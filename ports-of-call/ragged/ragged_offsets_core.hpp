#pragma once
// ragged_offsets_core.hpp
//
// Backend-agnostic core for building contiguous ragged arrays (CSR-style: one contiguous
// values buffer plus one offsets array per nesting level).
//
// The public surface is provided by the backend wrappers (std / thrust / kokkos):
//   build_nd<T, DepthDims, Index>(n_root, body [, exec]) runs body(i, row) for each root
//   i in [0, n_root), where `row` is a vector-like proxy supporting
//     * resize(n), operator[](j), emplace_back()   on non-leaf levels
//     * resize(n), operator[](j), push_back(v)     on the leaf level
//   DepthDims >= 2 keeps levels 1..DepthDims-1 of offsets; DepthDims == 1 builds the same
//   rows as DepthDims == 2 but keeps only the concatenated values (ordered compaction).
//
//   build_multi<spec<T, DepthDims, Index>...>(n_root, body [, exec]) builds several arrays from
//   one body(i, row_0, ..., row_{N-1}), one row per spec, and returns a std::tuple of them
//   (structured bindings work). Each row follows the rules below for its own array.
//
//   Uniform levels: build_nd<T, DepthDims>(n_root, uniform<d...>(width...), body [, exec]), or
//   build_multi(n_root, body, spec<T, DepthDims>{}.uniform<d...>(width...)..., [exec]), makes
//   every node of level d (level 1 holds the roots) have exactly `width` entries at the next
//   level. Such a level stores no offsets and needs no count pass; an array whose levels are
//   all uniform is built in the fill pass alone. Its rows still take resize / push_back /
//   emplace_back, up to the width; reading back, every row has size() == width, and entries
//   the body did not write are uninitialized.
//
//   Resizable rows: build_nd<T, DepthDims>(n_root, resizable, body), or spec{}.resizable(),
//   gives every row a size as well as its built extent, its capacity. In the body, resize /
//   push_back / emplace_back set the size, as on std::vector, and reserve(n) raises only the
//   capacity; the capacity is the largest of these. On a non-leaf row, reserve(n, child_cap)
//   also gives each child j < n a capacity of child_cap(j), so rows can start empty with room
//   at every level (the body cannot reach a child past the row's size otherwise). After the
//   build, rows of a non-const array or view (on the host via a[i], in kernels via root())
//   take resize, push_back, emplace_back, assign and clear within their capacity, without
//   moving anything: growing exposes values set to the fill value and children that start
//   empty. clear_all(a) empties every row; compact(a) builds the ordinary array of the
//   visible entries. The roots are fixed, and offsets / values / total_leaves describe the
//   capacities.
//
//   refill_like<V>(existing, body [, exec]) fills new values of type V (default: the same
//   type) laid out like an existing array of depth >= 2, in a single fill pass that reuses its
//   offsets: the shape is never recounted.
//
//   build_from_counts<T, DepthDims>(n_root, counts, body [, exec]) builds from known row sizes:
//   `counts` points at the n_root per-row counts, or is counts(per_level...) with one array per
//   level (each covering every node of its level, in order). The body runs once, as a fill
//   pass; rows start at their counted size, so row[j] works without a resize, and a row may
//   be left with fewer values than its count.
//
// The body runs once per ragged level to count (DepthDims - 1 times when no level is uniform,
// once at depth 1, not at all when every level is uniform; for build_multi, as many times as
// the array with the most ragged levels needs) and once more to fill values, so it must be
// deterministic and must obey:
//   * Make the same resize / emplace_back / push_back calls with the same sizes in every pass.
//   * Sizes may only grow; shrinking a row with resize is not supported.
//   * Fill a leaf row with push_back, or resize it before assigning through operator[].
//     (Debug builds of the sequential depth-1 path reject indexing past a row's current size.)
//   * Element values are only meaningful in the fill pass. Pass a leaf row a callable,
//     row.push_back(f), or wrap the value as only_fill(row, f): either way f is called only in
//     the fill pass. push_back(f) applies when f() converts to T and f itself does not.
//   * To write a leaf row directly, use leaf_span() (or data()) after resizing it, in the fill
//     pass only: count-pass rows have no storage, so guard the code with
//     `if constexpr (is_fill_v<decltype(row)>)`.
//   * Count-pass rows have no size(): they do not track the sizes of every level (a child
//     reached through row[j] starts from 0 in each handle, and levels counted in a later pass
//     are not tracked at all). Keep the sizes the body sets in locals. Fill-pass rows, which
//     are all a build_from_counts body sees, do have size().
//   * Use a single handle per node: `auto child = row[j];` then work through `child`.
//     Each fresh handle appends from position 0, so `row[j].push_back(a); row[j].push_back(b);`
//     does not append twice.
//   * Elements the body never writes are left uninitialized.
//   * Index must be able to represent the number of nodes at every level and the number of
//     leaves. This is checked on the host for the std and Kokkos backends.
// Debug builds (no NDEBUG) check fill-pass writes against the counted sizes. Resizing a
// resizable row past its capacity after the build is checked in every build: past it, a row
// would silently overwrite the next row's values or sizes.
//
// Backend concept required by build_multi_impl:
//   struct Backend {
//     template <class U> using vector = ...;        // has size(); value semantics optional
//     static void resize(vector<U>& v, std::size_t n); // contents may be discarded and left
//                                                     // uninitialized (sized once per buffer)
//     static auto raw_ptr(Vec& v);                  // U* or const U*, following Vec's constness
//     static std::size_t inclusive_scan(vector<Index>& v, Exec exec);   // in place; returns the
//                                                                        // total; blocks the host
//     static constexpr bool sequential = true;  // optional: roots run in order on the host, so
//                                               // bodies may be host-only and DepthDims == 1
//                                               // skips its offsets
//     static void for_each_index(std::size_t n, const F& f, Exec exec); // unless sequential:
//                                                                        // f(i), i in [0, n); may be async
//   };
//
// A backend header defines, in namespace <backend>::detail,
//   template <class Exec> using backend_for = ...;  // the Backend for an Exec argument
//   using default_exec = ...;                       // Exec when none is passed; Exec{} is used
// and then expands RAGGED_DETAIL_DEFINE_BACKEND_API() in namespace <backend>.

#include <ports-of-call/array.hpp>
#include <ports-of-call/portability.hpp>
#include <ports-of-call/portable_errors.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <limits>
#include <ranges>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>

