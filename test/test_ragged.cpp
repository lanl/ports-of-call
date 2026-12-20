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

// Tests for ports-of-call/ragged.hpp against whichever backend the portability strategy
// selects. Host checks copy offsets/values back; device checks walk root() in a kernel.

#include <ports-of-call/portability.hpp>
#include <ports-of-call/ragged.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <vector>

#ifndef CATCH_CONFIG_FAST_COMPILE
#define CATCH_CONFIG_FAST_COMPILE
#include <catch2/catch_test_macros.hpp>
#endif

namespace ragged = PortsOfCall::ragged;

namespace {

// Shapes include empty rows and empty subtrees.
PORTABLE_INLINE_FUNCTION std::size_t n_a(std::size_t i) { return (i * 7) % 5; }
PORTABLE_INLINE_FUNCTION std::size_t n_b(std::size_t i, std::size_t j) { return (i + 2 * j) % 4; }
PORTABLE_INLINE_FUNCTION std::size_t n_c(std::size_t i, std::size_t j, std::size_t k) {
  return (i + j + k) % 3;
}
// Hashed mask keeping roughly pct% of indices, scattered so kept runs have gaps.
PORTABLE_INLINE_FUNCTION bool keep(std::size_t i, unsigned pct) {
  return ((std::uint64_t(i) * 0x9E3779B97F4A7C15ull) >> 32) % 100 < pct;
}
PORTABLE_INLINE_FUNCTION double val(std::size_t i, std::size_t j, std::size_t k = 0,
                                    std::size_t l = 0) {
  return 1.0e6 * double(i) + 1.0e4 * double(j) + 1.0e2 * double(k) + double(l);
}

template <class U>
std::vector<U> to_host(const U *p, std::size_t n) {
  std::vector<U> h(n);
  if (n > 0) portableCopyToHost(h.data(), p, n * sizeof(U));
  return h;
}

template <class Rag>
auto offsets_host(const Rag &r, int level) {
  return to_host(r.root().off[level], r.offsets[level].size());
}

// Expected leaf values of a depth-2 build, concatenated in root order.
std::vector<double> expected_rows(std::size_t n_root) {
  std::vector<double> e;
  for (std::size_t i = 0; i < n_root; ++i)
    for (std::size_t j = 0; j < n_a(i); ++j)
      e.push_back(val(i, j));
  return e;
}

template <class Rag>
void check_depth2(const Rag &rag, std::size_t n_root) {
  const auto off = offsets_host(rag, 1);
  const auto vals = to_host(rag.root().values, rag.total_leaves);
  REQUIRE(off.size() == n_root + 1);
  REQUIRE(off[0] == 0);
  for (std::size_t i = 0; i < n_root; ++i)
    REQUIRE(std::size_t(off[i + 1] - off[i]) == n_a(i));
  REQUIRE(vals == expected_rows(n_root));

  const auto root = rag.root();
  int nfail = 0;
  portableReduce(
      "ragged depth2 view", 0, int(n_root),
      PORTABLE_LAMBDA(const int ii, int &fail) {
        const std::size_t i = ii;
        auto row = root[i];
        if (row.size() != n_a(i) || row.extent(0) != n_a(i)) ++fail;
        for (std::size_t j = 0; j < row.size(); ++j)
          if (row[j] != val(i, j) || row.data()[j] != val(i, j) || row.leaf_span()[j] != val(i, j))
            ++fail;
      },
      nfail);
  REQUIRE(nfail == 0);
}

template <class Rag>
void check_depth3(const Rag &rag, std::size_t n_root) {
  const auto off1 = offsets_host(rag, 1);
  const auto off2 = offsets_host(rag, 2);
  const auto vals = to_host(rag.root().values, rag.total_leaves);
  REQUIRE(off1.size() == n_root + 1);
  REQUIRE(off2.size() == std::size_t(off1.back()) + 1);
  REQUIRE(std::size_t(off2.back()) == vals.size());
  for (std::size_t i = 0; i < n_root; ++i) {
    REQUIRE(std::size_t(off1[i + 1] - off1[i]) == n_a(i));
    for (std::size_t j = 0; j < n_a(i); ++j) {
      const std::size_t node = off1[i] + j;
      REQUIRE(std::size_t(off2[node + 1] - off2[node]) == n_b(i, j));
      for (std::size_t k = 0; k < n_b(i, j); ++k)
        REQUIRE(vals[off2[node] + k] == val(i, j, k));
    }
  }

  const auto root = rag.root();
  int nfail = 0;
  portableReduce(
      "ragged depth3 view", 0, int(n_root),
      PORTABLE_LAMBDA(const int ii, int &fail) {
        const std::size_t i = ii;
        auto row = root[i];
        if (row.size() != n_a(i)) ++fail;
        for (std::size_t j = 0; j < row.size(); ++j) {
          auto leaf = row[j];
          if (leaf.size() != n_b(i, j)) ++fail;
          for (std::size_t k = 0; k < leaf.size(); ++k)
            if (leaf[k] != val(i, j, k)) ++fail;
        }
      },
      nfail);
  REQUIRE(nfail == 0);
}

} // namespace

TEST_CASE("ragged depth 1 concatenates rows", "[ragged]") {
  constexpr std::size_t n_root = 37;
  SECTION("resize + operator[]") {
    auto rag = ragged::build_nd<double, 1>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      row.resize(n_a(i));
      for (std::size_t j = 0; j < n_a(i); ++j)
        row[j] = ragged::only_fill(row, [&] { return val(i, j); });
    });
    REQUIRE(rag.n_root == n_root);
    REQUIRE(rag.total_leaves == expected_rows(n_root).size());
    REQUIRE(rag.root().size() == rag.total_leaves);
    REQUIRE(to_host(rag.root().data(), rag.total_leaves) == expected_rows(n_root));
    for (const auto &o : rag.offsets)
      REQUIRE(o.size() == 0);
  }
  SECTION("push_back") {
    auto rag = ragged::build_nd<double, 1>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      for (std::size_t j = 0; j < n_a(i); ++j)
        row.push_back(ragged::only_fill(row, [&] { return val(i, j); }));
    });
    REQUIRE(to_host(rag.root().data(), rag.total_leaves) == expected_rows(n_root));
  }
}

TEST_CASE("ragged depth 1 matches a masked std::vector push_back loop", "[ragged]") {
  // Large enough for many growth steps in single-pass backends.
  constexpr std::size_t n_root = 100003;
  for (const unsigned pct : {0u, 10u, 60u, 100u}) {
    DYNAMIC_SECTION("keep " << pct << "%") {
      std::vector<double> expected;
      for (std::size_t i = 0; i < n_root; ++i)
        if (keep(i, pct)) expected.push_back(val(i, 1));

      auto rag = ragged::build_nd<double, 1>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
        if (keep(i, pct)) row.push_back(ragged::only_fill(row, [&] { return val(i, 1); }));
      });
      REQUIRE(rag.n_root == n_root);
      REQUIRE(rag.total_leaves == expected.size());
      REQUIRE(to_host(rag.root().data(), rag.total_leaves) == expected);
    }
  }
}

TEST_CASE("ragged depth 2", "[ragged]") {
  constexpr std::size_t n_root = 41;
  SECTION("resize + operator[]") {
    auto rag = ragged::build_nd<double, 2>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      row.resize(n_a(i));
      for (std::size_t j = 0; j < n_a(i); ++j)
        row[j] = ragged::only_fill(row, [&] { return val(i, j); });
    });
    check_depth2(rag, n_root);
  }
  SECTION("push_back") {
    auto rag = ragged::build_nd<double, 2>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      for (std::size_t j = 0; j < n_a(i); ++j)
        row.push_back(ragged::only_fill(row, [&] { return val(i, j); }));
    });
    check_depth2(rag, n_root);
  }
  SECTION("resize then push_back appends") {
    auto rag = ragged::build_nd<double, 2>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      const std::size_t half = n_a(i) / 2;
      row.resize(half);
      for (std::size_t j = 0; j < half; ++j)
        row[j] = ragged::only_fill(row, [&] { return val(i, j); });
      for (std::size_t j = half; j < n_a(i); ++j)
        row.push_back(ragged::only_fill(row, [&] { return val(i, j); }));
    });
    check_depth2(rag, n_root);
  }
  SECTION("32-bit Index") {
    auto rag = ragged::build_nd<double, 2, std::uint32_t>(
        n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
          for (std::size_t j = 0; j < n_a(i); ++j)
            row.push_back(ragged::only_fill(row, [&] { return val(i, j); }));
        });
    static_assert(std::is_same_v<decltype(rag)::index_type, std::uint32_t>);
    check_depth2(rag, n_root);
  }
}

