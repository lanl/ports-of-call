#pragma once
// ragged_std.hpp
//
// Minimal STL backend for ragged_offsets_core.hpp.
// Exposes only:
//   * ragged_std::build_nd<T,DepthDims,Index>(n_root, body [, ignored_exec])
//   * ragged_std::only_fill(row, lambda)
//   * ragged_std::span<T>
//   * ragged_std::ContiguousRagged<T,DepthDims,Index>

#include "ragged_offsets_core.hpp"

#include <cstddef>
#include <cstring>
#include <memory>
#include <type_traits>
#include <utility>

namespace ragged_std {

namespace detail {

struct dummy_exec {};

// Minimal host vector. Allocates exactly what resize asks for (the builder sizes each buffer
// once, so there is never spare capacity) and leaves new elements uninitialized, since the
// builder overwrites them. std::vector with a default-initializing allocator would construct
// element by element, which is slow in unoptimized builds.
template <class U>
class host_buffer {
  static_assert(std::is_trivially_copyable_v<U>,
                "ragged_std: value and index types must be trivially copyable");

 public:
  using value_type = U;

  // Value semantics like std::vector: copies are deep (and exactly sized), moves steal the
  // allocation, and assignment is copy-and-swap.
  host_buffer() = default;
  host_buffer(const host_buffer &o) : n_(o.n_), cap_(o.n_) {
    if (n_ > 0) {
      p_ = std::allocator<U>{}.allocate(n_);
      std::memcpy(p_, o.p_, n_ * sizeof(U));
    }
  }
  host_buffer(host_buffer &&o) noexcept
      : p_(std::exchange(o.p_, nullptr)), n_(std::exchange(o.n_, 0)),
        cap_(std::exchange(o.cap_, 0)) {}
  host_buffer &operator=(host_buffer o) noexcept {
    std::swap(p_, o.p_);
    std::swap(n_, o.n_);
    std::swap(cap_, o.cap_);
    return *this;
  }
  ~host_buffer() {
    if (p_) std::allocator<U>{}.deallocate(p_, cap_);
  }

  POC_ALWAYS_INLINE std::size_t size() const noexcept { return n_; }
  POC_ALWAYS_INLINE U *data() noexcept { return p_; }
  POC_ALWAYS_INLINE const U *data() const noexcept { return p_; }
  POC_ALWAYS_INLINE U *begin() noexcept { return p_; }
  POC_ALWAYS_INLINE U *end() noexcept { return p_ + n_; }
  POC_ALWAYS_INLINE U &operator[](const std::size_t i) noexcept { return p_[i]; }
  POC_ALWAYS_INLINE const U &operator[](const std::size_t i) const noexcept { return p_[i]; }

  // Shrinking keeps the allocation (like std::vector); growing reallocates to exactly n.
  POC_ALWAYS_INLINE void resize(const std::size_t n) {
    if (n > cap_) reallocate(n);
    n_ = n;
  }

 private:
  U *p_ = nullptr;
  std::size_t n_ = 0;
  std::size_t cap_ = 0;

  // Out of line so the inlined resize stays small; icpx otherwise inlines less of the build
  // kernels.
  POC_NOINLINE void reallocate(const std::size_t cap) {
    U *q = std::allocator<U>{}.allocate(cap);
    if (n_ > 0) std::memcpy(q, p_, n_ * sizeof(U));
    if (p_) std::allocator<U>{}.deallocate(p_, cap_);
    p_ = q;
    cap_ = cap;
  }
};

struct backend_std {
  static constexpr bool sequential = true;

  template <class U>
  using vector = host_buffer<U>;

  template <class Vec>
  static auto raw_ptr(Vec &v) {
    return v.data();
  }

  template <class Vec>
  static auto raw_ptr(const Vec &v) {
    return v.data();
  }

  template <class Vec>
  static std::size_t inclusive_scan(Vec &v, dummy_exec) {
    std::size_t sum = 0;
    for (auto &x : v) {
      sum += x;
      x = static_cast<typename Vec::value_type>(sum);
    }
    return sum;
  }

  template <class F>
  static void for_each_index(const std::size_t n, const F &f, dummy_exec) {
    for (std::size_t i = 0; i < n; ++i)
      f(i);
  }
};

} // namespace detail

template <class T>
using span = ::ragged_detail::span<T>;

using ::ragged_detail::only_fill;

template <class T, int DepthDims, class Index = std::size_t>
using ContiguousRagged =
    ::ragged_detail::ContiguousRaggedOffsets<detail::backend_std, T, DepthDims, Index>;

template <class T, int DepthDims, class Index = std::size_t, class Body>
auto build_nd(const std::size_t n_root, const Body &body) -> ContiguousRagged<T, DepthDims, Index> {
  return ::ragged_detail::build_nd_impl<detail::backend_std, T, DepthDims, Index>(
      n_root, body, detail::dummy_exec{});
}

// Optional trailing argument for call-site uniformity across backends.
template <class T, int DepthDims, class Index = std::size_t, class Body, class Ignored>
auto build_nd(const std::size_t n_root, const Body &body, const Ignored &)
    -> ContiguousRagged<T, DepthDims, Index> {
  return build_nd<T, DepthDims, Index>(n_root, body);
}

} // namespace ragged_std