namespace ragged_detail {

// On device, std::span needs relaxed constexpr (nvcc: --expt-relaxed-constexpr).
template <class T>
using span = std::span<T>;

// ============================================================
// only_fill(row, f): f() in the fill pass, a default-constructed dummy in count passes
// ============================================================

struct NoOpValue {
  template <class R>
  PORTABLE_FORCEINLINE_FUNCTION constexpr operator R() const noexcept {
    return R{};
  }
};

template <class Row, class F>
PORTABLE_FORCEINLINE_FUNCTION auto only_fill(const Row &, F &&f) {
  if constexpr (Row::is_fill_phase) {
    return f();
  } else {
    return NoOpValue{};
  }
}

// True for fill-pass rows; pass decltype(row). A trait rather than a function, because before
// C++23 a reference parameter cannot appear in a constant expression: some compilers reject
// both `if constexpr (is_fill(row))` and `if constexpr (row.is_fill_phase)`.
template <class Row>
inline constexpr bool is_fill_v = std::remove_cvref_t<Row>::is_fill_phase;

// push_back(f) calls f() in the fill pass only. A callable that itself converts to T is stored
// as a value instead, so push_back(t) keeps its meaning when T is constructible from a lambda.
template <class F, class T>
concept fill_callable = std::is_invocable_v<F &> &&
                        std::is_convertible_v<std::invoke_result_t<F &>, T> &&
                        !std::is_convertible_v<F, T>;

// Count-pass stand-in for a leaf element: swallows assignments.
struct NoOpElem {
  template <class U>
  PORTABLE_FORCEINLINE_FUNCTION constexpr NoOpElem &operator=(const U &) noexcept {
    return *this;
  }
};

// Device-friendly table of per-level offsets pointers. Entry d is valid for d = 1..Depth-1.
template <class Index, int Depth>
using offsets_table = PortsOfCall::array<const Index *, Depth>;

// Layout bits (the U / Layout template argument), fixed at compile time:
// * Bit d set: level d is uniform. Every node of a uniform level has the same number of
//   entries at the next level (its width, a runtime value), so the level stores that width
//   instead of offsets: node k owns [k * width, (k + 1) * width).
// * resizable_rows: every row also has a size, at most its built extent (its capacity), that
//   can change after the build, as std::vector sizes do. One sizes array per level.
template <int... Levels>
inline constexpr unsigned uniform_levels = ((1u << Levels) | ... | 0u);
inline constexpr unsigned resizable_rows = 1u << 31;

constexpr bool is_uniform_level(const unsigned U, const int d) { return ((U >> d) & 1u) != 0; }
constexpr bool has_uniform_levels(const unsigned U) { return (U & ~resizable_rows) != 0; }
constexpr bool is_resizable(const unsigned U) { return (U & resizable_rows) != 0; }

// Per-level shape. Entry d is valid for d = 1..Depth-1: offsets for ragged levels, widths for
// uniform ones, and the row sizes when rows are resizable. The parts a layout does not use
// are empty bases, so they cost nothing.
template <class Index, int Depth, bool>
struct level_widths {
  PortsOfCall::array<Index, Depth> width{};
};
template <class Index, int Depth>
struct level_widths<Index, Depth, false> {};

template <class Index, int Depth, bool>
struct level_sizes {
  PortsOfCall::array<Index *, Depth> sizes{};
};
template <class Index, int Depth>
struct level_sizes<Index, Depth, false> {};

template <class Index, int Depth, unsigned U>
struct level_table : level_widths<Index, Depth, has_uniform_levels(U)>,
                     level_sizes<Index, Depth, is_resizable(U)> {
  offsets_table<Index, Depth> off{};
};

// First entry, at level d + 1, of node k of level d.
template <int d, class Index, int Depth, unsigned U>
PORTABLE_FORCEINLINE_FUNCTION Index level_begin(const level_table<Index, Depth, U> &t,
                                                const Index k) {
  if constexpr (is_uniform_level(U, d)) {
    return static_cast<Index>(k * t.width[d]);
  } else {
    return t.off[d][k];
  }
}

// First entry, at level To, under node k of level From (From <= To).
template <int From, int To, class Index, int Depth, unsigned U>
PORTABLE_FORCEINLINE_FUNCTION Index descend(const level_table<Index, Depth, U> &t, const Index k) {
  if constexpr (From == To) {
    return k;
  } else {
    return descend<From + 1, To>(t, level_begin<From>(t, k));
  }
}

// ============================================================
// Read access: node views over finished offsets
// ============================================================

// Node at level Cur. Its children (or, at the leaf level, its values) occupy [b, e); with
// resizable rows that is the capacity, and the first size() of them are visible.
template <class E, int Depth, int Cur, class Index, unsigned U = 0>
struct NodeView : level_table<Index, Depth, U> {
  static_assert(1 <= Cur && Cur < Depth);
  static constexpr bool is_leaf = (Cur == Depth - 1);
  static constexpr bool resizable = is_resizable(U);
  using levels_t = level_table<Index, Depth, U>;

  E *values;
  Index node, b, e;

  PORTABLE_FORCEINLINE_FUNCTION NodeView(const levels_t &t, E *v, const Index k)
      : levels_t(t), values(v), node(k), b(level_begin<Cur>(t, k)),
        e(level_begin<Cur>(t, static_cast<Index>(k + 1))) {}

  PORTABLE_FORCEINLINE_FUNCTION std::size_t size() const noexcept {
    if constexpr (resizable) {
      return this->sizes[Cur][node];
    } else {
      return e - b;
    }
  }
  PORTABLE_FORCEINLINE_FUNCTION std::size_t capacity() const noexcept { return e - b; }
  PORTABLE_FORCEINLINE_FUNCTION bool empty() const noexcept { return size() == 0; }
  PORTABLE_FORCEINLINE_FUNCTION std::size_t extent(const int d) const noexcept {
    return (d == 0) ? size() : 0u;
  }

  PORTABLE_FORCEINLINE_FUNCTION auto operator[](const std::size_t j) const
    requires(!is_leaf)
  {
    return NodeView<E, Depth, Cur + 1, Index, U>(*this, values, static_cast<Index>(b + j));
  }
  PORTABLE_FORCEINLINE_FUNCTION E &operator[](const std::size_t j) const
    requires(is_leaf)
  {
    return values[b + j];
  }

  PORTABLE_FORCEINLINE_FUNCTION E *data() const
    requires(is_leaf)
  {
    return values + b;
  }
  PORTABLE_FORCEINLINE_FUNCTION span<E> leaf_span() const
    requires(is_leaf)
  {
    return span<E>(data(), size());
  }
  // A leaf row iterates over its values (range-for, std algorithms) and, as a contiguous range,
  // converts to a std::span like a std::vector does
  PORTABLE_FORCEINLINE_FUNCTION E *begin() const
    requires(is_leaf)
  {
    return data();
  }
  PORTABLE_FORCEINLINE_FUNCTION E *end() const
    requires(is_leaf)
  {
    return data() + size();
  }

  // Resizable rows, after the build: sizes change within the capacity, and nothing moves, so
  // references and views stay valid. Growing exposes entries as std::vector does: values
  // become the fill value, children start empty. Different rows may be resized concurrently.
  // The capacity is checked in every build: past it, a row would silently overwrite the next
  // row's values or sizes.
  // v fills the values a leaf row exposes; a non-leaf row's new children start empty.
  PORTABLE_FORCEINLINE_FUNCTION void resize(const std::size_t m, const E &v = E{}) const
    requires(resizable && !std::is_const_v<E>)
  {
    set_size(m, &v);
  }
  PORTABLE_FORCEINLINE_FUNCTION void assign(const std::size_t m, const E &v) const
    requires(resizable && is_leaf && !std::is_const_v<E>)
  {
    set_size(0, nullptr);
    set_size(m, &v);
  }
  PORTABLE_FORCEINLINE_FUNCTION void clear() const
    requires(resizable && !std::is_const_v<E>)
  {
    set_size(0, nullptr);
  }
  PORTABLE_FORCEINLINE_FUNCTION void push_back(const E &v) const
    requires(resizable && is_leaf && !std::is_const_v<E>)
  {
    set_size(size() + 1, &v);
  }
  PORTABLE_FORCEINLINE_FUNCTION auto emplace_back() const
    requires(resizable && !is_leaf && !std::is_const_v<E>)
  {
    const std::size_t j = size();
    set_size(j + 1, nullptr);
    return (*this)[j];
  }

 protected:
  // Sets the size to m <= capacity(). Exposed values get *fill (unless fill is null); exposed
  // children get size 0. The build's fill pass uses set_size_unchecked: its writes are
  // already checked against the counted capacity, in debug builds as for every array.
  PORTABLE_FORCEINLINE_FUNCTION void set_size(const std::size_t m, const E *fill) const
    requires(resizable)
  {
    PORTABLE_ALWAYS_REQUIRE(m <= capacity(), "ragged: resize exceeds the row's capacity");
    set_size_unchecked(m, fill);
  }
  PORTABLE_FORCEINLINE_FUNCTION void set_size_unchecked(const std::size_t m, const E *fill) const
    requires(resizable)
  {
    Index &n = this->sizes[Cur][node];
    for (std::size_t k = n; k < m; ++k) {
      if constexpr (is_leaf) {
        if (fill) values[b + k] = *fill;
      } else {
        this->sizes[Cur + 1][b + k] = 0;
      }
    }
    n = static_cast<Index>(m);
  }
};

} // namespace ragged_detail

// Node views do not own their values, so a span or subrange of a row returned by value is valid
template <class E, int Depth, int Cur, class Index, unsigned U>
inline constexpr bool std::ranges::enable_borrowed_range<
    ragged_detail::NodeView<E, Depth, Cur, Index, U>> = true;

namespace ragged_detail {

// Root of a ragged array, and the public ragged::view for Depth >= 2: a non-owning view over
// a values pointer and, per level, prefix offsets (or a width, for uniform levels). It never
// allocates or frees, must not outlive the buffers it points at, and is trivially copyable, so
// it can be passed into kernels (copying it copies pointers). Index may be signed, e.g. int
// offsets from host codes.
template <class E, int Depth, class Index, unsigned U = 0>
struct RootView : level_table<Index, Depth, U> {
  static_assert(Depth >= 2);
  static_assert(std::is_integral_v<Index>, "Index must be an integral type.");
  using levels_t = level_table<Index, Depth, U>;

  E *values = nullptr;
  std::size_t n_root = 0;

  RootView() = default;
  // values: every leaf, rows back to back. Then one argument per level d = 1..Depth-1, in
  // order: for a ragged level, its n_d + 1 prefix offsets (first entry 0, n_1 = n_root), where
  // node k owns [offsets_d[k], offsets_d[k + 1]) of the next level (of values at the last);
  // for a uniform level, its width.
  template <class... Levels>
    requires(sizeof...(Levels) == Depth - 1)
  PORTABLE_FORCEINLINE_FUNCTION RootView(E *v, const std::size_t n, const Levels... levels)
      : values(v), n_root(n) {
    static_assert(!is_resizable(U), "ragged::view: caller buffers carry no row sizes");
    set_levels(std::make_integer_sequence<int, Depth - 1>{}, levels...);
  }
  // A view of T converts to a view of const T.
  template <class T>
    requires(std::is_same_v<E, const T>)
  PORTABLE_FORCEINLINE_FUNCTION RootView(const RootView<T, Depth, Index, U> &o)
      : levels_t(o), values(o.values), n_root(o.n_root) {}