TEST_CASE("ragged depth 3", "[ragged]") {
  constexpr std::size_t n_root = 29;
  SECTION("resize + operator[]") {
    auto rag = ragged::build_nd<double, 3>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      row.resize(n_a(i));
      for (std::size_t j = 0; j < n_a(i); ++j) {
        auto child = row[j];
        child.resize(n_b(i, j));
        for (std::size_t k = 0; k < n_b(i, j); ++k)
          child[k] = ragged::only_fill(child, [&] { return val(i, j, k); });
      }
    });
    check_depth3(rag, n_root);
  }
  SECTION("emplace_back + push_back") {
    auto rag = ragged::build_nd<double, 3>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      for (std::size_t j = 0; j < n_a(i); ++j) {
        auto child = row.emplace_back();
        for (std::size_t k = 0; k < n_b(i, j); ++k)
          child.push_back(ragged::only_fill(child, [&] { return val(i, j, k); }));
      }
    });
    check_depth3(rag, n_root);
  }
  SECTION("children filled out of order") {
    auto rag = ragged::build_nd<double, 3>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      row.resize(n_a(i));
      for (std::size_t jj = n_a(i); jj-- > 0;) {
        auto child = row[jj];
        for (std::size_t k = 0; k < n_b(i, jj); ++k)
          child.push_back(ragged::only_fill(child, [&] { return val(i, jj, k); }));
      }
    });
    check_depth3(rag, n_root);
  }
  SECTION("8-bit Index") {
    // Small enough that every level fits in uint8_t.
    auto rag = ragged::build_nd<double, 3, std::uint8_t>(
        n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
          row.resize(n_a(i));
          for (std::size_t j = 0; j < n_a(i); ++j) {
            auto child = row[j];
            child.resize(n_b(i, j));
            for (std::size_t k = 0; k < n_b(i, j); ++k)
              child[k] = ragged::only_fill(child, [&] { return val(i, j, k); });
          }
        });
    check_depth3(rag, n_root);
  }
}

TEST_CASE("ragged depth 4", "[ragged]") {
  constexpr std::size_t n_root = 23;
  auto rag = ragged::build_nd<double, 4, std::uint32_t>(
      n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
        row.resize(n_a(i));
        for (std::size_t j = 0; j < n_a(i); ++j) {
          auto mid = row[j];
          for (std::size_t k = 0; k < n_b(i, j); ++k) {
            auto leaf = mid.emplace_back();
            leaf.resize(n_c(i, j, k));
            for (std::size_t l = 0; l < n_c(i, j, k); ++l)
              leaf[l] = ragged::only_fill(leaf, [&] { return val(i, j, k, l); });
          }
        }
      });

  std::size_t n2 = 0, n3 = 0, n4 = 0;
  std::vector<double> expected;
  for (std::size_t i = 0; i < n_root; ++i)
    for (std::size_t j = 0; j < n_a(i); ++j, ++n2)
      for (std::size_t k = 0; k < n_b(i, j); ++k, ++n3)
        for (std::size_t l = 0; l < n_c(i, j, k); ++l, ++n4)
          expected.push_back(val(i, j, k, l));
  REQUIRE(rag.offsets[1].size() == n_root + 1);
  REQUIRE(rag.offsets[2].size() == n2 + 1);
  REQUIRE(rag.offsets[3].size() == n3 + 1);
  REQUIRE(rag.total_leaves == n4);
  REQUIRE(to_host(rag.root().values, rag.total_leaves) == expected);

  const auto root = rag.root();
  int nfail = 0;
  portableReduce(
      "ragged depth4 view", 0, int(n_root),
      PORTABLE_LAMBDA(const int ii, int &fail) {
        const std::size_t i = ii;
        auto a = root[i];
        if (a.size() != n_a(i)) ++fail;
        for (std::size_t j = 0; j < a.size(); ++j) {
          auto b = a[j];
          if (b.size() != n_b(i, j)) ++fail;
          for (std::size_t k = 0; k < b.size(); ++k) {
            auto c = b[k];
            if (c.size() != n_c(i, j, k)) ++fail;
            for (std::size_t l = 0; l < c.size(); ++l)
              if (c[l] != val(i, j, k, l)) ++fail;
          }
        }
      },
      nfail);
  REQUIRE(nfail == 0);
}

TEST_CASE("ragged degenerate shapes", "[ragged]") {
  SECTION("no roots") {
    auto rag = ragged::build_nd<double, 3>(0, PORTABLE_LAMBDA(std::size_t, auto &row) {
      row.resize(3);
    });
    REQUIRE(rag.n_root == 0);
    REQUIRE(rag.total_leaves == 0);
    REQUIRE(rag.root().size() == 0);
  }
  SECTION("all rows empty") {
    constexpr std::size_t n_root = 9;
    auto rag = ragged::build_nd<double, 3>(n_root, PORTABLE_LAMBDA(std::size_t, auto &) {});
    REQUIRE(rag.total_leaves == 0);
    REQUIRE(rag.values.size() == 0);
    const auto off1 = offsets_host(rag, 1);
    REQUIRE(off1 == std::vector<std::size_t>(n_root + 1, 0));
    REQUIRE(offsets_host(rag, 2) == std::vector<std::size_t>{0});
  }
  SECTION("empty leaves only") {
    constexpr std::size_t n_root = 9;
    auto rag = ragged::build_nd<double, 3>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      row.resize(i % 3);
    });
    REQUIRE(rag.total_leaves == 0);
    const auto off2 = offsets_host(rag, 2);
    REQUIRE(off2.size() == 9 + 1); // 0+1+2 per three roots
    REQUIRE(off2 == std::vector<std::size_t>(off2.size(), 0));
  }
}

TEST_CASE("ragged destroy releases storage", "[ragged]") {
  auto rag = ragged::build_nd<double, 2>(11, PORTABLE_LAMBDA(std::size_t i, auto &row) {
    row.resize(n_a(i));
    for (std::size_t j = 0; j < n_a(i); ++j)
      row[j] = ragged::only_fill(row, [&] { return val(i, j); });
  });
  REQUIRE(rag.values.size() > 0);
  rag.destroy();
  REQUIRE(rag.n_root == 0);
  REQUIRE(rag.total_leaves == 0);
  REQUIRE(rag.values.size() == 0);
  REQUIRE(rag.offsets[1].size() == 0);
}

template <class R>
concept has_offsets_ptr = requires(R &r) { r.offsets_ptr(1); };

TEST_CASE("ragged values_ptr / offsets_ptr expose the allocations", "[ragged]") {
  constexpr std::size_t n_root = 23;
  SECTION("depth 3") {
    auto rag = ragged::build_nd<double, 3>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      row.resize(n_a(i));
      for (std::size_t j = 0; j < n_a(i); ++j) {
        auto child = row[j];
        child.resize(n_b(i, j));
        for (std::size_t k = 0; k < n_b(i, j); ++k)
          child[k] = ragged::only_fill(child, [&] { return val(i, j, k); });
      }
    });
    const auto &crag = rag;
    static_assert(std::is_same_v<decltype(rag.values_ptr()), double *>);
    static_assert(std::is_same_v<decltype(crag.values_ptr()), const double *>);
    static_assert(std::is_same_v<decltype(rag.offsets_ptr(1)), std::size_t *>);
    static_assert(std::is_same_v<decltype(crag.offsets_ptr(1)), const std::size_t *>);

    // Same allocations that root() views.
    const auto root = crag.root();
    REQUIRE(rag.values_ptr() == root.values);
    REQUIRE(crag.values_ptr() == root.values);
    for (int d = 1; d < 3; ++d) {
      REQUIRE(rag.offsets_ptr(d) == root.off[d]);
      REQUIRE(crag.offsets_ptr(d) == root.off[d]);
    }

    // Contents read through the pointers.
    const auto off1 = to_host(crag.offsets_ptr(1), rag.offsets[1].size());
    const auto off2 = to_host(crag.offsets_ptr(2), rag.offsets[2].size());
    REQUIRE(off1.size() == n_root + 1);
    REQUIRE(off2.size() == std::size_t(off1.back()) + 1);
    REQUIRE(std::size_t(off2.back()) == rag.total_leaves);
    std::vector<double> expected;
    for (std::size_t i = 0; i < n_root; ++i)
      for (std::size_t j = 0; j < n_a(i); ++j)
        for (std::size_t k = 0; k < n_b(i, j); ++k)
          expected.push_back(val(i, j, k));
    REQUIRE(to_host(crag.values_ptr(), rag.total_leaves) == expected);
  }
  SECTION("depth 1 has values_ptr only") {
    auto flat = ragged::build_nd<double, 1>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      if (keep(i, 60)) row.push_back(ragged::only_fill(row, [&] { return val(i, 1); }));
    });
    static_assert(!has_offsets_ptr<decltype(flat)>);
    REQUIRE(flat.values_ptr() == flat.root().data());
    std::vector<double> expected;
    for (std::size_t i = 0; i < n_root; ++i)
      if (keep(i, 60)) expected.push_back(val(i, 1));
    REQUIRE(to_host(flat.values_ptr(), flat.total_leaves) == expected);
  }
}

