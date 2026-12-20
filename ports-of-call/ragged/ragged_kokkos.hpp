#pragma once
// ragged_kokkos.hpp
//
// Minimal Kokkos backend for ragged_offsets_core.hpp.
// Exposes only:
//   * ragged_kokkos::build_nd<T,DepthDims,Index,ExecSpace>(n_root, body [, exec])
//   * ragged_kokkos::build_multi<ragged_kokkos::spec<T,DepthDims,Index>...>(n_root, body [, exec])
//   * ragged_kokkos::uniform<d...>(width...) and spec objects for uniform levels (see the core)
//   * ragged_kokkos::refill_like<V>(existing, body [, exec])
//   * ragged_kokkos::resizable, ragged_kokkos::clear_all(a), ragged_kokkos::compact(a) (see the core)
//   * ragged_kokkos::build_from_counts<T,DepthDims,Index>(n_root, counts, body [, exec])
//   * ragged_kokkos::only_fill(row, lambda)
//   * ragged_kokkos::is_fill_v<decltype(row)>
//   * ragged_kokkos::span<T>
//   * ragged_kokkos::view<T,DepthDims,Index>, ragged_kokkos::offsets_from_counts(counts, n, out)
//   * ragged_kokkos::ContiguousRagged<T,DepthDims,Index,ExecSpace>
//
// The fill pass is asynchronous on `exec`: fence it (exec.fence() or PORTABLE_FENCE()) before
// touching values from the host.

#include <Kokkos_Core.hpp>

#include "ragged_offsets_core.hpp"

#include <cstddef>
#include <limits>
#include <type_traits>
#include <utility>

namespace ragged_kokkos {

namespace detail {

template <class View, class I>
struct ScanFunctor {
  View v;
  // Accumulate in size_t so the total is exact even if Index overflows.
  KOKKOS_FORCEINLINE_FUNCTION void operator()(const I i, std::size_t &upd, const bool final) const {
    upd += v(i);
    if (final) v(i) = static_cast<typename View::value_type>(upd);
  }
};

template <class ExecSpace>
struct backend_kokkos {
  using memory_space = typename ExecSpace::memory_space;

#ifdef KOKKOS_ENABLE_SERIAL
  // Serial runs roots in order on the host, so depth 1 can use the exact-allocation path.
  static constexpr bool sequential = std::is_same_v<ExecSpace, Kokkos::Serial>;
#endif

  template <class U>
  using vector = Kokkos::View<U *, memory_space>;

  template <class U>
  static void resize(vector<U> &v, const std::size_t n) {
    v = vector<U>(Kokkos::view_alloc(Kokkos::WithoutInitializing, "ragged_kokkos_vec"), n);
  }

  template <class Vec>
  static auto raw_ptr(const Vec &v) {
    return v.data();
  }

  // 32-bit loop indices are cheaper on GPUs; fall back to 64-bit for huge ranges.
  // Calls launch(policy) with a RangePolicy over [0, n).
  template <class Launch>
  static void with_policy(const std::size_t n, const ExecSpace &exec, const Launch &launch) {
    if (n <= static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
      launch(Kokkos::RangePolicy<ExecSpace, Kokkos::IndexType<int>>(exec, 0, static_cast<int>(n)));
    } else {
      launch(Kokkos::RangePolicy<ExecSpace, Kokkos::IndexType<std::size_t>>(exec, 0, n));
    }
  }

  template <class Vec>
  static std::size_t inclusive_scan(Vec &v, const ExecSpace &exec) {
    std::size_t total = 0;
    // Scalar result: blocks until the scan is done.
    with_policy(v.size(), exec, [&](const auto &policy) {
      using index_t = typename std::decay_t<decltype(policy)>::index_type;
      Kokkos::parallel_scan("ragged_kokkos_scan", policy, ScanFunctor<Vec, index_t>{v}, total);
    });
    return total;
  }

  template <class F>
  static void for_each_index(const std::size_t n, const F &f, const ExecSpace &exec) {
    with_policy(n, exec, [&](const auto &policy) {
      Kokkos::parallel_for("ragged_kokkos_for_each", policy, f);
    });
  }
};

template <class ExecSpace>
using backend_for = backend_kokkos<ExecSpace>;
using default_exec = Kokkos::DefaultExecutionSpace;

} // namespace detail

RAGGED_DETAIL_DEFINE_BACKEND_API()

} // namespace ragged_kokkos
