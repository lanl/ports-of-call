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
// The body runs once per offsets level to count (DepthDims - 1 times, at least once; for
// build_multi, as many times as its deepest array needs) and once more to fill values, so it
// must be deterministic and must obey:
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
//   * Use a single handle per node: `auto child = row[j];` then work through `child`.
//     Each fresh handle appends from position 0, so `row[j].push_back(a); row[j].push_back(b);`
//     does not append twice.
//   * Elements the body never writes are left uninitialized.
//   * Index must be able to represent the number of nodes at every level and the number of
//     leaves. This is checked on the host for the std and Kokkos backends.
// Debug builds (no NDEBUG) check fill-pass writes against the counted sizes.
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

// ============================================================
// Read access: node views over finished offsets
// ============================================================

// Node at level Cur. Its children (or, at the leaf level, its values) occupy [b, e).
template <class E, int Depth, int Cur, class Index>
struct NodeView {
  static_assert(1 <= Cur && Cur < Depth);
  static constexpr bool is_leaf = (Cur == Depth - 1);

  offsets_table<Index, Depth> off;
  E *values;
  Index b, e;

  PORTABLE_FORCEINLINE_FUNCTION NodeView(const offsets_table<Index, Depth> &o, E *v, Index node)
      : off(o), values(v), b(o[Cur][node]), e(o[Cur][node + 1]) {}

  PORTABLE_FORCEINLINE_FUNCTION std::size_t size() const noexcept { return e - b; }
  PORTABLE_FORCEINLINE_FUNCTION std::size_t extent(const int d) const noexcept {
    return (d == 0) ? size() : 0u;
  }

  PORTABLE_FORCEINLINE_FUNCTION auto operator[](const std::size_t j) const
    requires(!is_leaf)
  {
    return NodeView<E, Depth, Cur + 1, Index>(off, values, static_cast<Index>(b + j));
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
};

// Root of a ragged array, and the public ragged::view for Depth >= 2: a non-owning view over
// a values pointer and one prefix-offsets array per level. It never allocates or frees, must
// not outlive the buffers it points at, and is trivially copyable, so it can be passed into
// kernels (copying it copies pointers). Index may be signed, e.g. int offsets from host codes.
template <class E, int Depth, class Index>
struct RootView {
  static_assert(Depth >= 2);
  static_assert(std::is_integral_v<Index>, "Index must be an integral type.");

  offsets_table<Index, Depth> off{};
  E *values = nullptr;
  std::size_t n_root = 0;

  RootView() = default;
  // values: every leaf, rows back to back. offsets: for each level d = 1..Depth-1, the
  // n_d + 1 prefix offsets of its nodes (first entry 0, n_1 = n_root): node k of level d owns
  // [offsets_d[k], offsets_d[k + 1]) of the next level, or of values at the last level.
  template <class... Offsets>
    requires(sizeof...(Offsets) == Depth - 1 &&
             (std::is_convertible_v<Offsets, const Index *> && ...))
  PORTABLE_FORCEINLINE_FUNCTION RootView(E *v, const std::size_t n, const Offsets... offsets)
      : values(v), n_root(n) {
    int d = 1;
    ((off[d++] = offsets), ...);
  }
  // A view of T converts to a view of const T.
  template <class U>
    requires(std::is_same_v<E, const U>)
  PORTABLE_FORCEINLINE_FUNCTION RootView(const RootView<U, Depth, Index> &o)
      : off(o.off), values(o.values), n_root(o.n_root) {}

  PORTABLE_FORCEINLINE_FUNCTION std::size_t size() const noexcept { return n_root; }
  PORTABLE_FORCEINLINE_FUNCTION std::size_t extent(const int d) const noexcept {
    return (d == 0) ? n_root : 0u;
  }
  PORTABLE_FORCEINLINE_FUNCTION auto operator[](const std::size_t i) const {
    return NodeView<E, Depth, 1, Index>(off, values, static_cast<Index>(i));
  }
};

// The public ragged::view: std::span over the values at Depth 1, RootView otherwise.
template <class T, int Depth, class Index>
using view_t = std::conditional_t<Depth == 1, span<T>, RootView<T, Depth, Index>>;

// ============================================================
// Count pass proxy for level Target
// ============================================================
//
// Cur <  Target: navigates through the finished offsets of levels < Target.
// Cur == Target: counts this node's children (or values). The root row (Target == 1) is the
//                only handle to its node, so it counts in a register and the kernel stores the
//                result; deeper nodes may have several handles, so they count in memory
//                (read-modify-write), which keeps fill-pass writes in bounds.
// Cur >  Target: inert.
// Handles are non-copyable so the root row cannot be duplicated (prvalue returns still work).

template <class T, int Depth, int Target, int Cur, class Index>
struct CountRow {
  static_assert(1 <= Target && Target < Depth);
  static_assert(1 <= Cur && Cur < Depth);
  static constexpr bool is_fill_phase = false;
  static constexpr bool is_leaf = (Cur == Depth - 1);
  static constexpr bool counts_in_memory = (Cur == Target && Target > 1);