  PORTABLE_FORCEINLINE_FUNCTION std::size_t size() const noexcept { return n_root; }
  PORTABLE_FORCEINLINE_FUNCTION bool empty() const noexcept { return n_root == 0; }
  PORTABLE_FORCEINLINE_FUNCTION std::size_t extent(const int d) const noexcept {
    return (d == 0) ? n_root : 0u;
  }
  PORTABLE_FORCEINLINE_FUNCTION auto operator[](const std::size_t i) const {
    return NodeView<E, Depth, 1, Index, U>(*this, values, static_cast<Index>(i));
  }

 private:
  template <int... D, class... Levels>
  PORTABLE_FORCEINLINE_FUNCTION void set_levels(std::integer_sequence<int, D...>,
                                                const Levels... levels) {
    (set_level<D + 1>(levels), ...);
  }
  template <int d, class L>
  PORTABLE_FORCEINLINE_FUNCTION void set_level(const L level) {
    if constexpr (is_uniform_level(U, d)) {
      static_assert(std::is_integral_v<L>, "ragged::view: a uniform level takes its width");
      this->width[d] = static_cast<Index>(level);
    } else {
      static_assert(std::is_convertible_v<L, const Index *>,
                    "ragged::view: a ragged level takes its prefix offsets");
      this->off[d] = level;
    }
  }
};

// The public ragged::view: std::span over the values at Depth 1, RootView otherwise.
template <class T, int Depth, class Index, unsigned U = 0>
using view_t = std::conditional_t<Depth == 1, span<T>, RootView<T, Depth, Index, U>>;

// ============================================================
// Count pass proxy for level Target
// ============================================================
//
// Cur <  Target: navigates through levels < Target (their finished offsets, or widths).
// Cur == Target: counts this node's children (or values). The root row (Target == 1) is the
//                only handle to its node, so it counts in a register and the kernel stores the
//                result; deeper nodes may have several handles, so they count in memory
//                (read-modify-write), which keeps fill-pass writes in bounds.
// Cur >  Target: inert.
// Uniform levels are never counted (Target is a ragged level).
// Handles are non-copyable so the root row cannot be duplicated (prvalue returns still work).

template <class T, int Depth, int Target, int Cur, class Index, unsigned U = 0>
struct CountRow : level_table<Index, Depth, U> {
  static_assert(1 <= Target && Target < Depth);
  static_assert(1 <= Cur && Cur < Depth);
  static_assert(!is_uniform_level(U, Target));
  static constexpr bool is_fill_phase = false;
  static constexpr bool is_leaf = (Cur == Depth - 1);
  static constexpr bool counts_in_memory = (Cur == Target && Target > 1);
  static constexpr bool resizable = is_resizable(U);
  using levels_t = level_table<Index, Depth, U>;

  Index *counts;
  Index id;         // Cur < Target: first child; Cur == Target: this node
  Index cursor = 0; // append position (Cur == Target == 1: the count itself)
  Index cap = 0;    // resizable rows: the largest size or reserve, which becomes the capacity

  PORTABLE_FORCEINLINE_FUNCTION CountRow(const levels_t &t, Index *c, const Index node)
      : levels_t(t), counts(c), id(node) {
    if constexpr (Cur < Target) id = level_begin<Cur>(t, node);
  }
  CountRow(const CountRow &) = delete;
  CountRow &operator=(const CountRow &) = delete;

  PORTABLE_FORCEINLINE_FUNCTION void resize(const std::size_t n) {
    cursor = static_cast<Index>(n);
    if constexpr (resizable) {
      note_capacity(cursor);
    } else if constexpr (counts_in_memory) {
      counts[id] = cursor;
    }
  }
  PORTABLE_FORCEINLINE_FUNCTION void reserve(const std::size_t n)
    requires(resizable)
  {
    note_capacity(static_cast<Index>(n));
  }
  // Also reserves child_capacity(j) for each child j < n (counted in the pass of their level).
  template <class F>
  PORTABLE_FORCEINLINE_FUNCTION void reserve(const std::size_t n, const F &child_capacity)
    requires(resizable && !is_leaf)
  {
    note_capacity(static_cast<Index>(n));
    if constexpr (Cur < Target)
      for (std::size_t j = 0; j < n; ++j)
        child(static_cast<Index>(j)).reserve(static_cast<std::size_t>(child_capacity(j)));
  }
  // What this row adds to the count: its capacity for resizable rows, else its size.
  PORTABLE_FORCEINLINE_FUNCTION Index counted() const { return resizable ? cap : cursor; }

  PORTABLE_FORCEINLINE_FUNCTION auto operator[](const std::size_t j) const
    requires(!is_leaf)
  {
    return child(static_cast<Index>(j));
  }
  PORTABLE_FORCEINLINE_FUNCTION NoOpElem operator[](std::size_t) const
    requires(is_leaf)
  {
    return {};
  }

  PORTABLE_FORCEINLINE_FUNCTION auto emplace_back()
    requires(!is_leaf)
  {
    const Index j = cursor;
    grow();
    return child(j);
  }
  PORTABLE_FORCEINLINE_FUNCTION void push_back(const T &)
    requires(is_leaf)
  {
    grow();
  }
  template <fill_callable<T> F>
  PORTABLE_FORCEINLINE_FUNCTION void push_back(F &&)
    requires(is_leaf)
  {
    grow();
  }

 private:
  // A plain increment keeps the common path fast; resizable rows track the largest size or
  // reserve instead, since their size may shrink during the build.
  PORTABLE_FORCEINLINE_FUNCTION void grow() {
    ++cursor;
    if constexpr (resizable) {
      note_capacity(cursor);
    } else if constexpr (counts_in_memory) {
      ++counts[id];
    }
  }
  PORTABLE_FORCEINLINE_FUNCTION void note_capacity(const Index n) {
    if (n > cap) cap = n;
    if constexpr (counts_in_memory)
      if (cap > counts[id]) counts[id] = cap;
  }
  PORTABLE_FORCEINLINE_FUNCTION auto child(const Index j) const {
    using child_t = CountRow<T, Depth, Target, Cur + 1, Index, U>;
    if constexpr (Cur < Target) {
      return child_t(*this, counts, static_cast<Index>(id + j));
    } else {
      return child_t(*this, counts, Index(0));
    }
  }
};

// ============================================================
// Fill pass proxy
// ============================================================

// Writes are checked against the row's extent: its counted size, the width on a uniform level,
// or the capacity with resizable rows. A row may hold fewer entries than that (the rest stay
// uninitialized) but never more. With resizable rows the row's size is recorded as it changes;
// children exposed by growing a row start empty.
template <class T, int Depth, int Cur, class Index, unsigned U = 0>
struct FillRow : NodeView<T, Depth, Cur, Index, U> {
  using base_t = NodeView<T, Depth, Cur, Index, U>;
  using base_t::is_leaf;
  using base_t::resizable;
  using typename base_t::levels_t;
  static constexpr bool is_fill_phase = true;

  Index cursor = 0;

  PORTABLE_FORCEINLINE_FUNCTION FillRow(const levels_t &t, T *v, const Index node)
      : base_t(t, v, node) {}
  FillRow(const FillRow &) = delete;
  FillRow &operator=(const FillRow &) = delete;
  // After-build operations of resizable rows; a body uses resize instead.
  void clear() const = delete;
  void assign(std::size_t, const T &) const = delete;

  PORTABLE_FORCEINLINE_FUNCTION void resize(const std::size_t n) {
    PORTABLE_REQUIRE(n <= this->capacity(),
                     "ragged::build_nd: fill pass resize exceeds counted size");
    cursor = static_cast<Index>(n);
    record();
  }
  PORTABLE_FORCEINLINE_FUNCTION void reserve(std::size_t)
    requires(resizable)
  {}
  template <class F>
  PORTABLE_FORCEINLINE_FUNCTION void reserve(std::size_t, const F &)
    requires(resizable && !is_leaf)
  {}

  PORTABLE_FORCEINLINE_FUNCTION auto operator[](const std::size_t j) const
    requires(!is_leaf)
  {
    PORTABLE_REQUIRE(j < this->size(), "ragged::build_nd: row index out of range");
    return FillRow<T, Depth, Cur + 1, Index, U>(*this, this->values,
                                                static_cast<Index>(this->b + j));
  }
  PORTABLE_FORCEINLINE_FUNCTION T &operator[](const std::size_t j) const
    requires(is_leaf)
  {
    PORTABLE_REQUIRE(j < this->size(), "ragged::build_nd: row index out of range");
    return this->values[this->b + j];
  }