#ifdef PORTABILITY_STRATEGY_NONE
TEST_CASE("ragged only_fill is skipped in count passes", "[ragged]") {
  constexpr std::size_t n_root = 17;
  std::size_t calls = 0;
  std::size_t *pcalls = &calls;
  auto rag = ragged::build_nd<double, 3>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
    for (std::size_t j = 0; j < n_a(i); ++j) {
      auto child = row.emplace_back();
      for (std::size_t k = 0; k < n_b(i, j); ++k)
        child.push_back(ragged::only_fill(child, [&] {
          ++*pcalls;
          return val(i, j, k);
        }));
    }
  });
  REQUIRE(calls == rag.total_leaves);

  // Depth 1 has its own count pass on sequential backends.
  calls = 0;
  auto flat = ragged::build_nd<double, 1>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
    if (keep(i, 60)) row.push_back(ragged::only_fill(row, [&] {
      ++*pcalls;
      return val(i, 1);
    }));
  });
  REQUIRE(flat.total_leaves > 0);
  REQUIRE(calls == flat.total_leaves);
}
#endif

#if defined(PORTABILITY_STRATEGY_KOKKOS) && defined(KOKKOS_ENABLE_SERIAL)
TEST_CASE("ragged depth 1 uses the sequential path on Kokkos::Serial", "[ragged]") {
  static_assert(ragged_detail::is_sequential_v<ragged_kokkos::detail::backend_kokkos<Kokkos::Serial>>);
  constexpr std::size_t n_root = 17;
  std::size_t calls = 0;
  std::size_t *pcalls = &calls;
  // Host-only body: the sequential path calls it directly, never in a kernel.
  auto flat = ragged::build_nd<double, 1>(
      n_root,
      [=](std::size_t i, auto &row) {
        if (keep(i, 60)) row.push_back(ragged::only_fill(row, [&] {
          ++*pcalls;
          return val(i, 1);
        }));
      },
      Kokkos::Serial{});
  REQUIRE(flat.total_leaves > 0);
  REQUIRE(calls == flat.total_leaves);
  std::vector<double> expected;
  for (std::size_t i = 0; i < n_root; ++i)
    if (keep(i, 60)) expected.push_back(val(i, 1));
  REQUIRE(std::vector<double>(flat.values_ptr(), flat.values_ptr() + flat.total_leaves) ==
          expected);

  // build_multi also calls host-only bodies directly on Kokkos::Serial.
  auto [rows, flat2] = ragged::build_multi<ragged::spec<double, 2>, ragged::spec<double, 1>>(
      n_root,
      [=](std::size_t i, auto &ra, auto &rb) {
        for (std::size_t j = 0; j < n_a(i); ++j)
          ra.push_back(ragged::only_fill(ra, [&] { return val(i, j); }));
        if (keep(i, 60)) rb.push_back(ragged::only_fill(rb, [&] { return val(i, 1); }));
      },
      Kokkos::Serial{});
  check_depth2(rows, n_root);
  REQUIRE(std::vector<double>(flat2.values_ptr(), flat2.values_ptr() + flat2.total_leaves) ==
          expected);
}
#endif

TEST_CASE("ragged build_multi builds several arrays from one body", "[ragged][multi]") {
  constexpr std::size_t n_root = 31;
  // Depths 2, 3 and 1 with different value and index types, filled in different styles.
  auto [rows, tree, flat] =
      ragged::build_multi<ragged::spec<double, 2>, ragged::spec<double, 3, std::uint32_t>,
                          ragged::spec<std::uint32_t, 1>>(
          n_root, PORTABLE_LAMBDA(std::size_t i, auto &ra, auto &rb, auto &rc) {
            ra.resize(n_a(i));
            for (std::size_t j = 0; j < n_a(i); ++j)
              ra[j] = ragged::only_fill(ra, [&] { return val(i, j); });
            for (std::size_t j = 0; j < n_a(i); ++j) {
              auto child = rb.emplace_back();
              for (std::size_t k = 0; k < n_b(i, j); ++k)
                child.push_back(ragged::only_fill(child, [&] { return val(i, j, k); }));
            }
            if (keep(i, 60))
              rc.push_back(ragged::only_fill(rc, [&] { return static_cast<std::uint32_t>(i); }));
          });
  static_assert(std::is_same_v<decltype(rows), ragged::ContiguousRagged<double, 2>>);
  static_assert(
      std::is_same_v<decltype(tree), ragged::ContiguousRagged<double, 3, std::uint32_t>>);
  static_assert(std::is_same_v<decltype(flat), ragged::ContiguousRagged<std::uint32_t, 1>>);

  check_depth2(rows, n_root);
  check_depth3(tree, n_root);
  std::vector<std::uint32_t> expected;
  for (std::size_t i = 0; i < n_root; ++i)
    if (keep(i, 60)) expected.push_back(static_cast<std::uint32_t>(i));
  REQUIRE(flat.n_root == n_root);
  REQUIRE(to_host(flat.values_ptr(), flat.total_leaves) == expected);
}

TEST_CASE("ragged build_multi with no roots", "[ragged][multi]") {
  auto [a, b] = ragged::build_multi<ragged::spec<double, 3>, ragged::spec<int, 1>>(
      0, PORTABLE_LAMBDA(std::size_t, auto &ra, auto &rb) {
        ra.resize(3);
        rb.push_back(1);
      });
  REQUIRE(a.n_root == 0);
  REQUIRE(a.total_leaves == 0);
  REQUIRE(b.n_root == 0);
  REQUIRE(b.total_leaves == 0);
}

#ifdef PORTABILITY_STRATEGY_NONE
TEST_CASE("ragged build_multi runs the body once per pass of its deepest array",
          "[ragged][multi]") {
  constexpr std::size_t n_root = 17;
  std::size_t passes = 0, fills = 0;
  std::size_t *ppasses = &passes, *pfills = &fills;
  auto [tree, flat] = ragged::build_multi<ragged::spec<double, 3>, ragged::spec<double, 1>>(
      n_root, PORTABLE_LAMBDA(std::size_t i, auto &rt, auto &rf) {
        if (i == 0) ++*ppasses;
        for (std::size_t j = 0; j < n_a(i); ++j) {
          auto child = rt.emplace_back();
          for (std::size_t k = 0; k < n_b(i, j); ++k)
            child.push_back(ragged::only_fill(child, [&] {
              ++*pfills;
              return val(i, j, k);
            }));
        }
        // Depth 1 is counted in pass 1 and inert in pass 2.
        if (keep(i, 60)) rf.push_back(ragged::only_fill(rf, [&] {
          ++*pfills;
          return val(i, 1);
        }));
      });
  REQUIRE(passes == 3); // two count passes for depth 3, then one fill pass
  REQUIRE(flat.total_leaves > 0);
  REQUIRE(fills == tree.total_leaves + flat.total_leaves);
  check_depth3(tree, n_root);
}
#endif

// leaf_span() exists exactly on fill-pass leaf rows.
template <class Row>
constexpr bool leaf_span_iff_fill() {
  return ragged::is_fill_v<Row> == requires(Row &r) { r.leaf_span(); };
}

TEST_CASE("ragged leaf_span writes fill rows directly", "[ragged]") {
  constexpr std::size_t n_root = 37;
  SECTION("depth 1") {
    auto flat = ragged::build_nd<double, 1>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      static_assert(leaf_span_iff_fill<std::remove_cvref_t<decltype(row)>>());
      row.resize(n_a(i));
      if constexpr (ragged::is_fill_v<decltype(row)>) {
        const auto s = row.leaf_span();
        for (std::size_t j = 0; j < s.size(); ++j)
          s[j] = val(i, j);
      }
    });
    REQUIRE(to_host(flat.values_ptr(), flat.total_leaves) == expected_rows(n_root));
  }
  SECTION("depth 2") {
    auto rag = ragged::build_nd<double, 2>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      static_assert(leaf_span_iff_fill<std::remove_cvref_t<decltype(row)>>());
      row.resize(n_a(i));
      if constexpr (ragged::is_fill_v<decltype(row)>) {
        const auto s = row.leaf_span();
        for (std::size_t j = 0; j < s.size(); ++j)
          s[j] = val(i, j);
      }
    });
    check_depth2(rag, n_root);
  }
  SECTION("depth 3, through data()") {
    auto rag = ragged::build_nd<double, 3>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      row.resize(n_a(i));
      for (std::size_t j = 0; j < n_a(i); ++j) {
        auto child = row[j];
        static_assert(leaf_span_iff_fill<decltype(child)>());
        child.resize(n_b(i, j));
        if constexpr (ragged::is_fill_v<decltype(child)>) {
          double *p = child.data();
          for (std::size_t k = 0; k < n_b(i, j); ++k)
            p[k] = val(i, j, k);
        }
      }
    });
    check_depth3(rag, n_root);
  }
}

