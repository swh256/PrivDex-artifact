#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "privdex/planner/physical_plan.h"
#include "privdex/planner/plan_price.h"
#include "privdex/planner/planner_config.h"
#include "privdex/planner/secure_ir.h"

namespace privdex
{

/// Lower a secure logical IR tree into a physical execution plan.
/// Returns an empty plan and sets `error` if the IR shape cannot be lowered.
[[nodiscard]] LoweredPlan lower_ir(const SecIrNode& root, std::string& error);

/// Lower with an explicit physical execution route. The logical IR remains the
/// same; only the emitted operator family changes. On the orq route every
/// bucket-join site has a public plan family (plain, and bucketed with
/// K = 1, 2, ..., 32); lower_ir lowers each member in full and returns the
/// cheapest under price_lowered_plan with the thread's cost model
/// (PlannerCostScope, else the process defaults), so a query with s sites
/// costs up to 1 + 6s lowerings (49 members for two sites, 7 shared members
/// beyond). BucketFamilyMemberScope pins one member;
/// last_bucket_family_lowering() reports what the call saw.
[[nodiscard]] LoweredPlan lower_ir(const SecIrNode& root,
                                   const Catalog* catalog,
                                   ExecutionRoute route,
                                   std::string& error);

/// Holds one branch of a cost gate for the current thread. The advisor's
/// sensitivity helper prices both branches of a gate from concurrent worker
/// threads. Nestable.
class PlannerForceScope
{
public:
    enum class Flag
    {
        /// Hold the index gate open, also when the windows hold as many rows
        /// as the table.
        kIndexApply,
        /// Hold the degree-compaction price gate on its un-compacted branch.
        /// The gate is a min of two priced shapes and a min moves no more than
        /// either branch; the sensitivity helper prices the compacted shape
        /// through the real gate and the un-compacted one through this flag,
        /// and takes the larger endpoint step. Unlike kIndexApply this one
        /// holds the gate CLOSED: the real gate already opens it at the
        /// endpoint whenever the domain is materially narrower than the
        /// relation.
        kSuppressDegreeCompact,
    };

    PlannerForceScope(Flag flag, bool enable);
    ~PlannerForceScope();
    PlannerForceScope(const PlannerForceScope&) = delete;
    PlannerForceScope& operator=(const PlannerForceScope&) = delete;

private:
    Flag flag_;
    bool enabled_;
};

/// Thread-local cost model for every price-based plan choice lowering makes on
/// this thread (bucket-join plan family, degree compaction). Without a scope,
/// lowering prices with the process defaults: c_row = 1, c_q and c_compact
/// from PRIVDEX_SORT_COST_RATIO / PRIVDEX_COMPACT_COST_RATIO or the setters
/// below. The advisor opens one around each lowering with its own params, so
/// two WhatIf objects with different cost models never see each other's
/// constants through the process-wide defaults. Nestable.
class PlannerCostScope
{
public:
    explicit PlannerCostScope(const PlanCostModel& model);
    ~PlannerCostScope();
    PlannerCostScope(const PlannerCostScope&) = delete;
    PlannerCostScope& operator=(const PlannerCostScope&) = delete;

private:
    PlanCostModel model_;
    const PlanCostModel* previous_;
};

/// Pins every bucket-join site of the lowerings on this thread to one member
/// of the bucket-join plan family: site i (in visit order) takes
/// choice[min(i, size - 1)], where 0 is the plain join and K > 0 the bucketed
/// join on a K-bucket grid (an empty choice pins every site plain). lower_ir
/// then lowers only that member instead of the family minimum; whether it was
/// runnable is reported by last_bucket_family_lowering(). Lets the
/// sensitivity helper price each member separately (a minimum over a family
/// moves no more than its steepest member). Nestable.
class BucketFamilyMemberScope
{
public:
    explicit BucketFamilyMemberScope(std::vector<int64_t> choice);
    ~BucketFamilyMemberScope();
    BucketFamilyMemberScope(const BucketFamilyMemberScope&) = delete;
    BucketFamilyMemberScope& operator=(const BucketFamilyMemberScope&) = delete;

private:
    std::vector<int64_t> choice_;
    const std::vector<int64_t>* previous_;
};

/// What the last orq-route lower_ir on this thread saw of the bucket-join plan
/// family: the number of bucket-join sites, and whether the member it lowered
/// (the pinned one under BucketFamilyMemberScope) was runnable.
struct BucketFamilyLowering
{
    int sites = 0;
    bool member_runnable = true;
};
[[nodiscard]] BucketFamilyLowering last_bucket_family_lowering();

/// The members of the bucket-join plan family for a join tree with `sites`
/// sites, in the order lower_ir prices them (plain before ascending K,
/// lexicographic over sites; one shared member at every site past two sites).
[[nodiscard]] std::vector<std::vector<int64_t>> bucket_family_members(int sites);

/// Process-default sort constant for lowerings without a PlannerCostScope
/// (the MPC service): the price of an n-row oblivious sort is
/// `c_q_over_c_row * n * log2(n)` row-wise secure operations, the formula
/// price_lowered_plan charges. Default 4.3; set PRIVDEX_SORT_COST_RATIO to the
/// ratio that tools/calibration measures (the paper's experiments: 2.889), or use
/// this setter. The advisor does not use it: it prices
/// through a PlannerCostScope with its own params. Non-positive values are
/// ignored.
void set_bucket_join_sort_cost_ratio(double c_q_over_c_row);

/// Degree-compaction gate constant: the price of rank-route compacting one row
/// is `c_compact_over_c_row` row-wise secure operations, the same linear
/// formula price_plan charges kOrqCompact, so the gate's compact-vs-keep choice
/// is a pointwise min of the two priced shapes (the paper's property (ii),
/// cost-based plan choice). Process default only, like the sort constant:
/// default 41, set by PRIVDEX_COMPACT_COST_RATIO (the paper's experiments: 4.85);
/// the advisor prices through a PlannerCostScope instead. Non-positive values are ignored.
void set_degree_compact_cost_ratio(double c_compact_over_c_row);

/// Return a human-readable multi-line dump of a lowered plan.
[[nodiscard]] std::string lowered_plan_dump(const LoweredPlan& plan);

} // namespace privdex
