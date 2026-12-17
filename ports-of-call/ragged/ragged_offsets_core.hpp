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
// The body runs once per offsets level to count (DepthDims - 1 times, at least once) and
// once more to fill values, so it must be deterministic and must obey:
//   * Make the same resize / emplace_back / push_back calls with the same sizes in every pass.
//   * Sizes may only grow; shrinking a row with resize is not supported.
//   * Fill a leaf row with push_back, or resize it before assigning through operator[].
//     (Debug builds of the sequential depth-1 path reject indexing past a row's current size.)
//   * Element values are only meaningful in the fill pass. Wrap expensive value computations
//     in only_fill(row, f): f is not called in count passes.
//   * Use a single handle per node: `auto child = row[j];` then work through `child`.
//     Each fresh handle appends from position 0, so `row[j].push_back(a); row[j].push_back(b);`
//     does not append twice.
//   * Elements the body never writes are left uninitialized.
//   * Index must be able to represent the number of nodes at every level and the number of
//     leaves. This is checked on the host for the std and Kokkos backends.
// Debug builds (no NDEBUG) check fill-pass writes against the counted sizes.
//
// Backend concept required by build_nd_impl:
//   struct Backend {
//     template <class U> using vector = ...;        // has size(); value semantics optional
//     static void resize(vector<U>& v, std::size_t n); // contents may be discarded and left
//                                                     // uninitialized (sized once per buffer)
//     static auto raw_ptr(Vec& v);                  // U* or const U*, following Vec's constness
//     static void for_each_index(std::size_t n, const F& f, Exec exec); // f(i), i in [0, n); may be async
//     static std::size_t inclusive_scan(vector<Index>& v, Exec exec);   // in place; returns the
//                                                                        // total; blocks the host
//     static constexpr bool sequential = true;  // optional: roots run in order on the host;
//                                               // lets DepthDims == 1 skip its offsets
//   };
//
// A backend header defines, in namespace <backend>::detail,
//   template <class Exec> using backend_for = ...;  // the Backend for an Exec argument
//   using default_exec = ...;                       // Exec when none is passed; Exec{} is used
// and then expands RAGGED_DETAIL_DEFINE_BACKEND_API() in namespace <backend>.

#include <ports-of-call/array.hpp>
#include <ports-of-call/portability.hpp>
#include <ports-of-call/portable_errors.hpp>

#include <array>
#include <cstddef>
#include <limits>
#include <span>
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

template <class E, int Depth, class Index>
struct RootView {
  offsets_table<Index, Depth> off{};
  E *values = nullptr;
  std::size_t n_root = 0;

  PORTABLE_FORCEINLINE_FUNCTION std::size_t size() const noexcept { return n_root; }
  PORTABLE_FORCEINLINE_FUNCTION std::size_t extent(const int d) const noexcept {
    return (d == 0) ? n_root : 0u;
  }
  PORTABLE_FORCEINLINE_FUNCTION auto operator[](const std::size_t i) const {
    return NodeView<E, Depth, 1, Index>(off, values, static_cast<Index>(i));
  }
};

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
};

// ============================================================
// Kernels (namespace scope: CUDA forbids host-function-local types as kernel arguments)
// ============================================================

// Count pass for level Target: writes all of out[0..n_Target] (out[k + 1] = size of node k).
template <class T, int Depth, int Target, class Index, class Body>
struct CountKernel {
  offsets_table<Index, Depth> off; // levels < Target
  Index *out;
  Body body;

  PORTABLE_INLINE_FUNCTION void operator()(const std::size_t i) const {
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
    CountRow<T, Depth, Target, 1, Index> row(off, counts, static_cast<Index>(i));
    body(i, row);
    if constexpr (Target == 1) counts[i] = row.cursor;
  }
};

template <class T, int Depth, class Index, class Body>
struct FillKernel {
  offsets_table<Index, Depth> off;
  T *values;
  Body body;

  PORTABLE_INLINE_FUNCTION void operator()(const std::size_t i) const {
    FillRow<T, Depth, 1, Index> row(off, values, static_cast<Index>(i));
    body(i, row);
  }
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