// A value type that can be constructed from any callable: push_back(lambda) must store the
// lambda as a value, not call it.
struct FromAnything {
  double v = 0;
  FromAnything() = default;
  template <class F>
  PORTABLE_INLINE_FUNCTION FromAnything(const F &) : v(-1) {}
};
constexpr auto make_two = [] { return 2.0; };
static_assert(ragged_detail::fill_callable<decltype(make_two), double>);
static_assert(ragged_detail::fill_callable<decltype(make_two) &, float>);
static_assert(!ragged_detail::fill_callable<double, double>);
static_assert(!ragged_detail::fill_callable<decltype(make_two), FromAnything>);

TEST_CASE("ragged push_back(f) calls f in the fill pass only", "[ragged]") {
  constexpr std::size_t n_root = 29;
  SECTION("depth 1") {
    auto flat = ragged::build_nd<double, 1>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      for (std::size_t j = 0; j < n_a(i); ++j)
        row.push_back([&] { return val(i, j); });
    });
    REQUIRE(to_host(flat.values_ptr(), flat.total_leaves) == expected_rows(n_root));
  }
  SECTION("depth 2") {
    auto rag = ragged::build_nd<double, 2>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      for (std::size_t j = 0; j < n_a(i); ++j)
        row.push_back([&] { return val(i, j); });
    });
    check_depth2(rag, n_root);
  }
  SECTION("depth 3 alongside depth 2 in build_multi") {
    auto [tree, rows] = ragged::build_multi<ragged::spec<double, 3>, ragged::spec<double, 2>>(
        n_root, PORTABLE_LAMBDA(std::size_t i, auto &rt, auto &rr) {
          for (std::size_t j = 0; j < n_a(i); ++j) {
            auto child = rt.emplace_back();
            for (std::size_t k = 0; k < n_b(i, j); ++k)
              child.push_back([&] { return val(i, j, k); });
            rr.push_back([&] { return val(i, j); });
          }
        });
    check_depth3(tree, n_root);
    check_depth2(rows, n_root);
  }
}

#ifdef PORTABILITY_STRATEGY_NONE
TEST_CASE("ragged push_back(f) call counts and value types", "[ragged]") {
  constexpr std::size_t n_root = 17;
  std::size_t calls = 0;
  std::size_t *pcalls = &calls;
  auto [tree, flat] = ragged::build_multi<ragged::spec<double, 3>, ragged::spec<double, 1>>(
      n_root, PORTABLE_LAMBDA(std::size_t i, auto &rt, auto &rf) {
        for (std::size_t j = 0; j < n_a(i); ++j) {
          auto child = rt.emplace_back();
          for (std::size_t k = 0; k < n_b(i, j); ++k)
            child.push_back([&] {
              ++*pcalls;
              return val(i, j, k);
            });
        }
        if (keep(i, 60)) rf.push_back([&] {
          ++*pcalls;
          return val(i, 1);
        });
      });
  REQUIRE(calls == tree.total_leaves + flat.total_leaves);

  // A value type constructible from a callable stores the callable rather than calling it.
  auto held = ragged::build_nd<FromAnything, 2>(3, PORTABLE_LAMBDA(std::size_t, auto &row) {
    row.push_back([] { return FromAnything{}; });
  });
  REQUIRE(held.total_leaves == 3);
  for (std::size_t k = 0; k < 3; ++k)
    REQUIRE(held.values_ptr()[k].v == -1);
}
#endif

// Generic read-side code written as for nested std::vectors: accepts those, an owned ragged
// array, its root() or a view over caller buffers.
template <class Rows>
double sum_depth3(const Rows &v) {
  double s = 0;
  for (std::size_t i = 0; i < v.size(); ++i)
    for (std::size_t j = 0; j < v[i].size(); ++j)
      for (const double x : v[i][j])
        s += x;
  return s;
}

template <class Rows>
double sum_depth2(const Rows &v) {
  double s = 0;
  for (std::size_t i = 0; i < v.size(); ++i) {
    if (v[i].empty()) continue;
    const std::span<const double> row = v[i];
    for (const double x : row)
      s += x;
  }
  return s;
}

TEST_CASE("ragged view over caller buffers", "[ragged][view]") {
  static_assert(std::is_same_v<ragged::view<double, 1>, ragged::span<double>>);
  static_assert(std::is_trivially_copyable_v<ragged::view<const double, 3, int>>);

  SECTION("root() returns the public view type") {
    auto rag = ragged::build_nd<double, 3>(5, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      row.resize(n_a(i));
      for (std::size_t j = 0; j < n_a(i); ++j) {
        auto child = row[j];
        for (std::size_t k = 0; k < n_b(i, j); ++k)
          child.push_back([&] { return val(i, j, k); });
      }
    });
    const auto &crag = rag;
    static_assert(std::is_same_v<decltype(rag.root()), ragged::view<double, 3>>);
    static_assert(std::is_same_v<decltype(crag.root()), ragged::view<const double, 3>>);

    // A view rebuilt from the container's pointers matches root(), on host and in kernels.
    const ragged::view<const double, 3> v(crag.values_ptr(), rag.n_root, crag.offsets_ptr(1),
                                          crag.offsets_ptr(2));
    REQUIRE(v.values == crag.root().values);
    REQUIRE(v.off[1] == crag.root().off[1]);
    REQUIRE(v.off[2] == crag.root().off[2]);
    const ragged::view<const double, 3> from_mutable = rag.root();
    REQUIRE(from_mutable.values == v.values);
    int nfail = 0;
    portableReduce(
        "ragged view kernel", 0, int(rag.n_root),
        PORTABLE_LAMBDA(const int ii, int &fail) {
          const std::size_t i = ii;
          if (v[i].size() != n_a(i)) ++fail;
          for (std::size_t j = 0; j < v[i].size(); ++j) {
            if (v[i][j].size() != n_b(i, j)) ++fail;
            for (std::size_t k = 0; k < v[i][j].size(); ++k)
              if (v[i][j][k] != val(i, j, k)) ++fail;
          }
        },
        nfail);
    REQUIRE(nfail == 0);
  }

  SECTION("host data: int offsets from counts, read and filled in place") {
    // 4 roots with 2, 0, 3, 1 children; each child k of root i has (i + k) % 3 leaves.
    const std::vector<int> per_root{2, 0, 3, 1};
    std::vector<int> off1(per_root.size() + 1);
    const std::size_t n_children =
        ragged::offsets_from_counts(per_root.data(), per_root.size(), off1.data());
    REQUIRE(n_children == 6);
    REQUIRE(off1 == std::vector<int>{0, 2, 2, 5, 6});
    std::vector<int> per_child;
    for (std::size_t i = 0; i < per_root.size(); ++i)
      for (int k = 0; k < per_root[i]; ++k)
        per_child.push_back(int(i + k) % 3);
    std::vector<int> off2(per_child.size() + 1);
    const std::size_t n_leaves =
        ragged::offsets_from_counts(per_child.data(), per_child.size(), off2.data());
    std::vector<double> values(n_leaves);

    ragged::view<double, 3, int> w(values.data(), per_root.size(), off1.data(), off2.data());
    REQUIRE(w.size() == 4);
    double expected = 0;
    for (std::size_t i = 0; i < w.size(); ++i) {
      REQUIRE(w[i].size() == std::size_t(per_root[i]));
      for (std::size_t j = 0; j < w[i].size(); ++j) {
        REQUIRE(w[i][j].size() == std::size_t(int(i + j) % 3));
        for (std::size_t k = 0; k < w[i][j].size(); ++k) {
          w[i][j][k] = val(i, j, k);
          expected += val(i, j, k);
        }
      }
    }
    const ragged::view<const double, 3, int> r = w;
    REQUIRE(r[2][1].data() == values.data() + off2[off1[2] + 1]);
    REQUIRE(sum_depth3(r) == expected);
  }
}

