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
#include <memory>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

namespace ragged_std {

namespace detail {

struct dummy_exec {};

// Default- instead of value-initializes on resize, so resizing does not zero memory that the
// builder overwrites anyway.
template <class U>
struct default_init_allocator : std::allocator<U> {
  template <class V>
  struct rebind {
    using other = default_init_allocator<V>;
  };

  default_init_allocator() = default;
  template <class V>
  default_init_allocator(const default_init_allocator<V> &) noexcept {}

  template <class V>
  void construct(V *p) noexcept(std::is_nothrow_default_constructible_v<V>) {
    ::new (static_cast<void *>(p)) V;
  }
  template <class V, class... Args>
  void construct(V *p, Args &&...args) {
    ::new (static_cast<void *>(p)) V(std::forward<Args>(args)...);
  }
};

struct backend_std {
  template <class U>
  using vector = std::vector<U, default_init_allocator<U>>;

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
