#include "privdex/planner/plan_price.h"

#include <cmath>
#include <cstdint>
#include <iostream>
#include <map>
#include <string>

namespace privdex
{

double price_lowered_plan(const LoweredPlan& plan,
                          const Catalog& catalog,
                          const PlanCostModel& model,
                          bool trace,
                          std::vector<StepPrice>* steps)
{
    // Public output length of every step, the same lengths the executor's
    // oblivious operators are sized by.
    std::map<std::string, int64_t> lengths;
    auto len = [&](const std::string& name) -> int64_t
    {
        auto it = lengths.find(name);
        return it == lengths.end() ? 1 : it->second;
    };
    double cost = 0.0;
    // Every charge goes through charge(), which also records the step's class
    // and units.
    StepPrice step_price;
    auto charge = [&](CostClass cls, double units, double amount)
    {
        step_price = {cls, units, amount};
        cost += amount;
    };
    auto sort_charge = [&](int64_t n)
    {
        // Shuffle-then-quicksort (the deployed sort tier): expected cost
        // c_q * n * log2(n), which is smooth in n (the paper's property (iv)).
        if (n <= 1)
        {
            charge(CostClass::kSort, 0.0, 0.0);
            return;
        }
        const double nd = static_cast<double>(n);
        charge(CostClass::kSort, nd * std::log2(nd), model.c_q * nd * std::log2(nd));
    };
    if (steps != nullptr) steps->clear();
    for (const auto& s : plan.steps)
    {
        const double cost_before = cost;
        step_price = {};
        switch (s.op)
        {
        // Scans, window gathers, and concatenation are LOCAL share movement
        // (no secure computation, no communication), so they carry no c_row
        // charge themselves -- their output rows are priced by every secure
        // operator that consumes them (the paper's movement class,
        // cost 0).
        case PhysicalOp::kScan:
        {
            const TableEntry* t = catalog.find_table(s.table);
            lengths[s.output] = t ? t->row_count : 0;
            break;
        }
        case PhysicalOp::kIndexGather:
        {
            int64_t w = 0;
            for (const auto& [off, size] : s.windows)
            {
                (void)off;
                w += size;
            }
            for (const auto& o : s.gather_outputs) lengths[o] = w;
            lengths[s.output] = w;
            break;
        }
        case PhysicalOp::kCountStar:
            lengths[s.output] = 1;
            break;
        case PhysicalOp::kCount:
        case PhysicalOp::kCountSecret:
        case PhysicalOp::kSum:
        case PhysicalOp::kSumSecret:
        {
            charge(CostClass::kRow, static_cast<double>(len(s.input)),
                   model.c_row * static_cast<double>(len(s.input)));
            lengths[s.output] = 1;
            break;
        }
        case PhysicalOp::kMaskedSum:
        case PhysicalOp::kMaskedSumSecret:
        {
            charge(CostClass::kRow, static_cast<double>(len(s.input)),
                   model.c_row * static_cast<double>(len(s.input)));
            lengths[s.output] = 1;
            break;
        }
        case PhysicalOp::kRevealScalar:
        case PhysicalOp::kAvgFinalize:
            lengths[s.output] = 1;
            break;
        case PhysicalOp::kBroadcastScalar:
        {
            const int64_t n = len(s.input_b);
            charge(CostClass::kRow, static_cast<double>(n), model.c_row * static_cast<double>(n));
            lengths[s.output] = n;
            break;
        }
        case PhysicalOp::kMaterializedJoinEq:
        {
            const int64_t ll = len(s.left_key_input);
            const int64_t lr = len(s.right_key_input);
            charge(CostClass::kPair, static_cast<double>(ll) * static_cast<double>(lr),
                   model.c_pair * static_cast<double>(ll) * static_cast<double>(lr));
            lengths[s.output] = s.join_row_bound;
            for (const auto& o : s.left_payload_outputs)
            {
                lengths[o] = s.join_row_bound;
            }
            for (const auto& o : s.right_payload_outputs)
            {
                lengths[o] = s.join_row_bound;
            }
            break;
        }
        case PhysicalOp::kOrqJoinAgg:
        {
            const int64_t ll = len(s.left_key_input);
            const int64_t lr = len(s.right_key_input);
            sort_charge(ll + lr);
            lengths[s.output] = ll;
            for (const auto& o : s.orq_left_payload_outputs) lengths[o] = ll;
            for (const auto& o : s.orq_aggregate_outputs) lengths[o] = ll;
            break;
        }
        case PhysicalOp::kOrqJoin:
        {
            const int64_t ll = s.orqjoin_left_key_inputs.empty()
                                   ? 0
                                   : len(s.orqjoin_left_key_inputs.front());
            const int64_t lr = s.orqjoin_right_key_inputs.empty()
                                   ? 0
                                   : len(s.orqjoin_right_key_inputs.front());
            sort_charge(ll + lr);
            const int64_t bound = s.orqjoin_row_bound;
            lengths[s.output] = bound;
            for (const auto& o : s.orqjoin_key_outputs) lengths[o] = bound;
            for (const auto& o : s.orqjoin_left_payload_outputs)
            {
                lengths[o] = bound;
            }
            for (const auto& o : s.orqjoin_right_payload_outputs)
            {
                lengths[o] = bound;
            }
            break;
        }
        case PhysicalOp::kOrqGroupAggregate:
        {
            const int64_t n = s.orqgroup_key_inputs.empty()
                                  ? len(s.input)
                                  : len(s.orqgroup_key_inputs.front());
            // Presorted inputs (key-sorted auxiliary payload reads) skip the
            // oblivious sort; the aggregation network is linear-ish and
            // priced with the row term below like every other step.
            if (!s.orqgroup_input_presorted)
            {
                sort_charge(n);
            }
            for (const auto& o : s.orqgroup_key_outputs) lengths[o] = n;
            for (const auto& o : s.orqgroup_aggregate_outputs) lengths[o] = n;
            lengths[s.output] = n;
            break;
        }
        case PhysicalOp::kOrqCountDistinct:
        {
            const int64_t n = len(s.orqcd_distinct_input);
            sort_charge(n);
            for (const auto& o : s.orqcd_key_outputs) lengths[o] = n;
            lengths[s.orqcd_output] = n;
            lengths[s.output] = n;
            break;
        }
        case PhysicalOp::kOrqCompact:
        {
            // Rank-route compaction: LINEAR in the input (B2A + one arith
            // multiply per row + shuffle + open + plaintext route), not a
            // sort. The output length is the PUBLIC truncation bound `limit`,
            // so every downstream operator prices on a constant and the
            // marginal is nondecreasing (the paper's property (iv)). The gate
            // in lowering emits this step only when n > limit.
            const int64_t n = len(s.orqcompact_validity_input);
            charge(CostClass::kCompact, static_cast<double>(n),
                   model.c_compact * static_cast<double>(n));
            const int64_t out = s.orqcompact_limit;
            lengths[s.output] = out;
            for (const auto& o : s.orqcompact_carry_outputs)
            {
                lengths[o] = out;
            }
            break;
        }
        case PhysicalOp::kConcatBool:
        {
            int64_t n = 0;
            for (const auto& p : s.concat_inputs) n += len(p);
            lengths[s.output] = n;
            break;
        }
        default:
        {
            // Element-wise operators (filters, projections, arithmetic,
            // masks): one row-wise secure op per input row, length-preserving.
            const int64_t n = len(s.input);
            charge(CostClass::kRow, static_cast<double>(n), model.c_row * static_cast<double>(n));
            lengths[s.output] = n;
            break;
        }
        }
        if (steps != nullptr) steps->push_back(step_price);
        if (trace && cost != cost_before)
        {
            std::cerr << "    [price] " << s.output << " +"
                      << (cost - cost_before) << " (out_len="
                      << len(s.output) << ")\n";
        }
    }
    return cost;
}

} // namespace privdex