  // Lightweight view, cheap to copy into kernels: span<T> of all values for DepthDims == 1,
  // otherwise root[i][j]...[k]. Views alias this container's storage.
  auto root() { return make_root<T>(*this); }
  auto root() const { return make_root<const T>(*this); }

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

// Count pass + scan for one level; returns the number of nodes (or values) on the next level.
template <class Backend, class T, int Depth, int Level, class Index, class Body, class Exec>
std::size_t count_level(typename Backend::template vector<Index> &level_off,
                        offsets_table<Index, Depth> &off, const std::size_t n_nodes,
                        const std::size_t n_root, const Body &body, Exec exec) {
  Backend::resize(level_off, n_nodes + 1);
  Index *p = Backend::raw_ptr(level_off);
  Backend::for_each_index(n_root, CountKernel<T, Depth, Level, Index, Body>{off, p, body},
                          exec);
  const std::size_t total = Backend::inclusive_scan(level_off, exec);
  require_fits<Index>(total);
  off[Level] = p;
  return total;
}

template <class Backend, class T, int DepthDims, class Index, class Body, class Exec>
ContiguousRaggedOffsets<Backend, T, DepthDims, Index>
build_nd_impl(const std::size_t n_root, const Body &body, Exec exec) {
  using out_t = ContiguousRaggedOffsets<Backend, T, DepthDims, Index>;

  if constexpr (DepthDims == 1 && is_sequential_v<Backend>) {
    using count_row_t = SeqCountRow<T>;
    using fill_row_t = SeqFillRow<T>;
    static_assert(std::is_invocable_v<const Body &, std::size_t, fill_row_t &>,
                  "ragged::build_nd: body must be invocable as body(size_t, row).");
    // Exact-allocation path; see "Depth-1 count / fill proxies" for the tradeoff.
    out_t out;
    out.n_root = n_root;
    // Same Index requirements as the offsets path, so all backends accept the same builds.
    require_fits<Index>(n_root);

    // 1. Count: every row adds its size to the running total; nothing is allocated.
    std::size_t total = 0;
    for (std::size_t i = 0; i < n_root; ++i) {
      count_row_t row(total);
      body(i, row);
    }
    require_fits<Index>(total);

    // 2. Allocate once, exactly: this buffer is the only allocation of the build.
    Backend::resize(out.values, total);

    // 3. Fill: rows are written back to back in root order, as counted.
    std::size_t pos = 0;
    T *v = Backend::raw_ptr(out.values);
    for (std::size_t i = 0; i < n_root; ++i) {
      fill_row_t row(v, pos, total);
      body(i, row);
    }
    // A shortfall means the body is not deterministic; the unwritten tail would be garbage.
    PORTABLE_REQUIRE(pos == total, "ragged::build_nd: fill pass wrote fewer values than counted");
    out.total_leaves = total;
    return out;
  } else if constexpr (DepthDims == 1) {
    // Same rows as depth 2; the offsets are released on return.
    auto rows = build_nd_impl<Backend, T, 2, Index>(n_root, body, exec);
    out_t out;
    out.values = std::move(rows.values);
    out.n_root = rows.n_root;
    out.total_leaves = rows.total_leaves;
    return out;
  } else {
    static_assert(std::is_invocable_v<const Body &, std::size_t, FillRow<T, DepthDims, 1, Index> &>,
                  "ragged::build_nd: body must be invocable as body(size_t, row).");
    out_t out;
    out.n_root = n_root;
    if (n_root == 0) return out;
    require_fits<Index>(n_root);

    offsets_table<Index, DepthDims> off;
    std::size_t n_nodes = n_root;
    [&]<int... L>(std::integer_sequence<int, L...>) {
      ((n_nodes = count_level<Backend, T, DepthDims, L + 1>(out.offsets[L + 1], off, n_nodes,
                                                            n_root, body, exec)),
       ...);
    }(std::make_integer_sequence<int, DepthDims - 1>{});

    out.total_leaves = n_nodes;
    Backend::resize(out.values, n_nodes);
    Backend::for_each_index(
        n_root, FillKernel<T, DepthDims, Index, Body>{off, Backend::raw_ptr(out.values), body},
        exec);
    return out;
  }
}

} // namespace ragged_detail

// Public names of a backend namespace: span, only_fill, ContiguousRagged and build_nd.
// Exec is the backend's execution argument (Kokkos execution space, Thrust stream, or ignored
// by the std backend); backends whose Backend does not depend on it map every Exec to one type.
#define RAGGED_DETAIL_DEFINE_BACKEND_API()                                                     \
  template <class T>                                                                           \
  using span = ::ragged_detail::span<T>;                                                       \
                                                                                               \
  using ::ragged_detail::only_fill;                                                            \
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
  }
