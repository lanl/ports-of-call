#pragma once
// ragged_thrust.hpp
//
// Minimal Thrust backend for ragged_offsets_core.hpp.
// Exposes only:
//   * ragged_thrust::build_nd<T,DepthDims,Index,Stream>(n_root, body [, stream])
//   * ragged_thrust::only_fill(row, lambda)
//   * ragged_thrust::span<T>
//   * ragged_thrust::ContiguousRagged<T,DepthDims,Index>
//
// The fill pass is asynchronous on `stream`: synchronize it before touching values.
// Index overflow is not detected by this backend (the scan accumulates in Index).
// Define RAGGED_THRUST_USE_HOST to build with thrust::host_vector / thrust::host.

#include "ragged_offsets_core.hpp"

#include <cstddef>

#include <thrust/execution_policy.h>
#include <thrust/for_each.h>
#include <thrust/iterator/counting_iterator.h>
#include <thrust/scan.h>

#if defined(RAGGED_THRUST_USE_HOST)
#include <thrust/host_vector.h>
#else
#include <thrust/device_allocator.h>
#include <thrust/device_vector.h>
#if defined(__CUDACC__)
#include <cuda_runtime_api.h>
#include <thrust/system/cuda/execution_policy.h>
#elif defined(__HIPCC__)
#include <hip/hip_runtime_api.h>
#include <thrust/system/hip/execution_policy.h>
#endif
#endif

namespace ragged_thrust {

namespace detail {

#if defined(RAGGED_THRUST_USE_HOST)

using stream_t = int;
inline stream_t default_stream() { return 0; }
inline auto policy(stream_t) { return thrust::host; }

template <class U>
using vector_t = thrust::host_vector<U>;

#else

#if defined(__CUDACC__)
using stream_t = cudaStream_t;
inline auto policy(stream_t s) { return thrust::cuda::par.on(s); }
#elif defined(__HIPCC__)
using stream_t = hipStream_t;
inline auto policy(stream_t s) { return thrust::hip::par.on(s); }
#else
using stream_t = int;
inline auto policy(stream_t) { return thrust::device; }
#endif
inline stream_t default_stream() { return stream_t{}; }

// Skips value-initialization on resize (Thrust's uninitialized_vector idiom): the builder
// writes every element it needs, and an initialization kernel on the default stream could
// otherwise race with work on a non-blocking `stream`.
template <class U>
struct uninitialized_allocator : thrust::device_allocator<U> {
  __host__ uninitialized_allocator() {}
  __host__ uninitialized_allocator(const uninitialized_allocator &other)
      : thrust::device_allocator<U>(other) {}
  __host__ ~uninitialized_allocator() {}
  uninitialized_allocator &operator=(const uninitialized_allocator &) = default;

  template <class V>
  struct rebind {
    using other = uninitialized_allocator<V>;
  };

  __host__ __device__ void construct(U *) {}
};

template <class U>
using vector_t = thrust::device_vector<U, uninitialized_allocator<U>>;

#endif // host/device

struct backend_thrust {
  template <class U>
  using vector = vector_t<U>;

  template <class Vec>
  static auto raw_ptr(Vec &v) {
    return thrust::raw_pointer_cast(v.data());
  }

  template <class Vec>
  static auto raw_ptr(const Vec &v) {
    return thrust::raw_pointer_cast(v.data());
  }

  template <class Vec, class Stream>
  static std::size_t inclusive_scan(Vec &v, Stream s) {
    using value_type = typename Vec::value_type;
    thrust::inclusive_scan(policy(s), v.begin(), v.end(), v.begin());
    const value_type *last = raw_ptr(v) + (v.size() - 1);
    value_type out{};
#if defined(RAGGED_THRUST_USE_HOST)
    out = *last;
#elif defined(__CUDACC__)
    cudaMemcpyAsync(&out, last, sizeof(value_type), cudaMemcpyDeviceToHost, s);
    cudaStreamSynchronize(s);
#elif defined(__HIPCC__)
    hipMemcpyAsync(&out, last, sizeof(value_type), hipMemcpyDeviceToHost, s);
    hipStreamSynchronize(s);
#else
    out = v.back();
#endif
    return static_cast<std::size_t>(out);
  }

  template <class F, class Stream>
  static void for_each_index(const std::size_t n, const F &f, Stream s) {
    auto begin = thrust::make_counting_iterator<std::size_t>(0);
    thrust::for_each(policy(s), begin, begin + n, f);
  }
};

} // namespace detail

template <class T>
using span = ::ragged_detail::span<T>;

using ::ragged_detail::only_fill;

template <class T, int DepthDims, class Index = std::size_t>
using ContiguousRagged =
    ::ragged_detail::ContiguousRaggedOffsets<detail::backend_thrust, T, DepthDims, Index>;

template <class T, int DepthDims, class Index = std::size_t, class Stream = detail::stream_t,
          class Body>
auto build_nd(const std::size_t n_root, const Body &body,
              Stream stream = detail::default_stream()) -> ContiguousRagged<T, DepthDims, Index> {
  return ::ragged_detail::build_nd_impl<detail::backend_thrust, T, DepthDims, Index>(
      n_root, body, stream);
}

} // namespace ragged_thrust
