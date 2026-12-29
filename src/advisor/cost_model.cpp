#include "privdex/advisor/cost_model.h"

#include <algorithm>

namespace privdex::advisor
{

int64_t idx1_block_count(int64_t n_rows, int64_t rows_per_bin)
{
    if (n_rows <= 0) return 1;
    // N = ceil(n_rows / rows_per_bin): the block count scales with the table so
    // each block holds ~rows_per_bin rows regardless of table size. Purely a
    // function of public inputs; the per-node DP noise is a downstream
    // consequence of N (via the tree height), not an input to it.
    const int64_t rpb = std::max<int64_t>(rows_per_bin, 1);
    const int64_t blocks = (n_rows + rpb - 1) / rpb;
    return std::max<int64_t>(1, std::min<int64_t>(blocks, n_rows));
}

int64_t derive_bin_width(int64_t domain_min, int64_t domain_max, int64_t n_partitions)
{
    if (domain_min > domain_max || n_partitions <= 0) return 1;
    const int64_t span = domain_max - domain_min + 1;
    const int64_t width = (span + n_partitions - 1) / n_partitions; // ceil
    return std::max<int64_t>(1, width);
}

int64_t hilbert_ordered_bin_width(int64_t domain_min,
                                  int64_t domain_max,
                                  int64_t hilbert_bits)
{
    if (domain_min > domain_max || hilbert_bits < 1) return 1;
    const int64_t cells = int64_t{1} << hilbert_bits;
    return derive_bin_width(domain_min, domain_max, cells);
}

int64_t effective_hilbert_bits(int64_t requested_bits,
                               int64_t d_ordered,
                               int64_t max_hilbert_cells)
{
    if (requested_bits < 1 || d_ordered < 1 || max_hilbert_cells < 2) return 0;
    // Largest t with 2^t <= max_hilbert_cells, capped by the 62-bit key space.
    int64_t total_bits = 0;
    while (total_bits < 62
           && (int64_t{1} << (total_bits + 1)) <= max_hilbert_cells)
    {
        ++total_bits;
    }
    return std::min(requested_bits, total_bits / d_ordered);
}

} // namespace privdex::advisor
