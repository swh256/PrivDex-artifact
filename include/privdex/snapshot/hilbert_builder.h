#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "privdex/catalog/catalog.h"

namespace privdex
{

/// Owner-side builder for the `hilbert` index (the paper's IDX2) and, with
/// the lexicographic linearization, `lex_composite` (IDX3).
///
/// The Hilbert index is the multi-dimensional extension of `dp_range_tree`:
/// the ordered attributes are folded onto a Hilbert curve and indexed by the
/// same two one-sided DP count trees as `dp_range_tree`. Every dimension is
/// an integer column with a public domain. A categorical column qualifies
/// only through a declared vocabulary (dict_sorted surrogates over the public
/// domain [0, |vocab|]), which turns its equality predicates into point
/// ranges; the advisor proposes no other categorical column and mkindex
/// refuses one, and predicates on unindexed columns run as secure
/// post-filters. Like `dp_range_tree` it leaves the base table unchanged; the
/// noise lives in the released count bounds.
///
/// Operates on plaintext: the caller (`privdex_mkindex`) reconstructs the rows
/// from the XOR shares, calls the builder, then re-emits the secret-shared
/// payload. The builder only touches column-major int64 arrays.
///
/// Determinism contract: the Hilbert sort (stable, tie-broken by row id) and
/// the histogram are fully data-determined. Only the DP noise needs
/// randomness; the caller seeds `privdex::dp::seed_dp_sampler` once before
/// invoking any builder so the noisy trees are byte-identical across runs
/// under a fixed sampler seed.
struct HilbertBuilderInput
{
    /// Values of each ordered (Hilbert) column. Length d >= 1; each inner
    /// vector has length R = number of rows.
    std::vector<std::vector<int64_t>> ordered_values;
    std::vector<int64_t> ordered_domain_min;       // size d
    std::vector<int64_t> ordered_domain_max;       // size d
    std::vector<int64_t> ordered_bin_widths;       // size d; each > 0

    /// Cell linearization (see HilbertLinearization). kHilbert folds the grid
    /// onto the Hilbert curve; kLex sorts cells lexicographically with
    /// ordered_values[0] leading, making leading-column ranges contiguous in
    /// the payload (bucketed-join capable) at the price of a taller released
    /// hierarchy (every binary depth instead of every d-th).
    HilbertLinearization linearization = HilbertLinearization::kHilbert;

    /// DP budget for the released count trees:
    /// the released hierarchy has height h — hilbert: the 2^d-ary refinement
    /// tree, h = hilbert_bits; lex: the full binary tree over the lex key
    /// line, h = hilbert_bits * d — and bounded-DP sensitivity 4h, so each
    /// released node draws from (epsilon / 4h, delta / 4h).
    double epsilon = 0.0;
    double delta = 0.0;

    /// Safety cap. The build fails (rather than allocating unboundedly) when
    /// the dense heap size 2^(hilbert_bits*d) exceeds `max_hilbert_cells`.
    int64_t max_hilbert_cells = int64_t{1} << 20;

    /// OWNER-SIDE WHAT-IF ONLY: replace every noise draw by its integerized
    /// location parameter (lap_neg_mu / lap_pos_mu), making the trees a
    /// deterministic function of the data as the advisor's Report-Noisy-Max
    /// sensitivity bound requires. Never set on a materialized index:
    /// expectation-centered trees carry no DP guarantee.
    bool deterministic_expectation = false;

    /// Optional streaming sink for the noisy trees. When set, the (lower,
    /// upper) arrays (length tree_len, heap slot 0 unused) are handed to the
    /// sink and NOT accumulated in the output descriptor (tree_lower /
    /// tree_upper stay empty; every other descriptor field is still filled) —
    /// the caller (privdex_mkindex) streams them to the binary sidecar. A sink
    /// returning false aborts the build with its error message.
    std::function<bool(int64_t leaf,
                       const int64_t* lower,
                       const int64_t* upper,
                       int64_t tree_len,
                       std::string& error_out)> leaf_tree_sink;
};

struct HilbertBuilderOutput
{
    /// Row ids of the base table in Hilbert (or lexicographic) order.
    /// `payload.size() == R`.
    std::vector<int64_t> payload;

    /// Public descriptor ready to drop into AuxiliaryRelation::descriptor. The
    /// column-name fields are filled from `ordered_names`.
    HilbertDescriptor descriptor;
};

/// Build a hilbert index. `ordered_names` gives the column names recorded in
/// the descriptor and must match the length of `in.ordered_values`. On success
/// `out` carries the permutation payload and the descriptor; the manifest
/// layout invariants checked by `load_manifest`
/// (`tree_lower[k] <= tree_upper[k]`, `tree_len == 2 * 2^(hilbert_bits*d)`)
/// hold by construction. On failure, returns false with a populated
/// `error_out`.
[[nodiscard]] bool build_hilbert(
    const HilbertBuilderInput& in,
    const std::vector<std::string>& ordered_names,
    HilbertBuilderOutput& out,
    std::string& error_out);

} // namespace privdex
