#include "privdex/snapshot/hilbert_builder.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "privdex/dp/laplace.h"
#include "privdex/index/hilbert_curve.h"

namespace privdex
{

namespace
{

/// Overwrite a buffer with zeros (see dp_range_tree_builder.cpp). The volatile
/// write prevents the compiler from eliding the clear of a soon-dead buffer.
void secure_zero_vec(std::vector<int64_t>& v)
{
    volatile unsigned char* vp =
        reinterpret_cast<volatile unsigned char*>(v.data());
    size_t n = v.size() * sizeof(int64_t);
    while (n--) *vp++ = 0;
}

/// Smallest b with 2^b >= n, i.e. the number of bits needed to index [0, n).
/// Returns 0 for n <= 1 (a single-bin dimension contributes no Hilbert bits).
int ceil_log2(int64_t n)
{
    int b = 0;
    int64_t p = 1;
    while (p < n)
    {
        p <<= 1;
        ++b;
    }
    return b;
}

} // anonymous namespace

bool build_hilbert(const HilbertBuilderInput& in,
                   const std::vector<std::string>& ordered_names,
                   HilbertBuilderOutput& out,
                   std::string& error_out)
{
    const size_t d = in.ordered_values.size();

    if (d == 0)
    {
        error_out = "hilbert: at least one ordered column is required";
        return false;
    }
    if (ordered_names.size() != d)
    {
        error_out = "hilbert: ordered_names length "
                    + std::to_string(ordered_names.size())
                    + " does not match ordered_values length "
                    + std::to_string(d);
        return false;
    }
    if (in.ordered_domain_min.size() != d || in.ordered_domain_max.size() != d
        || in.ordered_bin_widths.size() != d)
    {
        error_out = "hilbert: ordered domain/bin-width arrays must have length "
                    + std::to_string(d);
        return false;
    }
    if (!(in.epsilon > 0.0))
    {
        error_out = "hilbert: epsilon must be > 0";
        return false;
    }
    if (!(in.delta > 0.0 && in.delta < 1.0))
    {
        error_out = "hilbert: delta must be in (0, 1)";
        return false;
    }

    const size_t R = in.ordered_values[0].size();
    for (size_t j = 0; j < d; ++j)
    {
        if (in.ordered_values[j].size() != R)
        {
            error_out = "hilbert: ordered_values[" + std::to_string(j)
                        + "] has row count "
                        + std::to_string(in.ordered_values[j].size())
                        + ", expected " + std::to_string(R);
            return false;
        }
        if (in.ordered_bin_widths[j] <= 0)
        {
            error_out = "hilbert: ordered_bin_widths[" + std::to_string(j)
                        + "] must be > 0";
            return false;
        }
        if (in.ordered_domain_min[j] > in.ordered_domain_max[j])
        {
            error_out = "hilbert: ordered_domain_min[" + std::to_string(j)
                        + "] > ordered_domain_max[" + std::to_string(j) + "]";
            return false;
        }
    }

    // Hilbert grid: equal bits-per-dimension p = max_j ceil(log2(num_bins_j)).
    int p = 0;
    for (size_t j = 0; j < d; ++j)
    {
        const int64_t domain_size =
            in.ordered_domain_max[j] - in.ordered_domain_min[j] + 1;
        const int64_t num_bins =
            (domain_size + in.ordered_bin_widths[j] - 1) / in.ordered_bin_widths[j];
        p = std::max(p, ceil_log2(num_bins));
    }
    const int64_t total_bits = static_cast<int64_t>(p) * static_cast<int64_t>(d);
    if (total_bits > 62)
    {
        error_out = "hilbert: hilbert_bits * d = " + std::to_string(total_bits)
                    + " exceeds 62 (Hilbert key space too large)";
        return false;
    }
    const int64_t cells = int64_t{1} << total_bits;
    if (cells > in.max_hilbert_cells)
    {
        error_out = "hilbert: Hilbert cell count 2^(bits*d) = "
                    + std::to_string(cells) + " exceeds max_hilbert_cells ("
                    + std::to_string(in.max_hilbert_cells) + ")";
        return false;
    }
    // cells is already a power of two, so the heap leaf count equals cells and
    // tree_len = 2 * cells.
    const int64_t tree_len = 2 * cells;

    // Assign every row a linearized cell key: Hilbert rank, or — for
    // kLex — the bit concatenation of the bin coordinates with
    // ordered_values[0] in the top p bits (lexicographic cell order, so any
    // leading-column bin is one contiguous key run).
    const bool lex = (in.linearization == HilbertLinearization::kLex);
    struct RowEntry
    {
        uint64_t key;
        int64_t rid;
    };
    std::vector<RowEntry> rows;
    rows.reserve(R);
    std::vector<uint64_t> coords(d, 0);
    for (size_t r = 0; r < R; ++r)
    {
        for (size_t j = 0; j < d; ++j)
        {
            const int64_t v = in.ordered_values[j][r];
            if (v < in.ordered_domain_min[j] || v > in.ordered_domain_max[j])
            {
                error_out = "hilbert: row " + std::to_string(r)
                            + " ordered value " + std::to_string(v)
                            + " outside domain of column '"
                            + ordered_names[j] + "'";
                return false;
            }
            coords[j] = static_cast<uint64_t>(
                (v - in.ordered_domain_min[j]) / in.ordered_bin_widths[j]);
        }
        uint64_t key = 0;
        if (lex)
        {
            for (size_t j = 0; j < d; ++j)
            {
                key = (key << p) | coords[j];
            }
        }
        else
        {
            key = hilbert_encode(p, coords);
        }
        rows.push_back(RowEntry{key, static_cast<int64_t>(r)});
    }

    // Stable key order; ties broken by row id so the payload is
    // fully data-determined.
    std::sort(rows.begin(), rows.end(),
              [](const RowEntry& a, const RowEntry& b) {
                  if (a.key != b.key) return a.key < b.key;
                  return a.rid < b.rid;
              });
    out.payload.clear();
    out.payload.reserve(R);
    for (const auto& e : rows)
    {
        out.payload.push_back(e.rid);
    }

    // Exact histogram over the Hilbert key space [0, cells) -> complete binary
    // tree (heap layout, leaves at [cells, 2*cells)). Both are sensitive (they
    // are what the noisy release hides) and are zeroed before return.
    std::vector<int64_t> bin_count(static_cast<size_t>(cells), 0);
    for (const auto& e : rows)
    {
        ++bin_count[static_cast<size_t>(e.key)];
    }
    std::vector<int64_t> tree(static_cast<size_t>(tree_len), 0);
    for (int64_t k = 0; k < cells; ++k)
    {
        tree[static_cast<size_t>(cells + k)] = bin_count[static_cast<size_t>(k)];
    }
    for (int64_t v = cells - 1; v >= 1; --v)
    {
        tree[static_cast<size_t>(v)] =
            tree[static_cast<size_t>(2 * v)]
            + tree[static_cast<size_t>(2 * v + 1)];
    }

    // Bounded-DP budget split. The declared hierarchy depends on the
    // linearization:
    //   - hilbert: the 2^d-ary refinement tree over the Hilbert grid —
    //     binary-heap depths d, 2d, ..., p*d — of height h = p (hilbert_bits);
    //   - lex: the full binary tree over the lex key line — every depth
    //     1..p*d — of height h = p*d, so any dyadic key range (in particular
    //     every leading-column bin at depth p) decomposes into released
    //     nodes without derived sums.
    // Either way a bounded replacement's +1/-1 paths cancel at common
    // ancestors (the root is the public row_count and is
    // replacement-invariant) and in the worst case diverge right below the
    // root, so the released vector's L1 sensitivity is 2 (one-sided trees)
    // x 2 (path nodes per level) x h, and each released node gets eps/(4h),
    // delta/(4h). Non-released binary depths — including the root — derive
    // their bounds as children sums (public post-processing, zero budget).
    // The clamp keeps the degenerate single-cell grid (total_bits = 0)
    // well-defined; it releases only the root node.
    const int64_t h_levels = lex
        ? std::max<int64_t>(total_bits, 1)
        : std::max<int64_t>(static_cast<int64_t>(p), 1);
    const double node_denom = 4.0 * static_cast<double>(h_levels);
    const double node_eps   = in.epsilon / node_denom;
    const double node_delta = in.delta   / node_denom;

    std::vector<int64_t> noisy_lower(static_cast<size_t>(tree_len), 0);
    std::vector<int64_t> noisy_upper(static_cast<size_t>(tree_len), 0);
    // Bottom-up over binary depths: released levels (every depth for lex, the
    // 2^d-ary hierarchy for hilbert) draw fresh one-sided noise; every other
    // depth is derived as children sums so each heap node still carries valid
    // conservative bounds for the probe's canonical decomposition
    // (lower <= exact <= upper is preserved by summation).
    for (int64_t depth = total_bits; depth >= 0; --depth)
    {
        const bool released = (total_bits == 0)
            ? (depth == 0)
            : (depth > 0
               && (lex || depth % static_cast<int64_t>(d) == 0));
        const int64_t first = int64_t{1} << depth;
        const int64_t last = std::min<int64_t>(tree_len, first << 1);
        for (int64_t v = first; v < last; ++v)
        {
            if (!released)
            {
                noisy_lower[static_cast<size_t>(v)] =
                    noisy_lower[static_cast<size_t>(2 * v)]
                    + noisy_lower[static_cast<size_t>(2 * v + 1)];
                noisy_upper[static_cast<size_t>(v)] =
                    noisy_upper[static_cast<size_t>(2 * v)]
                    + noisy_upper[static_cast<size_t>(2 * v + 1)];
                continue;
            }
            const int64_t exact = tree[static_cast<size_t>(v)];
            const int64_t neg = in.deterministic_expectation
                ? privdex::dp::lap_neg_mu(node_eps, node_delta)
                : privdex::dp::sample_lap_neg(node_eps, node_delta);
            const int64_t pos = in.deterministic_expectation
                ? privdex::dp::lap_pos_mu(node_eps, node_delta)
                : privdex::dp::sample_lap_pos(node_eps, node_delta);
            const int64_t lower = exact + neg;
            const int64_t upper = exact + pos;
            if (lower > upper)
            {
                error_out = "hilbert: sampler invariant violated at node "
                            + std::to_string(v) + ": tree_lower="
                            + std::to_string(lower) + " > tree_upper="
                            + std::to_string(upper);
                secure_zero_vec(bin_count);
                secure_zero_vec(tree);
                return false;
            }
            noisy_lower[static_cast<size_t>(v)] = lower;
            noisy_upper[static_cast<size_t>(v)] = upper;
        }
    }

    if (in.leaf_tree_sink)
    {
        // Single tree; the sink keeps the sidecar streaming interface.
        if (!in.leaf_tree_sink(0, noisy_lower.data(), noisy_upper.data(),
                               tree_len, error_out))
        {
            secure_zero_vec(bin_count);
            secure_zero_vec(tree);
            return false;
        }
        out.descriptor.tree_lower.clear();
        out.descriptor.tree_upper.clear();
    }
    else
    {
        out.descriptor.tree_lower = std::move(noisy_lower);
        out.descriptor.tree_upper = std::move(noisy_upper);
    }

    out.descriptor.ordered_columns = ordered_names;
    out.descriptor.ordered_bin_widths = in.ordered_bin_widths;
    out.descriptor.ordered_domain_min = in.ordered_domain_min;
    out.descriptor.hilbert_bits = p;
    out.descriptor.linearization = in.linearization;
    out.descriptor.row_count = static_cast<int64_t>(R);
    out.descriptor.tree_len = tree_len;
    out.descriptor.epsilon = in.epsilon;
    out.descriptor.delta = in.delta;
    out.descriptor.expectation_mode = in.deterministic_expectation;

    secure_zero_vec(bin_count);
    secure_zero_vec(tree);
    return true;
}

} // namespace privdex
