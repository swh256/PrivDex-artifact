#pragma once

#include <cstdint>
#include <utility>

namespace privdex
{

/// One contiguous range of an index's payload to read: (offset, size). Both are
/// public, because a probe derives them from the noisy counts of the index.
using IndexWindow = std::pair<int64_t, int64_t>;

} // namespace privdex
