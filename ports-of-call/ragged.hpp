#pragma once
// ragged.hpp
//
// Minimal compile-time backend selection.
// Exposes a single namespace:
//   namespace PortsOfCall::ragged = <selected backend>;
//
// Selected by the ports-of-call portability strategy:
//   * PORTABILITY_STRATEGY_KOKKOS -> ragged_kokkos
//   * PORTABILITY_STRATEGY_CUDA   -> ragged_thrust
//   * PORTABILITY_STRATEGY_NONE   -> ragged_std
//
// All backends provide:
//   * ragged::build_nd<T,DepthDims,Index>(n_root, body [, exec_or_stream_or_ignored])
//   * ragged::build_multi<ragged::spec<T,DepthDims,Index>...>(n_root, body [, exec...])
//   * ragged::refill_like<V>(existing, body [, exec]): new values over an existing array's shape
//   * ragged::build_from_counts<T,DepthDims,Index>(n_root, counts, body [, exec]): known row sizes
//   * ragged::threaded (std backend only): execution argument that opts in to OpenMP threads
//   * resizable rows: ragged::build_nd<T,DepthDims>(n_root, ragged::resizable, body);
//     ragged::clear_all(a), ragged::compact(a)
//   * uniform levels: ragged::build_nd<T,DepthDims>(n_root, ragged::uniform<d...>(width...), body),
//     ragged::build_multi(n_root, body, ragged::spec<T,DepthDims>{}.uniform<d...>(width...)...)
//   * ragged::only_fill(row, lambda)
//   * ragged::is_fill_v<decltype(row)>
//   * ragged::span<T>
//   * ragged::view<T,DepthDims,Index>: non-owning view over caller buffers, the type root()
//     returns (std::span at DepthDims == 1); ragged::offsets_from_counts(counts, n, out)
// See ragged/ragged_offsets_core.hpp for the body contract.

#include <ports-of-call/portability.hpp>

#if defined(PORTABILITY_STRATEGY_KOKKOS)
  #include <ports-of-call/ragged/ragged_kokkos.hpp>
  namespace PortsOfCall {
  namespace ragged = ragged_kokkos;
  }
#elif defined(PORTABILITY_STRATEGY_CUDA)
  #include <ports-of-call/ragged/ragged_thrust.hpp>
  namespace PortsOfCall {
  namespace ragged = ragged_thrust;
  }
#elif defined(PORTABILITY_STRATEGY_NONE)
  #include <ports-of-call/ragged/ragged_std.hpp>
  namespace PortsOfCall {
  namespace ragged = ragged_std;
  }
#endif
