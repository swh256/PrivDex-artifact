#pragma once

#include <cstdint>
#include <vector>

namespace privdex
{

/// Map `d` grid coordinates onto a single Hilbert-curve index.
///
/// Each coordinate must lie in `[0, 2^bits)`; the returned index lies in
/// `[0, 2^(bits * d))`. This is Skilling's n-dimensional "axes to transpose"
/// construction (J. Skilling, 2004) followed by a most-significant-first bit
/// interleave, which yields a genuine Hilbert ordering of the `2^bits`-per-side
/// hypercube.
///
/// The mapping is a pure, data-independent bijection. The snapshot builder uses
/// it to lay out tuples in Hilbert order; the planner uses the same routine when
/// decomposing a box predicate into Hilbert intervals. Keeping it header-only
/// guarantees the two stay in lockstep without coupling the snapshot and planner
/// libraries.
///
/// `coords` is taken by value because the algorithm rewrites it in place.
[[nodiscard]] inline uint64_t hilbert_encode(int bits,
                                             std::vector<uint64_t> coords)
{
    const int n = static_cast<int>(coords.size());
    if (n == 0 || bits <= 0)
    {
        return 0;
    }

    const uint64_t high_bit = uint64_t{1} << (bits - 1);
    uint64_t q = 0;
    uint64_t t = 0;

    // Inverse-undo step: walk the bit planes from the most significant down,
    // applying the rotation/reflection that turns axis coordinates into the
    // Hilbert transpose representation.
    for (q = high_bit; q > 1; q >>= 1)
    {
        const uint64_t p = q - 1;
        for (int i = 0; i < n; ++i)
        {
            if (coords[i] & q)
            {
                coords[0] ^= p;  // invert low bits of the leading axis
            }
            else
            {
                t = (coords[0] ^ coords[i]) & p;  // exchange low bits
                coords[0] ^= t;
                coords[i] ^= t;
            }
        }
    }

    // Gray-code the axes.
    for (int i = 1; i < n; ++i)
    {
        coords[i] ^= coords[i - 1];
    }
    t = 0;
    for (q = high_bit; q > 1; q >>= 1)
    {
        if (coords[n - 1] & q)
        {
            t ^= q - 1;
        }
    }
    for (int i = 0; i < n; ++i)
    {
        coords[i] ^= t;
    }

    // Interleave the transpose bits, most significant first across all axes, to
    // produce the scalar Hilbert index.
    uint64_t index = 0;
    for (int b = bits - 1; b >= 0; --b)
    {
        for (int i = 0; i < n; ++i)
        {
            index = (index << 1) | ((coords[i] >> b) & 1ULL);
        }
    }
    return index;
}

} // namespace privdex
