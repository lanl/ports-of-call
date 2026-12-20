#pragma once
// ragged_thrust.hpp
//
// Minimal Thrust backend for ragged_offsets_core.hpp.
// Exposes only:
//   * ragged_thrust::build_nd<T,DepthDims,Index,Stream>(n_root, body [, stream])
//   * ragged_thrust::build_multi<ragged_thrust::spec<T,DepthDims,Index>...>(n_root, body [, stream])
//   * ragged_thrust::uniform<d...>(width...) and spec objects for uniform levels (see the core)
//   * ragged_thrust::refill_like<V>(existing, body [, exec])
//   * ragged_thrust::resizable, ragged_thrust::clear_all(a), ragged_thrust::compact(a) (see the core)
//   * ragged_thrust::build_from_counts<T,DepthDims,Index>(n_root, counts, body [, exec])
//   * ragged_thrust::only_fill(row, lambda)
//   * ragged_thrust::is_fill_v<decltype(row)>
//   * ragged_thrust::span<T>
//   * ragged_thrust::view<T,DepthDims,Index>, ragged_thrust::offsets_from_counts(counts, n, out)
//   * ragged_thrust::ContiguousRagged<T,DepthDims,Index>
//
// The fill pass is asynchronous on `stream`: synchronize it (cudaStreamSynchronize, or
// PORTABLE_FENCE() for the device-wide fence) before touching values.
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

template <class U>
using vector_t = thrust::device_vector<U>;

#endif // host/device

struct backend_thrust {
  template <class U>
  using vector = vector_t<U>;

  // no_init skips the value-initialization kernel (requires CCCL >= 2.8): the builder writes
  // every element it needs, and that kernel would run on the default stream, where it could
  // race with work on a non-blocking `stream`.
  template <class U>
  static void resize(vector<U> &v, const std::size_t n) {
    v.resize(n, thrust::no_init);
  }

  template <class Vec>
  static auto raw_ptr(Vec &v) {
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

template <class>
using backend_for = backend_thrust;
using default_exec = stream_t;

} // namespace detail

RAGGED_DETAIL_DEFINE_BACKEND_API()

} // namespace ragged_thrust
