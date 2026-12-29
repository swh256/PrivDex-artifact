#pragma once

#include <vector>

#include "privdex/catalog/catalog.h"
#include "privdex/planner/physical_plan.h"

namespace privdex
{

/// Cost constants of the plan pricer, in units of one row-wise secure
/// operation when c_row = 1 (the paper's operator cost classes):
///   - c_row: one row-wise secure step (filters, masks, arithmetic, sums);
///   - c_q: one sorted row-unit of the deployed shuffle-then-quicksort,
///     charged c_q * n * log2(n) per sort-class operator;
///   - c_compact: one row of rank-route compaction (linear);
///   - c_pair: one examined pair of the materialized pairing join, which only
///     the base route emits.
/// A minimum over plans priced with one model is invariant under scaling all
/// four constants, so the planner can choose in ratio units.
struct PlanCostModel
{
    double c_pair = 1.0;
    double c_row = 1.0;
    double c_q = 4.3;
    double c_compact = 41.0;
};

/// The cost class one priced step is charged in, i.e. which constant its
/// charge is a multiple of. Every rule charges at most one class per step.
enum class CostClass
{
    kNone,    // local share movement or a scalar step: no charge
    kRow,     // c_row * rows
    kSort,    // c_q * n * log2(n)
    kCompact, // c_compact * rows
    kPair,    // c_pair * left rows * right rows
};

/// One step's share of a plan price: `units` is the class quantity before the
/// constant (rows, n log2 n, or pairs), `charge` the units times that constant.
struct StepPrice
{
    CostClass cost_class = CostClass::kNone;
    double units = 0.0;
    double charge = 0.0;
};

/// Price a lowered plan by walking its steps and tracking every step's public
/// output length, the same lengths the executor's oblivious operators are
/// sized by. Local share movement (scans, window gathers, concatenation)
/// carries no charge of its own; every secure operator is charged on the
/// lengths of its inputs. `catalog` resolves scan row counts. Steps whose op
/// has no rule are priced as length-preserving row-wise steps. With `trace`,
/// one line per charged step goes to stderr. With `steps`, it receives one
/// StepPrice per plan step (in step order); their charges sum to the result.
///
/// This is the single pricer behind both the advisor's what-if
/// (advisor::price_plan) and the planner's own plan choices, so a choice the
/// planner makes by comparing prices is a pointwise minimum of the prices the
/// what-if assigns (the paper's property (ii), cost-based plan choice).
[[nodiscard]] double price_lowered_plan(const LoweredPlan& plan,
                                        const Catalog& catalog,
                                        const PlanCostModel& model,
                                        bool trace = false,
                                        std::vector<StepPrice>* steps = nullptr);

} // namespace privdex
