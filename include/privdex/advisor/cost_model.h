#pragma once

#include <cstdint>

namespace privdex::advisor
{

// Public physical parameters of the indexes. All are deterministic functions of
// public metadata (domains, row counts, sizing knobs); they never read private
// data, so they do not enter the privacy accounting.

/// IDX1 block count N = ceil(n_rows / rows_per_bin), clamped to [1, n_rows]. The
/// block count scales with the table so each block holds ~rows_per_bin rows at
/// any table size. It is a pure function of public inputs and does NOT depend on
/// the DP noise: the per-node noise is a downstream consequence of N (via the
/// tree height), never an input to it.
[[nodiscard]] int64_t idx1_block_count(int64_t n_rows, int64_t rows_per_bin);

/// bin_width = ceil((domain_max - domain_min + 1) / n_partitions), clamped to
/// >= 1. Returns 1 when the domain is unknown (domain_min > domain_max) or
/// n_partitions <= 0.
[[nodiscard]] int64_t derive_bin_width(int64_t domain_min,
                                       int64_t domain_max,
                                       int64_t n_partitions);

/// IDX2 ordered-column bin width from the Hilbert grid resolution:
/// ceil((domain_max - domain_min + 1) / 2^hilbert_bits), clamped to >= 1.
[[nodiscard]] int64_t hilbert_ordered_bin_width(int64_t domain_min,
                                                int64_t domain_max,
                                                int64_t hilbert_bits);

/// Largest per-dimension Hilbert grid resolution the builder accepts for
/// `d_ordered` ordered columns: the builder requires bits*d <= 62 and
/// 2^(bits*d) <= max_hilbert_cells, so the advisor must not request more.
/// Returns min(requested_bits, floor(min(62, log2 max_hilbert_cells) / d));
/// 0 means even one bit per dimension overflows the cell cap and the
/// candidate is physically infeasible.
[[nodiscard]] int64_t effective_hilbert_bits(int64_t requested_bits,
                                             int64_t d_ordered,
                                             int64_t max_hilbert_cells);

} // namespace privdex::advisor
