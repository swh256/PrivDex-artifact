#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "privdex/catalog/catalog.h"
#include "privdex/frontend/bound_query.h"

namespace privdex::advisor
{

/// One workload entry: a bound query and its public weight (sum of weights over
/// the workload is 1; unweighted workloads use 1/|W|).
struct WorkloadQuery
{
    BoundQuery bound;
    double weight = 0.0;
};

using Workload = std::vector<WorkloadQuery>;

/// The index families the advisor selects among, with the paper's name and the
/// index kind that is built:
///   kIdx1 -> IDX1, single-attribute one-sided bound tree   (dp_range_tree)
///   kIdx2 -> IDX2, multi-attribute Hilbert bound tree      (hilbert)
///   kIdx6 -> IDX3, multi-attribute lexicographic bound tree (lex_composite)
///   kFlat -> SPECIAL's flat per-bin index on one filter or join-key column
///            (special_index); generated only when candidate.families lists it
///            (the ablation), never by default
/// The code and the JSON configuration spell the paper's IDX3 as `idx6`.
enum class IndexType
{
    kIdx1,
    kIdx2,
    kIdx6,
    kFlat,
};

/// A candidate index considered during private selection. Identity is
/// (table, type, attribute list): kIdx1/kIdx2 keep `attrs` in the public
/// schema column order (a set, effectively), while for kIdx6 the ORDER is
/// semantic — attrs[0] leads (a join key, or a small-domain filter column),
/// the trailing attributes refine within each leading bin — so the same column
/// set can legitimately appear both as a kIdx2 and as a kIdx6 candidate.
///
/// All attrs are ordered columns or categorical ones with a declared vocabulary;
/// for the multi-dimensional types the grid layout is a public
/// function of the schema and is materialized only at emit time (emit_config).
struct Candidate
{
    IndexType type = IndexType::kIdx1;
    std::string table;
    std::vector<std::string> attrs;

    [[nodiscard]] bool is_idx1() const { return type == IndexType::kIdx1; }
    [[nodiscard]] bool is_idx2() const { return type == IndexType::kIdx2; }
    [[nodiscard]] bool is_idx6() const { return type == IndexType::kIdx6; }
    [[nodiscard]] bool is_flat() const { return type == IndexType::kFlat; }
};

/// Identity tag of a candidate's type in (table, tag, attrs) keys: IDX1 and
/// IDX2 share 0 (their attribute lists never coincide: one column vs two or
/// more), IDX3 is 1, flat is 2 (a flat and an IDX1 index on the same column
/// are different indexes and must not share a cache entry).
[[nodiscard]] inline int identity_tag(IndexType type)
{
    switch (type)
    {
    case IndexType::kIdx1:
    case IndexType::kIdx2:
        return 0;
    case IndexType::kIdx6:
        return 1;
    case IndexType::kFlat:
        return 2;
    }
    return -1;
}

} // namespace privdex::advisor
