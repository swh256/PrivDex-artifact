#include "privdex/snapshot/dp_range_tree_builder.h"

#include <algorithm>
#include <cstdint>
#include <numeric>
#include <string>
#include <vector>

#include "privdex/dp/laplace.h"

namespace privdex
{

namespace
{

/// Overwrite a buffer with zeros. The volatile pointer prevents the compiler from
/// optimizing the write away when the buffer is about to go out of scope.
void secure_zero(void* p, size_t n)
{
    volatile unsigned char* vp = static_cast<volatile unsigned char*>(p);
    while (n--) *vp++ = 0;
}

void secure_zero_vec(std::vector<int64_t>& v)
{
    if (!v.empty())
    {
        secure_zero(v.data(), v.size() * sizeof(int64_t));
    }
}

/// Smallest power of two >= max(n, 1). The heap layout uses N = next_pow2(B)
/// leaf slots so the complete-binary-tree indexing arithmetic (children at
/// 2v / 2v+1) is closed.
int64_t next_pow2(int64_t n)
{
    int64_t p = 1;
    while (p < n) p <<= 1;
    return p;
}

} // anonymous namespace

bool build_dp_range_tree(const DpRangeTreeBuilderInput& in,
                         const std::string& base_column_name,
                         DpRangeTreeBuilderOutput& out,
                         std::string& error_out)
{
    if (in.base_columns == nullptr)
    {
        error_out = "dp_range_tree: base_columns must not be null";
        return false;
    }
    const auto& cols = *in.base_columns;
    const size_t C = cols.size();
    if (C == 0)
    {
        error_out = "dp_range_tree: base_columns is empty";
        return false;
    }
    if (in.indexed_column >= C)
    {
        error_out = "dp_range_tree: indexed_column "
                    + std::to_string(in.indexed_column)
                    + " out of range [0, " + std::to_string(C) + ")";
        return false;
    }
    if (in.bin_width <= 0)
    {
        error_out = "dp_range_tree: bin_width must be > 0";
        return false;
    }
    if (in.domain_min > in.domain_max)
    {
        error_out = "dp_range_tree: domain_min ("
                    + std::to_string(in.domain_min)
                    + ") must be <= domain_max ("
                    + std::to_string(in.domain_max) + ")";
        return false;
    }
    if (base_column_name.empty())
    {
        error_out = "dp_range_tree: base_column_name must not be empty";
        return false;
    }
    if (!(in.epsilon > 0.0))
    {
        error_out = "dp_range_tree: epsilon must be > 0";
        return false;
    }
    if (!(in.delta > 0.0 && in.delta < 1.0))
    {
        error_out = "dp_range_tree: delta must be in (0, 1)";
        return false;
    }

    const size_t R = cols[0].size();
    for (size_t c = 1; c < C; ++c)
    {
        if (cols[c].size() != R)
        {
            error_out = "dp_range_tree: base_columns[" + std::to_string(c)
                        + "] has row count " + std::to_string(cols[c].size())
                        + ", expected " + std::to_string(R);
            return false;
        }
    }

    // num_bins = ceil((domain_max - domain_min + 1) / bin_width). Same formula
    // as special_index, so that both kinds have the same bin edges.
    const int64_t domain_size = in.domain_max - in.domain_min + 1;
    const int64_t num_bins = (domain_size + in.bin_width - 1) / in.bin_width;
    if (num_bins <= 0)
    {
        error_out = "dp_range_tree: derived num_bins must be > 0";
        return false;
    }

    const auto& key_col = cols[in.indexed_column];
    for (size_t r = 0; r < R; ++r)
    {
        const int64_t v = key_col[r];
        if (v < in.domain_min || v > in.domain_max)
        {
            error_out = "dp_range_tree: row " + std::to_string(r)
                        + " has indexed value " + std::to_string(v)
                        + " outside [" + std::to_string(in.domain_min)
                        + ", " + std::to_string(in.domain_max) + "]";
            return false;
        }
    }

    // Phase 1 — stable argsort by the indexed column. Ties keep input order so
    // the payload is fully data-determined and re-running the builder on the
    // same plaintext always yields the same permutation.
    std::vector<int64_t> perm(R);
    std::iota(perm.begin(), perm.end(), int64_t{0});
    std::stable_sort(perm.begin(), perm.end(),
        [&key_col](int64_t a, int64_t b) {
            return key_col[static_cast<size_t>(a)]
                 < key_col[static_cast<size_t>(b)];
        });

    // Phase 2 — exact per-bin counts. `bin_count` is sensitive (its entries
    // are the unprotected histogram the DP mechanism is meant to hide) and is
    // zeroed before returning.
    std::vector<int64_t> bin_count(static_cast<size_t>(num_bins), 0);
    for (int64_t rid : perm)
    {
        const int64_t v = key_col[static_cast<size_t>(rid)];
        const int64_t i = (v - in.domain_min) / in.bin_width;
        ++bin_count[static_cast<size_t>(i)];
    }

    // Phase 3 — complete binary tree in heap layout. N = next_pow2(num_bins);
    // leaves live at [N, 2N). Internal nodes carry the exact count of their
    // subtree. Index 0 is unused (kept to make the (2v, 2v+1) child indexing
    // closed). The `tree` array is sensitive — it holds exact subtree counts
    // — and is zeroed before return.
    const int64_t N = next_pow2(num_bins);
    const size_t tree_len = static_cast<size_t>(2 * N);
    std::vector<int64_t> tree(tree_len, 0);
    for (int64_t i = 0; i < num_bins; ++i)
    {
        tree[static_cast<size_t>(N + i)] =
            bin_count[static_cast<size_t>(i)];
    }
    for (int64_t v = N - 1; v >= 1; --v)
    {
        tree[static_cast<size_t>(v)] =
            tree[static_cast<size_t>(2 * v)]
            + tree[static_cast<size_t>(2 * v + 1)];
    }

    // Phase 4 — two noisy copies of the tree. Lap- yields a non-positive sample
    // so tree_lower[v] <= tree[v]; Lap+ yields a non-negative sample so
    // tree_upper[v] >= tree[v]. The builder checks the tree_lower <= tree_upper
    // invariant on every used node: if the sampler ever returned a wrong-signed
    // value, the build fails here rather than emitting a malformed descriptor.
    out.descriptor.tree_lower.assign(tree_len, 0);
    out.descriptor.tree_upper.assign(tree_len, 0);
    // Bounded-DP budget split: under replacement adjacency the +1/-1
    // leaf-to-root paths cancel at common ancestors and in the worst case
    // diverge right below the root, so the released vector's L1 sensitivity is
    // 2 (one-sided trees) x 2 (path nodes per level) x height, with
    // height = log2(N) noisy levels — the root is replacement-invariant and
    // consumes no budget even though it is released. Each node gets
    // eps/(4*height), delta/(4*height); the clamp keeps the degenerate
    // single-bin tree (height 0) well-defined.
    int64_t height = 0;
    while ((int64_t{1} << height) < N) ++height;
    height = std::max<int64_t>(height, 1);
    const double node_denom = 4.0 * static_cast<double>(height);
    const double node_eps   = in.epsilon / node_denom;
    const double node_delta = in.delta   / node_denom;
    for (int64_t v = 1; v < 2 * N; ++v)
    {
        const int64_t exact = tree[static_cast<size_t>(v)];
        const int64_t neg   = in.deterministic_expectation
            ? privdex::dp::lap_neg_mu(node_eps, node_delta)
            : privdex::dp::sample_lap_neg(node_eps, node_delta);
        const int64_t pos   = in.deterministic_expectation
            ? privdex::dp::lap_pos_mu(node_eps, node_delta)
            : privdex::dp::sample_lap_pos(node_eps, node_delta);
        const int64_t lower = exact + neg;
        const int64_t upper = exact + pos;
        if (lower > upper)
        {
            error_out = "dp_range_tree: sampler invariant violated at node "
                        + std::to_string(v) + ": tree_lower="
                        + std::to_string(lower) + " > tree_upper="
                        + std::to_string(upper);
            secure_zero_vec(bin_count);
            secure_zero_vec(tree);
            return false;
        }
        out.descriptor.tree_lower[static_cast<size_t>(v)] = lower;
        out.descriptor.tree_upper[static_cast<size_t>(v)] = upper;
    }

    out.payload = std::move(perm);

    out.descriptor.base_column = base_column_name;
    out.descriptor.bin_width   = in.bin_width;
    out.descriptor.domain_min  = in.domain_min;
    out.descriptor.num_bins    = num_bins;
    out.descriptor.epsilon     = in.epsilon;
    out.descriptor.delta       = in.delta;
    out.descriptor.expectation_mode = in.deterministic_expectation;

    // Zero sensitive intermediates: the exact per-bin histogram and the exact
    // subtree counts are exactly what the noisy descriptor is meant to hide.
    secure_zero_vec(bin_count);
    secure_zero_vec(tree);

    return true;
}

} // namespace privdex