  PORTABLE_FORCEINLINE_FUNCTION auto emplace_back()
    requires(!is_leaf)
  {
    PORTABLE_REQUIRE(cursor < this->capacity(),
                     "ragged::build_nd: emplace_back exceeds counted size");
    const Index j = cursor++;
    record();
    return FillRow<T, Depth, Cur + 1, Index, U>(*this, this->values,
                                                static_cast<Index>(this->b + j));
  }
  PORTABLE_FORCEINLINE_FUNCTION void push_back(const T &v)
    requires(is_leaf)
  {
    PORTABLE_REQUIRE(cursor < this->capacity(),
                     "ragged::build_nd: push_back exceeds counted size");
    this->values[this->b + cursor++] = v;
    record();
  }
  template <fill_callable<T> F>
  PORTABLE_FORCEINLINE_FUNCTION void push_back(F &&f)
    requires(is_leaf)
  {
    push_back(static_cast<T>(f()));
  }

 private:
  // Resizable rows: the size follows the cursor; values are left for the body to write.
  PORTABLE_FORCEINLINE_FUNCTION void record() {
    if constexpr (resizable) this->set_size_unchecked(cursor, nullptr);
  }
};

// ============================================================
// Depth-1 count / fill proxies (sequential backends only)
// ============================================================
//
// Roots run in order on the host, so both passes advance one running position: the count
// pass only needs the total, and the fill pass writes rows back to back. No offsets are
// allocated, so the memory high-water mark is exactly the values. Host-only, hence
// POC_ALWAYS_INLINE.
//
// Design tradeoff: a single pass appending into a growing buffer would evaluate the body only
// once, but geometric growth leaves up to 2x spare capacity and briefly holds the old and new
// buffers together during each regrowth. Counting first makes the allocation exact at the
// cost of a second body evaluation per root. That cost matters most when few values are kept
// (the body is then mostly mask evaluation, so the build approaches 2x a push_back loop); when
// most values are kept, skipping the regrowth copies makes this faster than push_back.
//
// Both rows hold the shared position by reference and record their own start b, so each
// row's size is pos - b. The resize / push_back semantics match CountRow / FillRow: resize(n)
// sets the row's size to n, and push_back appends after the current size.

// True when Backend runs roots in order on the host (opt-in via `sequential = true`).

template <class Backend>
inline constexpr bool is_sequential_v = requires { requires Backend::sequential; };

// Count pass: tracks sizes only. Values are discarded (operator[] returns a sink and
// only_fill skips its lambda), so this pass never touches the values buffer.
template <class T>
struct SeqCountRow {
  static constexpr bool is_fill_phase = false;
  static constexpr bool is_leaf = true;

  std::size_t &pos; // values counted so far, shared by all rows
  std::size_t b;    // this row's first value

  POC_ALWAYS_INLINE explicit SeqCountRow(std::size_t &p) : pos(p), b(p) {}
  SeqCountRow(const SeqCountRow &) = delete;
  SeqCountRow &operator=(const SeqCountRow &) = delete;

  POC_ALWAYS_INLINE void resize(const std::size_t n) { pos = b + n; }
  POC_ALWAYS_INLINE NoOpElem operator[](std::size_t) const { return {}; }
  POC_ALWAYS_INLINE void push_back(const T &) { ++pos; }
  template <fill_callable<T> F>
  POC_ALWAYS_INLINE void push_back(F &&) {
    ++pos;
  }
};

// Fill pass: writes into the exactly-sized values buffer. The debug checks catch bodies whose
// fill pass would write past the counted total; per-row consistency with the count pass is
// not checked (no per-row counts are kept), but ArrayBuilder::result checks the total.
template <class T>
struct SeqFillRow {
  static constexpr bool is_fill_phase = true;
  static constexpr bool is_leaf = true;

  T *values;
  std::size_t &pos;  // end of the values written so far, shared by all rows
  std::size_t b;     // this row's first value
  std::size_t total; // counted number of values, for debug checks

  POC_ALWAYS_INLINE SeqFillRow(T *v, std::size_t &p, const std::size_t t)
      : values(v), pos(p), b(p), total(t) {}
  SeqFillRow(const SeqFillRow &) = delete;
  SeqFillRow &operator=(const SeqFillRow &) = delete;

  POC_ALWAYS_INLINE void resize(const std::size_t n) {
    PORTABLE_REQUIRE(b + n >= pos, "ragged::build_nd: resize may not shrink a row");
    PORTABLE_REQUIRE(b + n <= total, "ragged::build_nd: fill pass resize exceeds counted size");
    pos = b + n;
  }
  // Bounded by the row's current size, so a row must be resized before it is indexed.
  POC_ALWAYS_INLINE T &operator[](const std::size_t j) const {
    PORTABLE_REQUIRE(b + j < pos, "ragged::build_nd: row index out of range");
    return values[b + j];
  }
  POC_ALWAYS_INLINE void push_back(const T &v) {
    PORTABLE_REQUIRE(pos < total, "ragged::build_nd: push_back exceeds counted size");
    values[pos++] = v;
  }
  template <fill_callable<T> F>
  POC_ALWAYS_INLINE void push_back(F &&f) {
    push_back(static_cast<T>(f()));
  }

  // The row's current size: call after resizing it to its final size.
  POC_ALWAYS_INLINE T *data() const { return values + b; }
  POC_ALWAYS_INLINE span<T> leaf_span() const { return span<T>(data(), pos - b); }
};

// ============================================================
// Inert proxy: rows of an array with no work in the current pass
// ============================================================
//
// build_multi gives every array a row in every pass. An array that has already counted all
// of its levels gets an inert row in the remaining count passes: it accepts the same calls,
// discards them, and only_fill skips its lambda.

template <class T, int Depth, int Cur>
struct InertRow {
  static constexpr bool is_fill_phase = false;
  static constexpr bool is_leaf = (Cur == Depth - 1);

  InertRow() = default;
  InertRow(const InertRow &) = delete;
  InertRow &operator=(const InertRow &) = delete;

  PORTABLE_FORCEINLINE_FUNCTION void resize(std::size_t) {}
  PORTABLE_FORCEINLINE_FUNCTION void reserve(std::size_t) {}
  template <class F>
  PORTABLE_FORCEINLINE_FUNCTION void reserve(std::size_t, const F &)
    requires(!is_leaf)
  {}

  PORTABLE_FORCEINLINE_FUNCTION auto operator[](std::size_t) const
    requires(!is_leaf)
  {
    return InertRow<T, Depth, Cur + 1>();
  }
  PORTABLE_FORCEINLINE_FUNCTION NoOpElem operator[](std::size_t) const
    requires(is_leaf)
  {
    return {};
  }

  PORTABLE_FORCEINLINE_FUNCTION auto emplace_back()
    requires(!is_leaf)
  {
    return InertRow<T, Depth, Cur + 1>();
  }
  PORTABLE_FORCEINLINE_FUNCTION void push_back(const T &)
    requires(is_leaf)
  {}
  template <fill_callable<T> F>
  PORTABLE_FORCEINLINE_FUNCTION void push_back(F &&)
    requires(is_leaf)
  {}
};

// ============================================================
// Slots: one array's part of one pass
// ============================================================
//
// A slot holds the pointers one array needs for one pass and is cheap to copy into kernels.
// make_row(i) builds root i's row for that array; the optional finish(i, row) runs after the
// body returns.

// Count pass for level Target: writes all of out[0..n_Target] (out[k + 1] = size of node k).
template <class T, int Depth, int Target, class Index, unsigned U = 0>
struct CountSlot {
  level_table<Index, Depth, U> levels; // levels < Target
  Index *out;

  PORTABLE_FORCEINLINE_FUNCTION auto make_row(const std::size_t i) const {
    Index *counts = out + 1;
    if (i == 0) out[0] = 0;
    if constexpr (Target > 1) {
      // Zero the counts of the level-Target nodes owned by root i. These ranges partition
      // [0, n_Target), so no separate fill pass is needed.
      const Index lo = descend<1, Target>(levels, static_cast<Index>(i));
      const Index hi = descend<1, Target>(levels, static_cast<Index>(i + 1));
      for (Index k = lo; k < hi; ++k)
        counts[k] = 0;
    }
    return CountRow<T, Depth, Target, 1, Index, U>(levels, counts, static_cast<Index>(i));
  }
  template <class Row>
  PORTABLE_FORCEINLINE_FUNCTION void finish(const std::size_t i, const Row &row) const {
    if constexpr (Target == 1) out[i + 1] = row.counted();
  }
};

template <class T, int Depth, class Index, unsigned U = 0>
struct FillSlot {
  level_table<Index, Depth, U> levels;
  T *values;