TEST_CASE("ragged uniform levels", "[ragged][uniform]") {
  constexpr std::size_t n_root = 23;
  const std::size_t m = 4; // runtime width; n_a(i) and n_b(i, j) never exceed it

  SECTION("N x M, rows may hold fewer than M values") {
    auto rag = ragged::build_nd<double, 2>(
        n_root, ragged::uniform<1>(m), PORTABLE_LAMBDA(std::size_t i, auto &row) {
          row.resize(n_a(i));
          for (std::size_t j = 0; j < n_a(i); ++j)
            row[j] = ragged::only_fill(row, [&] { return val(i, j); });
        });
    static_assert(std::is_same_v<decltype(rag), ragged::ContiguousRagged<double, 2, std::size_t,
                                                                         ragged::detail::default_exec,
                                                                         ragged::uniform_levels<1>>>);
    static_assert(std::is_same_v<decltype(rag.root()),
                                 ragged::view<double, 2, std::size_t, ragged::uniform_levels<1>>>);
    REQUIRE(rag.total_leaves == n_root * m);
    REQUIRE(rag.offsets[1].size() == 0);
    REQUIRE(rag.widths[1] == m);
    const auto root = rag.root();
    int nfail = 0;
    portableReduce(
        "ragged uniform NxM", 0, int(n_root),
        PORTABLE_LAMBDA(const int ii, int &fail) {
          const std::size_t i = ii;
          if (root[i].size() != m || root[i].data() != root.values + i * m) ++fail;
          for (std::size_t j = 0; j < n_a(i); ++j)
            if (root[i][j] != val(i, j)) ++fail;
        },
        nfail);
    REQUIRE(nfail == 0);
  }

  SECTION("depth 3, last level uniform") {
    auto rag = ragged::build_nd<double, 3>(
        n_root, ragged::uniform<2>(m), PORTABLE_LAMBDA(std::size_t i, auto &row) {
          for (std::size_t j = 0; j < n_a(i); ++j) {
            auto child = row.emplace_back();
            for (std::size_t k = 0; k < m; ++k)
              child.push_back([&] { return val(i, j, k); });
          }
        });
    REQUIRE(rag.offsets[2].size() == 0);
    const auto off1 = offsets_host(rag, 1);
    REQUIRE(off1.size() == n_root + 1);
    for (std::size_t i = 0; i < n_root; ++i)
      REQUIRE(std::size_t(off1[i + 1] - off1[i]) == n_a(i));
    REQUIRE(rag.total_leaves == std::size_t(off1.back()) * m);
    const auto root = rag.root();
    int nfail = 0;
    portableReduce(
        "ragged uniform last", 0, int(n_root),
        PORTABLE_LAMBDA(const int ii, int &fail) {
          const std::size_t i = ii;
          if (root[i].size() != n_a(i)) ++fail;
          for (std::size_t j = 0; j < root[i].size(); ++j) {
            if (root[i][j].size() != m) ++fail;
            for (std::size_t k = 0; k < m; ++k)
              if (root[i][j][k] != val(i, j, k)) ++fail;
          }
        },
        nfail);
    REQUIRE(nfail == 0);
  }

  SECTION("depth 3, first level uniform") {
    auto rag = ragged::build_nd<double, 3>(
        n_root, ragged::uniform<1>(m), PORTABLE_LAMBDA(std::size_t i, auto &row) {
          row.resize(m);
          for (std::size_t j = 0; j < m; ++j) {
            auto child = row[j];
            child.resize(n_b(i, j));
            for (std::size_t k = 0; k < n_b(i, j); ++k)
              child[k] = ragged::only_fill(child, [&] { return val(i, j, k); });
          }
        });
    REQUIRE(rag.offsets[1].size() == 0);
    const auto off2 = offsets_host(rag, 2);
    REQUIRE(off2.size() == n_root * m + 1);
    REQUIRE(rag.total_leaves == std::size_t(off2.back()));
    const auto root = rag.root();
    int nfail = 0;
    portableReduce(
        "ragged uniform first", 0, int(n_root),
        PORTABLE_LAMBDA(const int ii, int &fail) {
          const std::size_t i = ii;
          if (root[i].size() != m) ++fail;
          for (std::size_t j = 0; j < m; ++j) {
            if (root[i][j].size() != n_b(i, j)) ++fail;
            for (std::size_t k = 0; k < root[i][j].size(); ++k)
              if (root[i][j][k] != val(i, j, k)) ++fail;
          }
        },
        nfail);
    REQUIRE(nfail == 0);
  }

  SECTION("depth 3, every level uniform") {
    const std::size_t m2 = 3;
    auto rag = ragged::build_nd<double, 3>(
        n_root, ragged::uniform<1, 2>(m, m2), PORTABLE_LAMBDA(std::size_t i, auto &row) {
          for (std::size_t j = 0; j < m; ++j) {
            auto child = row.emplace_back();
            for (std::size_t k = 0; k < m2; ++k)
              child.push_back([&] { return val(i, j, k); });
          }
        });
    REQUIRE(rag.offsets[1].size() == 0);
    REQUIRE(rag.offsets[2].size() == 0);
    REQUIRE(rag.total_leaves == n_root * m * m2);
    std::vector<double> expected;
    for (std::size_t i = 0; i < n_root; ++i)
      for (std::size_t j = 0; j < m; ++j)
        for (std::size_t k = 0; k < m2; ++k)
          expected.push_back(val(i, j, k));
    REQUIRE(to_host(rag.values_ptr(), rag.total_leaves) == expected);
  }

  SECTION("build_multi with spec objects and an explicit exec") {
    auto [tree, rows] = ragged::build_multi(
        n_root,
        PORTABLE_LAMBDA(std::size_t i, auto &rt, auto &rr) {
          for (std::size_t j = 0; j < n_a(i); ++j) {
            auto child = rt.emplace_back();
            for (std::size_t k = 0; k < m; ++k)
              child.push_back([&] { return val(i, j, k); });
            rr.push_back([&] { return val(i, j); });
          }
        },
        ragged::spec<double, 3>{}.uniform<2>(m), ragged::spec<double, 2>{},
        ragged::detail::default_exec{});
    static_assert(std::is_same_v<decltype(tree),
                                 ragged::ContiguousRagged<double, 3, std::size_t,
                                                          ragged::detail::default_exec,
                                                          ragged::uniform_levels<2>>>);
    check_depth2(rows, n_root);
    REQUIRE(tree.offsets[2].size() == 0);
    REQUIRE(tree.total_leaves == rows.total_leaves * m);
  }

  SECTION("view over host data with a uniform last level") {
    const std::vector<int> per_root{1, 3, 0, 2};
    std::vector<int> off1(per_root.size() + 1);
    const std::size_t n_children =
        ragged::offsets_from_counts(per_root.data(), per_root.size(), off1.data());
    std::vector<double> values(n_children * m);
    for (std::size_t k = 0; k < values.size(); ++k)
      values[k] = double(k);
    const ragged::view<const double, 3, int, ragged::uniform_levels<2>> v(
        values.data(), per_root.size(), off1.data(), int(m));
    REQUIRE(v.size() == 4);
    REQUIRE(v[1].size() == 3);
    REQUIRE(v[1][2].size() == m);
    REQUIRE(v[1][2][3] == double((off1[1] + 2) * int(m) + 3));
    REQUIRE(v[3][0].leaf_span().data() == values.data() + off1[3] * int(m));
  }
}

#ifdef PORTABILITY_STRATEGY_NONE
TEST_CASE("ragged uniform levels need no count pass", "[ragged][uniform]") {
  constexpr std::size_t n_root = 11;
  std::size_t passes = 0;
  std::size_t *ppasses = &passes;
  auto grid = ragged::build_nd<double, 2>(
      n_root, ragged::uniform<1>(3), PORTABLE_LAMBDA(std::size_t i, auto &row) {
        if (i == 0) ++*ppasses;
        for (std::size_t j = 0; j < 3; ++j)
          row.push_back([&] { return val(i, j); });
      });
  REQUIRE(passes == 1);
  REQUIRE(grid.total_leaves == n_root * 3);

  // Only level 1 of the depth-3 array is ragged, so one count pass plus the fill pass.
  passes = 0;
  auto [tree, rows] = ragged::build_multi(
      n_root,
      PORTABLE_LAMBDA(std::size_t i, auto &rt, auto &rr) {
        if (i == 0) ++*ppasses;
        for (std::size_t j = 0; j < n_a(i); ++j) {
          auto child = rt.emplace_back();
          for (std::size_t k = 0; k < 2; ++k)
            child.push_back([&] { return val(i, j, k); });
          rr.push_back([&] { return val(i, j); });
        }
      },
      ragged::spec<double, 3>{}.uniform<2>(2), ragged::spec<double, 2>{});
  REQUIRE(passes == 2);
  REQUIRE(tree.total_leaves == rows.total_leaves * 2);
}
#endif

TEST_CASE("ragged refill_like fills new values over an existing shape", "[ragged][refill]") {
  constexpr std::size_t n_root = 31;
  auto shape = ragged::build_nd<double, 3>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
    for (std::size_t j = 0; j < n_a(i); ++j) {
      auto child = row.emplace_back();
      for (std::size_t k = 0; k < n_b(i, j); ++k)
        child.push_back([&] { return val(i, j, k); });
    }
  });

  SECTION("same type, resize + operator[]") {
    auto again = ragged::refill_like(shape, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      for (std::size_t j = 0; j < n_a(i); ++j) {
        auto child = row[j];
        child.resize(n_b(i, j));
        for (std::size_t k = 0; k < n_b(i, j); ++k)
          child[k] = val(i, j, k);
      }
    });
    static_assert(std::is_same_v<decltype(again), decltype(shape)>);
    check_depth3(again, n_root);
    REQUIRE(again.values_ptr() != shape.values_ptr());
