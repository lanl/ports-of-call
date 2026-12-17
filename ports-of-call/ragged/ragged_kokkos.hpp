#pragma once
// ragged_kokkos.hpp
//
// Minimal Kokkos backend for ragged_offsets_core.hpp.
// Exposes only:
//   * ragged_kokkos::build_nd<T,DepthDims,Index,ExecSpace>(n_root, body [, exec])
//   * ragged_kokkos::only_fill(row, lambda)
//   * ragged_kokkos::span<T>
//   * ragged_kokkos::ContiguousRagged<T,DepthDims,Index,ExecSpace>
//
// The fill pass is asynchronous on `exec`: fence it before touching values from the host.

#include <Kokkos_Core.hpp>

#include "ragged_offsets_core.hpp"

#include <cstddef>
#include <limits>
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

  template <class U>
  struct view_vector {
    using value_type = U;
    using view_type = Kokkos::View<U *, memory_space>;

    view_type v{};

    std::size_t size() const noexcept { return static_cast<std::size_t>(v.extent(0)); }

    void resize(const std::size_t n) {
      v = view_type(Kokkos::view_alloc(Kokkos::WithoutInitializing, "ragged_kokkos_vec"), n);
    }
  };

  template <class U>
  using vector = view_vector<U>;

  template <class Vec>
  static auto raw_ptr(const Vec &vv) {
    return vv.v.data();
  }

  // 32-bit loop indices are cheaper on GPUs; fall back to 64-bit for huge ranges.
  template <class I>
  using policy = Kokkos::RangePolicy<ExecSpace, Kokkos::IndexType<I>>;
  static bool fits_int(const std::size_t n) {
    return n <= static_cast<std::size_t>((std::numeric_limits<int>::max)());
  }

  template <class Vec>
  static std::size_t inclusive_scan(Vec &vv, const ExecSpace &exec) {
    using view_t = typename Vec::view_type;
    const std::size_t n = vv.size();
    std::size_t total = 0;
    // Scalar result: blocks until the scan is done.
    if (fits_int(n)) {
      Kokkos::parallel_scan("ragged_kokkos_scan", policy<int>(exec, 0, static_cast<int>(n)),
                            ScanFunctor<view_t, int>{vv.v}, total);
    } else {
      Kokkos::parallel_scan("ragged_kokkos_scan", policy<std::size_t>(exec, 0, n),
                            ScanFunctor<view_t, std::size_t>{vv.v}, total);
    }
    return total;
  }

  template <class F>
  static void for_each_index(const std::size_t n, const F &f, const ExecSpace &exec) {
    if (fits_int(n)) {
      Kokkos::parallel_for("ragged_kokkos_for_each", policy<int>(exec, 0, static_cast<int>(n)),
                           f);
    } else {
      Kokkos::parallel_for("ragged_kokkos_for_each", policy<std::size_t>(exec, 0, n), f);
    }
  }
};

} // namespace detail

template <class T>
using span = ::ragged_detail::span<T>;

using ::ragged_detail::only_fill;

template <class T, int DepthDims, class Index = std::size_t,
          class ExecSpace = Kokkos::DefaultExecutionSpace>
using ContiguousRagged =
    ::ragged_detail::ContiguousRaggedOffsets<detail::backend_kokkos<ExecSpace>, T, DepthDims,
                                             Index>;

template <class T, int DepthDims, class Index = std::size_t,
          class ExecSpace = Kokkos::DefaultExecutionSpace, class Body>
auto build_nd(const std::size_t n_root, const Body &body, const ExecSpace &exec = ExecSpace{})
    -> ContiguousRagged<T, DepthDims, Index, ExecSpace> {
  return ::ragged_detail::build_nd_impl<detail::backend_kokkos<ExecSpace>, T, DepthDims, Index>(
      n_root, body, exec);
}

} // namespace ragged_kokkos