  PORTABLE_FORCEINLINE_FUNCTION auto make_row(const std::size_t i) const {
    if constexpr (is_resizable(U)) levels.sizes[1][i] = 0; // deeper rows start empty as exposed
    return FillRow<T, Depth, 1, Index, U>(levels, values, static_cast<Index>(i));
  }
};

template <class T, int Depth>
struct InertSlot {
  PORTABLE_FORCEINLINE_FUNCTION auto make_row(std::size_t) const {
    return InertRow<T, Depth, 1>();
  }
};

// Sequential depth-1 slots: the running position lives in the host-side builder.
template <class T>
struct SeqCountSlot {
  std::size_t *pos;

  POC_ALWAYS_INLINE auto make_row(std::size_t) const { return SeqCountRow<T>(*pos); }
};

template <class T>
struct SeqFillSlot {
  T *values;
  std::size_t *pos;
  std::size_t total;

  POC_ALWAYS_INLINE auto make_row(std::size_t) const { return SeqFillRow<T>(values, *pos, total); }
};

// Kernel-friendly list of slots (std::tuple is not trivially copyable).
template <class... Slots>
struct slot_pack {};

template <class S, class... Rest>
struct slot_pack<S, Rest...> {
  S head;
  slot_pack<Rest...> tail;
};

inline slot_pack<> make_slot_pack() { return {}; }

template <class S, class... Rest>
slot_pack<S, Rest...> make_slot_pack(const S &s, const Rest &...rest) {
  return {s, make_slot_pack(rest...)};
}

// ============================================================
// Kernels (namespace scope: CUDA forbids host-function-local types as kernel arguments)
// ============================================================
//
// For root i, build one row per slot, call body(i, rows...), then finish each row. Rows are
// non-copyable, so each recursion level builds one in place instead of collecting them in a
// tuple. run_root_host is the host-only twin used by sequential backends, whose bodies may be
// host-only.

template <class Body, class Pack, class... Rows>
PORTABLE_FORCEINLINE_FUNCTION void run_root(const Body &body, const std::size_t i, const Pack &p,
                                            Rows &...rows) {
  if constexpr (std::is_same_v<Pack, slot_pack<>>) {
    body(i, rows...);
  } else {
    auto row = p.head.make_row(i);
    run_root(body, i, p.tail, rows..., row);
    if constexpr (requires { p.head.finish(i, row); }) p.head.finish(i, row);
  }
}

template <class Body, class Pack, class... Rows>
POC_ALWAYS_INLINE void run_root_host(const Body &body, const std::size_t i, const Pack &p,
                                     Rows &...rows) {
  if constexpr (std::is_same_v<Pack, slot_pack<>>) {
    body(i, rows...);
  } else {
    auto row = p.head.make_row(i);
    run_root_host(body, i, p.tail, rows..., row);
    if constexpr (requires { p.head.finish(i, row); }) p.head.finish(i, row);
  }
}

// Copies per-node counts into the entries of an offsets array before its scan:
// out[0] = 0 and out[k + 1] = counts[k], for k in [0, n).
template <class Index, class Count>
struct CountsToOffsets {
  const Count *counts;
  Index *out;

  PORTABLE_INLINE_FUNCTION void operator()(const std::size_t k) const {
    if (k == 0) {
      out[0] = 0;
    } else {
      if constexpr (std::is_signed_v<Count>)
        PORTABLE_REQUIRE(counts[k - 1] >= 0, "ragged::build_from_counts: negative count");
      out[k] = static_cast<Index>(counts[k - 1]);
    }
  }
};

template <class Body, class Pack>
struct PassKernel {
  Body body;
  Pack slots;

  PORTABLE_INLINE_FUNCTION void operator()(const std::size_t i) const { run_root(body, i, slots); }
};

// ============================================================
// Owning container: contiguous values + offsets
// ============================================================

template <class Backend, class T, int DepthDims, class Index, unsigned Layout = 0>
struct ContiguousRaggedOffsets {
  static_assert(DepthDims >= 1);
  static_assert(std::is_integral_v<Index> && std::is_unsigned_v<Index>,
                "Index must be an unsigned integral type.");
  static_assert((Layout & ~resizable_rows & ~((1u << DepthDims) - 2u)) == 0,
                "ragged: uniform levels must be in [1, DepthDims)");
  static_assert(DepthDims >= 2 || !is_resizable(Layout), "ragged: a depth-1 array has no rows");

  template <class U>
  using vec_t = typename Backend::template vector<U>;

  using value_type = T;
  using index_type = Index;

  // For d = 1..DepthDims-1, node k of level d owns [offsets[d][k], offsets[d][k+1]) of the
  // next level (values at the last level). offsets[0] is unused; DepthDims == 1 keeps none.
  // All offsets are empty when n_root == 0. A uniform level d keeps no offsets: node k owns
  // [k * widths[d], (k + 1) * widths[d]). With resizable rows, sizes[d][k] is the size of node
  // k of level d, and the offsets, widths, values and total_leaves describe the capacities.
  // Copies share all of these, as Kokkos::View copies do (the Thrust backend copies them).
  std::array<vec_t<Index>, DepthDims> offsets{};
  std::array<Index, DepthDims> widths{};
  std::array<vec_t<Index>, DepthDims> sizes{};
  vec_t<T> values{};

  std::size_t n_root = 0;
  std::size_t total_leaves = 0;

  // The public view (view_t), cheap to copy into kernels: span<T> of all values for
  // DepthDims == 1, otherwise root[i][j]...[k]. Views alias this container's storage.
  // Host-side; always inlined, as host loops reach every row through root() or a[i].
  POC_ALWAYS_INLINE view_t<T, DepthDims, Index, Layout> root() { return make_root<T>(*this); }
  POC_ALWAYS_INLINE view_t<const T, DepthDims, Index, Layout> root() const {
    return make_root<const T>(*this);
  }

  // Container access, as for a nested std::vector: a[i] is root()[i] (row i, or value i at
  // DepthDims == 1), and size() / empty() count those. Host-side: on GPU backends the rows
  // point at device memory, so read them only where that memory is accessible; pass root() to
  // kernels.
  POC_ALWAYS_INLINE decltype(auto) operator[](const std::size_t i) { return root()[i]; }
  POC_ALWAYS_INLINE decltype(auto) operator[](const std::size_t i) const { return root()[i]; }
  std::size_t size() const noexcept {
    if constexpr (DepthDims == 1) {
      return total_leaves;
    } else {
      return n_root;
    }
  }
  bool empty() const noexcept { return size() == 0; }

  // Raw pointers to the owned allocations, the same on every backend (device memory on GPU
  // backends). Non-owning: valid until this container is destroyed or reassigned.
  // values_ptr() has total_leaves elements; offsets_ptr(d), d in [1, DepthDims), has
  // offsets[d].size() elements (none for a uniform level).
  T *values_ptr() { return Backend::raw_ptr(values); }
  const T *values_ptr() const { return Backend::raw_ptr(values); }
  Index *offsets_ptr(const int d)
    requires(DepthDims >= 2)
  {
    PORTABLE_REQUIRE(1 <= d && d < DepthDims, "ragged: offsets level out of range");
    return Backend::raw_ptr(offsets[d]);
  }
  const Index *offsets_ptr(const int d) const
    requires(DepthDims >= 2)
  {
    PORTABLE_REQUIRE(1 <= d && d < DepthDims, "ragged: offsets level out of range");
    return Backend::raw_ptr(offsets[d]);
  }

  void destroy() { *this = ContiguousRaggedOffsets{}; }

 private:
  template <class E, class Self>
  POC_ALWAYS_INLINE static auto make_root(Self &self) {
    E *v = Backend::raw_ptr(self.values);
    if constexpr (DepthDims == 1) {
      return span<E>(v, self.total_leaves);
    } else {
      RootView<E, DepthDims, Index, Layout> r;
      for (int d = 1; d < DepthDims; ++d) {
        r.off[d] = Backend::raw_ptr(self.offsets[d]);
        if constexpr (has_uniform_levels(Layout)) r.width[d] = self.widths[d];
        // A const container gives a const view, which never writes the sizes.
        if constexpr (is_resizable(Layout))
          r.sizes[d] = const_cast<Index *>(Backend::raw_ptr(self.sizes[d]));
      }
      r.values = v;
      r.n_root = self.n_root;
      return r;
    }
  }
};

// ============================================================
// Builder
// ============================================================

template <class Index>
inline void require_fits(const std::size_t n) {
  PORTABLE_ALWAYS_REQUIRE(n <= static_cast<std::size_t>((std::numeric_limits<Index>::max)()),
                          "ragged::build_nd: Index type is too narrow for this ragged array");
}

// Host-side helper for views over data that only has per-row counts: writes the n + 1 prefix
// offsets out[0] = 0, out[i + 1] = out[i] + counts[i] (host memory) and returns the total.
template <class Count, class Index>
std::size_t offsets_from_counts(const Count *counts, const std::size_t n, Index *out) {
  std::size_t total = 0;
  out[0] = 0;
  for (std::size_t i = 0; i < n; ++i) {
    total += static_cast<std::size_t>(counts[i]);
    require_fits<Index>(total);
    out[i + 1] = static_cast<Index>(total);
  }
  return total;
}

// Layout options for build_nd or a spec object: uniform<d...>(width...) makes levels d...
// uniform with those widths, resizable makes rows resizable; combine them with |.
template <unsigned L>
struct shape_t {
  static constexpr unsigned layout = L;
  std::array<std::size_t, 32> width{}; // entry d: the width of uniform level d