#ifndef PORTABILITY_STRATEGY_CUDA
    // The shape is shared, not copied (the Thrust backend copies it).
    REQUIRE(again.offsets_ptr(1) == shape.offsets_ptr(1));
    REQUIRE(again.offsets_ptr(2) == shape.offsets_ptr(2));
#endif
  }

  SECTION("another value type") {
    auto twice = ragged::refill_like<float>(shape, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      for (std::size_t j = 0; j < n_a(i); ++j) {
        auto child = row.emplace_back();
        for (std::size_t k = 0; k < n_b(i, j); ++k)
          child.push_back([&] { return float(2 * k + j); });
      }
    });
    static_assert(std::is_same_v<decltype(twice), ragged::ContiguousRagged<float, 3>>);
    REQUIRE(twice.total_leaves == shape.total_leaves);
    std::vector<float> expected;
    for (std::size_t i = 0; i < n_root; ++i)
      for (std::size_t j = 0; j < n_a(i); ++j)
        for (std::size_t k = 0; k < n_b(i, j); ++k)
          expected.push_back(float(2 * k + j));
    REQUIRE(to_host(twice.values_ptr(), twice.total_leaves) == expected);
  }

  SECTION("uniform shape") {
    auto grid = ragged::build_nd<double, 2>(n_root, ragged::uniform<1>(3),
                                            PORTABLE_LAMBDA(std::size_t, auto &) {});
    auto filled = ragged::refill_like(grid, PORTABLE_LAMBDA(std::size_t i, auto &row) {
      for (std::size_t j = 0; j < 3; ++j)
        row.push_back(val(i, j));
    });
    std::vector<double> expected;
    for (std::size_t i = 0; i < n_root; ++i)
      for (std::size_t j = 0; j < 3; ++j)
        expected.push_back(val(i, j));
    REQUIRE(to_host(filled.values_ptr(), filled.total_leaves) == expected);
  }
}

#ifdef PORTABILITY_STRATEGY_NONE
TEST_CASE("ragged refill_like runs the body once per root", "[ragged][refill]") {
  constexpr std::size_t n_root = 13;
  auto shape = ragged::build_nd<double, 2>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
    row.resize(n_a(i));
  });
  std::size_t calls = 0;
  std::size_t *pcalls = &calls;
  auto filled = ragged::refill_like(shape, PORTABLE_LAMBDA(std::size_t i, auto &row) {
    ++*pcalls;
    for (std::size_t j = 0; j < n_a(i); ++j)
      row.push_back(val(i, j));
  });
  REQUIRE(calls == n_root);
  check_depth2(filled, n_root);
}
#endif

#if defined(PORTABILITY_STRATEGY_KOKKOS) && defined(KOKKOS_ENABLE_SERIAL)
TEST_CASE("ragged refill_like with a host-only body on Kokkos::Serial", "[ragged][refill]") {
  constexpr std::size_t n_root = 13;
  auto shape = ragged::build_nd<double, 2>(
      n_root, [](std::size_t i, auto &row) { row.resize(n_a(i)); }, Kokkos::Serial{});
  auto filled = ragged::refill_like(
      shape,
      [](std::size_t i, auto &row) {
        for (std::size_t j = 0; j < n_a(i); ++j)
          row.push_back(val(i, j));
      },
      Kokkos::Serial{});
  check_depth2(filled, n_root);
}
#endif

#ifdef PORTABILITY_STRATEGY_NONE
// ragged::threaded runs on OpenMP threads when compiled with OpenMP, sequentially otherwise;
// either way it builds the same arrays.
TEST_CASE("ragged threaded std execution", "[ragged][threaded]") {
  constexpr std::size_t n_root = 100003; // large enough to split across threads
  static_assert(!std::is_same_v<ragged::ContiguousRagged<double, 2, std::size_t, ragged::threaded>,
                                ragged::ContiguousRagged<double, 2>>);
#ifdef _OPENMP
  static_assert(
      !ragged_detail::is_sequential_v<ragged::detail::backend_for<ragged::threaded>>);
#endif
  std::vector<double> flat_expected;
  for (std::size_t i = 0; i < n_root; ++i)
    if (keep(i, 60)) flat_expected.push_back(val(i, 1));

  SECTION("build_nd at depths 1, 2 and 3") {
    auto flat = ragged::build_nd<double, 1>(
        n_root,
        [](std::size_t i, auto &row) {
          if (keep(i, 60)) row.push_back([&] { return val(i, 1); });
        },
        ragged::threaded{});
    REQUIRE(to_host(flat.values_ptr(), flat.total_leaves) == flat_expected);
    auto rows = ragged::build_nd<double, 2>(
        n_root,
        [](std::size_t i, auto &row) {
          for (std::size_t j = 0; j < n_a(i); ++j)
            row.push_back([&] { return val(i, j); });
        },
        ragged::threaded{});
    check_depth2(rows, n_root);
    auto tree = ragged::build_nd<double, 3>(
        n_root,
        [](std::size_t i, auto &row) {
          for (std::size_t j = 0; j < n_a(i); ++j) {
            auto child = row.emplace_back();
            for (std::size_t k = 0; k < n_b(i, j); ++k)
              child.push_back([&] { return val(i, j, k); });
          }
        },
        ragged::threaded{});
    check_depth3(tree, n_root);
    auto again = ragged::refill_like(
        tree,
        [](std::size_t i, auto &row) {
          for (std::size_t j = 0; j < n_a(i); ++j) {
            auto child = row.emplace_back();
            for (std::size_t k = 0; k < n_b(i, j); ++k)
              child.push_back(val(i, j, k));
          }
        },
        ragged::threaded{});
    check_depth3(again, n_root);
  }

  SECTION("build_multi, uniform levels and only_fill counts") {
    std::atomic<std::size_t> fills = 0;
    std::atomic<std::size_t> *pfills = &fills;
    auto [tree, flat] = ragged::build_multi(
        n_root,
        [=](std::size_t i, auto &rt, auto &rf) {
          for (std::size_t j = 0; j < n_a(i); ++j) {
            auto child = rt.emplace_back();
            for (std::size_t k = 0; k < 2; ++k)
              child.push_back([&] {
                ++*pfills;
                return val(i, j, k);
              });
          }
          if (keep(i, 60)) rf.push_back([&] {
            ++*pfills;
            return val(i, 1);
          });
        },
        ragged::spec<double, 3>{}.uniform<2>(2), ragged::spec<double, 1>{}, ragged::threaded{});
    REQUIRE(fills == tree.total_leaves + flat.total_leaves);
    REQUIRE(to_host(flat.values_ptr(), flat.total_leaves) == flat_expected);
  }

  SECTION("an exception in the body reaches the caller") {
    const auto throwing = [](std::size_t i, auto &row) {
      if (i == n_root / 2) throw std::runtime_error("ragged test: body failed");
      row.resize(n_a(i));
    };
    REQUIRE_THROWS_AS((ragged::build_nd<double, 2>(n_root, throwing, ragged::threaded{})),
                      std::runtime_error);
    REQUIRE_THROWS_AS((ragged::build_nd<double, 1>(n_root, throwing, ragged::threaded{})),
                      std::runtime_error);
  }
}
#endif

// Host builds, whose values the host can read through container access.
#if defined(PORTABILITY_STRATEGY_NONE) ||                                                    \
    (defined(PORTABILITY_STRATEGY_KOKKOS) && !defined(KOKKOS_ENABLE_CUDA) &&                 \
     !defined(KOKKOS_ENABLE_HIP))
#define RAGGED_TEST_HOST_VALUES 1
#endif

TEST_CASE("ragged arrays work in code written for nested std::vector", "[ragged]") {
  constexpr std::size_t n_root = 29;
  auto rows = ragged::build_nd<double, 2>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
    for (std::size_t j = 0; j < n_a(i); ++j)
      row.push_back(val(i, j));
  });
  REQUIRE(rows.size() == n_root);
  REQUIRE(!rows.empty());
  REQUIRE(ragged::build_nd<double, 2>(0, PORTABLE_LAMBDA(std::size_t, auto &) {}).empty());

  // Leaf rows are ranges, with empty(), in kernels too.
  const auto root = rows.root();
  int nfail = 0;
  portableReduce(
      "ragged leaf ranges", 0, int(n_root),
      PORTABLE_LAMBDA(const int ii, int &fail) {
        const std::size_t i = ii;
        std::size_t j = 0;
        for (const double x : root[i])
          if (x != val(i, j++)) ++fail;
        if (j != n_a(i) || root[i].empty() != (j == 0)) ++fail;
      },
      nfail);
  REQUIRE(nfail == 0);