  offsets_table<Index, Depth> off;
  Index *counts;
  Index id;         // Cur < Target: first child; Cur == Target: this node
  Index cursor = 0; // append position (Cur == Target == 1: the count itself)

  PORTABLE_FORCEINLINE_FUNCTION CountRow(const offsets_table<Index, Depth> &o, Index *c, Index node)
      : off(o), counts(c), id(node) {
    if constexpr (Cur < Target) id = o[Cur][node];
  }
  CountRow(const CountRow &) = delete;
  CountRow &operator=(const CountRow &) = delete;

  PORTABLE_FORCEINLINE_FUNCTION void resize(const std::size_t n) {
    cursor = static_cast<Index>(n);
    if constexpr (counts_in_memory) counts[id] = cursor;
  }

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
  PORTABLE_FORCEINLINE_FUNCTION void grow() {
    ++cursor;
    if constexpr (counts_in_memory) ++counts[id];
  }
  PORTABLE_FORCEINLINE_FUNCTION auto child(const Index j) const {
    using child_t = CountRow<T, Depth, Target, Cur + 1, Index>;
    if constexpr (Cur < Target) {
      return child_t(off, counts, static_cast<Index>(id + j));
    } else {
      return child_t(off, counts, Index(0));
    }
  }
};

// ============================================================
// Fill pass proxy
// ============================================================

template <class T, int Depth, int Cur, class Index>
struct FillRow : NodeView<T, Depth, Cur, Index> {
  using base_t = NodeView<T, Depth, Cur, Index>;
  using base_t::is_leaf;
  static constexpr bool is_fill_phase = true;

  Index cursor = 0;

  PORTABLE_FORCEINLINE_FUNCTION FillRow(const offsets_table<Index, Depth> &o, T *v, Index node)
      : base_t(o, v, node) {}
  FillRow(const FillRow &) = delete;
  FillRow &operator=(const FillRow &) = delete;

  PORTABLE_FORCEINLINE_FUNCTION void resize(const std::size_t n) {
    PORTABLE_REQUIRE(n <= this->size(), "ragged::build_nd: fill pass resize exceeds counted size");
    cursor = static_cast<Index>(n);
  }

