#pragma once

/// SecColumn — a secret-shared column with domain metadata.
///
/// Value type used by the secure operator layer to pass column data
/// between operators without exposing raw vectors or Parsec types.
/// Carries the share domain and bit width so operators can validate
/// inputs and select the correct adapter calls.

#include <cstdint>
#include <string>
#include <vector>

#include "privdex/catalog/catalog.h"

namespace privdex
{

struct SecColumn
{
    std::string name;
    ShareDomain domain = ShareDomain::kBool;
    int bit_width = 32;
    int64_t row_count = 0;

    /// Column-major secret shares. Empty on the gateway rank.
    std::vector<int64_t> shares;
};

} // namespace privdex