  template <unsigned L2>
  constexpr shape_t<L | L2> operator|(const shape_t<L2> &o) const {
    shape_t<L | L2> out;
    for (int d = 0; d < 32; ++d)
      out.width[d] = is_uniform_level(L, d) ? width[d] : o.width[d];
    return out;
  }
};

template <int... Levels, class... W>
  requires(sizeof...(Levels) >= 1 && sizeof...(Levels) == sizeof...(W) &&
           (std::is_integral_v<W> && ...))
constexpr shape_t<uniform_levels<Levels...>> uniform(const W... w) {
  static_assert(((1 <= Levels && Levels < 31) && ...), "ragged: uniform levels start at 1");
  shape_t<uniform_levels<Levels...>> out;
  ((out.width[Levels] = static_cast<std::size_t>(w)), ...);
  return out;
}

inline constexpr shape_t<resizable_rows> resizable{};

template <class>
inline constexpr bool is_shape_v = false;
template <unsigned L>
inline constexpr bool is_shape_v<shape_t<L>> = true;

// One array of a build_multi call: element type, depth, index type and layout, as in
// build_nd. A spec type describes a plain ragged array; a spec object can also carry layout
// options: spec<double, 3>{}.uniform<2>(m), spec<double, 2>{}.resizable(), or .with(shape).
template <class T, int DepthDims, class Index = std::size_t, unsigned Layout = 0>
struct spec {
  using value_type = T;
  using index_type = Index;
  static constexpr int depth = DepthDims;
  static constexpr unsigned layout = Layout;

  std::array<std::size_t, DepthDims> width{}; // entry d: the width of uniform level d

  template <unsigned L>
  constexpr auto with(const shape_t<L> &shape) const {
    spec<T, DepthDims, Index, Layout | L> out; // the array type checks the levels
    for (int d = 0; d < DepthDims; ++d)
      out.width[d] = is_uniform_level(L, d) ? shape.width[d] : width[d];
    return out;
  }
  template <int... Levels, class... W>
  constexpr auto uniform(const W... w) const {
    return with(::ragged_detail::uniform<Levels...>(w...));
  }
  constexpr auto resizable() const { return with(::ragged_detail::resizable); }
};

template <class>
inline constexpr bool is_spec_v = false;
template <class T, int DepthDims, class Index, unsigned Layout>
inline constexpr bool is_spec_v<spec<T, DepthDims, Index, Layout>> = true;

// f(i) for i in [0, n): in order on the host for sequential backends, else on the backend.
template <class Backend, class F, class Exec>
void for_each_root(const std::size_t n, const F &f, Exec exec) {
  if constexpr (is_sequential_v<Backend>) {
    for (std::size_t i = 0; i < n; ++i)
      f(i);
  } else {
    Backend::for_each_index(n, f, exec);
  }
}

// Host-side build state of one array.
template <class Backend, class Spec>
struct ArrayBuilder {
  using T = typename Spec::value_type;
  using Index = typename Spec::index_type;
  static constexpr int depth = Spec::depth;
  static constexpr unsigned U = Spec::layout;
  using out_t = ContiguousRaggedOffsets<Backend, T, depth, Index, U>;

  // Depth 1 on a sequential backend uses the exact-allocation path (see "Depth-1 count / fill
  // proxies"). Otherwise depth 1 builds the depth-2 rows and drops their offsets at the end.
  static constexpr bool seq_flat = (depth == 1 && is_sequential_v<Backend>);
  static constexpr int rows_depth = (depth == 1) ? 2 : depth;

  // Each ragged level is counted in its own pass, in level order; uniform levels need none.
  static constexpr int counted_level(int pass) {
    for (int d = 1; d < rows_depth; ++d)
      if (!is_uniform_level(U, d) && --pass == 0) return d;
    return rows_depth;
  }
  static constexpr int n_count_passes = [] {
    int n = 0;
    while (counted_level(n + 1) < rows_depth)
      ++n;
    return n;
  }();

  using fill_row_t =
      std::conditional_t<seq_flat, SeqFillRow<T>, FillRow<T, rows_depth, 1, Index, U>>;

  template <class V>
  using vec_t = typename Backend::template vector<V>;

  std::array<vec_t<Index>, rows_depth> offsets{};
  vec_t<T> values{};
  level_table<Index, rows_depth, U> levels{}; // the offsets so far, and the uniform widths
  std::array<vec_t<Index>, rows_depth> sizes{};  // resizable rows: one size per node and level
  std::array<std::size_t, rows_depth> nodes{};   // nodes on each level, once known
  std::size_t n_nodes; // nodes on `level`; the number of leaves once level == rows_depth
  int level = 1;
  std::size_t pos = 0; // running position of the sequential depth-1 path

  ArrayBuilder(const std::size_t n_root, const Spec &s) : n_nodes(n_root) {
    require_fits<Index>(n_root);
    nodes[1] = n_root;
    if constexpr (has_uniform_levels(U)) {
      for (int d = 1; d < rows_depth; ++d) {
        if (!is_uniform_level(U, d)) continue;
        require_fits<Index>(s.width[d]);
        levels.width[d] = static_cast<Index>(s.width[d]);
      }
    }
  }

  // Steps n_nodes down through uniform levels until it counts the nodes of level d. Ragged
  // levels are always counted before this is reached, so only uniform levels are crossed.
  void advance_to(const int d) {
    if constexpr (has_uniform_levels(U)) {
      for (; level < d; ++level) {
        const std::size_t w = levels.width[level];
        PORTABLE_ALWAYS_REQUIRE(w == 0 || n_nodes <= (std::numeric_limits<Index>::max)() / w,
                                "ragged::build_nd: Index type is too narrow for this ragged array");
        n_nodes *= w;
        if (level + 1 < rows_depth) nodes[level + 1] = n_nodes;
      }
    }
  }

  // Slot for count pass P, which counts this array's P-th ragged level.
  template <int P>
  auto count_slot() {
    if constexpr (P > n_count_passes) {
      return InertSlot<T, rows_depth>{};
    } else if constexpr (seq_flat) {
      return SeqCountSlot<T>{&pos};
    } else {
      constexpr int L = counted_level(P);
      advance_to(L);
      Backend::resize(offsets[L], n_nodes + 1);
      return CountSlot<T, rows_depth, L, Index, U>{levels, Backend::raw_ptr(offsets[L])};
    }
  }

  // After count pass P: finish the level it counted.
  template <int P, class Exec>
  void after_count(Exec exec) {
    if constexpr (P <= n_count_passes) {
      constexpr int L = counted_level(P);
      if constexpr (seq_flat) {
        n_nodes = pos;
        level = L + 1;
      } else {
        scan_level<L>(exec);
      }
    }
  }

  // Level L from per-node counts instead of a count pass.
  template <int L, class Count, class Exec>
  void set_counts(const Count *counts, Exec exec) {
    static_assert(!seq_flat && !is_uniform_level(U, L));
    advance_to(L);
    Backend::resize(offsets[L], n_nodes + 1);
    for_each_root<Backend>(n_nodes + 1,
                           CountsToOffsets<Index, Count>{counts, Backend::raw_ptr(offsets[L])}, exec);
    scan_level<L>(exec);
  }

  // Scans level L's counts into offsets; n_nodes becomes the node count of level L + 1.
  template <int L, class Exec>
  void scan_level(Exec exec) {
    n_nodes = Backend::inclusive_scan(offsets[L], exec);
    levels.off[L] = Backend::raw_ptr(offsets[L]);
    require_fits<Index>(n_nodes);
    if constexpr (L + 1 < rows_depth) nodes[L + 1] = n_nodes;
    level = L + 1;
  }

  // Allocates the values (once, exactly) and returns the fill-pass slot.
  auto fill_slot() {
    advance_to(rows_depth);
    Backend::resize(values, n_nodes);
    if constexpr (is_resizable(U)) {
      for (int d = 1; d < rows_depth; ++d) {
        Backend::resize(sizes[d], nodes[d]);
        levels.sizes[d] = Backend::raw_ptr(sizes[d]);
      }
    }
    if constexpr (seq_flat) {
      pos = 0;
      return SeqFillSlot<T>{Backend::raw_ptr(values), &pos, n_nodes};
    } else {
      return FillSlot<T, rows_depth, Index, U>{levels, Backend::raw_ptr(values)};
    }
  }