#ifdef RAGGED_TEST_HOST_VALUES
  std::vector<std::vector<double>> nested2(n_root);
  std::vector<std::vector<std::vector<double>>> nested3(n_root);
  for (std::size_t i = 0; i < n_root; ++i)
    for (std::size_t j = 0; j < n_a(i); ++j) {
      nested2[i].push_back(val(i, j));
      nested3[i].emplace_back();
      for (std::size_t k = 0; k < n_b(i, j); ++k)
        nested3[i][j].push_back(val(i, j, k));
    }
  auto tree = ragged::build_nd<double, 3>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
    for (std::size_t j = 0; j < n_a(i); ++j) {
      auto child = row.emplace_back();
      for (std::size_t k = 0; k < n_b(i, j); ++k)
        child.push_back(val(i, j, k));
    }
  });
  REQUIRE(sum_depth2(rows) == sum_depth2(nested2));
  REQUIRE(sum_depth2(rows.root()) == sum_depth2(nested2));
  REQUIRE(sum_depth3(tree) == sum_depth3(nested3));
  REQUIRE(sum_depth3(tree.root()) == sum_depth3(nested3));

  // Depth 1 indexes values, as std::vector<double> does.
  auto flat = ragged::build_nd<double, 1>(n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
    for (std::size_t j = 0; j < n_a(i); ++j)
      row.push_back(val(i, j));
  });
  const auto expected = expected_rows(n_root);
  REQUIRE(flat.size() == expected.size());
  for (std::size_t k = 0; k < expected.size(); ++k)
    REQUIRE(flat[k] == expected[k]);

  // Writes through rows of a non-const array, including a span over a temporary row.
  rows[1][0] = -1.0;
  const std::span<double> row2 = rows[2];
  row2[0] = -2.0;
  flat[0] = -3.0;
  REQUIRE(rows.root()[1][0] == -1.0);
  REQUIRE(rows.root()[2][0] == -2.0);
  REQUIRE(flat.root()[0] == -3.0);
#endif
}

// A copy of host data in backend memory (device memory on GPU backends), freed on scope exit.
template <class U>
struct backend_copy {
  U *p = nullptr;
  explicit backend_copy(const std::vector<U> &h) {
    if (h.empty()) return;
    p = static_cast<U *>(PORTABLE_MALLOC(h.size() * sizeof(U)));
    portableCopyToDevice(p, h.data(), h.size() * sizeof(U));
  }
  ~backend_copy() {
    if (p) PORTABLE_FREE(p);
  }
  backend_copy(const backend_copy &) = delete;
  backend_copy &operator=(const backend_copy &) = delete;
};

TEST_CASE("ragged build_from_counts", "[ragged][counts]") {
  constexpr std::size_t n_root = 31;
  std::vector<std::uint32_t> per_root(n_root);
  std::vector<int> per_child;
  for (std::size_t i = 0; i < n_root; ++i) {
    per_root[i] = std::uint32_t(n_a(i));
    for (std::size_t j = 0; j < n_a(i); ++j)
      per_child.push_back(int(n_b(i, j)));
  }
  const backend_copy<std::uint32_t> d_root(per_root);
  const backend_copy<int> d_child(per_child);

  SECTION("depth 2: rows start at their counted size") {
    auto rag = ragged::build_from_counts<double, 2>(
        n_root, d_root.p, PORTABLE_LAMBDA(std::size_t i, auto &row) {
          for (std::size_t j = 0; j < row.size(); ++j)
            row[j] = val(i, j);
        });
    check_depth2(rag, n_root);
  }
  SECTION("depth 2: a row may hold fewer values than its count") {
    auto rag = ragged::build_from_counts<double, 2>(
        n_root, d_root.p, PORTABLE_LAMBDA(std::size_t i, auto &row) {
          if (n_a(i) > 0) row.push_back(val(i, 0));
        });
    const auto vals = to_host(rag.values_ptr(), rag.total_leaves);
    const auto off = offsets_host(rag, 1);
    for (std::size_t i = 0; i < n_root; ++i)
      if (n_a(i) > 0) REQUIRE(vals[off[i]] == val(i, 0));
  }
  SECTION("depth 3, one counts array per level") {
    auto rag = ragged::build_from_counts<double, 3>(
        n_root, ragged::counts(d_root.p, d_child.p), PORTABLE_LAMBDA(std::size_t i, auto &row) {
          for (std::size_t j = 0; j < row.size(); ++j) {
            auto child = row[j];
            for (std::size_t k = 0; k < child.size(); ++k)
              child[k] = val(i, j, k);
          }
        });
    check_depth3(rag, n_root);
  }
  SECTION("depth 1") {
    auto flat = ragged::build_from_counts<double, 1>(
        n_root, d_root.p, PORTABLE_LAMBDA(std::size_t i, auto &row) {
          for (std::size_t j = 0; j < row.size(); ++j)
            row[j] = val(i, j);
        });
    REQUIRE(to_host(flat.values_ptr(), flat.total_leaves) == expected_rows(n_root));
  }
  SECTION("no roots, and a level with no nodes") {
    auto none = ragged::build_from_counts<double, 2>(0, d_root.p,
                                                     PORTABLE_LAMBDA(std::size_t, auto &) {});
    REQUIRE(none.n_root == 0);
    REQUIRE(none.total_leaves == 0);
    const backend_copy<int> zeros(std::vector<int>(n_root, 0));
    auto empty = ragged::build_from_counts<double, 3>(
        n_root, ragged::counts(zeros.p, d_child.p), PORTABLE_LAMBDA(std::size_t, auto &) {});
    REQUIRE(offsets_host(empty, 1) == std::vector<std::size_t>(n_root + 1, 0));
    REQUIRE(offsets_host(empty, 2) == std::vector<std::size_t>{0});
    REQUIRE(empty.total_leaves == 0);
  }
}

#ifdef PORTABILITY_STRATEGY_NONE
TEST_CASE("ragged build_from_counts runs the body once per root", "[ragged][counts]") {
  const std::vector<int> per_root{3, 0, 2, 1};
  std::size_t calls = 0;
  std::size_t *pcalls = &calls;
  auto rag = ragged::build_from_counts<double, 2>(
      per_root.size(), per_root.data(), PORTABLE_LAMBDA(std::size_t i, auto &row) {
        ++*pcalls;
        for (std::size_t j = 0; j < row.size(); ++j)
          row[j] = val(i, j);
      });
  REQUIRE(calls == per_root.size());
  REQUIRE(offsets_host(rag, 1) == std::vector<std::size_t>{0, 3, 3, 5, 6});
}
#endif

