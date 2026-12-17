// © (or copyright) 2019-2026. Triad National Security, LLC. All rights
// reserved.  This program was produced under U.S. Government contract
// 89233218CNA000001 for Los Alamos National Laboratory (LANL), which is
// operated by Triad National Security, LLC for the U.S.  Department of
// Energy/National Nuclear Security Administration. All rights in the
// program are reserved by Triad National Security, LLC, and the
// U.S. Department of Energy/National Nuclear Security
// Administration. The Government is granted for itself and others acting
// on its behalf a nonexclusive, paid-up, irrevocable worldwide license
// in this material to reproduce, prepare derivative works, distribute
// copies to the public, perform publicly and display publicly, and to
// permit others to do so.

// This file was generated in part with generative AI

// Build-time benchmarks of ragged::build_nd at depths 1-3 against std::vector,
// std::vector<std::vector>, and std::vector<std::vector<std::vector>> holding the same
// shapes. The ragged builds run on the default execution space; the std::vector builds
// are serial on the host. Hidden by default; run with
//   test_portsofcall "[ragged][benchmark]"

#include <ports-of-call/portability.hpp>
#include <ports-of-call/ragged.hpp>

#include <cstddef>
#include <vector>

#ifndef CATCH_CONFIG_FAST_COMPILE
#define CATCH_CONFIG_FAST_COMPILE
#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/catch_test_macros.hpp>
#endif

namespace ragged = PortsOfCall::ragged;

namespace {

constexpr std::size_t n_root = std::size_t(1) << 16;

// Row lengths 8..24 (depth 1, 2) and 2..6 children of 8..16 leaves (depth 3).
PORTABLE_INLINE_FUNCTION std::size_t n_row(std::size_t i) { return 8 + (i * 7919u) % 17; }
PORTABLE_INLINE_FUNCTION std::size_t n_child(std::size_t i) { return 2 + i % 5; }
PORTABLE_INLINE_FUNCTION std::size_t n_leaf(std::size_t i, std::size_t j) {
  return 8 + ((i + j) * 7919u) % 9;
}
PORTABLE_INLINE_FUNCTION double val(std::size_t i, std::size_t j, std::size_t k = 0) {
  return double(i) + 0.25 * double(j) + 0.0625 * double(k);
}

// Builds may be asynchronous; fence so the timing covers the fill.
template <class Rag>
Rag fenced(Rag &&rag) {
  PORTABLE_FENCE();
  return static_cast<Rag &&>(rag);
}

} // namespace

TEST_CASE("ragged depth 1 vs std::vector", "[.][ragged][benchmark]") {
  BENCHMARK("ragged, resize") {
    return fenced(ragged::build_nd<double, 1>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      row.resize(n_row(i));
      for (std::size_t j = 0; j < n_row(i); ++j)
        row[j] = ragged::only_fill(row, [&] { return val(i, j); });
    }));
  };
  BENCHMARK("ragged, push_back") {
    return fenced(ragged::build_nd<double, 1>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      for (std::size_t j = 0; j < n_row(i); ++j)
        row.push_back(ragged::only_fill(row, [&] { return val(i, j); }));
    }));
  };
  BENCHMARK("vec, push_back") {
    std::vector<double> v;
    for (std::size_t i = 0; i < n_root; ++i)
      for (std::size_t j = 0; j < n_row(i); ++j)
        v.push_back(val(i, j));
    return v;
  };
}

TEST_CASE("ragged depth 2 vs std::vector<std::vector>", "[.][ragged][benchmark]") {
  BENCHMARK("ragged, resize") {
    return fenced(ragged::build_nd<double, 2>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      row.resize(n_row(i));
      for (std::size_t j = 0; j < n_row(i); ++j)
        row[j] = ragged::only_fill(row, [&] { return val(i, j); });
    }));
  };
  BENCHMARK("ragged, push_back") {
    return fenced(ragged::build_nd<double, 2>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      for (std::size_t j = 0; j < n_row(i); ++j)
        row.push_back(ragged::only_fill(row, [&] { return val(i, j); }));
    }));
  };
  BENCHMARK("vec<vec>, resize") {
    std::vector<std::vector<double>> v(n_root);
    for (std::size_t i = 0; i < n_root; ++i) {
      v[i].resize(n_row(i));
      for (std::size_t j = 0; j < n_row(i); ++j)
        v[i][j] = val(i, j);
    }
    return v;
  };
  BENCHMARK("vec<vec>, push_back") {
    std::vector<std::vector<double>> v(n_root);
    for (std::size_t i = 0; i < n_root; ++i)
      for (std::size_t j = 0; j < n_row(i); ++j)
        v[i].push_back(val(i, j));
    return v;
  };
}

TEST_CASE("ragged depth 3 vs std::vector<std::vector<std::vector>>", "[.][ragged][benchmark]") {
  BENCHMARK("ragged, resize") {
    return fenced(ragged::build_nd<double, 3>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      row.resize(n_child(i));
      for (std::size_t j = 0; j < n_child(i); ++j) {
        auto child = row[j];
        child.resize(n_leaf(i, j));
        for (std::size_t k = 0; k < n_leaf(i, j); ++k)
          child[k] = ragged::only_fill(child, [&] { return val(i, j, k); });
      }
    }));
  };
  BENCHMARK("ragged, emplace/push") {
    return fenced(ragged::build_nd<double, 3>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      for (std::size_t j = 0; j < n_child(i); ++j) {
        auto child = row.emplace_back();
        for (std::size_t k = 0; k < n_leaf(i, j); ++k)
          child.push_back(ragged::only_fill(child, [&] { return val(i, j, k); }));
      }
    }));
  };
  BENCHMARK("vec<vec<vec>>, resize") {
    std::vector<std::vector<std::vector<double>>> v(n_root);
    for (std::size_t i = 0; i < n_root; ++i) {
      v[i].resize(n_child(i));
      for (std::size_t j = 0; j < n_child(i); ++j) {
        v[i][j].resize(n_leaf(i, j));
        for (std::size_t k = 0; k < n_leaf(i, j); ++k)
          v[i][j][k] = val(i, j, k);
      }
    }
    return v;
  };
  BENCHMARK("vec<vec<vec>>, emplace/push") {
    std::vector<std::vector<std::vector<double>>> v(n_root);
    for (std::size_t i = 0; i < n_root; ++i)
      for (std::size_t j = 0; j < n_child(i); ++j) {
        auto &child = v[i].emplace_back();
        for (std::size_t k = 0; k < n_leaf(i, j); ++k)
          child.push_back(val(i, j, k));
      }
    return v;
  };
}
