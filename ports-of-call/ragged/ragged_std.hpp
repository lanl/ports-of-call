#pragma once
// ragged_std.hpp
//
// Minimal STL backend for ragged_offsets_core.hpp.
// Exposes only:
//   * ragged_std::build_nd<T,DepthDims,Index>(n_root, body [, ignored_exec])
//   * ragged_std::build_multi<ragged_std::spec<T,DepthDims,Index>...>(n_root, body [, ignored_exec])
//   * ragged_std::uniform<d...>(width...) and spec objects for uniform levels (see the core)
//   * ragged_std::refill_like<V>(existing, body [, exec])
//   * ragged_std::resizable, ragged_std::clear_all(a), ragged_std::compact(a) (see the core)
//   * ragged_std::build_from_counts<T,DepthDims,Index>(n_root, counts, body [, exec])
//   * ragged_std::only_fill(row, lambda)
//   * ragged_std::is_fill_v<decltype(row)>
//   * ragged_std::span<T>
//   * ragged_std::view<T,DepthDims,Index>, ragged_std::offsets_from_counts(counts, n, out)
//   * ragged_std::ContiguousRagged<T,DepthDims,Index>
//   * ragged_std::threaded: opt-in execution argument that runs the passes on OpenMP threads
//
// Roots run in order on one thread by default. Passing ragged_std::threaded{} as the execution
// argument runs them on OpenMP threads when compiled with OpenMP (bodies must then be safe to
// run concurrently, and depth 1 keeps temporary offsets like the other parallel backends);
// without OpenMP it runs sequentially. An exception thrown by a body on a worker thread stops
// the remaining roots and is rethrown on the calling thread.

#include "ragged_offsets_core.hpp"

#include <atomic>
#include <cstddef>
#include <exception>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef _OPENMP
#include <omp.h>
#endif

namespace ragged_std {

// Opt-in execution argument: run on OpenMP threads (sequentially without OpenMP). A pass over
// fewer than serial_below items (roots, or the entries of a scan) runs on the calling thread,
// since starting the threads would cost more than it saves. The default, 512 per available
// thread, suits cheap bodies. Lower it for expensive ones: threaded{.serial_below = 0} always
// threads, e.g. for a few thousand rows that each do an integral or a table lookup.
struct threaded {
#ifdef _OPENMP
  std::size_t serial_below = 512 * static_cast<std::size_t>(omp_get_max_threads());
#else
  std::size_t serial_below = 0;
#endif
};

namespace detail {

struct dummy_exec {};

// Minimal host vector. The builder sizes each buffer exactly once, so resize allocates exactly
// n elements, discards the old contents, and leaves the new ones uninitialized. std::vector
// would construct element by element, which is slow in unoptimized builds. Copies share the
// allocation, like Kokkos::View: it is freed when the last copy is destroyed.
template <class U>
class host_buffer {
  static_assert(std::is_trivially_copyable_v<U>,
                "ragged_std: value and index types must be trivially copyable");

 public:
  using value_type = U;

  host_buffer() = default;
  host_buffer(const host_buffer &) = default;
  host_buffer &operator=(const host_buffer &) = default;
  // Moved-from buffers are empty rather than keeping a size with no data.
  host_buffer(host_buffer &&o) noexcept : p_(std::move(o.p_)), n_(std::exchange(o.n_, 0)) {}
  host_buffer &operator=(host_buffer &&o) noexcept {
    p_ = std::move(o.p_);
    n_ = std::exchange(o.n_, 0);
    return *this;
  }

  POC_ALWAYS_INLINE std::size_t size() const noexcept { return n_; }
  POC_ALWAYS_INLINE U *data() noexcept { return p_.get(); }
  POC_ALWAYS_INLINE const U *data() const noexcept { return p_.get(); }

  void resize(const std::size_t n) {
    p_ = (n > 0) ? std::make_shared_for_overwrite<U[]>(n) : nullptr;
    n_ = n;
  }

 private:
  std::shared_ptr<U[]> p_;
  std::size_t n_ = 0;
};

template <bool Threaded>
struct backend_std {
#ifdef _OPENMP
  static constexpr bool sequential = !Threaded;
#else
  static constexpr bool sequential = true;
#endif

  template <class U>
  using vector = host_buffer<U>;

  template <class U>
  static void resize(vector<U> &v, const std::size_t n) {
    v.resize(n);
  }

  template <class Vec>
  static auto raw_ptr(Vec &v) {
    return v.data();
  }

  // Sums in size_t, so the total is exact even if it overflows Index.
  template <class Vec, class Exec>
  static std::size_t inclusive_scan(Vec &v, [[maybe_unused]] const Exec &exec) {
    using I = typename Vec::value_type;
    auto *p = v.data();
    const std::size_t n = v.size();
#ifdef _OPENMP
    if constexpr (Threaded) {
      // Two passes over one contiguous chunk per thread: chunk sums, then the scan of each
      // chunk starting from the sum of the chunks before it.
      std::vector<std::size_t> part;
#pragma omp parallel if (n >= exec.serial_below)
      {
        const std::size_t nt = omp_get_num_threads(), t = omp_get_thread_num();
        const std::size_t lo = n * t / nt, hi = n * (t + 1) / nt;
#pragma omp single
        part.assign(nt + 1, 0);
        std::size_t sum = 0;
        for (std::size_t i = lo; i < hi; ++i)
          sum += p[i];
        part[t + 1] = sum;
#pragma omp barrier
#pragma omp single
        for (std::size_t k = 0; k < nt; ++k)
          part[k + 1] += part[k];
        sum = part[t];
        for (std::size_t i = lo; i < hi; ++i) {
          sum += p[i];
          p[i] = static_cast<I>(sum);
        }
      }
      return part.back();
    }
#endif
    std::size_t sum = 0;
    for (std::size_t i = 0; i < n; ++i) {
      sum += p[i];
      p[i] = static_cast<I>(sum);
    }
    return sum;
  }

#ifdef _OPENMP
  // Used only when threaded: sequential backends, including threaded without OpenMP, run
  // roots in a plain host loop.
  template <class F, class Exec>
  static void for_each_index(const std::size_t n, const F &f, const Exec &exec) {
    std::atomic<bool> failed = false;
    std::exception_ptr error;
#pragma omp parallel for schedule(static) if (n >= exec.serial_below)
    for (std::size_t i = 0; i < n; ++i) {
      if (failed.load(std::memory_order_relaxed)) continue;
      try {
        f(i);
      } catch (...) {
#pragma omp critical(ragged_std_error)
        if (!error) error = std::current_exception();
        failed.store(true, std::memory_order_relaxed);
      }
    }
    if (error) std::rethrow_exception(error);
  }
#endif
};

// The execution argument selects threading (ragged_std::threaded) or not (anything else).
template <class Exec>
using backend_for = backend_std<std::is_same_v<Exec, threaded>>;
using default_exec = dummy_exec;

} // namespace detail

RAGGED_DETAIL_DEFINE_BACKEND_API()

} // namespace ragged_std