  out_t result(const std::size_t n_root) {
    // A shortfall means the body is not deterministic; the unwritten tail would be garbage.
    if constexpr (seq_flat)
      PORTABLE_REQUIRE(pos == n_nodes, "ragged::build_nd: fill pass wrote fewer values than counted");
    out_t out;
    out.n_root = n_root;
    out.total_leaves = n_nodes;
    out.values = std::move(values);
    if constexpr (depth >= 2) {
      out.offsets = std::move(offsets);
      out.sizes = std::move(sizes);
      if constexpr (has_uniform_levels(U))
        for (int d = 1; d < depth; ++d)
          out.widths[d] = levels.width[d];
    }
    return out;
  }
};

// One pass over the roots with one slot per array.
template <class Backend, class Body, class Exec, class... Slots>
void run_pass(const std::size_t n_root, const Body &body, Exec exec, const Slots &...slots) {
  const auto pack = make_slot_pack(slots...);
  if constexpr (is_sequential_v<Backend>) {
    // Roots run in order on the host; calling the body directly lets it be host-only.
    for (std::size_t i = 0; i < n_root; ++i)
      run_root_host(body, i, pack);
  } else {
    Backend::for_each_index(n_root, PassKernel<Body, std::decay_t<decltype(pack)>>{body, pack},
                            exec);
  }
}

// Builds every array in one set of passes: pass P counts the P-th ragged level of each array
// that has one (the others get inert rows), and a final pass fills all of them. The body
// therefore runs (most ragged levels in any array) + 1 times per root, however many arrays
// there are; a depth-1 array counts as one ragged level, and an array whose levels are all
// uniform needs only the fill pass.
template <class Backend, class Body, class Exec, class... Specs>
std::tuple<typename ArrayBuilder<Backend, Specs>::out_t...>
build_multi_impl(const std::size_t n_root, const Body &body, Exec exec, const Specs &...specs) {
  using result_t = std::tuple<typename ArrayBuilder<Backend, Specs>::out_t...>;
  static_assert(sizeof...(Specs) >= 1, "ragged::build_multi: at least one array is required.");
  static_assert(std::is_invocable_v<const Body &, std::size_t,
                                    typename ArrayBuilder<Backend, Specs>::fill_row_t &...>,
                "ragged::build_nd / build_multi: body must be invocable as "
                "body(size_t, row...), with one row per array.");

  std::tuple<ArrayBuilder<Backend, Specs>...> arrays{ArrayBuilder<Backend, Specs>(n_root, specs)...};
  const auto results = [&] {
    return std::apply([&](auto &...a) { return result_t(a.result(n_root)...); }, arrays);
  };
  if (n_root == 0) return results();

  constexpr int n_passes = (std::max)({ArrayBuilder<Backend, Specs>::n_count_passes...});
  const auto count_pass = [&]<int P>(std::integral_constant<int, P>) {
    std::apply(
        [&](auto &...a) {
          run_pass<Backend>(n_root, body, exec, a.template count_slot<P>()...);
          (a.template after_count<P>(exec), ...);
        },
        arrays);
  };
  [&]<int... P>(std::integer_sequence<int, P...>) {
    (count_pass(std::integral_constant<int, P + 1>{}), ...);
  }(std::make_integer_sequence<int, n_passes>{});

  std::apply([&](auto &...a) { run_pass<Backend>(n_root, body, exec, a.fill_slot()...); },
             arrays);
  return results();
}

template <class Backend, class Spec, class Body, class Exec>
typename ArrayBuilder<Backend, Spec>::out_t build_nd_impl(const std::size_t n_root,
                                                          const Spec &s, const Body &body,
                                                          Exec exec) {
  return std::get<0>(build_multi_impl<Backend>(n_root, body, exec, s));
}

// Fill-only build over an existing array's shape: runs body(i, row) once per root, in a single
// fill pass, into new values of type V laid out like `like`. The result shares like's offsets
// where container copies share storage (std and Kokkos backends; the Thrust backend copies
// them). Rows may hold fewer entries than like's rows, never more; the rest stay uninitialized.
template <class V, class Backend, class T, int DepthDims, class Index, unsigned Layout,
          class Body, class Exec>
ContiguousRaggedOffsets<Backend, V, DepthDims, Index, Layout>
refill_like_impl(const ContiguousRaggedOffsets<Backend, T, DepthDims, Index, Layout> &like,
                 const Body &body, Exec exec) {
  static_assert(DepthDims >= 2, "ragged::refill_like: a depth-1 array keeps no row boundaries");
  static_assert(!is_resizable(Layout), "ragged::refill_like: rows are resizable; compact first");
  static_assert(
      std::is_invocable_v<const Body &, std::size_t, FillRow<V, DepthDims, 1, Index, Layout> &>,
      "ragged::refill_like: body must be invocable as body(size_t, row).");
  ContiguousRaggedOffsets<Backend, V, DepthDims, Index, Layout> out;
  out.n_root = like.n_root;
  out.total_leaves = like.total_leaves;
  out.offsets = like.offsets;
  out.widths = like.widths;
  if (out.n_root == 0) return out;

  Backend::resize(out.values, out.total_leaves);
  // root() is a view, and a view is its level table (offsets and widths) plus the values.
  run_pass<Backend>(out.n_root, body, exec,
                    FillSlot<V, DepthDims, Index, Layout>{out.root(), out.values_ptr()});
  return out;
}

// Resizable rows: clear_all empties every row (the roots stay); compact builds the ordinary
// array of exactly the visible entries.
template <class Index>
struct ClearRoots {
  Index *sizes;
  PORTABLE_INLINE_FUNCTION void operator()(const std::size_t i) const { sizes[i] = 0; }
};

template <class Backend, class T, int DepthDims, class Index, unsigned Layout, class Exec>
void clear_all_impl(ContiguousRaggedOffsets<Backend, T, DepthDims, Index, Layout> &a,
                    Exec exec) {
  static_assert(is_resizable(Layout), "ragged::clear_all: rows are not resizable");
  for_each_root<Backend>(a.n_root, ClearRoots<Index>{Backend::raw_ptr(a.sizes[1])}, exec);
}

// Body of compact(): copies root i's visible entries, level by level.
template <class View>
struct CopyVisible {
  View src;

  template <class Row>
  PORTABLE_INLINE_FUNCTION void operator()(const std::size_t i, Row &row) const {
    copy(src[i], row);
  }
  template <class Src, class Row>
  PORTABLE_INLINE_FUNCTION static void copy(const Src &from, Row &to) {
    for (std::size_t j = 0; j < from.size(); ++j) {
      if constexpr (Src::is_leaf) {
        to.push_back([&] { return from[j]; });
      } else {
        auto child = to.emplace_back();
        copy(from[j], child);
      }
    }
  }
};

template <class Backend, class T, int DepthDims, class Index, unsigned Layout, class Exec>
ContiguousRaggedOffsets<Backend, T, DepthDims, Index>
compact_impl(const ContiguousRaggedOffsets<Backend, T, DepthDims, Index, Layout> &a, Exec exec) {
  static_assert(DepthDims >= 2, "ragged::compact: a depth-1 array has no rows");
  return build_nd_impl<Backend>(a.n_root, spec<T, DepthDims, Index>{},
                                CopyVisible<decltype(a.root())>{a.root()}, exec);
}

// Per-node counts for each ragged level of build_from_counts, in level order; counts(p1, p2)
// for depth 3. Each array is read where the backend runs (device memory on GPU backends).
template <class... Count>
struct counts_t {
  std::tuple<const Count *...> per_level;
};

template <class... Count>
constexpr counts_t<Count...> counts(const Count *...per_level) {
  return {{per_level...}};
}

// Builds from known row sizes: the counts are scanned into offsets level by level, and the
// body runs once per root, as a fill pass, with every row already at its counted size.
template <class Backend, class T, int DepthDims, class Index, class... Count, class Body,
          class Exec>
ContiguousRaggedOffsets<Backend, T, DepthDims, Index>
build_from_counts_impl(const std::size_t n_root, const counts_t<Count...> &c, const Body &body,
                       Exec exec) {
  if constexpr (DepthDims == 1) {
    // The depth-2 rows, keeping only their values.
    auto rows = build_from_counts_impl<Backend, T, 2, Index>(n_root, c, body, exec);
    ContiguousRaggedOffsets<Backend, T, 1, Index> out;
    out.values = std::move(rows.values);
    out.n_root = rows.n_root;
    out.total_leaves = rows.total_leaves;
    return out;
  } else {
    static_assert(sizeof...(Count) == DepthDims - 1,
                  "ragged::build_from_counts: pass one counts array per level");
    static_assert(
        std::is_invocable_v<const Body &, std::size_t, FillRow<T, DepthDims, 1, Index> &>,
        "ragged::build_from_counts: body must be invocable as body(size_t, row).");
    ArrayBuilder<Backend, spec<T, DepthDims, Index>> a(n_root, {});
    if (n_root == 0) return a.result(0);
    [&]<std::size_t... L>(std::index_sequence<L...>) {
      (a.template set_counts<int(L) + 1>(std::get<L>(c.per_level), exec), ...);
    }(std::make_index_sequence<DepthDims - 1>{});
    run_pass<Backend>(n_root, body, exec, a.fill_slot());
    return a.result(n_root);
  }
}

// build_multi(n_root, body, spec_objects... [, exec]): the trailing argument is the execution
// argument unless it is a spec.
template <template <class> class BackendFor, class DefaultExec, class Body, class... Args>
auto build_multi_from_args(const std::size_t n_root, const Body &body, const Args &...args) {
  using args_t = std::tuple<std::remove_cvref_t<Args>...>;
  constexpr std::size_t n = sizeof...(Args);
  constexpr bool has_exec = !is_spec_v<std::tuple_element_t<n - 1, args_t>>;
  const auto all = std::forward_as_tuple(args...);
  const auto exec = [&] {
    if constexpr (has_exec) {
      return std::get<n - 1>(all);
    } else {
      return DefaultExec{};
    }
  }();
  return [&]<std::size_t... K>(std::index_sequence<K...>) {
    static_assert((is_spec_v<std::tuple_element_t<K, args_t>> && ...),
                  "ragged::build_multi: expected spec objects, then an optional exec");
    return build_multi_impl<BackendFor<std::remove_cvref_t<decltype(exec)>>>(
        n_root, body, exec, std::get<K>(all)...);
  }(std::make_index_sequence<has_exec ? n - 1 : n>{});
}

} // namespace ragged_detail