  PORTABLE_FORCEINLINE_FUNCTION auto operator[](const std::size_t j) const
    requires(!is_leaf)
  {
    PORTABLE_REQUIRE(j < this->size(), "ragged::build_nd: row index out of range");
    return FillRow<T, Depth, Cur + 1, Index>(this->off, this->values,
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
    PORTABLE_REQUIRE(cursor < this->size(), "ragged::build_nd: emplace_back exceeds counted size");
    return FillRow<T, Depth, Cur + 1, Index>(this->off, this->values,
                                             static_cast<Index>(this->b + cursor++));
  }
  PORTABLE_FORCEINLINE_FUNCTION void push_back(const T &v)
    requires(is_leaf)
  {
    PORTABLE_REQUIRE(cursor < this->size(), "ragged::build_nd: push_back exceeds counted size");
    this->values[this->b + cursor++] = v;
  }
  template <fill_callable<T> F>
  PORTABLE_FORCEINLINE_FUNCTION void push_back(F &&f)
    requires(is_leaf)
  {
    push_back(static_cast<T>(f()));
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
// not checked (no per-row counts are kept), but build_nd_impl checks the total at the end.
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
template <class T, int Depth, int Target, class Index>
struct CountSlot {
  offsets_table<Index, Depth> off; // levels < Target
  Index *out;

  PORTABLE_FORCEINLINE_FUNCTION auto make_row(const std::size_t i) const {
    Index *counts = out + 1;
    if (i == 0) out[0] = 0;
    if constexpr (Target > 1) {
      // Zero the counts of the level-Target nodes owned by root i. These ranges partition
      // [0, n_Target), so no separate fill pass is needed.
      Index lo = static_cast<Index>(i), hi = static_cast<Index>(i + 1);
      for (int d = 1; d < Target; ++d) {
        lo = off[d][lo];
        hi = off[d][hi];
      }
      for (Index k = lo; k < hi; ++k)
        counts[k] = 0;
    }
    return CountRow<T, Depth, Target, 1, Index>(off, counts, static_cast<Index>(i));
  }
  template <class Row>
  PORTABLE_FORCEINLINE_FUNCTION void finish(const std::size_t i, const Row &row) const {
    if constexpr (Target == 1) out[i + 1] = row.cursor;
  }
};

template <class T, int Depth, class Index>
struct FillSlot {
  offsets_table<Index, Depth> off;
  T *values;

  PORTABLE_FORCEINLINE_FUNCTION auto make_row(const std::size_t i) const {
    return FillRow<T, Depth, 1, Index>(off, values, static_cast<Index>(i));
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

template <class Body, class Pack>
struct PassKernel {
  Body body;
  Pack slots;

  PORTABLE_INLINE_FUNCTION void operator()(const std::size_t i) const { run_root(body, i, slots); }
};

// ============================================================
// Owning container: contiguous values + offsets
// ============================================================

template <class Backend, class T, int DepthDims, class Index>
struct ContiguousRaggedOffsets {
  static_assert(DepthDims >= 1);
  static_assert(std::is_integral_v<Index> && std::is_unsigned_v<Index>,
                "Index must be an unsigned integral type.");

  template <class U>
  using vec_t = typename Backend::template vector<U>;

  using value_type = T;
  using index_type = Index;

  // For d = 1..DepthDims-1, node k of level d owns [offsets[d][k], offsets[d][k+1]) of the
  // next level (values at the last level). offsets[0] is unused; DepthDims == 1 keeps none.
  // All offsets are empty when n_root == 0.
  std::array<vec_t<Index>, DepthDims> offsets{};
  vec_t<T> values{};

  std::size_t n_root = 0;
  std::size_t total_leaves = 0;

  // The public view (view_t), cheap to copy into kernels: span<T> of all values for
  // DepthDims == 1, otherwise root[i][j]...[k]. Views alias this container's storage.
  view_t<T, DepthDims, Index> root() { return make_root<T>(*this); }
  view_t<const T, DepthDims, Index> root() const { return make_root<const T>(*this); }

  // Raw pointers to the owned allocations, the same on every backend (device memory on GPU
  // backends). Non-owning: valid until this container is destroyed or reassigned.
  // values_ptr() has total_leaves elements; offsets_ptr(d), d in [1, DepthDims), has
  // offsets[d].size() elements.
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
  static auto make_root(Self &self) {
    E *v = Backend::raw_ptr(self.values);
    if constexpr (DepthDims == 1) {
      return span<E>(v, self.total_leaves);
    } else {
      RootView<E, DepthDims, Index> r;
      for (int d = 1; d < DepthDims; ++d)
        r.off[d] = Backend::raw_ptr(self.offsets[d]);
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

// One array of a build_multi call: element type, depth and index type, as in build_nd.
template <class T, int DepthDims, class Index = std::size_t>
struct spec {
  using value_type = T;
  using index_type = Index;
  static constexpr int depth = DepthDims;
};

// Host-side build state of one array.
template <class Backend, class Spec>
struct ArrayBuilder {
  using T = typename Spec::value_type;
  using Index = typename Spec::index_type;
  static constexpr int depth = Spec::depth;
  using out_t = ContiguousRaggedOffsets<Backend, T, depth, Index>;

  // Depth 1 on a sequential backend uses the exact-allocation path (see "Depth-1 count / fill
  // proxies"). Otherwise depth 1 builds the depth-2 rows and drops their offsets at the end.
  static constexpr bool seq_flat = (depth == 1 && is_sequential_v<Backend>);
  static constexpr int rows_depth = (depth == 1) ? 2 : depth;
  static constexpr int n_count_passes = rows_depth - 1;

  using fill_row_t =
      std::conditional_t<seq_flat, SeqFillRow<T>, FillRow<T, rows_depth, 1, Index>>;

  template <class U>
  using vec_t = typename Backend::template vector<U>;

  std::array<vec_t<Index>, rows_depth> offsets{};
  vec_t<T> values{};
  offsets_table<Index, rows_depth> off{};
  std::size_t n_nodes; // nodes on the level being counted; the number of leaves once counted
  std::size_t pos = 0; // running position of the sequential depth-1 path

  explicit ArrayBuilder(const std::size_t n_root) : n_nodes(n_root) {
    require_fits<Index>(n_root);
  }

  // Slot for count pass P; this array counts its level P in passes 1..n_count_passes.
  template <int P>
  auto count_slot() {
    if constexpr (P > n_count_passes) {
      return InertSlot<T, rows_depth>{};
    } else if constexpr (seq_flat) {
      return SeqCountSlot<T>{&pos};
    } else {
      Backend::resize(offsets[P], n_nodes + 1);
      return CountSlot<T, rows_depth, P, Index>{off, Backend::raw_ptr(offsets[P])};
    }
  }

  // After count pass P: finish level P.
  template <int P, class Exec>
  void after_count(Exec exec) {
    if constexpr (P <= n_count_passes) {
      if constexpr (seq_flat) {
        n_nodes = pos;
      } else {
        n_nodes = Backend::inclusive_scan(offsets[P], exec);
        off[P] = Backend::raw_ptr(offsets[P]);
      }
      require_fits<Index>(n_nodes);
    }
  }

  // Allocates the values (once, exactly) and returns the fill-pass slot.
  auto fill_slot() {
    Backend::resize(values, n_nodes);
    if constexpr (seq_flat) {
      pos = 0;
      return SeqFillSlot<T>{Backend::raw_ptr(values), &pos, n_nodes};
    } else {
      return FillSlot<T, rows_depth, Index>{off, Backend::raw_ptr(values)};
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
    if constexpr (depth >= 2) out.offsets = std::move(offsets);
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

// Builds every array in one set of passes: pass P counts level P of each array that has one
// (the others get inert rows), and a final pass fills all of them. The body therefore runs
// max(DepthDims - 1, 1) + 1 times per root, however many arrays there are.
template <class Backend, class... Specs, class Body, class Exec>
std::tuple<typename ArrayBuilder<Backend, Specs>::out_t...>
build_multi_impl(const std::size_t n_root, const Body &body, Exec exec) {
  using result_t = std::tuple<typename ArrayBuilder<Backend, Specs>::out_t...>;
  static_assert(sizeof...(Specs) >= 1, "ragged::build_multi: at least one array is required.");
  static_assert(std::is_invocable_v<const Body &, std::size_t,
                                    typename ArrayBuilder<Backend, Specs>::fill_row_t &...>,
                "ragged::build_nd / build_multi: body must be invocable as "
                "body(size_t, row...), with one row per array.");
  if (n_root == 0) return result_t{};

  std::tuple<ArrayBuilder<Backend, Specs>...> arrays{ArrayBuilder<Backend, Specs>(n_root)...};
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

  return std::apply(
      [&](auto &...a) {
        run_pass<Backend>(n_root, body, exec, a.fill_slot()...);
        return result_t(a.result(n_root)...);
      },
      arrays);
}

template <class Backend, class T, int DepthDims, class Index, class Body, class Exec>
ContiguousRaggedOffsets<Backend, T, DepthDims, Index>
build_nd_impl(const std::size_t n_root, const Body &body, Exec exec) {
  return std::get<0>(build_multi_impl<Backend, spec<T, DepthDims, Index>>(n_root, body, exec));
}

} // namespace ragged_detail

// Public names of a backend namespace: span, view, offsets_from_counts, only_fill, is_fill_v,
// ContiguousRagged, build_nd, spec and build_multi.
// Exec is the backend's execution argument (Kokkos execution space, Thrust stream, or ignored
// by the std backend); backends whose Backend does not depend on it map every Exec to one type.
#define RAGGED_DETAIL_DEFINE_BACKEND_API()                                                     \
  template <class T>                                                                           \
  using span = ::ragged_detail::span<T>;                                                       \
                                                                                               \
  template <class T, int DepthDims, class Index = std::size_t>                                 \
  using view = ::ragged_detail::view_t<T, DepthDims, Index>;                                   \
  using ::ragged_detail::offsets_from_counts;                                                  \
                                                                                               \
  using ::ragged_detail::only_fill;                                                            \
  using ::ragged_detail::is_fill_v;                                                            \
                                                                                               \
  template <class T, int DepthDims, class Index = std::size_t,                                 \
            class Exec = detail::default_exec>                                                 \
  using ContiguousRagged = ::ragged_detail::ContiguousRaggedOffsets<detail::backend_for<Exec>, \
                                                                    T, DepthDims, Index>;      \
                                                                                               \
  template <class T, int DepthDims, class Index = std::size_t,                                 \
            class Exec = detail::default_exec, class Body>                                     \
  auto build_nd(const std::size_t n_root, const Body &body, const Exec &exec = Exec{})         \
      -> ContiguousRagged<T, DepthDims, Index, Exec> {                                         \
    return ::ragged_detail::build_nd_impl<detail::backend_for<Exec>, T, DepthDims, Index>(     \
        n_root, body, exec);                                                                   \
  }                                                                                            \
                                                                                               \
  template <class T, int DepthDims, class Index = std::size_t>                                 \
  using spec = ::ragged_detail::spec<T, DepthDims, Index>;                                     \
                                                                                               \
  template <class... Specs, class Exec = detail::default_exec, class Body>                     \
  auto build_multi(const std::size_t n_root, const Body &body, const Exec &exec = Exec{})      \
      -> std::tuple<ContiguousRagged<typename Specs::value_type, Specs::depth,                 \
                                     typename Specs::index_type, Exec>...> {                   \
    return ::ragged_detail::build_multi_impl<detail::backend_for<Exec>, Specs...>(n_root, body, \
                                                                                exec);         \
  }
