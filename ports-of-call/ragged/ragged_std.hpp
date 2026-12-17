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

// Minimal host vector. The builder sizes each buffer exactly once, so resize allocates exactly
// n elements, discards the old contents, and leaves the new ones uninitialized. std::vector
// would construct element by element, which is slow in unoptimized builds. Copies are deep.
template <class U>
class host_buffer {
  static_assert(std::is_trivially_copyable_v<U>,
                "ragged_std: value and index types must be trivially copyable");

 public:
  using value_type = U;

  host_buffer() = default;
  host_buffer(const host_buffer &o) {
    resize(o.n_);
    if (n_ > 0) std::memcpy(p_.get(), o.p_.get(), n_ * sizeof(U));
  }
  host_buffer(host_buffer &&o) noexcept : p_(std::move(o.p_)), n_(std::exchange(o.n_, 0)) {}
  host_buffer &operator=(const host_buffer &o) { return *this = host_buffer(o); }
  host_buffer &operator=(host_buffer &&o) noexcept {
    p_ = std::move(o.p_);
    n_ = std::exchange(o.n_, 0);
    return *this;
  }

  POC_ALWAYS_INLINE std::size_t size() const noexcept { return n_; }
  POC_ALWAYS_INLINE U *data() noexcept { return p_.get(); }
  POC_ALWAYS_INLINE const U *data() const noexcept { return p_.get(); }
  POC_ALWAYS_INLINE U *begin() noexcept { return data(); }
  POC_ALWAYS_INLINE U *end() noexcept { return data() + n_; }

  void resize(const std::size_t n) {
    p_ = (n > 0) ? std::make_unique_for_overwrite<U[]>(n) : nullptr;
    n_ = n;
  }

 private:
  std::unique_ptr<U[]> p_;
  std::size_t n_ = 0;
};

struct backend_std {
  static constexpr bool sequential = true;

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

  template <class Vec, class Exec>
  static std::size_t inclusive_scan(Vec &v, const Exec &) {
    std::size_t sum = 0;
    for (auto &x : v) {
      sum += x;
      x = static_cast<typename Vec::value_type>(sum);
    }
    return sum;
  }

  template <class F, class Exec>
  static void for_each_index(const std::size_t n, const F &f, const Exec &) {
    for (std::size_t i = 0; i < n; ++i)
      f(i);
  }
};

// The execution argument is accepted for call-site uniformity across backends and ignored.
template <class>
using backend_for = backend_std;
using default_exec = dummy_exec;

} // namespace detail

RAGGED_DETAIL_DEFINE_BACKEND_API()

} // namespace ragged_std