// Public names of a backend namespace: span, view, offsets_from_counts, only_fill, is_fill_v,
// ContiguousRagged, build_nd, uniform_levels, resizable_rows, uniform, resizable, spec,
// build_multi, refill_like, clear_all, compact, counts and build_from_counts.
// Exec is the backend's execution argument (Kokkos execution space, Thrust stream, or ignored
// by the std backend); backends whose Backend does not depend on it map every Exec to one type.
#define RAGGED_DETAIL_DEFINE_BACKEND_API()                                                     \
  template <class T>                                                                           \
  using span = ::ragged_detail::span<T>;                                                       \
                                                                                               \
  template <class T, int DepthDims, class Index = std::size_t, unsigned Layout = 0>            \
  using view = ::ragged_detail::view_t<T, DepthDims, Index, Layout>;                           \
  using ::ragged_detail::offsets_from_counts;                                                  \
                                                                                               \
  using ::ragged_detail::only_fill;                                                            \
  using ::ragged_detail::is_fill_v;                                                            \
                                                                                               \
  using ::ragged_detail::uniform_levels;                                                       \
  using ::ragged_detail::resizable_rows;                                                       \
  using ::ragged_detail::uniform;                                                              \
  using ::ragged_detail::resizable;                                                            \
                                                                                               \
  template <class T, int DepthDims, class Index = std::size_t,                                 \
            class Exec = detail::default_exec, unsigned Layout = 0>                            \
  using ContiguousRagged = ::ragged_detail::ContiguousRaggedOffsets<detail::backend_for<Exec>, \
                                                                    T, DepthDims, Index,       \
                                                                    Layout>;                   \
                                                                                               \
  namespace detail {                                                                           \
  template <class Backend, class Exec>                                                         \
  inline constexpr bool built_with_v = std::is_same_v<Backend, backend_for<Exec>>;            \
  }                                                                                            \
                                                                                               \
  template <class T, int DepthDims, class Index = std::size_t,                                 \
            class Exec = detail::default_exec, class Body>                                     \
    requires(!::ragged_detail::is_shape_v<Body>)                                               \
  auto build_nd(const std::size_t n_root, const Body &body, const Exec &exec = Exec{})         \
      -> ContiguousRagged<T, DepthDims, Index, Exec> {                                         \
    return ::ragged_detail::build_nd_impl<detail::backend_for<Exec>>(                          \
        n_root, ::ragged_detail::spec<T, DepthDims, Index>{}, body, exec);                     \
  }                                                                                            \
                                                                                               \
  template <class T, int DepthDims, class Index = std::size_t,                                 \
            class Exec = detail::default_exec, unsigned L, class Body>                         \
  auto build_nd(const std::size_t n_root, const ::ragged_detail::shape_t<L> &shape,            \
                const Body &body, const Exec &exec = Exec{})                                   \
      -> ContiguousRagged<T, DepthDims, Index, Exec, L> {                                      \
    return ::ragged_detail::build_nd_impl<detail::backend_for<Exec>>(                          \
        n_root, ::ragged_detail::spec<T, DepthDims, Index>{}.with(shape), body, exec);         \
  }                                                                                            \
                                                                                               \
  template <class T, int DepthDims, class Index = std::size_t>                                 \
  using spec = ::ragged_detail::spec<T, DepthDims, Index>;                                     \
                                                                                               \
  template <class... Specs, class Exec = detail::default_exec, class Body>                     \
    requires(sizeof...(Specs) >= 1)                                                            \
  auto build_multi(const std::size_t n_root, const Body &body, const Exec &exec = Exec{})      \
      -> std::tuple<ContiguousRagged<typename Specs::value_type, Specs::depth,                 \
                                     typename Specs::index_type, Exec>...> {                   \
    static_assert(((Specs::layout == 0) && ...),                                               \
                  "ragged::build_multi: pass spec objects for arrays with layout options");    \
    return ::ragged_detail::build_multi_impl<detail::backend_for<Exec>>(n_root, body, exec,    \
                                                                        Specs{}...);           \
  }                                                                                            \
                                                                                               \
  template <class Body, class First, class... Rest>                                            \
    requires ::ragged_detail::is_spec_v<First>                                                 \
  auto build_multi(const std::size_t n_root, const Body &body, const First &first,             \
                   const Rest &...rest) {                                                      \
    return ::ragged_detail::build_multi_from_args<detail::backend_for, detail::default_exec>(  \
        n_root, body, first, rest...);                                                         \
  }                                                                                            \
                                                                                               \
  template <class V = void, class Backend, class T, int DepthDims, class Index,                \
            unsigned Layout, class Body, class Exec = detail::default_exec>                    \
  auto refill_like(                                                                            \
      const ::ragged_detail::ContiguousRaggedOffsets<Backend, T, DepthDims, Index, Layout> &like, \
      const Body &body, const Exec &exec = Exec{}) {                                           \
    static_assert(detail::built_with_v<Backend, Exec>,                                         \
                  "ragged::refill_like: pass the execution argument the array was built with"); \
    return ::ragged_detail::refill_like_impl<std::conditional_t<std::is_void_v<V>, T, V>>(     \
        like, body, exec);                                                                     \
  }                                                                                            \
                                                                                               \
  template <class Backend, class T, int DepthDims, class Index, unsigned Layout,               \
            class Exec = detail::default_exec>                                                 \
  void clear_all(::ragged_detail::ContiguousRaggedOffsets<Backend, T, DepthDims, Index, Layout> &a, \
                 const Exec &exec = Exec{}) {                                                  \
    static_assert(detail::built_with_v<Backend, Exec>,                                         \
                  "ragged::clear_all: pass the execution argument the array was built with");  \
    ::ragged_detail::clear_all_impl(a, exec);                                                  \
  }                                                                                            \
                                                                                               \
  template <class Backend, class T, int DepthDims, class Index, unsigned Layout,               \
            class Exec = detail::default_exec>                                                 \
  auto compact(                                                                                \
      const ::ragged_detail::ContiguousRaggedOffsets<Backend, T, DepthDims, Index, Layout> &a, \
      const Exec &exec = Exec{}) {                                                             \
    static_assert(detail::built_with_v<Backend, Exec>,                                         \
                  "ragged::compact: pass the execution argument the array was built with");    \
    return ::ragged_detail::compact_impl(a, exec);                                             \
  }                                                                                            \
                                                                                               \
  using ::ragged_detail::counts;                                                               \
                                                                                               \
  template <class T, int DepthDims, class Index = std::size_t,                                 \
            class Exec = detail::default_exec, class Counts, class Body>                       \
  auto build_from_counts(const std::size_t n_root, const Counts &c, const Body &body,          \
                         const Exec &exec = Exec{})                                            \
      -> ContiguousRagged<T, DepthDims, Index, Exec> {                                         \
    if constexpr (std::is_pointer_v<Counts>) {                                                 \
      return ::ragged_detail::build_from_counts_impl<detail::backend_for<Exec>, T, DepthDims,  \
                                                     Index>(n_root, counts(c), body, exec);    \
    } else {                                                                                   \
      return ::ragged_detail::build_from_counts_impl<detail::backend_for<Exec>, T, DepthDims,  \
                                                     Index>(n_root, c, body, exec);            \
    }                                                                                          \
  }