TEST_CASE("ragged resizable rows", "[ragged][resizable]") {
  constexpr std::size_t n_root = 23, cap = 4; // n_a(i) <= cap

  SECTION("depth 2: built sizes, then shrink, grow back and clear within the capacity") {
    auto rag = ragged::build_nd<double, 2>(
        n_root, ragged::resizable, PORTABLE_LAMBDA(std::size_t i, auto &row) {
          row.reserve(cap);
          for (std::size_t j = 0; j < n_a(i); ++j)
            row.push_back(val(i, j));
        });
    static_assert(std::is_same_v<decltype(rag),
                                 ragged::ContiguousRagged<double, 2, std::size_t,
                                                          ragged::detail::default_exec,
                                                          ragged::resizable_rows>>);
    const auto root = rag.root();
    int nfail = 0;
    portableReduce(
        "ragged resizable depth 2", 0, int(n_root),
        PORTABLE_LAMBDA(const int ii, int &fail) {
          const std::size_t i = ii;
          const auto row = root[i];
          if (row.size() != n_a(i) || row.capacity() != cap) ++fail;
          for (std::size_t j = 0; j < row.size(); ++j)
            if (row[j] != val(i, j)) ++fail;
          row.resize(1); // a value exposed by growing an empty row is T{}
          row.resize(3, -1.0);
          if (row.size() != 3 || row[0] != (n_a(i) > 0 ? val(i, 0) : 0.0) || row[1] != -1.0 ||
              row[2] != -1.0)
            ++fail;
          row.clear();
          row.push_back(7.0);
          if (row.size() != 1 || row[0] != 7.0) ++fail;
        },
        nfail);
    REQUIRE(nfail == 0);

    const auto c = ragged::compact(rag);
    static_assert(std::is_same_v<decltype(c), const ragged::ContiguousRagged<double, 2>>);
    std::vector<std::size_t> off(n_root + 1);
    for (std::size_t i = 0; i <= n_root; ++i)
      off[i] = i;
    REQUIRE(offsets_host(c, 1) == off);
    REQUIRE(to_host(c.values_ptr(), c.total_leaves) == std::vector<double>(n_root, 7.0));

#ifdef RAGGED_TEST_HOST_VALUES
    // Copies share the sizes, as they share the values.
    auto copy = rag;
    copy[0].clear();
    REQUIRE(rag[0].empty());
#endif
    ragged::clear_all(rag);
    const auto cleared = ragged::compact(rag);
    REQUIRE(cleared.total_leaves == 0);
    REQUIRE(offsets_host(cleared, 1) == std::vector<std::size_t>(n_root + 1, 0));
    REQUIRE(rag.total_leaves == n_root * cap); // the capacity layout is unchanged
  }

  SECTION("depth 3: children exposed by growing a row start empty") {
    auto rag = ragged::build_nd<double, 3>(
        n_root, ragged::resizable, PORTABLE_LAMBDA(std::size_t i, auto &row) {
          row.reserve(cap);
          for (std::size_t j = 0; j < n_a(i); ++j) {
            auto child = row.emplace_back();
            child.reserve(cap);
            for (std::size_t k = 0; k < n_b(i, j); ++k)
              child.push_back(val(i, j, k));
          }
        });
    const auto root = rag.root();
    int nfail = 0;
    portableReduce(
        "ragged resizable depth 3", 0, int(n_root),
        PORTABLE_LAMBDA(const int ii, int &fail) {
          const std::size_t i = ii;
          const auto row = root[i];
          if (row.size() != n_a(i)) ++fail;
          for (std::size_t j = 0; j < row.size(); ++j) {
            if (row[j].size() != n_b(i, j) || row[j].capacity() != cap) ++fail;
            for (std::size_t k = 0; k < row[j].size(); ++k)
              if (row[j][k] != val(i, j, k)) ++fail;
          }
          row.clear();
          row.resize(row.capacity());
          for (std::size_t j = 0; j < row.size(); ++j)
            if (!row[j].empty()) ++fail;
          if (n_a(i) > 0) { // child 0 was built, so its capacity is cap
            row[0].resize(2, 2.0);
            if (row[0].size() != 2 || row[0][1] != 2.0) ++fail;
          }
        },
        nfail);
    REQUIRE(nfail == 0);
    const auto c = ragged::compact(rag);
    std::vector<std::size_t> off(n_root + 1);
    for (std::size_t i = 0; i <= n_root; ++i)
      off[i] = i * cap;
    REQUIRE(offsets_host(c, 1) == off);
    std::size_t grown = 0;
    for (std::size_t i = 0; i < n_root; ++i)
      grown += (n_a(i) > 0);
    REQUIRE(c.total_leaves == 2 * grown);
  }

  SECTION("depth 3: rows start empty with room at every level") {
    // n_a / n_b are the capacities; the depth-4 array makes the depth-3 one inert in its last
    // count pass.
    auto [rag, deep] = ragged::build_multi(
        n_root,
        PORTABLE_LAMBDA(std::size_t i, auto &row, auto &d) {
          row.reserve(n_a(i), [=](std::size_t j) { return n_b(i, j); });
          d.emplace_back().emplace_back().push_back(val(i, 0));
        },
        ragged::spec<double, 3>{}.resizable(), ragged::spec<double, 4>{});
    REQUIRE(deep.total_leaves == n_root);
    const auto root = rag.root();
    int nfail = 0;
    portableReduce(
        "ragged resizable depth 3 reserve", 0, int(n_root),
        PORTABLE_LAMBDA(const int ii, int &fail) {
          const std::size_t i = ii;
          const auto row = root[i];
          if (!row.empty() || row.capacity() != n_a(i)) ++fail;
          row.resize(row.capacity());
          for (std::size_t j = 0; j < row.size(); ++j) {
            const auto child = row[j];
            if (!child.empty() || child.capacity() != n_b(i, j)) ++fail;
            for (std::size_t k = 0; k < child.capacity(); ++k)
              child.push_back(val(i, j, k));
          }
        },
        nfail);
    REQUIRE(nfail == 0);
    // Grown to the capacities, the rows are those of the ordinary build.
    const auto c = ragged::compact(rag);
    const auto plain = ragged::build_nd<double, 3>(
        n_root, PORTABLE_LAMBDA(std::size_t i, auto &row) {
          for (std::size_t j = 0; j < n_a(i); ++j) {
            auto child = row.emplace_back();
            for (std::size_t k = 0; k < n_b(i, j); ++k)
              child.push_back(val(i, j, k));
          }
        });
    REQUIRE(offsets_host(c, 1) == offsets_host(plain, 1));
    REQUIRE(offsets_host(c, 2) == offsets_host(plain, 2));
    REQUIRE(to_host(c.values_ptr(), c.total_leaves) ==
            to_host(plain.values_ptr(), plain.total_leaves));
  }

  SECTION("depth 4 with a uniform last level, and build_multi") {
    auto [tree, rows] = ragged::build_multi(
        n_root,
        PORTABLE_LAMBDA(std::size_t i, auto &rt, auto &rr) {
          auto leaf = rt.emplace_back().emplace_back();
          leaf.push_back(val(i, 0));
          rr.reserve(2);
        },
        ragged::spec<double, 4>{}.uniform<3>(2).resizable(),
        ragged::spec<double, 2>{}.resizable());
    const auto root = tree.root();
    const auto rroot = rows.root();
    int nfail = 0;
    portableReduce(
        "ragged resizable depth 4", 0, int(n_root),
        PORTABLE_LAMBDA(const int ii, int &fail) {
          const std::size_t i = ii;
          const auto leaf = root[i][0][0];
          if (root[i].size() != 1 || leaf.size() != 1 || leaf.capacity() != 2 ||
              leaf[0] != val(i, 0))
            ++fail;
          leaf.push_back(1.0);
          if (leaf.size() != 2 || leaf[1] != 1.0) ++fail;
          if (!rroot[i].empty() || rroot[i].capacity() != 2) ++fail;
        },
        nfail);
    REQUIRE(nfail == 0);
    REQUIRE(ragged::compact(tree).total_leaves == 2 * n_root);
  }

  SECTION("no roots") {
    auto rag = ragged::build_nd<double, 3>(0, ragged::resizable,
                                           PORTABLE_LAMBDA(std::size_t, auto &) {});
    ragged::clear_all(rag);
    REQUIRE(ragged::compact(rag).n_root == 0);
  }
}

#if defined(PORTABILITY_STRATEGY_NONE) && defined(__unix__)
#include <csignal>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
// The capacity check is on in every build, so this runs with and without NDEBUG.
TEST_CASE("ragged resizable rows abort past their capacity", "[ragged][resizable]") {
  auto rag = ragged::build_nd<double, 2>(
      3, ragged::resizable, [](std::size_t, auto &row) { row.reserve(2); });
  rag[0].resize(2); // at the capacity is fine
  const pid_t pid = fork();
  REQUIRE(pid >= 0);
  if (pid == 0) { // the child reports the error to /dev/null, then aborts without a core file
    const rlimit no_core{0, 0};
    setrlimit(RLIMIT_CORE, &no_core);
    const int null = open("/dev/null", O_WRONLY);
    dup2(null, STDOUT_FILENO);
    dup2(null, STDERR_FILENO);
    rag[1].resize(3);
    _exit(0);
  }
  int status = 0;
  REQUIRE(waitpid(pid, &status, 0) == pid);
  REQUIRE(WIFSIGNALED(status));
  REQUIRE(WTERMSIG(status) == SIGABRT);
  REQUIRE(rag[1].empty());
}
#endif

#if defined(PORTABILITY_STRATEGY_NONE) && defined(_OPENMP)
#include <omp.h>
TEST_CASE("ragged threaded runs small passes on the calling thread", "[ragged][threaded]") {
  const auto threaded_calls = [](const std::size_t n_root, const ragged::threaded exec) {
    std::atomic<std::size_t> in_parallel = 0;
    std::atomic<std::size_t> *p = &in_parallel;
    auto rows = ragged::build_nd<double, 2>(
        n_root,
        [=](std::size_t i, auto &row) {
          if (omp_in_parallel()) ++*p;
          row.push_back(val(i, 0));
        },
        exec);
    REQUIRE(rows.total_leaves == n_root);
    return in_parallel.load();
  };
  REQUIRE(ragged::threaded{}.serial_below == 512 * std::size_t(omp_get_max_threads()));
  REQUIRE(threaded_calls(100, ragged::threaded{}) == 0);
  // A team of one thread is not "in parallel", so this needs more than one thread.
  if (omp_get_max_threads() > 1)
    REQUIRE(threaded_calls(100, ragged::threaded{.serial_below = 0}) > 0);
}
#endif
