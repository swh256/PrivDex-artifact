#include "privdex/execution/sec_opac.h"

#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "privdex/mpc/backend.h"

namespace privdex
{

namespace
{

constexpr int kBoolMaskWidth = 1;

[[noreturn]] void fail_precondition(const char* detail)
{
    throw std::logic_error(std::string("privdex::sec_opac: ")
                           + "precondition violated: " + detail);
}

#define PRIVDEX_REQUIRE(cond, detail) \
    do { if (!(cond)) fail_precondition((detail)); } while (0)

/// Smallest power of two >= n. n must be > 0.
int64_t next_pow2(int64_t n)
{
    if (n <= 1) return 1;
    int64_t p = 1;
    while (p < n) p <<= 1;
    return p;
}

/// Pad a server-side share vector to `n_pad` length with zero shares.
/// Zero shares reconstruct to zero on both XOR (bool) and additive
/// (arith) sharing, which is what we want for the padding rows.
void pad_shares(std::vector<int64_t>& shares, int64_t n_pad)
{
    if (!mpc_backend::is_server()) return;
    if (static_cast<int64_t>(shares.size()) >= n_pad) return;
    shares.resize(static_cast<size_t>(n_pad), 0);
}

struct PayloadBuffer
{
    int bit_width = 32;
    bool is_arith = false;
    std::vector<int64_t> shares;  // length n_pad
};

void refresh_output_column(SecColumn& col)
{
    if (col.domain == ShareDomain::kArith)
    {
        col.shares = mpc_backend::arith_refresh(col.shares, col.bit_width);
    }
    else
    {
        col.shares = mpc_backend::bool_refresh(col.shares, col.bit_width);
    }
}

/// Swap rows `a` and `b` in the clear across every column plus the public
/// padding bookkeeping. Used for comparator pairs where at least one side
/// is a padding row: padding validity is publicly 0, so the descending
/// outcome is known without any secure computation. Server ranks swap
/// their shares; every rank swaps the public padding flag so the schedule
/// stays in lockstep. This mirrors Parsec's bitonic padding-skip
/// (external/parsec/primitives/src/secret/Secrets.cpp), which `std::swap`s whole secrets.
void plaintext_swap(std::vector<PayloadBuffer>& columns,
                    std::vector<char>& padding,
                    int64_t a, int64_t b)
{
    if (mpc_backend::is_server())
    {
        for (auto& pb : columns)
        {
            std::swap(pb.shares[static_cast<size_t>(a)],
                      pb.shares[static_cast<size_t>(b)]);
        }
    }
    std::swap(padding[static_cast<size_t>(a)], padding[static_cast<size_t>(b)]);
}

/// One bitonic comparator level.
///
/// Issues exactly:
///   - one `bool_less` over `pair_count` 1-bit validity values
///     (the per-pair `sel`).
///   - one bidirectional `bool_mux` op per bool-domain column.
///   - one bidirectional `arith_mux` op per arith-domain column.
///
/// Columns in `columns` are sorted jointly. `columns[0]` is BOTH the
/// sort key (validity) AND the validity output payload, so we do not
/// maintain a separate `key` buffer — the comparator reads validity
/// shares directly and the same swap mutates them in place, which saves
/// one mux call per comparator level.
///
/// `pairs` is a list of `(lo, hi)` index pairs. The caller pre-orders
/// `(lo, hi)` according to the current bitonic direction so "swap to
/// descending" reads as the always-the-same
/// `sel = (validity[lo] < validity[hi])` and `swap(lo, hi) iff sel`.
/// Pairs touching a padding row are resolved by the caller in the clear
/// and never reach this function.
void apply_comparator_level(std::vector<PayloadBuffer>& columns,
                            const std::vector<std::pair<int64_t, int64_t>>& pairs)
{
    const size_t pair_count = pairs.size();
    if (pair_count == 0) return;

    // columns[0] is validity — its shares double as the sort key.
    auto& validity_shares = columns[0].shares;

    // Per-pair validity values for the comparator. Server collects;
    // client passes empty buffers through bool_less (server-only op).
    std::vector<int64_t> lo_keys;
    std::vector<int64_t> hi_keys;
    if (mpc_backend::is_server())
    {
        lo_keys.reserve(pair_count);
        hi_keys.reserve(pair_count);
        for (const auto& [lo, hi] : pairs)
        {
            lo_keys.push_back(validity_shares[static_cast<size_t>(lo)]);
            hi_keys.push_back(validity_shares[static_cast<size_t>(hi)]);
        }
    }

    // Descending order on validity (valid=1 rows toward the front):
    // for each (lo, hi) with lo < hi, we want validity[lo] >= validity[hi].
    // Swap iff validity[lo] < validity[hi]. bool_less returns 1 when
    // xs < ys, so sel = bool_less(validity[lo], validity[hi], 1).
    auto sel_shares = mpc_backend::bool_less(lo_keys, hi_keys, kBoolMaskWidth);

    // Conditional swap helper. Domain selects bool_mux_bidir vs
    // arith_mux_bidir; the wrappers consume their input buffers
    // (Parsec mutates internally), so we feed throwaway copies per call.
    auto swap_column = [&](std::vector<int64_t>& col, int bit_width,
                           bool is_arith)
    {
        std::vector<int64_t> lo_vals;
        std::vector<int64_t> hi_vals;
        if (mpc_backend::is_server())
        {
            lo_vals.reserve(pair_count);
            hi_vals.reserve(pair_count);
            for (const auto& [lo, hi] : pairs)
            {
                lo_vals.push_back(col[static_cast<size_t>(lo)]);
                hi_vals.push_back(col[static_cast<size_t>(hi)]);
            }
        }

        auto sel_for_swap = sel_shares;
        auto hi_for_swap = hi_vals;
        auto lo_for_swap = lo_vals;

        std::pair<std::vector<int64_t>, std::vector<int64_t>> swapped;
        if (is_arith)
        {
            swapped = mpc_backend::arith_mux_bidir(sel_for_swap, hi_for_swap,
                                                   lo_for_swap, bit_width);
        }
        else
        {
            swapped = mpc_backend::bool_mux_bidir(sel_for_swap, hi_for_swap,
                                                  lo_for_swap, bit_width);
        }

        if (mpc_backend::is_server())
        {
            for (size_t p = 0; p < pair_count; ++p)
            {
                col[static_cast<size_t>(pairs[p].first)]  = swapped.first[p];
                col[static_cast<size_t>(pairs[p].second)] = swapped.second[p];
            }
        }
    };

    // Validity is columns[0]; it is the key AND the validity output.
    // Swap every column under the same `sel` so they stay row-aligned.
    for (auto& pb : columns)
    {
        swap_column(pb.shares, pb.bit_width, pb.is_arith);
    }
}

} // anonymous namespace

OpacResult sec_opac(const SecColumn& validity_mask,
                          const std::vector<SecColumn>& payload_columns,
                          int64_t target_size)
{
    // -----------------------------------------------------------------
    // Precondition checks.
    // -----------------------------------------------------------------
    PRIVDEX_REQUIRE(validity_mask.domain == ShareDomain::kBool,
                     "validity_mask must be bool-domain");
    PRIVDEX_REQUIRE(validity_mask.bit_width == kBoolMaskWidth,
                     "validity_mask must have bit_width == 1");
    PRIVDEX_REQUIRE(target_size >= 0,
                     "target_size must be non-negative");
    PRIVDEX_REQUIRE(target_size <= validity_mask.row_count,
                     "target_size must be <= validity_mask.row_count");

    const int64_t n_in = validity_mask.row_count;

    for (size_t c = 0; c < payload_columns.size(); ++c)
    {
        const auto& col = payload_columns[c];
        PRIVDEX_REQUIRE(col.row_count == n_in,
                         ("payload column row_count must match "
                          "validity_mask.row_count (column "
                          + std::to_string(c) + ")").c_str());
    }
    if (mpc_backend::is_server())
    {
        PRIVDEX_REQUIRE(static_cast<int64_t>(validity_mask.shares.size())
                             == n_in,
                         "validity_mask.shares.size() must equal row_count");
        for (size_t c = 0; c < payload_columns.size(); ++c)
        {
            const auto& col = payload_columns[c];
            PRIVDEX_REQUIRE(static_cast<int64_t>(col.shares.size()) == n_in,
                             ("payload column shares.size() must equal "
                              "row_count (column "
                              + std::to_string(c) + ")").c_str());
        }
    }

    // -----------------------------------------------------------------
    // Output skeleton.
    // -----------------------------------------------------------------
    OpacResult result;
    result.validity.name = "opac_validity";
    result.validity.domain = ShareDomain::kBool;
    result.validity.bit_width = kBoolMaskWidth;
    result.validity.row_count = target_size;
    result.payloads.reserve(payload_columns.size());
    for (const auto& col : payload_columns)
    {
        SecColumn out;
        out.name = "opac_" + col.name;
        out.domain = col.domain;
        out.bit_width = col.bit_width;
        out.row_count = target_size;
        result.payloads.push_back(std::move(out));
    }

    // Zero-target_size short-circuit: no comparators needed, every output
    // is empty. The empty result is consistent across ranks because
    // target_size is public.
    if (target_size == 0)
    {
        return result;
    }

    // -----------------------------------------------------------------
    // Pad working buffers to the next power of two. Padding rows get
    // validity=0 by construction, so they trail valid rows under the
    // descending sort and the truncate step drops them first.
    // -----------------------------------------------------------------
    const int64_t n_pad = next_pow2(n_in);

    std::vector<PayloadBuffer> columns;
    columns.reserve(payload_columns.size() + 1);

    // columns[0] is validity — both the sort key and the validity output.
    PayloadBuffer validity_pb;
    validity_pb.bit_width = kBoolMaskWidth;
    validity_pb.is_arith = false;
    if (mpc_backend::is_server())
    {
        validity_pb.shares = validity_mask.shares;
    }
    pad_shares(validity_pb.shares, n_pad);
    columns.push_back(std::move(validity_pb));

    for (const auto& col : payload_columns)
    {
        PayloadBuffer pb;
        pb.bit_width = col.bit_width;
        pb.is_arith = (col.domain == ShareDomain::kArith);
        if (mpc_backend::is_server())
        {
            pb.shares = col.shares;
        }
        pad_shares(pb.shares, n_pad);
        columns.push_back(std::move(pb));
    }

    // Public padding bookkeeping: rows [n_in, n_pad) are synthetic pad
    // rows whose validity is publicly 0. `n_in` is public, so a pair
    // touching a padding row can be resolved in the clear instead of
    // burning a secure comparator. The padding flags move with the rows
    // as the network permutes them, exactly like Parsec's bitonic sort
    // (external/parsec/primitives/src/secret/Secrets.cpp).
    std::vector<char> padding(static_cast<size_t>(n_pad), 0);
    for (int64_t idx = n_in; idx < n_pad; ++idx)
    {
        padding[static_cast<size_t>(idx)] = 1;
    }

    // -----------------------------------------------------------------
    // Bitonic merge sort on validity (DESCENDING — valid rows first).
    // Standard Batcher schedule:
    //
    //   for k = 2; k <= n_pad; k *= 2:                  outer subseq
    //       for j = k/2; j > 0; j /= 2:                 inner distance
    //           for i in 0..n_pad with l = i ^ j, l > i:
    //               descending_segment = ((i & k) == 0)
    //               // pre-order the pair so the swap-comparator code
    //               // can stay direction-agnostic.
    //
    // `apply_comparator_level` uses `bool_less(validity[lo],
    // validity[hi])` and swaps iff that is 1 — i.e. it always sorts
    // each (lo, hi) into descending order. So the caller picks
    // `(lo, hi) = (i, l)` for the descending segment and
    // `(lo, hi) = (l, i)` for the (internal) ascending segment.
    //
    // Padding-skip: padding validity is publicly 0 (the minimum under
    // the descending sort), so for a pair where one side is padding the
    // outcome is known without secure work. Only pairs whose both sides
    // are real rows reach `apply_comparator_level`.
    // -----------------------------------------------------------------
    for (int64_t k = 2; k <= n_pad; k <<= 1)
    {
        for (int64_t j = k >> 1; j > 0; j >>= 1)
        {
            std::vector<std::pair<int64_t, int64_t>> pairs;
            pairs.reserve(static_cast<size_t>(n_pad / 2));
            for (int64_t i = 0; i < n_pad; ++i)
            {
                const int64_t l = i ^ j;
                if (l <= i) continue;
                const bool descending_segment = ((i & k) == 0);
                const int64_t lo = descending_segment ? i : l;
                const int64_t hi = descending_segment ? l : i;

                const bool lo_pad = padding[static_cast<size_t>(lo)] != 0;
                const bool hi_pad = padding[static_cast<size_t>(hi)] != 0;
                if (lo_pad && hi_pad)
                {
                    // Both padding: both publicly 0, any order is valid.
                    continue;
                }
                if (lo_pad)
                {
                    // Padding (=0) sits at the lo slot; the real hi row is
                    // >= 0, so descending order wants it moved down to lo.
                    plaintext_swap(columns, padding, lo, hi);
                    continue;
                }
                if (hi_pad)
                {
                    // Padding already sits at the hi slot: descending order
                    // is satisfied, nothing to do.
                    continue;
                }
                pairs.emplace_back(lo, hi);
            }
            apply_comparator_level(columns, pairs);
        }
    }

    // -----------------------------------------------------------------
    // Truncate (server-local). columns[0] is the OPAC validity;
    // the rest line up with `payload_columns`.
    // -----------------------------------------------------------------
    if (mpc_backend::is_server())
    {
        auto& v = columns[0].shares;
        v.resize(static_cast<size_t>(target_size));
        result.validity.shares = std::move(v);

        for (size_t c = 0; c < payload_columns.size(); ++c)
        {
            auto& s = columns[c + 1].shares;
            s.resize(static_cast<size_t>(target_size));
            result.payloads[c].shares = std::move(s);
        }
    }

    // Re-randomize output shares so OPAC does not expose the pre-refresh
    // share vectors as a plain permutation of the final result. The
    // plaintext relation is unchanged; only the sharing changes. The
    // client rank has empty vectors but still calls in the same order so
    // the underlying collective mux tags stay aligned.
    refresh_output_column(result.validity);
    for (auto& payload : result.payloads)
    {
        refresh_output_column(payload);
    }

    return result;
}

} // namespace privdex
