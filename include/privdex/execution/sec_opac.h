#pragma once

/// Oblivious Pad-And-Compact (OPAC).
///
/// Compaction by a sorting network, used with the bitonic sort protocol (with
/// --orq_sort=quicksort, as in the paper's experiments, orq_compact_valid_rows uses
/// rank routing instead). Sorts `(validity_mask, payload_columns)` jointly so that
/// every `validity == 1` row precedes every `validity == 0` row, then truncates to
/// `target_size` rows and re-randomizes the output shares.
///
/// The pass is sort-only, with no random shuffle before it. The sorting network
/// is data-independent with respect to the secret validity bits: the comparator
/// schedule is fixed by the public input length (the padding-skip resolves
/// pad-row pairs in the clear, so the secure comparator count depends only on
/// the public `row_count`). The final share-refresh pass changes the output
/// shares without changing the plaintext rows.
///
/// Built on:
///   - `mpc_backend::bool_less` for the 1-bit per-pair comparator;
///   - `mpc_backend::bool_mux_bidir` / `arith_mux_bidir` for the conditional
///     swap;
///   - `mpc_backend::bool_refresh` / `arith_refresh` for output share
///     re-randomization.
/// Both primitives are provided by the MPC backend.

#include <cstdint>
#include <vector>

#include "privdex/mpc/sec_column.h"

namespace privdex
{

/// Multi-output return shape: the OPAC validity mask plus one
/// SecColumn per input payload column, all of length `target_size`.
struct OpacResult
{
    /// OPAC validity mask, length `target_size`, 1-bit bool. Front
    /// rows are 1 up to `min(num_valid_input, target_size)`; trailing
    /// rows are 0. Callers MUST AND this into any downstream mask — at
    /// fixed `target_size = n` the dummy trailing rows still flow
    /// through later joins and need a validity bit to ride along.
    SecColumn validity;

    /// One column per `payload_columns` input, each of length
    /// `target_size`, in input order. Same `(domain, bit_width)` as the
    /// corresponding input.
    std::vector<SecColumn> payloads;
};

/// Oblivious sort-by-validity + truncate.
///
/// Sorts `(validity_mask, payload_columns)` jointly so that all
/// `validity == 1` rows precede all `validity == 0` rows, then truncates
/// the result to `target_size` rows.
///
/// Preconditions (asserted):
///   - `validity_mask` is bool-domain, `bit_width == 1`, length N.
///   - every `payload_columns[c]` has `row_count == N`.
///   - `0 <= target_size <= N` and is public.
///
/// Collective: must be called in lockstep on every rank.
[[nodiscard]] OpacResult sec_opac(
    const SecColumn& validity_mask,
    const std::vector<SecColumn>& payload_columns,
    int64_t target_size);

} // namespace privdex
