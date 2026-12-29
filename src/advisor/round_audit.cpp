#include "privdex/advisor/round_audit.h"

#include <algorithm>
#include <set>

namespace privdex::advisor
{

bool selection_order_from_config(const IndexAdvisorConfig& config,
                                 const std::vector<Candidate>& candidates,
                                 std::vector<const Candidate*>& order_out,
                                 std::string& error_out)
{
    order_out.clear();
    std::set<std::string> tables;
    for (size_t i = 0; i < config.entries.size(); ++i)
    {
        const IndexAdvisorEntry& e = config.entries[i];
        const std::string where = "indexes[" + std::to_string(i) + "]";
        IndexType type = IndexType::kIdx1;
        std::vector<std::string> attrs;
        switch (e.kind)
        {
        case IndexKind::kDpRangeTree:
            attrs = {e.column};
            break;
        case IndexKind::kHilbert:
            type = IndexType::kIdx2;
            attrs = e.ordered_columns;
            break;
        case IndexKind::kLexComposite:
            type = IndexType::kIdx6;
            attrs = e.ordered_columns;
            break;
        case IndexKind::kSpecialIndex:
            type = IndexType::kFlat;
            attrs = {e.column};
            break;
        }
        const auto it = std::find_if(
            candidates.begin(), candidates.end(), [&](const Candidate& c)
            { return c.table == e.table && c.type == type && c.attrs == attrs; });
        if (it == candidates.end())
        {
            std::string cols;
            for (const auto& a : attrs) cols += (cols.empty() ? "" : ",") + a;
            error_out = where + ": " + index_kind_to_string(e.kind) + " " + e.table + "(" + cols
                        + ") is not a candidate of this run (a different workload, schema or "
                          "params than the run that wrote the design?)";
            return false;
        }
        if (!tables.insert(e.table).second)
        {
            error_out = where + ": a second index on table '" + e.table
                        + "'; a selection run fills one slot per table";
            return false;
        }
        order_out.push_back(&*it);
    }
    return true;
}

std::vector<RoundDeltaInput> realized_rounds(const std::vector<Candidate>& candidates,
                                             const std::vector<const Candidate*>& order)
{
    std::vector<RoundDeltaInput> out;
    for (size_t r = 1; r <= order.size(); ++r)
    {
        RoundDeltaInput in;
        in.round = static_cast<int>(r);
        for (size_t k = 0; k + 1 < r; ++k) in.prefix[order[k]->table] = order[k];
        for (const Candidate& c : candidates)
        {
            if (!in.prefix.count(c.table)) in.pool.push_back(&c);
        }
        out.push_back(std::move(in));
    }
    return out;
}

} // namespace privdex::advisor
