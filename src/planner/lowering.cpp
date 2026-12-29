#include "privdex/planner/lowering.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <variant>

#include "privdex/planner/index_probe_dp_range_tree.h"
#include "privdex/planner/index_probe_hilbert.h"
#include "privdex/planner/index_probe_special_index.h"

namespace privdex
{

namespace
{
/// Thread-local counters behind PlannerForceScope. Counters (not bools) so
/// nested scopes compose; > 0 holds the gate's branch on this thread.
thread_local int tl_force_index_apply = 0;
thread_local int tl_suppress_degree_compact = 0;
/// Thread-local cost model behind PlannerCostScope (nullptr = process defaults).
thread_local const PlanCostModel* tl_cost_model = nullptr;

/// Per-thread state of the bucket-join plan-family driver (lower_ir).
/// Outside the driver `choice` is empty, so every join site lowers plain.
struct BucketFamilyState
{
    bool enumerating = false;    // lower_ir's driver owns this thread's lowering
    std::vector<int64_t> choice; // per site in visit order: 0 plain, K > 0 bucketed
    int next_site = 0;           // join sites visited by the current lowering pass
    bool infeasible = false;     // a requested K emitted no bucket
};
thread_local BucketFamilyState tl_bucket_family;

/// Member pinned by BucketFamilyMemberScope (nullptr = the driver chooses).
thread_local const std::vector<int64_t>* tl_bucket_member_override = nullptr;

/// What the last orq-route lower_ir on this thread saw of the family.
thread_local BucketFamilyLowering tl_last_bucket_family;

/// The member the driver asks for at the next join site in visit order.
int64_t bucket_family_next_site_choice()
{
    BucketFamilyState& st = tl_bucket_family;
    const auto site = static_cast<size_t>(st.next_site++);
    if (const std::vector<int64_t>* pinned = tl_bucket_member_override)
    {
        if (pinned->empty()) return 0;
        return (*pinned)[std::min(site, pinned->size() - 1)];
    }
    return site < st.choice.size() ? st.choice[site] : 0;
}

/// Experiment switch PRIVDEX_SCAN_PLANNER (unset = snap), read once per process:
/// the scan-planning policy of every hilbert / lex_composite probe, in runtime
/// lowering and in what-if pricing alike. A value that cannot be lowered aborts,
/// split_all included: its windows can overlap and sec_index_gather does not
/// deduplicate.
ScanPlannerPolicy env_scan_planner_policy()
{
    static const ScanPlannerPolicy policy = []() -> ScanPlannerPolicy
    {
        const char* v = std::getenv("PRIVDEX_SCAN_PLANNER");
        if (v == nullptr || v[0] == '\0') return ScanPlannerPolicy::kSnap;
        const auto parsed = parse_scan_planner_policy(v);
        if (!parsed || *parsed == ScanPlannerPolicy::kSplitAll)
        {
            std::cerr << "[planner] PRIVDEX_SCAN_PLANNER='" << v
                      << "' cannot be lowered; expected 'snap' (default), 'endpoint' or"
                         " 'merge_all', or unset it (split_all is offline-only, see"
                         " privdex_probe_dump)\n";
            std::abort();
        }
        return *parsed;
    }();
    return policy;
}

int& force_counter(PlannerForceScope::Flag flag)
{
    return flag == PlannerForceScope::Flag::kIndexApply ? tl_force_index_apply
                                                        : tl_suppress_degree_compact;
}
} // namespace

PlannerForceScope::PlannerForceScope(Flag flag, bool enable)
    : flag_(flag), enabled_(enable)
{
    if (enabled_) ++force_counter(flag_);
}

PlannerForceScope::~PlannerForceScope()
{
    if (enabled_) --force_counter(flag_);
}

PlannerCostScope::PlannerCostScope(const PlanCostModel& model)
    : model_(model), previous_(tl_cost_model)
{
    tl_cost_model = &model_;
}

PlannerCostScope::~PlannerCostScope()
{
    tl_cost_model = previous_;
}

BucketFamilyMemberScope::BucketFamilyMemberScope(std::vector<int64_t> choice)
    : choice_(std::move(choice)), previous_(tl_bucket_member_override)
{
    tl_bucket_member_override = &choice_;
}

BucketFamilyMemberScope::~BucketFamilyMemberScope()
{
    tl_bucket_member_override = previous_;
}

BucketFamilyLowering last_bucket_family_lowering()
{
    return tl_last_bucket_family;
}

// -----------------------------------------------------------------------
// Helpers
// -----------------------------------------------------------------------

namespace
{

/// Decompose the IR tree into its constituent parts.
/// The supported single-table shape is a linear chain:
///   root (Aggregate|Project) -> [Filter]* -> Scan
struct IrComponents
{
    const SecScan* scan = nullptr;
    std::vector<const SecFilter*> filters;  // bottom-to-top order
    const SecAggregate* aggregate = nullptr;
    const SecProject* project = nullptr;
};

/// Walk the IR tree and fill `out`. Returns false if the shape is
/// not a supported linear chain.
bool collect_ir_components(const SecIrNode& root, IrComponents& out)
{
    const SecIrNode* current = &root;

    if (auto* agg = std::get_if<SecAggregate>(current))
    {
        out.aggregate = agg;
        current = agg->child.get();
    }
    else if (auto* proj = std::get_if<SecProject>(current))
    {
        out.project = proj;
        current = proj->child.get();
    }
    else if (std::get_if<SecScan>(current))
    {
        out.scan = std::get_if<SecScan>(current);
        return true;
    }
    else
    {
        return false;
    }

    // Collect any chained filters.
    while (current)
    {
        if (auto* filt = std::get_if<SecFilter>(current))
        {
            out.filters.push_back(filt);
            current = filt->child.get();
        }
        else if (auto* scan = std::get_if<SecScan>(current))
        {
            out.scan = scan;
            break;
        }
        else
        {
            return false;
        }
    }

    return out.scan != nullptr;
}

/// Find an IrColumn by name in the scan's column list.
const IrColumn* find_scan_column(const SecScan& scan, const std::string& name)
{
    for (const auto& c : scan.columns)
    {
        if (c.name == name)
        {
            return &c;
        }
    }
    return nullptr;
}

/// Emit a kScan step.
LoweredStep make_scan(const std::string& output,
                       const std::string& table,
                       const std::string& column)
{
    LoweredStep s;
    s.op = PhysicalOp::kScan;
    s.output = output;
    s.table = table;
    s.column = column;
    return s;
}

/// Emit a filter step (kFilterEq or kFilterLess).
/// For <= and >= predicates, decomposes using integer bounds and NOT.
LoweredStep make_filter(const std::string& output,
                         const std::string& input,
                         CompareOp op,
                         int64_t literal,
                         int bit_width)
{
    LoweredStep s;
    // The caller is responsible for decomposing <= and >= into
    // sequences of kFilterLess + kBoolNot.  This helper handles only
    // the two primitive ops.
    s.op = (op == CompareOp::kEqual) ? PhysicalOp::kFilterEq
                                     : PhysicalOp::kFilterLess;
    s.output = output;
    s.input = input;
    s.literal = literal;
    s.bit_width = bit_width;
    return s;
}

/// Emit a sequence of steps for a single predicate, handling decomposition
/// of <= (as < literal+1) and >= (as NOT(< literal)).
/// `idx` is a mutable counter used for unique step naming.
/// Returns the output name of the final mask step.
std::string emit_filter_steps(std::vector<LoweredStep>& steps,
                               const std::string& input,
                               CompareOp op,
                               int64_t literal,
                               int bit_width,
                               int& idx)
{
    if (op == CompareOp::kEqual || op == CompareOp::kLess)
    {
        std::string out = "filter_" + std::to_string(idx++);
        steps.push_back(make_filter(out, input, op, literal, bit_width));
        return out;
    }

    if (op == CompareOp::kLessEqual)
    {
        // x <= k  =>  x < (k + 1) for integers
        std::string out = "filter_" + std::to_string(idx++);
        steps.push_back(make_filter(out, input, CompareOp::kLess,
                                    literal + 1, bit_width));
        return out;
    }

    if (op == CompareOp::kGreaterEqual)
    {
        // x >= k  =>  NOT(x < k)
        std::string lt_out = "filter_" + std::to_string(idx++);
        steps.push_back(make_filter(lt_out, input, CompareOp::kLess,
                                    literal, bit_width));
        std::string not_out = "not_" + std::to_string(idx++);
        LoweredStep ns;
        ns.op = PhysicalOp::kBoolNot;
        ns.output = not_out;
        ns.input = lt_out;
        steps.push_back(std::move(ns));
        return not_out;
    }

    if (op == CompareOp::kGreater)
    {
        // x > k  =>  NOT(x <= k)  =>  NOT(x < k+1)
        std::string lt_out = "filter_" + std::to_string(idx++);
        steps.push_back(make_filter(lt_out, input, CompareOp::kLess,
                                    literal + 1, bit_width));
        std::string not_out = "not_" + std::to_string(idx++);
        LoweredStep ns;
        ns.op = PhysicalOp::kBoolNot;
        ns.output = not_out;
        ns.input = lt_out;
        steps.push_back(std::move(ns));
        return not_out;
    }

    // NotEqual: NOT(x == k)
    std::string eq_out = "filter_" + std::to_string(idx++);
    steps.push_back(make_filter(eq_out, input, CompareOp::kEqual,
                                literal, bit_width));
    std::string not_out = "not_" + std::to_string(idx++);
    LoweredStep ns;
    ns.op = PhysicalOp::kBoolNot;
    ns.output = not_out;
    ns.input = eq_out;
    steps.push_back(std::move(ns));
    return not_out;
}

struct CombinedRange
{
    bool constrained = false;
    int64_t lo = std::numeric_limits<int64_t>::min();
    int64_t hi = std::numeric_limits<int64_t>::max();
};

bool add_range_constraint(CombinedRange& range,
                          CompareOp op,
                          int64_t literal)
{
    CombinedRange next;
    switch (op)
    {
    case CompareOp::kEqual:
        next.constrained = true;
        next.lo = literal;
        next.hi = literal;
        break;
    case CompareOp::kLess:
        if (literal == std::numeric_limits<int64_t>::min())
        {
            next.constrained = true;
            next.lo = 1;
            next.hi = 0;
            break;
        }
        next.constrained = true;
        next.hi = literal - 1;
        break;
    case CompareOp::kLessEqual:
        next.constrained = true;
        next.hi = literal;
        break;
    case CompareOp::kGreater:
        if (literal == std::numeric_limits<int64_t>::max())
        {
            next.constrained = true;
            next.lo = 1;
            next.hi = 0;
            break;
        }
        next.constrained = true;
        next.lo = literal + 1;
        break;
    case CompareOp::kGreaterEqual:
        next.constrained = true;
        next.lo = literal;
        break;
    case CompareOp::kNotEqual:
        // Private-index probes cannot prune a hole in the middle of a range.
        // Leave it to the post-gather secure filter.
        return true;
    }

    if (!range.constrained)
    {
        range = next;
    }
    else
    {
        range.lo = std::max(range.lo, next.lo);
        range.hi = std::min(range.hi, next.hi);
    }
    return range.lo <= range.hi;
}

std::vector<std::string> unique_filter_columns_sorted(
    const std::vector<const SecFilter*>& filters)
{
    std::vector<std::string> cols;
    cols.reserve(filters.size());
    for (const auto* f : filters)
    {
        if (std::find(cols.begin(), cols.end(), f->column) == cols.end())
        {
            cols.push_back(f->column);
        }
    }
    std::sort(cols.begin(), cols.end());
    return cols;
}

std::string join_column_names(const std::vector<std::string>& columns)
{
    std::ostringstream out;
    for (size_t i = 0; i < columns.size(); ++i)
    {
        if (i) out << ",";
        out << columns[i];
    }
    return out.str();
}

bool append_unique_column(std::vector<std::string>& columns,
                          std::vector<std::string>& outputs,
                          const std::string& column,
                          const std::string& output)
{
    if (std::find(columns.begin(), columns.end(), column) != columns.end())
    {
        return false;
    }
    columns.push_back(column);
    outputs.push_back(output);
    return true;
}

std::optional<std::string> find_output_for_column(
    const std::vector<std::pair<std::string, std::string>>& outputs,
    const std::string& column)
{
    for (const auto& [c, out] : outputs)
    {
        if (c == column) return out;
    }
    return std::nullopt;
}

CombinedRange combined_range_for_column(
    const std::vector<const SecFilter*>& filters,
    const std::string& column,
    bool& empty)
{
    CombinedRange range;
    empty = false;
    for (const auto* filter : filters)
    {
        if (filter->column != column) continue;
        if (!add_range_constraint(range, filter->op, filter->literal))
        {
            empty = true;
            return range;
        }
    }
    return range;
}

std::vector<std::pair<int64_t, int64_t>> clip_index_windows_to_row_count(
    const std::vector<std::pair<int64_t, int64_t>>& windows,
    int64_t row_count)
{
    std::vector<std::pair<int64_t, int64_t>> clipped;
    if (row_count <= 0) return clipped;

    clipped.reserve(windows.size());
    for (const auto& [off, sz] : windows)
    {
        if (off < 0 || sz <= 0) continue;
        if (off >= row_count) continue;

        const int64_t room = row_count - off;
        const int64_t clipped_size = std::min(sz, room);
        if (clipped_size > 0)
        {
            clipped.emplace_back(off, clipped_size);
        }
    }
    return clipped;
}

std::string physical_op_str(PhysicalOp op)
{
    switch (op)
    {
    case PhysicalOp::kScan:         return "Scan";
    case PhysicalOp::kFilterEq:     return "FilterEq";
    case PhysicalOp::kFilterLess:   return "FilterLess";
    case PhysicalOp::kProject:      return "Project";
    case PhysicalOp::kCount:        return "Count";
    case PhysicalOp::kCountSecret:  return "CountSecret";
    case PhysicalOp::kCountStar:    return "CountStar";
    case PhysicalOp::kSum:          return "Sum";
    case PhysicalOp::kSumSecret:    return "SumSecret";
    case PhysicalOp::kMaskedSum:    return "MaskedSum";
    case PhysicalOp::kMaskedSumSecret: return "MaskedSumSecret";
    case PhysicalOp::kRevealScalar: return "RevealScalar";
    case PhysicalOp::kMaskAnd:      return "MaskAnd";
    case PhysicalOp::kBoolNot:      return "BoolNot";
    case PhysicalOp::kAvgFinalize:  return "AvgFinalize";
    case PhysicalOp::kArithAdd:     return "ArithAdd";
    case PhysicalOp::kArithSub:     return "ArithSub";
    case PhysicalOp::kArithMul:     return "ArithMul";
    case PhysicalOp::kArithEqual:   return "ArithEqual";
    case PhysicalOp::kArithLess:    return "ArithLess";
    case PhysicalOp::kArithDivConst: return "ArithDivConst";
    case PhysicalOp::kArithDiv:     return "ArithDiv";
    case PhysicalOp::kMaskOr:       return "MaskOr";
    case PhysicalOp::kIndexGather:  return "IndexGather";
    case PhysicalOp::kMaterializedJoinEq: return "MaterializedJoinEq";
    case PhysicalOp::kOrqJoinAgg: return "OrqJoinAgg";
    case PhysicalOp::kOrqJoin: return "OrqJoin";
    case PhysicalOp::kOrqGroupAggregate: return "OrqGroupAggregate";
    case PhysicalOp::kOrqCountDistinct: return "OrqCountDistinct";
    case PhysicalOp::kOrqCompact:         return "OrqCompact";
    case PhysicalOp::kConcatBool:         return "ConcatBool";
    case PhysicalOp::kArithToBoolMask:    return "ArithToBoolMask";
    case PhysicalOp::kBroadcastScalar:    return "BroadcastScalar";
    }
    return "?";
}

// -----------------------------------------------------------------------
// probe_index_scan — shared auxiliary-index probe for filtered scans
// -----------------------------------------------------------------------

/// Outcome of probing the catalog for an auxiliary index matching a table's
/// literal filter set. Shared by the single-table path and the
/// general-relation path so both apply the same probe and cost gate.
struct IndexScanProbe
{
    const AuxEntry* aux = nullptr;
    bool descriptor_ok = false;
    bool gate_passes = false;
    std::vector<std::pair<int64_t, int64_t>> windows;
    int64_t total_window = 0;
    std::vector<std::string> filter_columns;
    std::string reason;
};

/// Whether an auxiliary carries an expectation-mode (what-if) descriptor.
/// Expectation-mode probes return unclamped prefix differences, whose offsets can
/// be negative. Pricing keeps the raw window sizes, so a row moves only the
/// windows of its own bins (nu = 1). Real descriptors clamp inside the probe, so
/// for them the clip below is only the execution overshoot guard.
bool aux_is_expectation_mode(const AuxEntry& aux)
{
    return std::visit(
        [](const auto& d) -> bool
        {
            using T = std::decay_t<decltype(d)>;
            if constexpr (std::is_same_v<T, DpRangeTreeDescriptor>
                          || std::is_same_v<T, HilbertDescriptor>
                          || std::is_same_v<T, SpecialIndexDescriptor>)
            {
                return d.expectation_mode;
            }
            else
            {
                return false;
            }
        },
        aux.descriptor);
}

/// Probe one auxiliary against a table's literal filter set; the caller
/// (probe_index_scan) compares the outcome across every matching auxiliary.
IndexScanProbe probe_index_scan_one(
    const AuxEntry* aux_in,
    const std::vector<const SecFilter*>& filters,
    int64_t row_count,
    const std::vector<std::string>& gather_columns,
    const std::vector<std::string>& filter_columns)
{
    IndexScanProbe out;
    out.filter_columns = filter_columns;
    out.aux = aux_in;
    const AuxEntry* aux = out.aux;

    // Per-kind probe dispatch. `descriptor_ok` flags whether the matched
    // aux carries a probe-able descriptor of the expected variant.
    const DpRangeTreeDescriptor*  dpd = nullptr;
    const SpecialIndexDescriptor* ssd = nullptr;
    const HilbertDescriptor*      hpd = nullptr;
    bool probe_empty_by_contradiction = false;
    bool force_gate_reject = false;
    std::string force_gate_reject_reason;

    if (aux->kind == IndexKind::kDpRangeTree)
    {
        dpd = std::get_if<DpRangeTreeDescriptor>(&aux->descriptor);
        if (dpd)
        {
            bool empty = false;
            const auto range = combined_range_for_column(
                filters, aux->base_column, empty);
            probe_empty_by_contradiction = empty;
            if (!empty)
            {
                out.windows = range.constrained
                    ? probe_dp_range_tree_range(*dpd, range.lo, range.hi)
                    : probe_dp_range_tree(*dpd, CompareOp::kNotEqual, 0);
            }
        }
    }
    else if (aux->kind == IndexKind::kSpecialIndex)
    {
        ssd = std::get_if<SpecialIndexDescriptor>(&aux->descriptor);
        if (ssd)
        {
            bool empty = false;
            const auto range = combined_range_for_column(
                filters, aux->base_column, empty);
            probe_empty_by_contradiction = empty;
            if (!empty)
            {
                out.windows = range.constrained
                    ? probe_special_index_range(*ssd, range.lo, range.hi)
                    : probe_special_index(*ssd, CompareOp::kNotEqual, 0);
            }
        }
    }
    else if (aux->kind == IndexKind::kHilbert
             || aux->kind == IndexKind::kLexComposite)
    {
        hpd = std::get_if<HilbertDescriptor>(&aux->descriptor);
        if (hpd)
        {
            // Filters on indexed ordered columns constrain the query box.
            // Filters on any other column are not probe inputs: the
            // gather's secure post-filter re-checks the full predicate (same
            // contract as the dp_range_tree path), so skipping them here only
            // loosens the lossless window superset.
            std::vector<CombinedRange> ord_cr(hpd->ordered_columns.size());
            for (const auto* filter : filters)
            {
                CombinedRange* target = nullptr;
                for (size_t i = 0; i < hpd->ordered_columns.size(); ++i)
                {
                    if (hpd->ordered_columns[i] == filter->column)
                    {
                        target = &ord_cr[i];
                        break;
                    }
                }
                if (!target) continue;
                if (!add_range_constraint(*target, filter->op,
                                          filter->literal))
                {
                    probe_empty_by_contradiction = true;
                    break;
                }
            }
            size_t constrained_dims = 0;
            for (const auto& cr : ord_cr)
            {
                if (cr.constrained) ++constrained_dims;
            }
            if (!probe_empty_by_contradiction
                && aux->kind == IndexKind::kLexComposite
                && !ord_cr[0].constrained && constrained_dims > 0)
            {
                // Trailing-only lex probe. Normally unusable (see below), but
                // a small declared leading domain is a bounded enumeration:
                // constrain the leading dim to its full declared domain and
                // let the probe walk its bins (<= kLexLeadEnumMaxBins windows
                // before merging). Same rule as the catalog's predicate-match
                // prefilter (lex_leading_enum_bins), which is what admitted
                // this auxiliary for a trailing-only filter set at all.
                const int64_t bins0 = lex_leading_enum_bins(*aux);
                if (bins0 >= 0 && bins0 <= kLexLeadEnumMaxBins)
                {
                    for (const auto& cm : aux->columns)
                    {
                        if (cm.name != hpd->ordered_columns[0]) continue;
                        ord_cr[0].constrained = true;
                        ord_cr[0].lo = cm.domain_min;
                        ord_cr[0].hi = cm.domain_max;
                        ++constrained_dims;
                        break;
                    }
                }
            }
            if (probe_empty_by_contradiction)
            {
                // Contradictory box: no row can match; windows stay empty.
            }
            else if (constrained_dims == 0
                     || (aux->kind == IndexKind::kLexComposite
                         && !ord_cr[0].constrained))
            {
                // Unusable: no indexed column constrained, or — lex only —
                // the leading column is unconstrained with a leading domain
                // too large to enumerate (a trailing-only probe would shatter
                // across the whole leading axis).
                hpd = nullptr;
            }
            else
            {
                std::vector<HilbertColumnRange> ord_ranges(ord_cr.size());
                for (size_t i = 0; i < ord_cr.size(); ++i)
                {
                    ord_ranges[i] = {ord_cr[i].constrained,
                                     ord_cr[i].lo, ord_cr[i].hi};
                }
                out.windows = probe_hilbert(*hpd, ord_ranges,
                                            env_scan_planner_policy());
            }
        }
    }

    if (!aux_is_expectation_mode(*aux))
    {
        out.windows =
            clip_index_windows_to_row_count(out.windows, aux->row_count);
    }
    for (const auto& [off, sz] : out.windows)
    {
        out.total_window += sz;
    }

    // Indexes built by privdex_mkindex, and what-if indexes, carry every column of
    // their table, so sec_index_gather is a server-local window read whose cost is
    // linear in total_window regardless of window count. An auxiliary without the
    // requested columns gathers through row ids, at most 128 rows.
    if (aux->kind == IndexKind::kHilbert
        || aux->kind == IndexKind::kLexComposite)
    {
        auto aux_has_column = [&](const std::string& name) -> bool
        {
            for (const auto& cm : aux->columns)
            {
                if (cm.name == name) return true;
            }
            return false;
        };
        bool covered = true;
        for (const auto& col : gather_columns)
        {
            covered = covered && aux_has_column(col);
        }
        if (!covered && out.total_window > 128)
        {
            force_gate_reject = true;
            force_gate_reject_reason =
                "cost gate rejected: " + index_kind_to_string(aux->kind)
                + " probe touched " + std::to_string(out.total_window)
                + " rows without payload coverage; the row_id gather cap"
                  " is 128";
        }
    }

    out.descriptor_ok =
        (dpd != nullptr) || (ssd != nullptr) || (hpd != nullptr);

    // Cost gate: prefer the index when the probe touches strictly fewer rows
    // than a plain scan would. The metric is the number of rows loaded into MPC
    // working columns.
    // PlannerForceScope::Flag::kIndexApply holds the gate open past the row
    // comparison: the advisor's sensitivity helper prices the indexed branch AT
    // the gate threshold (window == row_count), the endpoint of the min-gate
    // majorant.
    out.gate_passes = out.descriptor_ok
                   && ((!force_gate_reject && out.total_window < row_count)
                       || tl_force_index_apply > 0);

    if (out.gate_passes)
    {
        out.reason = index_kind_to_string(aux->kind) + " probe touched "
                   + std::to_string(out.total_window) + " of "
                   + std::to_string(row_count) + " rows";
    }
    else if (out.descriptor_ok && force_gate_reject)
    {
        out.reason = force_gate_reject_reason;
    }
    else if (out.descriptor_ok)
    {
        out.reason = "cost gate rejected: probe touched "
                   + std::to_string(out.total_window) + " rows >= base "
                   + std::to_string(row_count);
        if (probe_empty_by_contradiction)
        {
            out.reason = index_kind_to_string(aux->kind)
                       + " probe touched 0 of " + std::to_string(row_count)
                       + " rows";
        }
    }
    else
    {
        out.reason = "auxiliary kind " + index_kind_to_string(aux->kind)
                   + " is not supported in this lowering path";
    }
    return out;
}

IndexScanProbe probe_index_scan(const std::string& physical_table,
                                const std::vector<const SecFilter*>& filters,
                                int64_t row_count,
                                const std::vector<std::string>& gather_columns)
{
    IndexScanProbe out;
    if (filters.empty()) return out;

    out.filter_columns = unique_filter_columns_sorted(filters);
    const auto& cat = Catalog::instance();
    bool all_point = true;
    for (const auto* filter : filters)
    {
        all_point = all_point && (filter->op == CompareOp::kEqual);
    }
    const PredicateShape shape = all_point
        ? PredicateShape::kPoint : PredicateShape::kRange;
    const auto candidates = cat.find_auxiliaries_for_predicate(
        physical_table, out.filter_columns, shape);
    if (candidates.empty()) return out;

    // Probe every matching auxiliary and keep the best one: gate-passers
    // first, then the smallest total window, then registration name (the
    // candidate list is name-sorted). Several auxiliaries can serve the same
    // table (e.g. per-column 1-D synopses); comparing probed windows makes
    // the pick cost-based and deterministic.
    IndexScanProbe best;
    for (const AuxEntry* aux : candidates)
    {
        IndexScanProbe probe = probe_index_scan_one(
            aux, filters, row_count, gather_columns, out.filter_columns);
        if (best.aux == nullptr
            || (probe.gate_passes && !best.gate_passes)
            || (probe.gate_passes == best.gate_passes
                && probe.total_window < best.total_window))
        {
            best = std::move(probe);
        }
    }
    return best;
}

} // anonymous namespace

// -----------------------------------------------------------------------
// lower_ir — translate a secure IR tree into a flat physical plan
// -----------------------------------------------------------------------

LoweredPlan lower_ir(const SecIrNode& root, std::string& error)
{
    LoweredPlan plan;
    error.clear();

    IrComponents parts;
    if (!collect_ir_components(root, parts))
    {
        error = "unsupported IR shape for lowering";
        return plan;
    }

    const SecScan& scan = *parts.scan;
    int step_idx = 0;

    // --- Optional index path for filtered single-table scans -------------
    // When the catalog carries an auxiliary that matches the predicate's
    // column set, we gather the referenced base columns through the index
    // payload instead of doing a full plain scan. The index path emits
    // the same set of downstream ops the plain path would (kFilter*,
    // kMaskAnd), so the aggregate emission below is shared between the two
    // paths.
    std::string combined_mask;
    std::string index_measure_step;   // empty if index path was not chosen
    int index_measure_bit_width = 0;
    // Filtered projection over the index path: projected payload columns
    // materialized in window order, keyed by source column name. Aligns with
    // `combined_mask`, which the index path also produces in window order.
    std::vector<std::pair<std::string, std::string>> index_proj_outputs;

    bool index_path_used = false;
    if (!parts.filters.empty())
    {
        // Candidate gather set for the probe's payload-coverage check.
        std::vector<std::string> wanted_columns =
            unique_filter_columns_sorted(parts.filters);
        if (parts.aggregate && !parts.aggregate->column.empty())
        {
            wanted_columns.push_back(parts.aggregate->column);
        }
        if (parts.project)
        {
            for (const auto& pc : parts.project->columns)
            {
                wanted_columns.push_back(pc);
            }
        }
        const std::string& scan_physical = scan.physical_table.empty()
            ? scan.table : scan.physical_table;
        const IndexScanProbe probe = probe_index_scan(
            scan_physical, parts.filters, scan.row_count, wanted_columns);
        const AuxEntry* aux = probe.aux;
        const std::vector<std::string>& filter_columns = probe.filter_columns;
        const std::vector<std::pair<int64_t, int64_t>>& windows =
            probe.windows;

        if (aux)
        {
            AuxiliaryRewriteEntry rw;
            rw.dim_table = scan.table;
            rw.dim_column = join_column_names(filter_columns);
            rw.auxiliary_name = aux->name;
            rw.kind = index_kind_to_string(aux->kind);
            rw.applied = probe.gate_passes;
            rw.reason = probe.reason;
            plan.auxiliary_rewrites.push_back(std::move(rw));
        }

        if (probe.gate_passes)
        {
            // Build the column list to gather: filter columns, then the
            // measure column for SUM/AVG or the projected columns.
            // Order matters: gather_outputs[i] pairs with gather_columns[i].
            std::vector<std::string> gather_cols;
            std::vector<std::string> gather_outs;
            std::vector<std::pair<std::string, std::string>> filter_outputs;
            int filter_gather_idx = 0;
            for (const auto& col : filter_columns)
            {
                if (!find_scan_column(scan, col))
                {
                    error = "filter column '" + col
                          + "' not found in scan columns";
                    return plan;
                }
                const std::string gout =
                    "gather_filter_" + std::to_string(filter_gather_idx++);
                append_unique_column(gather_cols, gather_outs, col, gout);
                filter_outputs.emplace_back(col, gout);
            }

            const IrColumn* mcol = nullptr;
            if (parts.aggregate
                && (parts.aggregate->kind == AggregateKind::kSum
                    || parts.aggregate->kind == AggregateKind::kAvg)
                && !parts.aggregate->column.empty())
            {
                mcol = find_scan_column(scan, parts.aggregate->column);
                if (!mcol)
                {
                    error = "aggregate column '" + parts.aggregate->column
                          + "' not found in scan columns";
                    return plan;
                }
                if (auto out = find_output_for_column(
                        filter_outputs, parts.aggregate->column))
                {
                    index_measure_step = *out;
                }
                else
                {
                    append_unique_column(gather_cols, gather_outs,
                                         parts.aggregate->column,
                                         "gather_meas_0");
                    index_measure_step = "gather_meas_0";
                }
                index_measure_bit_width = mcol->bit_width;
            }

            // Filtered projection: gather each projected payload column in
            // window order so it aligns with the validity mask built below.
            // Filter columns are already gathered as gather_filter_*.
            if (parts.project)
            {
                int proj_idx = 0;
                for (const auto& pc : parts.project->columns)
                {
                    if (auto out = find_output_for_column(filter_outputs, pc))
                    {
                        index_proj_outputs.emplace_back(pc, *out);
                        continue;
                    }
                    if (!find_scan_column(scan, pc))
                    {
                        error = "projected column '" + pc
                              + "' not found in scan columns";
                        return plan;
                    }
                    std::string gout =
                        "gather_proj_" + std::to_string(proj_idx++);
                    gather_cols.push_back(pc);
                    gather_outs.push_back(gout);
                    index_proj_outputs.emplace_back(pc, gout);
                }
            }

            // Emit kIndexGather.
            LoweredStep ig;
            ig.op = PhysicalOp::kIndexGather;
            ig.output = gather_outs.front();
            ig.table = aux->base_table;
            ig.auxiliary_name = aux->name;
            ig.gather_columns = gather_cols;
            ig.gather_outputs = gather_outs;
            ig.windows = windows;
            plan.steps.push_back(std::move(ig));

            // Apply every original predicate to the gathered filter columns.
            // This keeps the index probe lossless: even if the public window
            // over-approximates, the secure filters below enforce SQL
            // semantics exactly.
            for (const auto* filter : parts.filters)
            {
                const IrColumn* fcol = find_scan_column(scan, filter->column);
                if (!fcol)
                {
                    error = "filter column '" + filter->column
                          + "' not found in scan columns";
                    return plan;
                }
                auto input = find_output_for_column(filter_outputs,
                                                    filter->column);
                if (!input)
                {
                    error = "filter column '" + filter->column
                          + "' missing from index gather outputs";
                    return plan;
                }
                std::string mask_out = emit_filter_steps(
                    plan.steps, *input, filter->op, filter->literal,
                    fcol->bit_width, step_idx);
                if (combined_mask.empty())
                {
                    combined_mask = mask_out;
                }
                else
                {
                    std::string and_out = "and_"
                        + std::to_string(step_idx++);
                    LoweredStep as;
                    as.op = PhysicalOp::kMaskAnd;
                    as.output = and_out;
                    as.input = combined_mask;
                    as.input_b = mask_out;
                    plan.steps.push_back(std::move(as));
                    combined_mask = and_out;
                }
            }

            index_path_used = true;
        }
    }

    if (!index_path_used)
    {
        // --- Emit plain-scan filter chain ---
        // Each filter produces a boolean mask. Multiple filters are ANDed.
        for (const auto* filter : parts.filters)
        {
            const IrColumn* fcol = find_scan_column(scan, filter->column);
            if (!fcol)
            {
                error = "filter column '" + filter->column
                      + "' not found in scan columns";
                return plan;
            }

            std::string scan_out = "scan_" + std::to_string(step_idx++);
            plan.steps.push_back(make_scan(scan_out, scan.table, filter->column));

            std::string mask_out = emit_filter_steps(
                plan.steps, scan_out, filter->op, filter->literal,
                fcol->bit_width, step_idx);

            if (combined_mask.empty())
            {
                combined_mask = mask_out;
            }
            else
            {
                std::string and_out = "and_" + std::to_string(step_idx++);
                LoweredStep as;
                as.op = PhysicalOp::kMaskAnd;
                as.output = and_out;
                as.input = combined_mask;
                as.input_b = mask_out;
                plan.steps.push_back(std::move(as));
                combined_mask = and_out;
            }
        }
    }

    bool has_filter = !combined_mask.empty();

    // -----------------------------------------------------------------
    // Case 1: Aggregate root
    // -----------------------------------------------------------------
    if (parts.aggregate)
    {
        const auto& agg = *parts.aggregate;
        plan.is_aggregate = true;

        if (agg.kind == AggregateKind::kCountStar
            || agg.kind == AggregateKind::kCount)
        {
            if (!has_filter)
            {
                LoweredStep s;
                s.op = PhysicalOp::kCountStar;
                s.output = "count_0";
                s.static_value = scan.row_count;
                plan.steps.push_back(std::move(s));
                plan.results.push_back({"count_0", agg.result_alias});
                return plan;
            }

            LoweredStep cnt;
            cnt.op = PhysicalOp::kCount;
            cnt.output = "count_0";
            cnt.input = combined_mask;
            plan.steps.push_back(std::move(cnt));
            plan.results.push_back({"count_0", agg.result_alias});
            return plan;
        }

        if (agg.kind == AggregateKind::kSum)
        {
            const IrColumn* mcol = find_scan_column(scan, agg.column);
            if (!mcol)
            {
                error = "sum column '" + agg.column
                      + "' not found in scan columns";
                return plan;
            }

            if (!has_filter)
            {
                std::string scan_out = "scan_" + std::to_string(step_idx++);
                plan.steps.push_back(
                    make_scan(scan_out, scan.table, agg.column));

                LoweredStep sm;
                sm.op = PhysicalOp::kSum;
                sm.output = "sum_0";
                sm.input = scan_out;
                sm.bit_width = mcol->bit_width;
                plan.steps.push_back(std::move(sm));
                plan.results.push_back({"sum_0", agg.result_alias});
                return plan;
            }

            // When the index path was taken, the measure column is
            // already materialized in window order under
            // `index_measure_step`. Reusing it avoids a redundant scan
            // that would read the full base table.
            std::string meas_out;
            int meas_bw;
            if (!index_measure_step.empty())
            {
                meas_out = index_measure_step;
                meas_bw = index_measure_bit_width;
            }
            else
            {
                meas_out = "scan_" + std::to_string(step_idx++);
                plan.steps.push_back(
                    make_scan(meas_out, scan.table, agg.column));
                meas_bw = mcol->bit_width;
            }

            LoweredStep ms;
            ms.op = PhysicalOp::kMaskedSum;
            ms.output = "msum_0";
            ms.input = combined_mask;
            ms.input_b = meas_out;
            ms.bit_width = meas_bw;
            plan.steps.push_back(std::move(ms));
            plan.results.push_back({"msum_0", agg.result_alias});
            return plan;
        }

        if (agg.kind == AggregateKind::kAvg)
        {
            const IrColumn* mcol = find_scan_column(scan, agg.column);
            if (!mcol)
            {
                error = "avg column '" + agg.column
                      + "' not found in scan columns";
                return plan;
            }

            if (!has_filter)
            {
                std::string scan_out = "scan_" + std::to_string(step_idx++);
                plan.steps.push_back(make_scan(scan_out, scan.table, agg.column));

                LoweredStep sm;
                sm.op = PhysicalOp::kSumSecret;
                sm.output = "sum_secret_0";
                sm.input = scan_out;
                sm.bit_width = mcol->bit_width;
                plan.steps.push_back(std::move(sm));

                LoweredStep cnt_lit;
                cnt_lit.op = PhysicalOp::kScan;
                cnt_lit.output = "count_lit_0";
                cnt_lit.static_value = scan.row_count;
                plan.steps.push_back(std::move(cnt_lit));

                LoweredStep avg;
                avg.op = PhysicalOp::kAvgFinalize;
                avg.output = "avg_0";
                avg.input = "sum_secret_0";
                avg.input_b = "count_lit_0";
                plan.steps.push_back(std::move(avg));

                plan.results.push_back({"avg_0", agg.result_alias});
                return plan;
            }

            std::string meas_out;
            int meas_bw;
            if (!index_measure_step.empty())
            {
                meas_out = index_measure_step;
                meas_bw = index_measure_bit_width;
            }
            else
            {
                meas_out = "scan_" + std::to_string(step_idx++);
                plan.steps.push_back(
                    make_scan(meas_out, scan.table, agg.column));
                meas_bw = mcol->bit_width;
            }

            LoweredStep ms;
            ms.op = PhysicalOp::kMaskedSumSecret;
            ms.output = "sum_secret_0";
            ms.input = combined_mask;
            ms.input_b = meas_out;
            ms.bit_width = meas_bw;
            plan.steps.push_back(std::move(ms));

            LoweredStep cnt;
            cnt.op = PhysicalOp::kCountSecret;
            cnt.output = "count_secret_0";
            cnt.input = combined_mask;
            plan.steps.push_back(std::move(cnt));

            LoweredStep avg;
            avg.op = PhysicalOp::kAvgFinalize;
            avg.output = "avg_0";
            avg.input = "sum_secret_0";
            avg.input_b = "count_secret_0";
            plan.steps.push_back(std::move(avg));

            plan.results.push_back({"avg_0", agg.result_alias});
            return plan;
        }

        error = "unsupported aggregate kind in lowering";
        return plan;
    }

    // -----------------------------------------------------------------
    // Case 2: Projection root
    // -----------------------------------------------------------------
    if (parts.project)
    {
        plan.is_aggregate = false;

        if (has_filter)
        {
            // The server applies the predicate to a full-length validity mask
            // and returns masked, full-length payload columns (rows that fail
            // the predicate read back as 0). The client drops those rows using
            // the reconstructed validity bit (`plan.validity_step`). No
            // oblivious server-side compaction runs, so the servers never learn
            // the result cardinality.
            for (const auto& col_name : parts.project->columns)
            {
                const IrColumn* col = find_scan_column(scan, col_name);
                if (!col)
                {
                    error = "projected column '" + col_name
                          + "' not found in scan columns";
                    return plan;
                }

                // Payload source: window-order gather output when the index
                // path ran, otherwise a full base-table scan. Both align with
                // `combined_mask` (full length, or window length respectively).
                std::string payload_in;
                if (index_path_used)
                {
                    for (const auto& [c, out] : index_proj_outputs)
                    {
                        if (c == col_name)
                        {
                            payload_in = out;
                            break;
                        }
                    }
                    if (payload_in.empty())
                    {
                        error = "projected column '" + col_name
                              + "' missing from index gather outputs";
                        return plan;
                    }
                }
                else
                {
                    payload_in = "scan_" + std::to_string(step_idx++);
                    plan.steps.push_back(
                        make_scan(payload_in, scan.table, col_name));
                }

                // masked[i] = validity[i] * payload[i]: matching rows keep
                // their value, others become 0.
                std::string masked_out = "pmask_" + std::to_string(step_idx++);
                LoweredStep ms;
                ms.op = PhysicalOp::kArithMul;
                ms.output = masked_out;
                ms.input = combined_mask;
                ms.input_b = payload_in;
                plan.steps.push_back(std::move(ms));

                plan.results.push_back(
                    {masked_out, col_name, scan.table, col_name});
            }

            plan.validity_step = combined_mask;
            return plan;
        }

        for (const auto& col_name : parts.project->columns)
        {
            const IrColumn* col = find_scan_column(scan, col_name);
            if (!col)
            {
                error = "projected column '" + col_name
                      + "' not found in scan columns";
                return plan;
            }

            std::string scan_out = "scan_" + std::to_string(step_idx);
            std::string proj_out = "proj_" + std::to_string(step_idx);
            ++step_idx;

            plan.steps.push_back(make_scan(scan_out, scan.table, col_name));

            LoweredStep ps;
            ps.op = PhysicalOp::kProject;
            ps.output = proj_out;
            ps.input = scan_out;
            plan.steps.push_back(std::move(ps));

            plan.results.push_back({proj_out, col_name, scan.table, col_name});
        }

        return plan;
    }

    error = "bare scan without aggregate or project is not supported";
    return plan;
}

// -----------------------------------------------------------------------
// lower_ir (with Catalog) — handles index-aware and supported multi-table IR
// -----------------------------------------------------------------------

namespace
{

/// Emit physical steps for a SecExpr arithmetic tree.
/// Returns the output step name of the final computed column.
std::string emit_expression_steps(
    std::vector<LoweredStep>& steps,
    const SecExpr& expr,
    int& idx,
    const std::map<std::pair<std::string, std::string>, std::string>*
        column_view = nullptr)
{
    switch (expr.kind)
    {
        case SecExprKind::kColumnRef:
        {
            if (column_view)
            {
                auto it = column_view->find({expr.table, expr.column});
                if (it != column_view->end()) return it->second;
                if (expr.table.empty())
                {
                    for (const auto& entry : *column_view)
                    {
                        if (entry.first.second == expr.column)
                        {
                            return entry.second;
                        }
                    }
                }
            }
            std::string out = "scan_" + std::to_string(idx++);
            steps.push_back(make_scan(out, expr.table, expr.column));
            return out;
        }
        case SecExprKind::kLiteral:
        {
            // Literal broadcast: represented as a Scan with a static_value.
            // The execution layer expands it to a column of that value.
            std::string out = "lit_" + std::to_string(idx++);
            LoweredStep s;
            s.op = PhysicalOp::kScan;
            s.output = out;
            s.static_value = expr.literal_value;
            steps.push_back(std::move(s));
            return out;
        }
        case SecExprKind::kDiv:
        {
            // Division is only by a public constant: the binder guarantees
            // that the right operand is a literal.
            std::string l = emit_expression_steps(steps, *expr.left, idx,
                                                  column_view);
            std::string out = "arith_" + std::to_string(idx++);
            LoweredStep s;
            s.op = PhysicalOp::kArithDivConst;
            s.output = out;
            s.input = l;
            s.static_value = expr.right ? expr.right->literal_value : 1;
            s.bit_width = 64;
            steps.push_back(std::move(s));
            return out;
        }
        case SecExprKind::kAdd:
        case SecExprKind::kSub:
        case SecExprKind::kMul:
        case SecExprKind::kEq:
        case SecExprKind::kLt:
        {
            std::string l = emit_expression_steps(steps, *expr.left, idx,
                                                  column_view);
            std::string r = emit_expression_steps(steps, *expr.right, idx,
                                                  column_view);
            PhysicalOp op;
            switch (expr.kind)
            {
                case SecExprKind::kAdd: op = PhysicalOp::kArithAdd; break;
                case SecExprKind::kSub: op = PhysicalOp::kArithSub; break;
                case SecExprKind::kEq:  op = PhysicalOp::kArithEqual; break;
                case SecExprKind::kLt:  op = PhysicalOp::kArithLess; break;
                default:                op = PhysicalOp::kArithMul; break;
            }
            std::string out = "arith_" + std::to_string(idx++);
            LoweredStep s;
            s.op = op;
            s.output = out;
            s.input = l;
            s.input_b = r;
            s.bit_width = 64;
            steps.push_back(std::move(s));
            return out;
        }
    }
    return "";
}

struct GeneralRelation
{
    std::string validity;
    std::map<std::pair<std::string, std::string>, std::string> columns;
    std::map<std::pair<std::string, std::string>, IrColumn> metadata;
    int64_t row_bound = 0;
    /// Binding with one row per row of this relation: the scanned table, and
    /// after a PK-FK join the foreign-key side's. Only its primary key is still
    /// unique here. Empty for grouped and many-to-many relations.
    std::string row_table;
};

// Forward declarations: the scalar-subquery predicate lowering (used by
// emit_relation_predicate_steps below) needs to lower an inner relation, which
// is defined further down; the join-path router also dispatches subquery-
// bearing scalar aggregates to the general-relation path defined below it.
GeneralRelation lower_general_relation(const SecIrNode& node, LoweredPlan& plan,
                                       int& idx, ExecutionRoute route,
                                       const Catalog* catalog,
                                       std::string& error);
bool ir_has_scalar_subquery(const SecIrNode& node);
LoweredPlan lower_orq_scalar_relation_ir(const SecIrNode& root,
                                         const Catalog* catalog,
                                         std::string& error);

// Post-aggregate divisor on a scalar-aggregate root (Q17's `sum(..)/7.0`);
// 1 when absent. Only the orq general-relation path evaluates it.
int64_t scalar_aggregate_post_div(const SecIrNode& root)
{
    const SecAggregate* a = std::get_if<SecAggregate>(&root);
    return a ? a->post_div : 1;
}
std::optional<std::string> find_relation_column(const GeneralRelation& rel,
                                                 const std::string& table,
                                                 const std::string& column);
const IrColumn* find_relation_meta(const GeneralRelation& rel,
                                   const std::string& table,
                                   const std::string& column);

bool contains_sec_join(const SecIrNode& node)
{
    return std::visit([](const auto& n) -> bool
    {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, SecJoin>)
        {
            return true;
        }
        else if constexpr (std::is_same_v<T, SecFilter>
                           || std::is_same_v<T, SecProject>
                           || std::is_same_v<T, SecAggregate>
                           || std::is_same_v<T, SecGroupAggregate>
                           || std::is_same_v<T, SecFilterTree>)
        {
            return n.child && contains_sec_join(*n.child);
        }
        else
        {
            return false;
        }
    }, node);
}

std::optional<std::string> find_relation_column(
    const GeneralRelation& rel,
    const std::string& table,
    const std::string& column)
{
    auto it = rel.columns.find({table, column});
    if (it != rel.columns.end()) return it->second;
    if (!table.empty()) return std::nullopt;

    std::optional<std::string> found;
    for (const auto& [key, step] : rel.columns)
    {
        if (key.second != column) continue;
        if (found) return std::nullopt;
        found = step;
    }
    return found;
}

const IrColumn* find_relation_meta(const GeneralRelation& rel,
                                   const std::string& table,
                                   const std::string& column)
{
    auto it = rel.metadata.find({table, column});
    if (it != rel.metadata.end()) return &it->second;
    if (!table.empty()) return nullptr;
    const IrColumn* found = nullptr;
    for (const auto& [key, meta] : rel.metadata)
    {
        if (key.second != column) continue;
        if (found) return nullptr;
        found = &meta;
    }
    return found;
}

// Can the uncorrelated scalar-subquery inner aggregate be SQL NULL? SUM over a
// relation that carries a WHERE or a join (anything but a bare scan) is NULL
// when no inner row qualifies; that count is secret, so the plan cannot branch
// on it. COUNT is never NULL; MIN / MAX / AVG are refused before this matters.
bool scalar_subquery_can_be_null(const SecIrNode& inner)
{
    const SecAggregate* agg = std::get_if<SecAggregate>(&inner);
    return agg && agg->kind == AggregateKind::kSum && agg->child
        && !std::holds_alternative<SecScan>(*agg->child);
}

// Does a predicate tree carry an uncorrelated scalar-subquery atom whose inner
// aggregate can be NULL (see scalar_subquery_can_be_null)?
bool predicate_has_nullable_subquery(const SecPredicate& p)
{
    if (p.kind == SecPredKind::kAtom)
    {
        return p.subquery && p.subquery_corr_column.empty()
            && scalar_subquery_can_be_null(*p.subquery);
    }
    for (const auto& c : p.children)
    {
        if (c && predicate_has_nullable_subquery(*c)) return true;
    }
    return false;
}

// Lower an uncorrelated scalar-subquery inner aggregate to a single secret
// scalar step (1 row). Returns the step name.
//   - SUM with no WHERE: plain secret sum (kSumSecret).
//   - SUM with a WHERE (or over a join): kMaskedSumSecret over the inner
//     validity, plus `out_inner_count` = kCountSecret over the same validity,
//     so the caller can make the atom false on every row when no inner row
//     qualifies (SQL: SUM of no rows is NULL, and `x op NULL` is not true).
//   - COUNT / COUNT(*) with a WHERE: kCountSecret over the inner validity.
//   - Everything else is an explicit error (the WHERE contract of build_ir in
//     secure_ir.cpp): MIN / MAX (no exact 1-row secret reduction here), AVG, a
//     post-aggregate divisor, an aggregate expression, DISTINCT, COUNT with no
//     WHERE.
// Both reductions return one row, which the broadcast needs.
std::string lower_scalar_subquery_secret(const SecIrNode& inner,
                                         LoweredPlan& plan, int& idx,
                                         const Catalog* catalog,
                                         std::string& error, int& out_bit_width,
                                         std::string& out_inner_count)
{
    out_inner_count.clear();
    const SecAggregate* agg = std::get_if<SecAggregate>(&inner);
    if (!agg)
    {
        error = "scalar subquery inner is not an aggregate";
        return "";
    }
    if (agg->post_div != 1)
    {
        error = "scalar subquery inner aggregate with a post-aggregate divisor "
                "(e.g. SUM(x) / 2) is not supported";
        return "";
    }
    if (agg->expression || agg->distinct)
    {
        error = "scalar subquery inner aggregate over an expression or with "
                "DISTINCT is not supported";
        return "";
    }
    if (agg->kind == AggregateKind::kMin || agg->kind == AggregateKind::kMax)
    {
        error = "scalar subquery inner MIN / MAX is not supported (no exact "
                "one-row secret reduction)";
        return "";
    }
    GeneralRelation rel = lower_general_relation(*agg->child, plan, idx,
                                                 ExecutionRoute::kOrq, catalog,
                                                 error);
    if (!error.empty()) return "";

    std::string measure;
    int measure_bw = 64;
    if (agg->kind != AggregateKind::kCount
        && agg->kind != AggregateKind::kCountStar)
    {
        auto mc = find_relation_column(rel, agg->table, agg->column);
        const IrColumn* mm = find_relation_meta(rel, agg->table, agg->column);
        if (!mc || !mm)
        {
            error = "scalar subquery measure column '" + agg->table + "."
                  + agg->column + "' not found";
            return "";
        }
        measure = *mc;
        measure_bw = mm->bit_width;
    }
    out_bit_width = std::max(measure_bw, 64);

    if (agg->kind == AggregateKind::kSum && rel.validity.empty())
    {
        LoweredStep s;
        s.op = PhysicalOp::kSumSecret;
        s.output = "subqsum_" + std::to_string(idx++);
        s.input = measure;
        s.bit_width = out_bit_width;
        plan.steps.push_back(std::move(s));
        return plan.steps.back().output;
    }
    if (rel.validity.empty())
    {
        error = "scalar subquery aggregate without a WHERE supports only SUM";
        return "";
    }

    if (agg->kind == AggregateKind::kCount
        || agg->kind == AggregateKind::kCountStar)
    {
        LoweredStep c;
        c.op = PhysicalOp::kCountSecret;
        c.output = "subqcnt_" + std::to_string(idx++);
        c.input = rel.validity;
        plan.steps.push_back(std::move(c));
        return plan.steps.back().output;
    }
    if (agg->kind != AggregateKind::kSum)
    {
        error = "unsupported scalar subquery aggregate";
        return "";
    }
    LoweredStep s;
    s.op = PhysicalOp::kMaskedSumSecret;
    s.output = "subqmsum_" + std::to_string(idx++);
    s.input = rel.validity;
    s.input_b = measure;
    s.bit_width = out_bit_width;
    plan.steps.push_back(std::move(s));
    const std::string sum_out = plan.steps.back().output;

    LoweredStep c;
    c.op = PhysicalOp::kCountSecret;
    c.output = "subqcnt_" + std::to_string(idx++);
    c.input = rel.validity;
    plan.steps.push_back(std::move(c));
    out_inner_count = plan.steps.back().output;
    return sum_out;
}

// Element-wise secret comparison `lhs op rhs` between two row-aligned secret
// columns, returned as a 1-bit bool mask. The signed arith comparison yields a
// 0/1 arith column; the six SQL operators map onto kArithLess/kArithEqual with
// an operand swap and/or a bool NOT. Shared by the scalar-subquery paths
// (uncorrelated: rhs is a broadcast scalar; correlated: rhs is the per-key
// aggregate broadcast through the join).
std::string emit_secret_compare_mask(std::vector<LoweredStep>& steps,
                                     const std::string& lhs,
                                     const std::string& rhs,
                                     CompareOp op,
                                     int& idx)
{
    const bool use_equal = (op == CompareOp::kEqual
                            || op == CompareOp::kNotEqual);
    // For >, <= the comparison is (rhs < lhs); otherwise (lhs < rhs).
    const bool swap = (op == CompareOp::kGreater || op == CompareOp::kLessEqual);
    const bool negate = (op == CompareOp::kNotEqual
                         || op == CompareOp::kGreaterEqual
                         || op == CompareOp::kLessEqual);

    LoweredStep c;
    c.op = use_equal ? PhysicalOp::kArithEqual : PhysicalOp::kArithLess;
    c.output = "subqc_" + std::to_string(idx++);
    c.input = swap ? rhs : lhs;
    c.input_b = swap ? lhs : rhs;
    steps.push_back(std::move(c));
    const std::string cmp_out = steps.back().output;

    LoweredStep m;
    m.op = PhysicalOp::kArithToBoolMask;
    m.output = "subqm_" + std::to_string(idx++);
    m.input = cmp_out;
    steps.push_back(std::move(m));
    std::string mask = steps.back().output;

    if (negate)
    {
        LoweredStep n;
        n.op = PhysicalOp::kBoolNot;
        n.output = "subqn_" + std::to_string(idx++);
        n.input = mask;
        steps.push_back(std::move(n));
        mask = steps.back().output;
    }
    return mask;
}

std::string emit_relation_predicate_steps(
    LoweredPlan& plan,
    const Catalog* catalog,
    const GeneralRelation& rel,
    const SecPredicate& pred,
    int& idx,
    std::string& error)
{
    std::vector<LoweredStep>& steps = plan.steps;
    if (pred.kind == SecPredKind::kAtom)
    {
        auto input = find_relation_column(rel, pred.table, pred.column);
        if (!input)
        {
            error = "predicate column '" + pred.table + "." + pred.column
                  + "' not found in general relation";
            return "";
        }
        // Uncorrelated scalar-subquery RHS: compute the inner secret scalar,
        // broadcast it across the relation, then compare element-wise.
        // Correlated atoms transform the relation itself (they join it) and are
        // handled by apply_correlated_predicate before this mask path.
        if (pred.subquery)
        {
            if (!pred.subquery_corr_column.empty())
            {
                error = "correlated scalar subquery in an unsupported position "
                        "(must be a top-level AND conjunct of the WHERE)";
                return "";
            }
            int sub_bw = 64;
            std::string inner_count;
            std::string scalar = lower_scalar_subquery_secret(
                *pred.subquery, plan, idx, catalog, error, sub_bw, inner_count);
            if (!error.empty()) return "";

            LoweredStep b;
            b.op = PhysicalOp::kBroadcastScalar;
            b.output = "subqb_" + std::to_string(idx++);
            b.input = scalar;         // 1-row secret scalar
            b.input_b = *input;       // reference length = outer relation
            steps.push_back(std::move(b));
            const std::string bcast = steps.back().output;

            const std::string cmp =
                emit_secret_compare_mask(steps, *input, bcast, pred.op, idx);
            if (inner_count.empty()) return cmp;

            // The inner SUM is NULL when no inner row qualifies; `x op NULL` is
            // not true, so AND the comparison with (inner count > 0). This is
            // exact in every position except under NOT, which
            // emit_relation_predicate_steps refuses for such atoms. Same
            // broadcast + literal compare as the arith HAVING path above.
            LoweredStep nb;
            nb.op = PhysicalOp::kBroadcastScalar;
            nb.output = "subqnb_" + std::to_string(idx++);
            nb.input = inner_count;
            nb.input_b = *input;
            steps.push_back(std::move(nb));
            const std::string count_bcast = steps.back().output;
            LoweredStep zero;
            zero.op = PhysicalOp::kScan;  // literal broadcast marker
            zero.output = "subqz_" + std::to_string(idx++);
            zero.static_value = 0;
            steps.push_back(std::move(zero));
            const std::string zero_name = steps.back().output;
            const std::string nonempty = emit_secret_compare_mask(
                steps, count_bcast, zero_name, CompareOp::kGreater, idx);
            LoweredStep a;
            a.op = PhysicalOp::kMaskAnd;
            a.output = "subqne_" + std::to_string(idx++);
            a.input = cmp;
            a.input_b = nonempty;
            steps.push_back(std::move(a));
            return steps.back().output;
        }
        // Arith-domain columns (e.g. grouped-relation SUM/COUNT outputs used
        // by a HAVING) cannot go through the bool-share filters; compare
        // against the literal on the signed arith path instead.
        const IrColumn* meta = find_relation_meta(rel, pred.table, pred.column);
        if (meta && meta->domain == ShareDomain::kArith)
        {
            LoweredStep lit;
            lit.op = PhysicalOp::kScan;  // literal broadcast marker
            lit.output = "hlit_" + std::to_string(idx++);
            lit.static_value = pred.literal;
            steps.push_back(std::move(lit));
            const std::string lit_name = steps.back().output;
            return emit_secret_compare_mask(steps, *input, lit_name, pred.op,
                                            idx);
        }
        return emit_filter_steps(steps, *input, pred.op, pred.literal,
                                 pred.bit_width, idx);
    }

    if (pred.kind == SecPredKind::kAnd || pred.kind == SecPredKind::kOr)
    {
        const PhysicalOp combine_op = pred.kind == SecPredKind::kAnd
            ? PhysicalOp::kMaskAnd
            : PhysicalOp::kMaskOr;
        std::string combined;
        for (const auto& child : pred.children)
        {
            std::string mask = emit_relation_predicate_steps(
                plan, catalog, rel, *child, idx, error);
            if (!error.empty()) return "";
            if (combined.empty())
            {
                combined = mask;
            }
            else
            {
                LoweredStep s;
                s.op = combine_op;
                s.output = (pred.kind == SecPredKind::kAnd ? "and_" : "or_")
                    + std::to_string(idx++);
                s.input = combined;
                s.input_b = mask;
                steps.push_back(std::move(s));
                combined = steps.back().output;
            }
        }
        return combined;
    }

    if (pred.kind == SecPredKind::kNot)
    {
        // SQL three-valued logic: NOT (x op NULL) is not true. The (comparison AND
        // inner-count > 0) mask above does not express this, so such an atom is
        // refused under NOT.
        if (predicate_has_nullable_subquery(*pred.children.at(0)))
        {
            error = "scalar subquery whose inner SUM has a WHERE (it is NULL "
                    "when no inner row qualifies) is not supported under NOT";
            return "";
        }
        std::string mask = emit_relation_predicate_steps(
            plan, catalog, rel, *pred.children.at(0), idx, error);
        if (!error.empty()) return "";
        LoweredStep s;
        s.op = PhysicalOp::kBoolNot;
        s.output = "not_" + std::to_string(idx++);
        s.input = mask;
        steps.push_back(std::move(s));
        return steps.back().output;
    }

    error = "unknown predicate kind in general relation";
    return "";
}

bool and_into_relation_validity(std::vector<LoweredStep>& steps,
                                GeneralRelation& rel,
                                const std::string& mask,
                                int& idx)
{
    if (mask.empty()) return true;
    if (rel.validity.empty())
    {
        rel.validity = mask;
        return true;
    }
    LoweredStep s;
    s.op = PhysicalOp::kMaskAnd;
    s.output = "and_" + std::to_string(idx++);
    s.input = rel.validity;
    s.input_b = mask;
    steps.push_back(std::move(s));
    rel.validity = steps.back().output;
    return true;
}

bool relation_column_is_pk(const Catalog* catalog,
                           const std::string& table,
                           const std::string& column)
{
    if (!catalog) return false;
    const auto* t = catalog->find_table(table);
    if (!t) return false;
    for (const auto& c : t->columns)
    {
        if (c.name == column) return c.is_primary_key;
    }
    return false;
}

// Does a predicate tree carry a CORRELATED scalar-subquery atom? These
// transform the relation (per-key aggregate + broadcast join) rather than
// producing a row-aligned mask, so they are routed to
// apply_correlated_predicate instead of emit_relation_predicate_steps.
bool predicate_has_correlated_subquery(const SecPredicate& p)
{
    if (p.kind == SecPredKind::kAtom)
    {
        return p.subquery && !p.subquery_corr_column.empty();
    }
    for (const auto& c : p.children)
    {
        if (c && predicate_has_correlated_subquery(*c)) return true;
    }
    return false;
}

// Correlated scalar subquery (the shape of TPC-H Q17):
//   WHERE outer.col op (SELECT agg(y) FROM inner WHERE inner.k = outer.k ...)
// The subplan is a SecGroupAggregate keyed by inner.k. Lower it as: per-key
// aggregate over the inner (its group-end validity marks the one valid row per
// key, so it feeds kOrqJoin's build directly, same enabler as the degree
// pushdown) -> PK-FK broadcast join against the outer probe key, threading
// EVERY outer column through as right payloads (the join re-orders rows, so
// the relation is re-keyed to the join outputs) -> element-wise compare of the
// outer column against the broadcast aggregate, folded into validity. Inner
// join semantics: an outer row with no inner match compares against NULL in
// SQL and is filtered -- exactly what the join validity produces.
void apply_correlated_subquery_atom(LoweredPlan& plan,
                                    const Catalog* catalog,
                                    GeneralRelation& rel,
                                    const SecPredicate& atom,
                                    int& idx,
                                    std::string& error)
{
    const SecGroupAggregate* g = atom.subquery
        ? std::get_if<SecGroupAggregate>(atom.subquery.get())
        : nullptr;
    if (!g || g->group_columns.size() != 1 || g->aggregates.empty()
        || g->aggregates.size() > 2)
    {
        error = "correlated scalar subquery subplan is malformed";
        return;
    }

    GeneralRelation inner = lower_general_relation(*g->child, plan, idx,
                                                   ExecutionRoute::kOrq,
                                                   catalog, error);
    if (!error.empty()) return;

    auto ikey = find_relation_column(inner, "", g->group_columns[0]);
    if (!ikey)
    {
        error = "correlated subquery key '" + g->group_columns[0]
              + "' not found in inner relation";
        return;
    }

    // Aggregates: one entry (SUM/MIN/MAX/COUNT) or two ([SUM, COUNT]) when the
    // SQL aggregate was AVG -- the comparison later multiplies through by the
    // per-key COUNT instead of dividing.
    std::vector<PhysicalAggregateKind> agg_pks;
    std::vector<std::string> agg_measures;
    for (const AggregateExpr& ae : g->aggregates)
    {
        PhysicalAggregateKind pk;
        switch (ae.kind)
        {
            case AggregateKind::kSum: pk = PhysicalAggregateKind::kSum; break;
            case AggregateKind::kMin: pk = PhysicalAggregateKind::kMin; break;
            case AggregateKind::kMax: pk = PhysicalAggregateKind::kMax; break;
            case AggregateKind::kCount:
            case AggregateKind::kCountStar:
                pk = PhysicalAggregateKind::kCount;
                break;
            default:
                error = "correlated scalar subquery supports "
                        "SUM/MIN/MAX/COUNT/AVG";
                return;
        }
        std::string measure;
        if (pk != PhysicalAggregateKind::kCount)
        {
            auto mc = find_relation_column(inner, "", ae.column);
            if (!mc)
            {
                error = "correlated subquery measure '" + ae.column
                      + "' not found in inner relation";
                return;
            }
            measure = *mc;
        }
        agg_pks.push_back(pk);
        agg_measures.push_back(std::move(measure));
    }

    // 1. Per-key aggregate over the inner; group-end validity marks the single
    // valid row per key (a unique build for the broadcast join).
    LoweredStep gs;
    gs.op = PhysicalOp::kOrqGroupAggregate;
    gs.output = "csubg_v_" + std::to_string(idx++);
    gs.orqgroup_validity_input = inner.validity;  // empty => all valid
    const std::string gkey_out = "csubg_k_" + std::to_string(idx++);
    gs.orqgroup_key_inputs.push_back(*ikey);
    gs.orqgroup_key_outputs.push_back(gkey_out);
    std::vector<std::string> agg_outs;
    for (size_t a = 0; a < agg_pks.size(); ++a)
    {
        const std::string out = "csubg_a_" + std::to_string(idx++);
        gs.orqgroup_aggregate_kinds.push_back(agg_pks[a]);
        gs.orqgroup_aggregate_inputs.push_back(agg_measures[a]);
        gs.orqgroup_aggregate_outputs.push_back(out);
        agg_outs.push_back(out);
    }
    const std::string g_validity = gs.output;
    plan.steps.push_back(std::move(gs));

    // 2. Broadcast join: build = per-key aggregate, probe = outer relation.
    auto pkey = find_relation_column(rel, atom.subquery_corr_table,
                                     atom.subquery_corr_column);
    if (!pkey)
    {
        error = "correlation column '" + atom.subquery_corr_table + "."
              + atom.subquery_corr_column + "' not found in outer relation";
        return;
    }
    LoweredStep j;
    j.op = PhysicalOp::kOrqJoin;
    j.output = "csubj_v_" + std::to_string(idx++);
    j.orqjoin_left_key_inputs.push_back(gkey_out);
    j.orqjoin_right_key_inputs.push_back(*pkey);
    j.orqjoin_left_validity_input = g_validity;
    j.orqjoin_right_validity_input = rel.validity;
    j.orqjoin_row_bound = rel.row_bound;
    j.orqjoin_join_type = "inner";
    const std::string jkey_out = "csubj_k_" + std::to_string(idx++);
    j.orqjoin_key_outputs.push_back(jkey_out);
    std::vector<std::string> agg_bcasts;
    for (const std::string& out : agg_outs)
    {
        const std::string bc = "csubj_a_" + std::to_string(idx++);
        j.orqjoin_left_payload_inputs.push_back(out);
        j.orqjoin_left_payload_outputs.push_back(bc);
        agg_bcasts.push_back(bc);
    }
    std::map<std::pair<std::string, std::string>, std::string> new_columns;
    for (const auto& [tc, step] : rel.columns)
    {
        if (tc.first == atom.subquery_corr_table
            && tc.second == atom.subquery_corr_column)
        {
            new_columns[tc] = jkey_out;  // probe key returns as the join key
            continue;
        }
        const std::string out = "csubj_p_" + std::to_string(idx++);
        j.orqjoin_right_payload_inputs.push_back(step);
        j.orqjoin_right_payload_outputs.push_back(out);
        new_columns[tc] = out;
    }
    const std::string j_validity = j.output;
    plan.steps.push_back(std::move(j));

    rel.columns = std::move(new_columns);
    rel.validity = j_validity;  // matched AND probe-valid; row_bound unchanged

    // 3. Compare the outer column against the (row-aligned) broadcast
    // aggregate and fold the result into validity. Scale and AVG are evaluated
    // by multiplying the inequality through by strictly positive factors
    // (scale denominator, per-key COUNT), which preserves every comparison:
    //   col op (num/den) * (sum/cnt)   <=>   den*cnt*col op num*sum.
    // Unmatched rows carry garbage products but are already invalid.
    auto cmp_col = find_relation_column(rel, atom.table, atom.column);
    if (!cmp_col)
    {
        error = "predicate column '" + atom.table + "." + atom.column
              + "' not found after correlated subquery join";
        return;
    }

    auto emit_mul = [&](const std::string& a, const std::string& b)
    {
        LoweredStep m;
        m.op = PhysicalOp::kArithMul;
        m.output = "csubm_" + std::to_string(idx++);
        m.input = a;
        m.input_b = b;
        plan.steps.push_back(std::move(m));
        return plan.steps.back().output;
    };
    auto emit_const = [&](int64_t v)
    {
        // Literal broadcast marker (kScan with static_value, no table); the
        // element-wise arith ops expand it to the operand length.
        LoweredStep s;
        s.op = PhysicalOp::kScan;
        s.output = "csubl_" + std::to_string(idx++);
        s.static_value = v;
        plan.steps.push_back(std::move(s));
        return plan.steps.back().output;
    };

    std::string lhs = *cmp_col;
    if (atom.subquery_is_avg)
    {
        if (agg_bcasts.size() != 2)
        {
            error = "correlated AVG subquery subplan is malformed";
            return;
        }
        lhs = emit_mul(lhs, agg_bcasts[1]);  // * per-key COUNT
    }
    if (atom.subquery_scale_den != 1)
    {
        lhs = emit_mul(lhs, emit_const(atom.subquery_scale_den));
    }
    std::string rhs = agg_bcasts[0];  // SUM (avg) or the single aggregate
    if (atom.subquery_scale_num != 1)
    {
        rhs = emit_mul(rhs, emit_const(atom.subquery_scale_num));
    }

    std::string mask = emit_secret_compare_mask(plan.steps, lhs, rhs,
                                                atom.op, idx);
    and_into_relation_validity(plan.steps, rel, mask, idx);
}

// Apply a WHERE tree that contains correlated scalar-subquery atoms to a
// relation. Only a bare atom or a top-level AND is supported: ordinary
// conjuncts become masks against the CURRENT row layout first (the join
// re-keys columns), then each correlated atom transforms the relation.
void apply_correlated_predicate(LoweredPlan& plan,
                                const Catalog* catalog,
                                GeneralRelation& rel,
                                const SecPredicate& pred,
                                int& idx,
                                std::string& error)
{
    std::vector<const SecPredicate*> corr_atoms;
    std::vector<const SecPredicate*> others;
    if (pred.kind == SecPredKind::kAtom)
    {
        corr_atoms.push_back(&pred);
    }
    else if (pred.kind == SecPredKind::kAnd)
    {
        for (const auto& c : pred.children)
        {
            if (!c) continue;
            if (predicate_has_correlated_subquery(*c))
            {
                if (c->kind != SecPredKind::kAtom)
                {
                    error = "correlated scalar subquery must be a top-level "
                            "AND conjunct of the WHERE";
                    return;
                }
                corr_atoms.push_back(c.get());
            }
            else
            {
                others.push_back(c.get());
            }
        }
    }
    else
    {
        error = "correlated scalar subquery is not supported under OR / NOT";
        return;
    }

    for (const auto* o : others)
    {
        std::string mask =
            emit_relation_predicate_steps(plan, catalog, rel, *o, idx, error);
        if (!error.empty()) return;
        and_into_relation_validity(plan.steps, rel, mask, idx);
    }
    for (const auto* a : corr_atoms)
    {
        apply_correlated_subquery_atom(plan, catalog, rel, *a, idx, error);
        if (!error.empty()) return;
    }
}

// Emit an ORQ-style PK-FK inner join (`kOrqJoin`). The unique/primary-key side
// becomes the operator's left (build) side; the FK side is the right (probe)
// side and the public output bound is the FK side's row bound. Many-to-many
// joins (no PK side) are rejected on the ORQ route.
GeneralRelation lower_orq_join_relation(const SecJoin& n,
                                        GeneralRelation left,
                                        GeneralRelation right,
                                        const Catalog* catalog,
                                        LoweredPlan& plan,
                                        int& idx,
                                        std::string& error)
{
    const bool is_semi = (n.kind == SecJoinKind::kSemi
                          || n.kind == SecJoinKind::kAnti);
    const bool is_left_outer = (n.kind == SecJoinKind::kLeftOuter);

    // The join-key tables are binding identities (aliases); primary-key flags
    // live in the catalog under physical names. Resolve through the physical
    // fields recorded by the IR builder, falling back to the identity when the
    // IR was built by hand (no aliasing) so the two coincide.
    const std::string& left_phys = n.left_physical_table.empty()
                                        ? n.left_table : n.left_physical_table;
    const std::string& right_phys = n.right_physical_table.empty()
                                        ? n.right_table : n.right_physical_table;

    // The IR fixes build = edge.left, probe = edge.right for semi/anti/left
    // outer. Semi/anti are existence tests so the build need not be unique.
    // LEFT JOIN keeps every probe row exactly once, so its build (the optional
    // right-SQL operand) must be unique. Inner joins require some PK side.
    // An earlier join can have repeated the rows of a table; its primary key is
    // then no longer unique.
    auto is_unique = [](const GeneralRelation& rel, const std::string& table)
    {
        return rel.row_table == table;
    };
    bool left_is_pk = false;
    bool right_is_pk = false;
    if (is_semi)
    {
        left_is_pk = true;
    }
    else if (is_left_outer)
    {
        if (!relation_column_is_pk(catalog, left_phys, n.left_column)
            || !is_unique(left, n.left_table))
        {
            error = "orq route LEFT JOIN requires the optional (right-hand) "
                    "table's join key to be a primary key (join on "
                  + n.left_table + "." + n.left_column + ")";
            return left;
        }
        left_is_pk = true;
    }
    else
    {
        left_is_pk = relation_column_is_pk(catalog, left_phys, n.left_column)
                  && is_unique(left, n.left_table);
        right_is_pk = relation_column_is_pk(catalog, right_phys, n.right_column)
                   && is_unique(right, n.right_table);
        if (!left_is_pk && !right_is_pk)
        {
            const bool repeated = relation_column_is_pk(catalog, left_phys, n.left_column)
                || relation_column_is_pk(catalog, right_phys, n.right_column);
            error = std::string("orq route requires a primary-key join side; ")
                  + (repeated ? "two tables joined to the same key of a third"
                              : "many-to-many joins")
                  + " are not supported (join on " + n.left_table + "."
                  + n.left_column + " = " + n.right_table + "." + n.right_column
                  + ")";
            return left;
        }
    }

    // Bind (build side, probe side) and their key column locations. For semi/
    // anti, build is always the left (subquery) side.
    GeneralRelation& pk = left_is_pk ? left : right;
    GeneralRelation& fk = left_is_pk ? right : left;
    const std::string& pk_table = left_is_pk ? n.left_table : n.right_table;
    const std::string& pk_column = left_is_pk ? n.left_column : n.right_column;
    const std::string& fk_table = left_is_pk ? n.right_table : n.left_table;
    const std::string& fk_column = left_is_pk ? n.right_column : n.left_column;

    auto pk_key = find_relation_column(pk, pk_table, pk_column);
    auto fk_key = find_relation_column(fk, fk_table, fk_column);
    if (!pk_key || !fk_key)
    {
        error = "join key not found in general relation";
        return left;
    }

    // The join's oblivious sort takes at most 62-bit keys; reject wider join
    // keys here instead of hitting the operator precondition at runtime.
    const IrColumn* pk_meta = find_relation_meta(pk, pk_table, pk_column);
    const IrColumn* fk_meta = find_relation_meta(fk, fk_table, fk_column);
    if ((pk_meta && pk_meta->bit_width > 62)
        || (fk_meta && fk_meta->bit_width > 62))
    {
        error = "join key " + pk_table + "." + pk_column + " = " + fk_table
              + "." + fk_column
              + " exceeds the oblivious sort limit of 62 bits";
        return left;
    }

    LoweredStep s;
    s.op = PhysicalOp::kOrqJoin;
    s.output = "orqjoin_v_" + std::to_string(idx++);
    s.orqjoin_left_key_inputs.push_back(*pk_key);
    s.orqjoin_right_key_inputs.push_back(*fk_key);
    s.orqjoin_left_validity_input = pk.validity;
    s.orqjoin_right_validity_input = fk.validity;
    s.orqjoin_row_bound = fk.row_bound;
    s.orqjoin_join_type = (n.kind == SecJoinKind::kSemi) ? "semi"
                        : (n.kind == SecJoinKind::kAnti) ? "anti"
                        : (n.kind == SecJoinKind::kLeftOuter) ? "left_outer"
                                                              : "inner";

    GeneralRelation out;
    out.validity = s.output;
    out.row_bound = fk.row_bound;
    out.row_table = fk.row_table;

    // Shared join key: one physical output column referenced under both the PK
    // and FK logical names (they are equal post-join).
    const std::string key_out = "orqjoin_k_" + std::to_string(idx++);
    s.orqjoin_key_outputs.push_back(key_out);
    out.columns[{pk_table, pk_column}] = key_out;
    out.metadata[{pk_table, pk_column}] = pk.metadata.at({pk_table, pk_column});
    out.columns[{fk_table, fk_column}] = key_out;
    out.metadata[{fk_table, fk_column}] = fk.metadata.at({fk_table, fk_column});

    // Semi/anti emit only probe (outer) rows as an existence test, so the build
    // side's payload columns are dropped (they are never referenced downstream).
    if (!is_semi)
    {
        for (const auto& [key, step] : pk.columns)
        {
            if (key.first == pk_table && key.second == pk_column) continue;
            const std::string out_name = "orqjoin_l_" + key.first + "_"
                + key.second + "_" + std::to_string(idx++);
            s.orqjoin_left_payload_inputs.push_back(step);
            s.orqjoin_left_payload_outputs.push_back(out_name);
            out.columns[key] = out_name;
            out.metadata[key] = pk.metadata.at(key);
        }
    }
    for (const auto& [key, step] : fk.columns)
    {
        if (key.first == fk_table && key.second == fk_column) continue;
        const std::string out_name = "orqjoin_r_" + key.first + "_"
            + key.second + "_" + std::to_string(idx++);
        s.orqjoin_right_payload_inputs.push_back(step);
        s.orqjoin_right_payload_outputs.push_back(out_name);
        out.columns[key] = out_name;
        out.metadata[key] = fk.metadata.at(key);
    }

    plan.steps.push_back(std::move(s));
    return out;
}

/// One side of a candidate index-bucketed join: the filter chain over a base
/// scan plus an auxiliary sorted by that side's join key — a dp_range_tree, a
/// flat special_index on the join key, or a lex_composite whose LEADING column
/// is the join key (its payload is join-key-major, so every key range is one
/// contiguous window, the same per-bucket shape dp_range_tree yields).
/// Exactly one of dpd / lexd / ssd is set.
struct BucketJoinSide
{
    const SecScan* scan = nullptr;
    std::vector<const SecFilter*> filters; // outermost first
    /// Residual predicate trees (OR / NOT units): they contract no probe
    /// window, and are replayed as oblivious masks after each per-bucket
    /// gather — correctness never depends on them being index-readable.
    std::vector<const SecFilterTree*> tree_filters;
    /// Owns SecFilters synthesized from AND-of-atom predicate trees so
    /// `filters` can point at them (deque: stable element addresses).
    std::deque<SecFilter> atom_storage;
    std::string physical_table;
    const AuxEntry* aux = nullptr;
    // A flat (special_index) side has the dp_range_tree geometry:
    // single-attribute bins of bin_width over the declared domain.
    const DpRangeTreeDescriptor* dpd = nullptr;
    const HilbertDescriptor* lexd = nullptr;
    const SpecialIndexDescriptor* ssd = nullptr;
};

/// True when every atom under `p` is a plain literal comparison on `table`'s
/// own columns — the precondition for replaying the tree as a per-bucket
/// mask. Subquery atoms transform the relation instead of masking it, and a
/// cross-table atom cannot resolve inside a single-side gather.
bool predicate_is_local_mask(const SecPredicate& p, const std::string& table)
{
    if (p.kind == SecPredKind::kAtom)
    {
        return p.subquery == nullptr && p.table == table;
    }
    for (const auto& c : p.children)
    {
        if (!c || !predicate_is_local_mask(*c, table)) return false;
    }
    return true;
}

[[nodiscard]] bool predicate_is_and_of_atoms(const SecPredicate& p)
{
    if (p.kind == SecPredKind::kAtom) return true;
    if (p.kind != SecPredKind::kAnd) return false;
    for (const auto& c : p.children)
    {
        if (!c || !predicate_is_and_of_atoms(*c)) return false;
    }
    return true;
}

/// Flatten an AND-of-atoms tree into synthesized SecFilters so its atoms
/// contract probe windows exactly like a plain SecFilter chain (the non-flat
/// WHERE path emits every per-table conjunct as a SecFilterTree, single
/// atoms included).
void fold_predicate_atoms(const SecPredicate& p, BucketJoinSide& out)
{
    if (p.kind == SecPredKind::kAtom)
    {
        out.atom_storage.push_back({nullptr, p.column, p.op, p.literal});
        out.filters.push_back(&out.atom_storage.back());
        return;
    }
    for (const auto& c : p.children)
    {
        fold_predicate_atoms(*c, out);
    }
}

/// Decompose a join child into (filter chain, base scan) and find a
/// join-key-sorted auxiliary (dp_range_tree keyed by `join_column`, or
/// lex_composite leading with it) whose payload covers every scan column.
/// Returns false when the child shape or the catalog cannot support
/// bucketing.
bool resolve_bucket_join_side(const SecIrNode& child,
                              const std::string& join_column,
                              const Catalog* catalog,
                              BucketJoinSide& out)
{
    // The flat WHERE path emits SecFilter chains; the non-flat path emits one
    // SecFilterTree per per-table conjunct unit (single atoms included), so
    // the chain interleaves both node kinds. Trees are classified once the
    // base scan (binding table) is known: AND-of-atom units fold into
    // `filters`, OR / NOT units stay residual masks, and any non-local unit
    // rejects the rewrite.
    const SecIrNode* cur = &child;
    std::vector<const SecFilterTree*> trees;
    for (;;)
    {
        if (const auto* f = std::get_if<SecFilter>(cur))
        {
            out.filters.push_back(f);
            cur = f->child.get();
        }
        else if (const auto* ft = std::get_if<SecFilterTree>(cur))
        {
            if (ft->predicate == nullptr) return false;
            trees.push_back(ft);
            cur = ft->child.get();
        }
        else
        {
            break;
        }
    }
    out.scan = std::get_if<SecScan>(cur);
    if (out.scan == nullptr || catalog == nullptr) return false;
    for (const SecFilterTree* ft : trees)
    {
        if (!predicate_is_local_mask(*ft->predicate, out.scan->table))
        {
            return false;
        }
        if (predicate_is_and_of_atoms(*ft->predicate))
        {
            fold_predicate_atoms(*ft->predicate, out);
        }
        else
        {
            out.tree_filters.push_back(ft);
        }
    }
    out.physical_table = out.scan->physical_table.empty()
                             ? out.scan->table : out.scan->physical_table;

    for (const AuxEntry* aux :
         catalog->find_auxiliaries_for_table(out.physical_table))
    {
        const DpRangeTreeDescriptor* dpd = nullptr;
        const HilbertDescriptor* lexd = nullptr;
        const SpecialIndexDescriptor* ssd = nullptr;
        if (aux->kind == IndexKind::kDpRangeTree)
        {
            if (aux->base_column != join_column) continue;
            dpd = std::get_if<DpRangeTreeDescriptor>(&aux->descriptor);
            if (dpd == nullptr) continue;
        }
        else if (aux->kind == IndexKind::kSpecialIndex)
        {
            // SPECIAL's flat index on the join key: its per-bin CFC
            // windows are lossless and touch, so a bucket's key range reads
            // one window covering the bucket's bins, like dp_range_tree.
            if (aux->base_column != join_column) continue;
            ssd = std::get_if<SpecialIndexDescriptor>(&aux->descriptor);
            if (ssd == nullptr) continue;
        }
        else if (aux->kind == IndexKind::kLexComposite
                 || aux->kind == IndexKind::kHilbert)
        {
            // Both multi-dimensional kinds carry a HilbertDescriptor and share
            // the probe_hilbert cut/merge planner, so a bucket's key-band probe
            // (leading dim pinned to the bucket range, trailing dims from side
            // filters) works for either linearization. Requiring the join key
            // to be the leading ordered column keeps the domain/grid geometry
            // below -- which reads ordered_*[0] and hilbert_bits -- aligned
            // with the bucketed dimension. lex keeps that band contiguous (one
            // window per bucket); hilbert's bit-interleaving shatters it and
            // the cut/merge planner re-stitches the fragments into a looser
            // (but still lossless) superset, and the plan family's price
            // minimum decides whether the extra window rows still beat the
            // plain join.
            lexd = std::get_if<HilbertDescriptor>(&aux->descriptor);
            if (lexd == nullptr || lexd->ordered_columns.empty()
                || lexd->ordered_columns[0] != join_column)
            {
                continue;
            }
        }
        else
        {
            continue;
        }
        auto has_column = [&](const std::string& name)
        {
            for (const auto& cm : aux->columns)
            {
                if (cm.name == name) return true;
            }
            return false;
        };
        bool covered = true;
        for (const auto& col : out.scan->columns)
        {
            covered = covered && has_column(col.name);
        }
        if (!covered) continue;
        out.aux = aux;
        out.dpd = dpd;
        out.lexd = lexd;
        out.ssd = ssd;
        return true;
    }
    return false;
}

/// Compiled-in sort constant (a fallback; see lowering.h).
constexpr double kDefaultSortCostRatio = 4.3;

/// Process-default sort constant (see lowering.h): price of one sorted
/// row-unit in row-wise secure ops, c_q / c_row of the calibrated cost model.
/// It prices the plan choices of every lowering that runs without a
/// PlannerCostScope, i.e. the MPC service.
///
/// Set PRIVDEX_SORT_COST_RATIO to c_q / c_row of the advisor's parameter file, so
/// that the service and the advisor's what-if price with one cost model. Read once,
/// at static-init time; set_bucket_join_sort_cost_ratio overrides it.
double g_bucket_join_sort_cost_ratio = []() -> double
{
    const char* v = std::getenv("PRIVDEX_SORT_COST_RATIO");
    if (v == nullptr) return kDefaultSortCostRatio;
    char* end = nullptr;
    const double ratio = std::strtod(v, &end);
    if (end == v || *end != '\0' || !std::isfinite(ratio) || ratio <= 0.0)
    {
        std::cerr << "[planner] PRIVDEX_SORT_COST_RATIO=\"" << v
                  << "\" is not a finite positive number; keeping the compiled"
                     " default " << kDefaultSortCostRatio
                  << " (expected c_q / c_row of the calibrated cost model,"
                     " e.g. 2.889)\n";
        return kDefaultSortCostRatio;
    }
    return ratio;
}();

/// Degree-compaction constant (see lowering.h): price of rank-route
/// compacting one row in row-wise secure ops, c_compact / c_row of the
/// advisor cost model, with the same precedence as the sort constant. Set
/// PRIVDEX_COMPACT_COST_RATIO together with PRIVDEX_SORT_COST_RATIO (the paper's
/// experiments: 4.85 and 2.889).
constexpr double kDefaultCompactCostRatio = 41.0;
double g_degree_compact_cost_ratio = []() -> double
{
    const char* v = std::getenv("PRIVDEX_COMPACT_COST_RATIO");
    if (v == nullptr) return kDefaultCompactCostRatio;
    char* end = nullptr;
    const double ratio = std::strtod(v, &end);
    if (end == v || *end != '\0' || !std::isfinite(ratio) || ratio <= 0.0)
    {
        std::cerr << "[planner] PRIVDEX_COMPACT_COST_RATIO=\"" << v
                  << "\" is not a finite positive number; keeping the compiled"
                     " default " << kDefaultCompactCostRatio
                  << " (expected c_compact / c_row of the calibrated cost"
                     " model, e.g. 4.85)\n";
        return kDefaultCompactCostRatio;
    }
    return ratio;
}();

/// The cost model lowering prices its plan choices with on this thread: the
/// PlannerCostScope's when one is open, else the process defaults. c_pair is
/// NaN in the defaults: the service plans on the orq route, which never emits
/// the pairing join, and a NaN makes any price that would need it fail loudly.
PlanCostModel active_cost_model()
{
    if (tl_cost_model != nullptr) return *tl_cost_model;
    PlanCostModel model;
    model.c_pair = std::numeric_limits<double>::quiet_NaN();
    model.c_row = 1.0;
    model.c_q = g_bucket_join_sort_cost_ratio;
    model.c_compact = g_degree_compact_cost_ratio;
    return model;
}

/// Sort price in row-op units under the thread's cost model: ratio * n *
/// log2(n), the SAME smooth formula price_lowered_plan uses, so the
/// degree-compaction gate's compact-vs-keep choice is a pointwise min of the
/// prices the what-if assigns the two shapes. The formula is smooth in n (the
/// paper's property (iv)).
double bucket_sort_cost(int64_t n)
{
    if (n <= 1) return 0.0;
    const double nd = static_cast<double>(n);
    const PlanCostModel model = active_cost_model();
    return (model.c_q / model.c_row) * nd * std::log2(nd);
}

/// Index-bucketed inner equi-join: both sides carry auxiliaries sorted by the
/// join key (see BucketJoinSide), so the planner can cut the key domain into K
/// public value ranges, probe each side's one-sided bound trees per range, and
/// join each (left window, right window) pair independently with the existing
/// sec_orq_join, concatenating per-bucket outputs. Windows are lossless
/// over-approximations and may overlap across buckets; a public key-range mask
/// on the PK side keeps every matching pair in exactly one bucket. Leakage:
/// bucket boundaries are public domain grid points and window offsets/sizes
/// derive from the already-released noisy trees -- the same release an index
/// scan reads.
///
/// Lowers the member of the bucket-join plan family that the driver in
/// lower_ir asks for at this site. Returns nullopt (with no error) when the
/// shape or catalog rules the rewrite out, when the plain member is asked
/// for, or when the requested K has no runnable grid; the normal join path
/// then runs.
std::optional<GeneralRelation> try_lower_bucketed_general_join(
    const SecJoin& n,
    LoweredPlan& plan,
    int& idx,
    const Catalog* catalog,
    std::string& error)
{
    if (n.kind != SecJoinKind::kInner) return std::nullopt;

    BucketJoinSide left_side;
    BucketJoinSide right_side;
    if (!resolve_bucket_join_side(*n.left_child, n.left_column, catalog,
                                  left_side)
        || !resolve_bucket_join_side(*n.right_child, n.right_column, catalog,
                                     right_side))
    {
        return std::nullopt;
    }

    // sec_orq_join needs one unique (PK) build side, same as the normal path.
    const bool left_is_pk =
        relation_column_is_pk(catalog, left_side.physical_table, n.left_column);
    const bool right_is_pk = relation_column_is_pk(
        catalog, right_side.physical_table, n.right_column);
    if (!left_is_pk && !right_is_pk) return std::nullopt;

    BucketJoinSide& pk = left_is_pk ? left_side : right_side;
    BucketJoinSide& fk = left_is_pk ? right_side : left_side;
    const std::string& pk_table = left_is_pk ? n.left_table : n.right_table;
    const std::string& pk_column = left_is_pk ? n.left_column : n.right_column;
    const std::string& fk_table = left_is_pk ? n.right_table : n.left_table;
    const std::string& fk_column = left_is_pk ? n.right_column : n.left_column;

    // Join keys can only match inside the intersection of the two indexed
    // domains (each descriptor's grid covers all values in its table). For a
    // lex side the join-key grid is dimension 0: 2^hilbert_bits bins of
    // ordered_bin_widths[0] from ordered_domain_min[0] (the power-of-two
    // padding tail only adds empty cells, which is lossless here).
    auto side_domain_min = [](const BucketJoinSide& s)
    {
        if (s.ssd) return s.ssd->domain_min;
        return s.dpd ? s.dpd->domain_min : s.lexd->ordered_domain_min[0];
    };
    auto side_grid_hi = [](const BucketJoinSide& s)
    {
        if (s.ssd)
        {
            return s.ssd->domain_min + s.ssd->num_bins * s.ssd->bin_width - 1;
        }
        if (s.dpd)
        {
            return s.dpd->domain_min + s.dpd->num_bins * s.dpd->bin_width - 1;
        }
        const int64_t side_bins = int64_t{1} << s.lexd->hilbert_bits;
        return s.lexd->ordered_domain_min[0]
               + side_bins * s.lexd->ordered_bin_widths[0] - 1;
    };
    const int64_t lo0 = std::max(side_domain_min(pk), side_domain_min(fk));
    const int64_t hi0 = std::min(side_grid_hi(pk), side_grid_hi(fk));
    if (lo0 > hi0) return std::nullopt;

    // The 62-bit sort guard, mirrored from the normal orq join path.
    for (const auto& col : pk.scan->columns)
    {
        if (col.name == pk_column && col.bit_width > 62) return std::nullopt;
    }
    for (const auto& col : fk.scan->columns)
    {
        if (col.name == fk_column && col.bit_width > 62) return std::nullopt;
    }

    // Bucket-join plan family. Every precondition above reads only the
    // query, the catalog and the design's public geometry, so the runnable
    // plans at this join form a public family: the plain join, and the
    // bucketed join over a public K-bucket grid of the key domain for each K
    // the driver in lower_ir enumerates. This function lowers exactly the
    // member the driver asks for at this site and compares no cost; the driver
    // lowers every member and keeps the cheapest under price_lowered_plan, the
    // pricer the what-if uses, so the what-if cost of a query is a minimum of
    // priced plans (the paper's property (ii), cost-based plan choice).
    const int64_t want = bucket_family_next_site_choice();
    AuxiliaryRewriteEntry rw;
    rw.dim_table = fk_table;
    rw.dim_column = fk_column;
    rw.auxiliary_name = pk.aux->name + "+" + fk.aux->name;
    rw.kind = "bucket_join";
    if (want <= 0)
    {
        rw.applied = false;
        rw.reason = "plain member"; // the driver writes the family summary
        plan.auxiliary_rewrites.push_back(std::move(rw));
        return std::nullopt;
    }

    struct Bucket
    {
        int64_t lo = 0;
        int64_t hi = 0; // inclusive
        std::vector<IndexWindow> pk_windows;
        std::vector<IndexWindow> fk_windows;
        int64_t pk_rows = 0;
        int64_t fk_rows = 0;
    };
    auto window_rows = [](const std::vector<IndexWindow>& ws)
    {
        int64_t total = 0;
        for (const auto& [off, size] : ws)
        {
            (void)off;
            total += size;
        }
        return total;
    };

    // Per-bucket window probe. dp_range_tree: canonical range decomposition.
    // lex_composite: the bucket range constrains the leading (join-key)
    // dimension — one contiguous window — and the side's own range filters on
    // TRAILING indexed columns tighten it further (the K x F sub-box); rows
    // they exclude would be masked out by the replayed filters anyway, so the
    // window stays a lossless superset of the bucket's surviving rows.
    auto side_probe_range = [](const BucketJoinSide& s, int64_t lo,
                               int64_t hi) -> std::vector<IndexWindow>
    {
        if (s.ssd)
        {
            auto windows = probe_special_index_range(*s.ssd, lo, hi);
            if (s.ssd->expectation_mode && s.ssd->forced_window_rows < 0)
            {
                // What-if flat windows are capped at the public row count N: a
                // priced size is the smaller of N and the count of the window's
                // own bins plus the public pad, so the window stays local.
                for (auto& [off, size] : windows)
                {
                    (void)off;
                    size = std::min(size, s.aux->row_count);
                }
            }
            return windows;
        }
        if (s.dpd)
        {
            return probe_dp_range_tree_range(*s.dpd, lo, hi);
        }
        const auto& cols = s.lexd->ordered_columns;
        std::vector<CombinedRange> cr(cols.size());
        for (const auto* f : s.filters)
        {
            for (size_t j = 1; j < cols.size(); ++j)
            {
                if (cols[j] != f->column) continue;
                if (!add_range_constraint(cr[j], f->op, f->literal))
                {
                    return {}; // contradictory side filter: no rows survive
                }
                break;
            }
        }
        std::vector<HilbertColumnRange> ord(cols.size());
        ord[0] = {true, lo, hi};
        for (size_t j = 1; j < cols.size(); ++j)
        {
            ord[j] = {cr[j].constrained, cr[j].lo, cr[j].hi};
        }
        return probe_hilbert(*s.lexd, ord, env_scan_planner_policy());
    };

    // Expectation-mode (what-if) windows: a bucket is dropped only when a
    // side's window LIST is empty, which the public geometry decides (a
    // contradictory trailing filter, a box outside the grid). A window whose
    // priced size is zero still runs, so whether K is feasible never depends
    // on counts. Runtime windows come from the released noisy trees and are
    // clipped to the payload (an out-of-range window aborts sec_index_gather);
    // dropping an empty one there is post-processing of the release.
    const int64_t span = hi0 - lo0 + 1;
    const int64_t width = (span + want - 1) / want;
    const int64_t grid_buckets = std::min(want, (span + width - 1) / width);

    // Family restriction: a bucket narrower than a side's leading bin
    // re-reads that whole bin window in every bucket it overlaps (no fewer
    // rows, more sorts and pads), and a one-row change then moves that many
    // windows, which the sensitivity must cover. Such members are left out of
    // the family by a public rule (K, the key span, the descriptors' bin
    // widths), so one bin lies in at most two bucket windows.
    auto leading_bin_width = [](const BucketJoinSide& side) -> int64_t
    {
        if (side.ssd) return side.ssd->bin_width;
        return side.dpd ? side.dpd->bin_width : side.lexd->ordered_bin_widths[0];
    };
    const int64_t coarsest_bin = std::max(leading_bin_width(pk), leading_bin_width(fk));
    if (want > 1 && width < coarsest_bin)
    {
        tl_bucket_family.infeasible = true;
        rw.applied = false;
        rw.reason = "bucketed member K=" + std::to_string(want) + " is finer than a leading bin"
                    " (bucket width " + std::to_string(width) + " < bin width "
                    + std::to_string(coarsest_bin) + ")";
        plan.auxiliary_rewrites.push_back(std::move(rw));
        return std::nullopt;
    }
    if (want > 1 && (span + want / 2 - 1) / (want / 2) == width)
    {
        // On a key span this short, K and K/2 cut the same grid: the member
        // is a duplicate of K/2 (same plan, same price), so the family skips
        // it rather than lowering and pricing it twice. Public: span and K.
        tl_bucket_family.infeasible = true;
        rw.applied = false;
        rw.reason = "bucketed member K=" + std::to_string(want) + " duplicates K="
                    + std::to_string(want / 2) + " on a " + std::to_string(span)
                    + "-value key span";
        plan.auxiliary_rewrites.push_back(std::move(rw));
        return std::nullopt;
    }

    // Sensitivity helper (forced windows, WhatIf::delta_bound): every probe of
    // a forced auxiliary returns [0, forced_window_rows) whatever the bucket
    // range, so all bucket windows of a side are identical. A one-row
    // neighbour changes only the windows of the buckets its join-key bin
    // overlaps, so the probe step (forced_probe_delta) is kept on that many
    // windows -- the side's worst-case multiplicity on this grid -- and the
    // other windows are priced at the base size. Hilbert reads through curve
    // gaps that can leave the bucket's leading range, so any of its windows
    // may hold the row: all keep the step.
    auto forced_step_windows = [&](const BucketJoinSide& side) -> int64_t
    {
        if (side.aux->kind == IndexKind::kHilbert) return grid_buckets;
        const int64_t bin_min = side.ssd   ? side.ssd->domain_min
                                : side.dpd ? side.dpd->domain_min
                                           : side.lexd->ordered_domain_min[0];
        const int64_t bin_width = side.ssd   ? side.ssd->bin_width
                                  : side.dpd ? side.dpd->bin_width
                                             : side.lexd->ordered_bin_widths[0];
        const int64_t bins = side.ssd   ? side.ssd->num_bins
                             : side.dpd ? side.dpd->num_bins
                                        : (int64_t{1} << side.lexd->hilbert_bits);
        if (bin_width <= 0) return grid_buckets;
        int64_t worst = 1;
        const int64_t first = std::max<int64_t>(0, (lo0 - bin_min) / bin_width);
        const int64_t last = std::min<int64_t>(bins - 1, (hi0 - bin_min) / bin_width);
        for (int64_t j = first; j <= last; ++j)
        {
            const int64_t bin_lo = std::max(lo0, bin_min + j * bin_width);
            const int64_t bin_hi = std::min(hi0, bin_min + (j + 1) * bin_width - 1);
            if (bin_lo > bin_hi) continue;
            worst = std::max(worst, (bin_hi - lo0) / width - (bin_lo - lo0) / width + 1);
        }
        return std::min(worst, grid_buckets);
    };
    auto forced_probe_delta_of = [](const BucketJoinSide& side) -> int64_t
    {
        if (side.ssd)
        {
            return side.ssd->forced_window_rows >= 0 ? side.ssd->forced_probe_delta : 0;
        }
        if (side.dpd)
        {
            return side.dpd->forced_window_rows >= 0 ? side.dpd->forced_probe_delta : 0;
        }
        return side.lexd->forced_window_rows >= 0 ? side.lexd->forced_probe_delta : 0;
    };
    const int64_t pk_step = forced_probe_delta_of(pk);
    const int64_t fk_step = forced_probe_delta_of(fk);
    const int64_t pk_step_windows = pk_step != 0 ? forced_step_windows(pk) : grid_buckets;
    const int64_t fk_step_windows = fk_step != 0 ? forced_step_windows(fk) : grid_buckets;
    auto drop_forced_step = [](std::vector<IndexWindow>& ws, int64_t step)
    {
        for (auto& [off, size] : ws)
        {
            (void)off;
            size = std::max<int64_t>(0, size - step);
        }
    };

    std::vector<Bucket> buckets;
    for (int64_t b = 0; b < want; ++b)
    {
        Bucket bk;
        bk.lo = lo0 + b * width;
        if (bk.lo > hi0) break;
        bk.hi = std::min(hi0, bk.lo + width - 1);
        bk.pk_windows = side_probe_range(pk, bk.lo, bk.hi);
        if (pk_step != 0 && b >= pk_step_windows) drop_forced_step(bk.pk_windows, pk_step);
        if (!aux_is_expectation_mode(*pk.aux))
        {
            bk.pk_windows = clip_index_windows_to_row_count(
                bk.pk_windows, pk.aux->row_count);
        }
        bk.fk_windows = side_probe_range(fk, bk.lo, bk.hi);
        if (fk_step != 0 && b >= fk_step_windows) drop_forced_step(bk.fk_windows, fk_step);
        if (!aux_is_expectation_mode(*fk.aux))
        {
            bk.fk_windows = clip_index_windows_to_row_count(
                bk.fk_windows, fk.aux->row_count);
        }
        bk.pk_rows = window_rows(bk.pk_windows);
        bk.fk_rows = window_rows(bk.fk_windows);
        const bool expectation =
            aux_is_expectation_mode(*pk.aux) && aux_is_expectation_mode(*fk.aux);
        const bool empty = expectation
            ? (bk.pk_windows.empty() || bk.fk_windows.empty())
            : (bk.pk_rows == 0 || bk.fk_rows == 0);
        // No key in this range on one side means no pair can match.
        if (empty) continue;
        buckets.push_back(std::move(bk));
    }
    if (buckets.empty())
    {
        tl_bucket_family.infeasible = true;
        rw.applied = false;
        rw.reason = "no bucket grid produced non-empty window pairs at K="
                    + std::to_string(want);
        plan.auxiliary_rewrites.push_back(std::move(rw));
        return std::nullopt;
    }
    rw.applied = true;
    rw.reason = "bucketed member K=" + std::to_string(want) + ": "
                + std::to_string(buckets.size()) + " buckets";
    plan.auxiliary_rewrites.push_back(std::move(rw));

    // ---- Emission. Per bucket: gather both windows, replay side filters as
    // masks, add the PK-side bucket-range mask, join, and collect outputs.
    struct SidePlan
    {
        BucketJoinSide* side;
        const std::string* table;   // binding identity
        const std::string* column;  // join column
    };
    const SidePlan pk_plan{&pk, &pk_table, &pk_column};
    const SidePlan fk_plan{&fk, &fk_table, &fk_column};

    // Gather one side of one bucket into a temporary relation with the side's
    // filters (and, for the PK side, the bucket-range mask) applied.
    auto lower_bucket_side = [&](const SidePlan& sp,
                                 const std::vector<IndexWindow>& windows,
                                 int64_t rows,
                                 const Bucket* range_mask) -> GeneralRelation
    {
        GeneralRelation rel;
        LoweredStep ig;
        ig.op = PhysicalOp::kIndexGather;
        ig.table = sp.side->aux->base_table;
        ig.auxiliary_name = sp.side->aux->name;
        ig.windows = windows;
        for (const auto& col : sp.side->scan->columns)
        {
            const std::string out_name =
                "bjgather_" + col.name + "_" + std::to_string(idx++);
            ig.gather_columns.push_back(col.name);
            ig.gather_outputs.push_back(out_name);
            rel.columns[{sp.side->scan->table, col.name}] = out_name;
            IrColumn meta = col;
            meta.table = sp.side->scan->table;
            rel.metadata[{sp.side->scan->table, col.name}] = std::move(meta);
        }
        ig.output = ig.gather_outputs.front();
        rel.row_bound = rows;
        plan.steps.push_back(std::move(ig));

        for (const auto* filter : sp.side->filters)
        {
            auto input = find_relation_column(rel, "", filter->column);
            const IrColumn* meta = find_relation_meta(rel, "", filter->column);
            if (!input || !meta)
            {
                error = "bucket join: filter column '" + filter->column
                      + "' not found in gathered relation";
                return rel;
            }
            std::string mask = emit_filter_steps(
                plan.steps, *input, filter->op, filter->literal,
                meta->bit_width, idx);
            and_into_relation_validity(plan.steps, rel, mask, idx);
        }
        for (const auto* tree : sp.side->tree_filters)
        {
            std::string mask = emit_relation_predicate_steps(
                plan, catalog, rel, *tree->predicate, idx, error);
            if (!error.empty()) return rel;
            and_into_relation_validity(plan.steps, rel, mask, idx);
        }
        if (range_mask != nullptr)
        {
            auto key = find_relation_column(rel, "", *sp.column);
            const IrColumn* meta = find_relation_meta(rel, "", *sp.column);
            if (!key || !meta)
            {
                error = "bucket join: join key '" + *sp.column
                      + "' not found in gathered relation";
                return rel;
            }
            // key in [lo, hi]: windows are lossless over-approximations that
            // can overlap across buckets; this mask pins every matching pair
            // to the single bucket owning its key value.
            std::string ge = emit_filter_steps(plan.steps, *key,
                                               CompareOp::kGreaterEqual,
                                               range_mask->lo,
                                               meta->bit_width, idx);
            and_into_relation_validity(plan.steps, rel, ge, idx);
            std::string le = emit_filter_steps(plan.steps, *key,
                                               CompareOp::kLessEqual,
                                               range_mask->hi,
                                               meta->bit_width, idx);
            and_into_relation_validity(plan.steps, rel, le, idx);
        }
        return rel;
    };

    // Per-column concat parts, keyed like GeneralRelation columns. The key
    // column is shared under both logical names, so collect it once.
    std::vector<std::string> validity_parts;
    std::map<std::pair<std::string, std::string>, std::vector<std::string>>
        column_parts;
    int64_t total_bound = 0;

    int bucket_ordinal = 0;
    for (const Bucket& bk : buckets)
    {
        // Each bucket's chain (gathers, replayed masks, range mask, join) is
        // self-contained: stamp it so the executor may run buckets
        // concurrently. The concat steps after the loop stay sequential and
        // form the barrier.
        const size_t bucket_steps_begin = plan.steps.size();
        GeneralRelation pk_rel = lower_bucket_side(
            pk_plan, bk.pk_windows, bk.pk_rows, &bk);
        if (!error.empty()) return GeneralRelation{};
        GeneralRelation fk_rel = lower_bucket_side(
            fk_plan, bk.fk_windows, bk.fk_rows, nullptr);
        if (!error.empty()) return GeneralRelation{};

        auto pk_key = find_relation_column(pk_rel, pk_table, pk_column);
        auto fk_key = find_relation_column(fk_rel, fk_table, fk_column);

        LoweredStep s;
        s.op = PhysicalOp::kOrqJoin;
        s.output = "bjoin_v_" + std::to_string(idx++);
        s.orqjoin_left_key_inputs.push_back(*pk_key);
        s.orqjoin_right_key_inputs.push_back(*fk_key);
        s.orqjoin_left_validity_input = pk_rel.validity;
        s.orqjoin_right_validity_input = fk_rel.validity;
        s.orqjoin_row_bound = bk.fk_rows;
        s.orqjoin_join_type = "inner";
        validity_parts.push_back(s.output);
        total_bound += bk.fk_rows;

        const std::string key_out = "bjoin_k_" + std::to_string(idx++);
        s.orqjoin_key_outputs.push_back(key_out);
        column_parts[{pk_table, pk_column}].push_back(key_out);

        for (const auto& [key, step] : pk_rel.columns)
        {
            if (key.first == pk_table && key.second == pk_column) continue;
            const std::string out_name = "bjoin_l_" + key.first + "_"
                + key.second + "_" + std::to_string(idx++);
            s.orqjoin_left_payload_inputs.push_back(step);
            s.orqjoin_left_payload_outputs.push_back(out_name);
            column_parts[key].push_back(out_name);
        }
        for (const auto& [key, step] : fk_rel.columns)
        {
            if (key.first == fk_table && key.second == fk_column) continue;
            const std::string out_name = "bjoin_r_" + key.first + "_"
                + key.second + "_" + std::to_string(idx++);
            s.orqjoin_right_payload_inputs.push_back(step);
            s.orqjoin_right_payload_outputs.push_back(out_name);
            column_parts[key].push_back(out_name);
        }
        plan.steps.push_back(std::move(s));
        for (size_t si = bucket_steps_begin; si < plan.steps.size(); ++si)
        {
            plan.steps[si].bucket = bucket_ordinal;
        }
        ++bucket_ordinal;
    }

    auto emit_concat = [&](const std::vector<std::string>& parts)
    {
        LoweredStep c;
        c.op = PhysicalOp::kConcatBool;
        c.output = "bjcat_" + std::to_string(idx++);
        c.concat_inputs = parts;
        plan.steps.push_back(c);
        return c.output;
    };

    GeneralRelation out;
    out.row_bound = total_bound;
    out.row_table = fk_table;
    out.validity = emit_concat(validity_parts);
    for (const auto& [key, parts] : column_parts)
    {
        out.columns[key] = emit_concat(parts);
    }
    // The concatenated key column serves both logical names, and metadata
    // carries over from the scans.
    out.columns[{fk_table, fk_column}] = out.columns.at({pk_table, pk_column});
    for (const auto& col : pk.scan->columns)
    {
        IrColumn meta = col;
        meta.table = pk_table;
        out.metadata[{pk_table, col.name}] = std::move(meta);
    }
    for (const auto& col : fk.scan->columns)
    {
        IrColumn meta = col;
        meta.table = fk_table;
        out.metadata[{fk_table, col.name}] = std::move(meta);
    }
    return out;
}

GeneralRelation lower_general_relation(const SecIrNode& node,
                                       LoweredPlan& plan,
                                       int& idx,
                                       ExecutionRoute route,
                                       const Catalog* catalog,
                                       std::string& error)
{
    return std::visit([&](const auto& n) -> GeneralRelation
    {
        using T = std::decay_t<decltype(n)>;
        GeneralRelation rel;

        if constexpr (std::is_same_v<T, SecScan>)
        {
            rel.row_bound = n.row_count;
            rel.row_table = n.table;
            // `n.table` is the binding identity (alias) used to key columns so
            // self-join arms stay distinct; the scan step loads the physical
            // table (falling back to the identity when unset by hand-built IR).
            const std::string& phys =
                n.physical_table.empty() ? n.table : n.physical_table;
            for (const auto& col : n.columns)
            {
                std::string out = "scan_" + std::to_string(idx++);
                plan.steps.push_back(make_scan(out, phys, col.name));
                rel.columns[{n.table, col.name}] = out;
                IrColumn meta = col;
                meta.table = n.table;
                rel.metadata[{n.table, col.name}] = std::move(meta);
            }
            return rel;
        }
        else if constexpr (std::is_same_v<T, SecFilter>)
        {
            // Collect the whole SecFilter chain. When it bottoms at a scan,
            // the chain may ride a private index: gather the pruned scan
            // columns through the auxiliary's public windows and re-apply
            // every predicate as a secure mask (the probe over-approximates,
            // the masks keep SQL semantics exact). Handling the full chain
            // here (instead of one recursion step per filter) evaluates the
            // probe once against the complete filter set.
            std::vector<const SecFilter*> chain;
            const SecIrNode* cur_node = nullptr;
            {
                const SecFilter* f = &n;
                chain.push_back(f);
                cur_node = f->child.get();
                while (const auto* inner = std::get_if<SecFilter>(cur_node))
                {
                    chain.push_back(inner);
                    cur_node = inner->child.get();
                }
            }
            const SecScan* base_scan = std::get_if<SecScan>(cur_node);

            if (base_scan)
            {
                const std::string& phys = base_scan->physical_table.empty()
                    ? base_scan->table : base_scan->physical_table;
                std::vector<std::string> scan_cols;
                scan_cols.reserve(base_scan->columns.size());
                for (const auto& col : base_scan->columns)
                {
                    scan_cols.push_back(col.name);
                }
                const IndexScanProbe probe = probe_index_scan(
                    phys, chain, base_scan->row_count, scan_cols);
                if (probe.aux)
                {
                    AuxiliaryRewriteEntry rw;
                    rw.dim_table = base_scan->table;
                    rw.dim_column = join_column_names(probe.filter_columns);
                    rw.auxiliary_name = probe.aux->name;
                    rw.kind = index_kind_to_string(probe.aux->kind);
                    rw.applied = probe.gate_passes;
                    rw.reason = probe.reason;
                    plan.auxiliary_rewrites.push_back(std::move(rw));
                }
                if (probe.gate_passes)
                {
                    // Gather every live scan column in window order.
                    LoweredStep ig;
                    ig.op = PhysicalOp::kIndexGather;
                    ig.table = probe.aux->base_table;
                    ig.auxiliary_name = probe.aux->name;
                    ig.windows = probe.windows;
                    for (const auto& col : base_scan->columns)
                    {
                        const std::string out_name =
                            "ggather_" + col.name + "_" + std::to_string(idx++);
                        ig.gather_columns.push_back(col.name);
                        ig.gather_outputs.push_back(out_name);
                        rel.columns[{base_scan->table, col.name}] = out_name;
                        IrColumn meta = col;
                        meta.table = base_scan->table;
                        rel.metadata[{base_scan->table, col.name}] =
                            std::move(meta);
                    }
                    ig.output = ig.gather_outputs.front();
                    rel.row_bound = probe.total_window;
                    rel.row_table = base_scan->table;
                    plan.steps.push_back(std::move(ig));

                    for (const auto* filter : chain)
                    {
                        auto input =
                            find_relation_column(rel, "", filter->column);
                        const IrColumn* meta =
                            find_relation_meta(rel, "", filter->column);
                        if (!input || !meta)
                        {
                            error = "filter column '" + filter->column
                                  + "' not found in gathered relation";
                            return rel;
                        }
                        std::string mask = emit_filter_steps(
                            plan.steps, *input, filter->op, filter->literal,
                            meta->bit_width, idx);
                        and_into_relation_validity(plan.steps, rel, mask, idx);
                    }
                    return rel;
                }

                // No index (or gate rejected): plain scan, then every filter
                // in the chain as a mask. Lowering the chain here keeps the
                // probe from being re-evaluated per inner SecFilter.
                rel = lower_general_relation(*cur_node, plan, idx, route,
                                             catalog, error);
                if (!error.empty()) return rel;
                for (const auto* filter : chain)
                {
                    auto input = find_relation_column(rel, "", filter->column);
                    const IrColumn* meta =
                        find_relation_meta(rel, "", filter->column);
                    if (!input || !meta)
                    {
                        error = "filter column '" + filter->column
                              + "' not found in general relation";
                        return rel;
                    }
                    std::string mask = emit_filter_steps(
                        plan.steps, *input, filter->op, filter->literal,
                        meta->bit_width, idx);
                    and_into_relation_validity(plan.steps, rel, mask, idx);
                }
                return rel;
            }

            rel = lower_general_relation(*n.child, plan, idx, route, catalog,
                                         error);
            if (!error.empty()) return rel;
            auto input = find_relation_column(rel, "", n.column);
            const IrColumn* meta = find_relation_meta(rel, "", n.column);
            if (!input || !meta)
            {
                error = "filter column '" + n.column
                      + "' not found in general relation";
                return rel;
            }
            std::string mask = emit_filter_steps(
                plan.steps, *input, n.op, n.literal, meta->bit_width, idx);
            and_into_relation_validity(plan.steps, rel, mask, idx);
            return rel;
        }
        else if constexpr (std::is_same_v<T, SecFilterTree>)
        {
            rel = lower_general_relation(*n.child, plan, idx, route, catalog,
                                         error);
            if (!error.empty()) return rel;
            // Correlated scalar-subquery atoms transform the relation (per-key
            // aggregate + broadcast join) rather than producing a mask.
            if (n.predicate && predicate_has_correlated_subquery(*n.predicate))
            {
                apply_correlated_predicate(plan, catalog, rel, *n.predicate,
                                           idx, error);
                return rel;
            }
            std::string mask = emit_relation_predicate_steps(
                plan, catalog, rel, *n.predicate, idx, error);
            if (!error.empty()) return rel;
            and_into_relation_validity(plan.steps, rel, mask, idx);
            return rel;
        }
        else if constexpr (std::is_same_v<T, SecJoin>)
        {
            // Index-bucketed join: decided before the children lower, because
            // it replaces their scans with per-bucket window gathers.
            if (route == ExecutionRoute::kOrq)
            {
                auto bucketed = try_lower_bucketed_general_join(
                    n, plan, idx, catalog, error);
                if (!error.empty()) return GeneralRelation{};
                if (bucketed) return std::move(*bucketed);
            }

            GeneralRelation left = lower_general_relation(
                *n.left_child, plan, idx, route, catalog, error);
            if (!error.empty()) return left;
            GeneralRelation right = lower_general_relation(
                *n.right_child, plan, idx, route, catalog, error);
            if (!error.empty()) return left;

            if (route == ExecutionRoute::kOrq)
            {
                return lower_orq_join_relation(n, std::move(left),
                                               std::move(right), catalog, plan,
                                               idx, error);
            }

            // The pairwise join below keeps every matching pair.
            if (n.kind != SecJoinKind::kInner)
            {
                error = "outer joins, EXISTS and IN need the execution route orq (the default)";
                return left;
            }

            auto left_key = find_relation_column(left, n.left_table,
                                                 n.left_column);
            auto right_key = find_relation_column(right, n.right_table,
                                                  n.right_column);
            if (!left_key || !right_key)
            {
                error = "join key not found in general relation";
                return left;
            }

            // The materialized join emits the full n*m candidate grid, so its
            // public bound is the product of the child bounds. The IR join
            // bound is the tighter PK-FK output bound and would under-size
            // this buffer.
            int64_t mjoin_bound = 0;
            if (left.row_bound < 0 || right.row_bound < 0
                || (right.row_bound != 0
                    && left.row_bound > std::numeric_limits<int64_t>::max()
                                            / right.row_bound))
            {
                error = "materialized join row_bound overflow";
                return left;
            }
            mjoin_bound = left.row_bound * right.row_bound;

            LoweredStep s;
            s.op = PhysicalOp::kMaterializedJoinEq;
            s.output = "mjoin_v_" + std::to_string(idx++);
            s.left_validity_input = left.validity;
            s.left_key_input = *left_key;
            s.right_validity_input = right.validity;
            s.right_key_input = *right_key;
            s.join_row_bound = mjoin_bound;

            GeneralRelation out;
            out.validity = s.output;
            out.row_bound = mjoin_bound;

            for (const auto& [key, step] : left.columns)
            {
                const std::string out_name = "mjoin_l_" + key.first + "_"
                    + key.second + "_" + std::to_string(idx++);
                s.left_payload_inputs.push_back(step);
                s.left_payload_outputs.push_back(out_name);
                out.columns[key] = out_name;
                out.metadata[key] = left.metadata.at(key);
            }
            for (const auto& [key, step] : right.columns)
            {
                const std::string out_name = "mjoin_r_" + key.first + "_"
                    + key.second + "_" + std::to_string(idx++);
                s.right_payload_inputs.push_back(step);
                s.right_payload_outputs.push_back(out_name);
                out.columns[key] = out_name;
                out.metadata[key] = right.metadata.at(key);
            }

            plan.steps.push_back(std::move(s));
            return out;
        }
        else if constexpr (std::is_same_v<T, SecGroupAggregate>)
        {
            // Grouped relation (Q18's IN build side): per-key aggregate whose
            // group-end validity marks one valid row per key. The result feeds
            // joins directly (kOrqJoin/kSemi tolerate a validity-masked build)
            // and a HAVING FilterTree above masks failing groups.
            //
            // Sorted-auxiliary fast path: a single-key grouping over a bare
            // base scan whose table carries a key-sorted auxiliary payload
            // (lex leading column, or a 1-D tree/synopsis base column; never
            // hilbert's curve order) reads the FULL payload window instead of
            // the base scan. The payload is publicly sorted by the group key,
            // so the aggregate skips its oblivious sort. The access pattern is
            // the whole auxiliary (no probe, no data-dependent windows) and
            // the decision reads only catalog metadata, so the plan shape
            // stays data-independent.
            GeneralRelation child;
            bool child_presorted = false;
            const SecScan* bare_scan = std::get_if<SecScan>(n.child.get());
            if (route == ExecutionRoute::kOrq && catalog != nullptr
                && bare_scan != nullptr && n.group_columns.size() == 1)
            {
                const std::string& gc = n.group_columns.front();
                const std::string physical = bare_scan->physical_table.empty()
                    ? bare_scan->table : bare_scan->physical_table;
                const AuxEntry* sorted_aux = nullptr;
                for (const AuxEntry* aux :
                     catalog->find_auxiliaries_for_table(physical))
                {
                    // Payloads are sorted by the GRID key (binned values),
                    // not the raw column: with bin_width > 1 equal raw keys
                    // are not adjacent inside a bin and adjacent-equality
                    // grouping would split groups. A bin of width 1 holds a
                    // single value, so bin order IS raw-value order — the
                    // fast path is sound exactly then.
                    bool key_sorted = false;
                    if (aux->kind == IndexKind::kLexComposite)
                    {
                        const auto* d =
                            std::get_if<HilbertDescriptor>(&aux->descriptor);
                        key_sorted = d != nullptr
                            && !d->ordered_columns.empty()
                            && d->ordered_columns[0] == gc
                            && !d->ordered_bin_widths.empty()
                            && d->ordered_bin_widths[0] == 1;
                    }
                    else if (aux->kind == IndexKind::kDpRangeTree)
                    {
                        const auto* d = std::get_if<DpRangeTreeDescriptor>(
                            &aux->descriptor);
                        key_sorted = aux->base_column == gc && d != nullptr
                                     && d->bin_width == 1;
                    }
                    else if (aux->kind == IndexKind::kSpecialIndex)
                    {
                        const auto* d = std::get_if<SpecialIndexDescriptor>(
                            &aux->descriptor);
                        key_sorted = aux->base_column == gc && d != nullptr
                                     && d->bin_width == 1;
                    }
                    if (!key_sorted) continue;
                    bool covered = true;
                    for (const auto& col : bare_scan->columns)
                    {
                        bool found = false;
                        for (const auto& cm : aux->columns)
                        {
                            if (cm.name == col.name) { found = true; break; }
                        }
                        covered = covered && found;
                    }
                    if (!covered) continue;
                    sorted_aux = aux;
                    break;
                }
                if (sorted_aux != nullptr)
                {
                    LoweredStep ig;
                    ig.op = PhysicalOp::kIndexGather;
                    ig.table = sorted_aux->base_table;
                    ig.auxiliary_name = sorted_aux->name;
                    ig.windows = {{0, sorted_aux->row_count}};
                    for (const auto& col : bare_scan->columns)
                    {
                        const std::string gout =
                            "sgath_" + std::to_string(idx++);
                        ig.gather_columns.push_back(col.name);
                        ig.gather_outputs.push_back(gout);
                        const auto key =
                            std::make_pair(bare_scan->table, col.name);
                        child.columns[key] = gout;
                        child.metadata[key] = col;
                    }
                    ig.output = ig.gather_outputs.front();
                    plan.steps.push_back(std::move(ig));
                    child.row_bound = sorted_aux->row_count;
                    child_presorted = true;
                }
            }
            if (!child_presorted)
            {
                child = lower_general_relation(*n.child, plan, idx, route,
                                               catalog, error);
                if (!error.empty()) return rel;
            }
            if (route != ExecutionRoute::kOrq)
            {
                error = "grouped subquery relation requires the orq route";
                return rel;
            }

            LoweredStep g;
            g.op = PhysicalOp::kOrqGroupAggregate;
            g.output = "grel_v_" + std::to_string(idx++);
            g.orqgroup_validity_input = child.validity;  // empty => all valid
            g.orqgroup_input_presorted = child_presorted;

            GeneralRelation out;
            out.row_bound = child.row_bound;
            std::string group_table;
            for (const auto& gc : n.group_columns)
            {
                auto in = find_relation_column(child, "", gc);
                if (!in)
                {
                    error = "group column '" + gc
                          + "' not found in grouped relation";
                    return rel;
                }
                const std::string kout = "grel_k_" + std::to_string(idx++);
                g.orqgroup_key_inputs.push_back(*in);
                g.orqgroup_key_outputs.push_back(kout);
                for (const auto& [tc, step] : child.columns)
                {
                    if (step != *in) continue;
                    out.columns[tc] = kout;
                    auto mit = child.metadata.find(tc);
                    if (mit != child.metadata.end())
                    {
                        out.metadata[tc] = mit->second;
                    }
                    group_table = tc.first;
                    break;
                }
            }
            for (const auto& ae : n.aggregates)
            {
                if (ae.distinct || ae.expression)
                {
                    error = "grouped subquery relation supports plain "
                            "SUM/MIN/MAX/COUNT aggregates";
                    return rel;
                }
                PhysicalAggregateKind pk;
                switch (ae.kind)
                {
                    case AggregateKind::kSum:
                        pk = PhysicalAggregateKind::kSum;
                        break;
                    case AggregateKind::kMin:
                        pk = PhysicalAggregateKind::kMin;
                        break;
                    case AggregateKind::kMax:
                        pk = PhysicalAggregateKind::kMax;
                        break;
                    case AggregateKind::kCount:
                    case AggregateKind::kCountStar:
                        pk = PhysicalAggregateKind::kCount;
                        break;
                    default:
                        error = "grouped subquery relation supports plain "
                                "SUM/MIN/MAX/COUNT aggregates";
                        return rel;
                }
                std::string measure;
                if (pk != PhysicalAggregateKind::kCount)
                {
                    auto mc = find_relation_column(child, "", ae.column);
                    if (!mc)
                    {
                        error = "aggregate column '" + ae.column
                              + "' not found in grouped relation";
                        return rel;
                    }
                    measure = *mc;
                }
                const std::string aout = "grel_a_" + std::to_string(idx++);
                g.orqgroup_aggregate_kinds.push_back(pk);
                g.orqgroup_aggregate_inputs.push_back(measure);
                g.orqgroup_aggregate_outputs.push_back(aout);
                out.columns[{group_table, ae.result_alias}] = aout;
                IrColumn meta;
                meta.name = ae.result_alias;
                meta.table = group_table;
                meta.logical_type = "int64";
                meta.bit_width = 64;
                // Mirrors sec_orq_aggnet_sorted: MIN/MAX stay bool-domain,
                // SUM/COUNT come back arithmetic. Predicates over the output
                // pick the comparison path from this domain.
                meta.domain = (pk == PhysicalAggregateKind::kMin
                               || pk == PhysicalAggregateKind::kMax)
                                  ? ShareDomain::kBool
                                  : ShareDomain::kArith;
                out.metadata[{group_table, ae.result_alias}] = meta;
            }
            out.validity = g.output;
            plan.steps.push_back(std::move(g));
            return out;
        }
        else
        {
            error = "unsupported node inside general join relation";
            return rel;
        }
    }, node);
}

LoweredPlan lower_orq_general_join_aggregate_ir(const SecIrNode& root,
                                                const Catalog* catalog,
                                                std::string& error)
{
    LoweredPlan plan;
    error.clear();
    int idx = 0;

    const SecAggregate* aggregate = std::get_if<SecAggregate>(&root);
    if (!aggregate)
    {
        error = "orq route supports general joins only under simple aggregate";
        return plan;
    }
    if (aggregate->expression)
    {
        error = "orq route does not support expression aggregates over joins";
        return plan;
    }

    const SecJoin* join = std::get_if<SecJoin>(aggregate->child.get());
    if (!join)
    {
        error = "orq route requires Aggregate directly over SecJoin";
        return plan;
    }
    if (contains_sec_join(*join->left_child)
        || contains_sec_join(*join->right_child))
    {
        error = "orq route does not support nested general joins";
        return plan;
    }

    GeneralRelation left = lower_general_relation(*join->left_child, plan, idx,
                                                  ExecutionRoute::kBase,
                                                  catalog, error);
    if (!error.empty()) return plan;
    GeneralRelation right = lower_general_relation(*join->right_child, plan, idx,
                                                   ExecutionRoute::kBase,
                                                   catalog, error);
    if (!error.empty()) return plan;

    auto left_key = find_relation_column(left, join->left_table,
                                         join->left_column);
    auto right_key = find_relation_column(right, join->right_table,
                                          join->right_column);
    if (!left_key || !right_key)
    {
        error = "join key not found for ORQ join-aggregation";
        return plan;
    }

    LoweredStep orq;
    orq.op = PhysicalOp::kOrqJoinAgg;
    orq.output = "orq_join_v_" + std::to_string(idx++);
    const std::string orq_validity_output = orq.output;
    orq.left_validity_input = left.validity;
    orq.left_key_input = *left_key;
    orq.right_validity_input = right.validity;
    orq.right_key_input = *right_key;

    std::string measure_after_join;
    std::string aggregate_after_join;
    int measure_width = 64;

    if (aggregate->kind == AggregateKind::kCountStar
        || aggregate->kind == AggregateKind::kCount)
    {
        aggregate_after_join = "orq_join_count_" + std::to_string(idx++);
        orq.orq_aggregate_kinds.push_back(PhysicalAggregateKind::kCount);
        orq.orq_aggregate_inputs.push_back("");
        orq.orq_aggregate_outputs.push_back(aggregate_after_join);
        measure_after_join = aggregate_after_join;
        measure_width = 64;
    }
    else if (aggregate->kind == AggregateKind::kSum)
    {
        auto left_measure = find_relation_column(left, aggregate->table,
                                                 aggregate->column);
        auto right_measure = find_relation_column(right, aggregate->table,
                                                  aggregate->column);
        const IrColumn* left_meta = find_relation_meta(left, aggregate->table,
                                                       aggregate->column);
        const IrColumn* right_meta = find_relation_meta(right, aggregate->table,
                                                        aggregate->column);

        if (left_measure && right_measure)
        {
            error = "orq route aggregate column '" + aggregate->column
                  + "' is ambiguous between join sides";
            return plan;
        }
        if (right_measure)
        {
            aggregate_after_join = "orq_join_sum_" + std::to_string(idx++);
            orq.orq_aggregate_kinds.push_back(PhysicalAggregateKind::kSum);
            orq.orq_aggregate_inputs.push_back(*right_measure);
            orq.orq_aggregate_outputs.push_back(aggregate_after_join);
            measure_after_join = aggregate_after_join;
            measure_width = right_meta ? right_meta->bit_width : 64;
        }
        else if (left_measure)
        {
            const std::string left_payload =
                "orq_left_measure_" + std::to_string(idx++);
            aggregate_after_join = "orq_join_count_" + std::to_string(idx++);
            orq.orq_left_payload_inputs.push_back(*left_measure);
            orq.orq_left_payload_outputs.push_back(left_payload);
            orq.orq_aggregate_kinds.push_back(PhysicalAggregateKind::kCount);
            orq.orq_aggregate_inputs.push_back("");
            orq.orq_aggregate_outputs.push_back(aggregate_after_join);

            LoweredStep scale;
            scale.op = PhysicalOp::kArithMul;
            scale.output = "orq_scaled_left_sum_" + std::to_string(idx++);
            scale.input = left_payload;
            scale.input_b = aggregate_after_join;
            scale.bit_width = left_meta ? left_meta->bit_width : 64;
            measure_after_join = scale.output;
            measure_width = left_meta ? left_meta->bit_width : 64;

            plan.steps.push_back(std::move(orq));
            plan.steps.push_back(std::move(scale));
            orq.output.clear();
        }
        else
        {
            error = "aggregate column '" + aggregate->table + "."
                  + aggregate->column + "' not found for ORQ join-aggregation";
            return plan;
        }
    }
    else
    {
        error = "orq route supports only COUNT and SUM over joins";
        return plan;
    }

    if (!orq.output.empty())
    {
        plan.steps.push_back(std::move(orq));
    }

    LoweredStep final_sum;
    final_sum.op = PhysicalOp::kMaskedSum;
    final_sum.output = (aggregate->kind == AggregateKind::kCountStar
                        || aggregate->kind == AggregateKind::kCount)
        ? "count_0" : "sum_0";
    final_sum.input = orq_validity_output;
    final_sum.input_b = measure_after_join;
    final_sum.bit_width = measure_width;
    plan.steps.push_back(std::move(final_sum));
    plan.is_aggregate = true;
    plan.results.push_back({plan.steps.back().output,
                            aggregate->result_alias});
    return plan;
}

// The fused `kOrqJoinAgg` fast path handles only a simple aggregate directly
// over a single (non-nested) SecJoin with COUNT/SUM. Any other ORQ-route shape
// (projection, join chains, aggregates over chains) goes through the general
// `kOrqJoin` table pipeline instead.
bool orq_join_agg_applicable(const SecIrNode& root)
{
    const SecAggregate* aggregate = std::get_if<SecAggregate>(&root);
    if (!aggregate || aggregate->expression) return false;
    if (aggregate->kind != AggregateKind::kCountStar
        && aggregate->kind != AggregateKind::kCount
        && aggregate->kind != AggregateKind::kSum)
    {
        return false;
    }
    const SecJoin* join = std::get_if<SecJoin>(aggregate->child.get());
    if (!join) return false;
    // The fused path computes an inner-join *matched-pair* aggregation. That
    // equals a semi/anti aggregation only when the build side is unique, which
    // is not guaranteed for IN/EXISTS (e.g. a correlated EXISTS over a fact
    // table has a non-unique build). Route every semi/anti join through the
    // kOrqJoin table pipeline, which materializes one validity bit per probe
    // row and so counts distinct surviving probe rows correctly.
    if (join->kind != SecJoinKind::kInner) return false;
    return !contains_sec_join(*join->left_child)
        && !contains_sec_join(*join->right_child);
}

// A join whose keys are both foreign (neither side is a catalog primary key)
// is a many-to-many join; the fused matched-pair aggregation assumes a unique
// build.
bool join_is_fkfk(const SecJoin& j, const Catalog* catalog)
{
    const std::string& lp = j.left_physical_table.empty()
                                ? j.left_table : j.left_physical_table;
    const std::string& rp = j.right_physical_table.empty()
                                ? j.right_table : j.right_physical_table;
    return !relation_column_is_pk(catalog, lp, j.left_column)
        && !relation_column_is_pk(catalog, rp, j.right_column);
}

// `SUM(measure)` / `COUNT(*)` over a single FK-FK join is multiplicity-sensitive
// but reduces to a PK-FK degree pushdown: pre-aggregate the count side by the
// join key (per-key COUNT = degree, which is unique on the key), broadcast the
// degree into the measure side via the ordinary PK-FK kOrqJoin, then sum the
// per-row measure weighted by its degree. See lower_orq_fkfk_degree_ir.
bool fkfk_degree_applicable(const SecIrNode& root, const Catalog* catalog)
{
    const SecAggregate* a = std::get_if<SecAggregate>(&root);
    if (!a || a->distinct || a->expression) return false;
    if (a->kind != AggregateKind::kSum
        && a->kind != AggregateKind::kCountStar
        && a->kind != AggregateKind::kCount)
    {
        return false;
    }
    const SecJoin* j = std::get_if<SecJoin>(a->child.get());
    if (!j || j->kind != SecJoinKind::kInner) return false;
    if (contains_sec_join(*j->left_child)
        || contains_sec_join(*j->right_child))
    {
        return false;  // multi-way: see fkfk_multi_sibling_degree_applicable
    }
    return join_is_fkfk(*j, catalog);
}

// Degree pushdown for SUM / COUNT(*) over a single FK-FK join. Reuses the
// existing group-aggregate (per-key COUNT) and PK-FK kOrqJoin (whose build side
// tolerates a validity mask, so the group result feeds it directly without an
// oblivious compaction), then a masked weighted sum.
const SecScan* find_bottom_scan(const SecIrNode* node);

/// Degree-relation state threaded into a broadcast join: the per-key COUNT
/// column, its key column, and the group-end validity, plus the relation's
/// public row bound.
struct DegreeSide
{
    std::string key;
    std::string cnt;
    std::string validity;
    int64_t row_bound = 0;
};

/// Bounded oblivious compaction of a degree relation before its broadcast
/// join. The group-aggregate leaves at most one valid row per distinct join
/// key, and the key's declared domain caps the distinct count, so compacting
/// to that PUBLIC bound keeps every valid row while shedding the n - bound
/// dummies the join's doubling broadcast would otherwise drag through every
/// round (the arith-domain COUNT payload makes each dragged row cost a B2A +
/// 64-bit multiply per round).
///
/// The gate compares the prices of the two shapes (the paper's property (ii)).
/// The two shapes differ only in this step and the join sort that follows
/// (the join output stays `other_bound`-sized either way), so comparing
///   compact: c_compact * n + sort(width + other_bound)
///   keep:                    sort(n     + other_bound)
/// with the same smooth constants price_plan uses makes the emitted plan the
/// pointwise min of the two priced shapes; the sensitivity helper prices the
/// un-compacted branch separately via kSuppressDegreeCompact. price_plan
/// charges the compacted output at the constant `width` (never min(n, width))
/// so the compacted branch's marginal is nondecreasing (property (iv));
/// the comparison here uses that same rule.
void maybe_compact_degree_side(LoweredPlan& plan,
                               int& idx,
                               const Catalog* catalog,
                               const std::string& physical_table,
                               const std::string& key_column,
                               int64_t other_bound,
                               DegreeSide& side)
{
    if (catalog == nullptr) return;
    if (tl_suppress_degree_compact > 0) return;
    const TableEntry* t = catalog->find_table(physical_table);
    if (t == nullptr) return;
    const ColumnMeta* key_meta = nullptr;
    for (const auto& c : t->columns)
    {
        if (c.name == key_column)
        {
            key_meta = &c;
            break;
        }
    }
    if (key_meta == nullptr || key_meta->domain_min > key_meta->domain_max)
    {
        return;
    }
    const int64_t width = key_meta->domain_max - key_meta->domain_min + 1;
    if (width <= 0 || side.row_bound <= 0 || other_bound < 0) return;
    const double keep = bucket_sort_cost(side.row_bound + other_bound);
    const PlanCostModel model = active_cost_model();
    const double compact =
        (model.c_compact / model.c_row) * static_cast<double>(side.row_bound)
        + bucket_sort_cost(width + other_bound);
    if (!(compact < keep)) return;

    LoweredStep c;
    c.op = PhysicalOp::kOrqCompact;
    c.output = "degcompact_v_" + std::to_string(idx++);
    c.orqcompact_validity_input = side.validity;
    c.orqcompact_limit = width;
    const std::string key_out = "degcompact_k_" + std::to_string(idx++);
    const std::string cnt_out = "degcompact_cnt_" + std::to_string(idx++);
    c.orqcompact_carry_inputs = {side.key, side.cnt};
    c.orqcompact_carry_outputs = {key_out, cnt_out};
    plan.steps.push_back(std::move(c));

    side.key = key_out;
    side.cnt = cnt_out;
    side.validity = plan.steps.back().output;
    side.row_bound = width;
}

LoweredPlan lower_orq_fkfk_degree_ir(const SecIrNode& root,
                                     const Catalog* catalog,
                                     std::string& error)
{
    LoweredPlan plan;
    error.clear();
    int idx = 0;

    const SecAggregate* agg = std::get_if<SecAggregate>(&root);
    const SecJoin* join = std::get_if<SecJoin>(agg->child.get());
    const bool is_sum = (agg->kind == AggregateKind::kSum);

    GeneralRelation lrel = lower_general_relation(*join->left_child, plan, idx,
                                                  ExecutionRoute::kOrq, catalog,
                                                  error);
    if (!error.empty()) return plan;
    GeneralRelation rrel = lower_general_relation(*join->right_child, plan, idx,
                                                  ExecutionRoute::kOrq, catalog,
                                                  error);
    if (!error.empty()) return plan;

    // Which relation holds each join-key endpoint.
    const bool left_endpoint_in_lrel =
        find_relation_column(lrel, join->left_table, join->left_column)
            .has_value();
    GeneralRelation& lkeyrel = left_endpoint_in_lrel ? lrel : rrel;
    GeneralRelation& rkeyrel = left_endpoint_in_lrel ? rrel : lrel;

    // Measure side carries the summed column; the other side is counted. For
    // COUNT(*) the sides are symmetric, so count the left-endpoint relation.
    GeneralRelation* measure = &lkeyrel;
    GeneralRelation* counts = &rkeyrel;
    std::string mkey_t = join->left_table, mkey_c = join->left_column;
    std::string ckey_t = join->right_table, ckey_c = join->right_column;
    if (is_sum
        && !find_relation_column(lkeyrel, agg->table, agg->column).has_value())
    {
        measure = &rkeyrel;
        counts = &lkeyrel;
        std::swap(mkey_t, ckey_t);
        std::swap(mkey_c, ckey_c);
    }

    auto ckey = find_relation_column(*counts, ckey_t, ckey_c);
    auto mkey = find_relation_column(*measure, mkey_t, mkey_c);
    if (!ckey || !mkey)
    {
        error = "fk-fk degree pushdown: join key not found in relation";
        return plan;
    }

    std::string measure_step;
    int measure_bw = 64;
    if (is_sum)
    {
        auto mc = find_relation_column(*measure, agg->table, agg->column);
        const IrColumn* mm = find_relation_meta(*measure, agg->table,
                                                agg->column);
        if (!mc || !mm)
        {
            error = "fk-fk degree pushdown: measure column '" + agg->table + "."
                  + agg->column + "' not found";
            return plan;
        }
        measure_step = *mc;
        measure_bw = mm->bit_width;
    }

    // 1. Per-key COUNT on the count side = degree (unique on the join key).
    LoweredStep g;
    g.op = PhysicalOp::kOrqGroupAggregate;
    g.output = "fkfkdeg_v_" + std::to_string(idx++);
    g.orqgroup_validity_input = counts->validity;  // empty => all valid
    const std::string deg_key_out = "fkfkdeg_k_" + std::to_string(idx++);
    g.orqgroup_key_inputs.push_back(*ckey);
    g.orqgroup_key_outputs.push_back(deg_key_out);
    const std::string deg_cnt_out = "fkfkdeg_cnt_" + std::to_string(idx++);
    g.orqgroup_aggregate_kinds.push_back(PhysicalAggregateKind::kCount);
    g.orqgroup_aggregate_inputs.push_back("");
    g.orqgroup_aggregate_outputs.push_back(deg_cnt_out);
    const std::string deg_validity = g.output;
    plan.steps.push_back(std::move(g));

    // 1b. Bounded compaction of the degree relation (no-op unless the key's
    // declared domain is materially narrower than the counted side).
    const std::string& counts_physical =
        (ckey_t == join->left_table)
            ? (join->left_physical_table.empty() ? join->left_table
                                                 : join->left_physical_table)
            : (join->right_physical_table.empty() ? join->right_table
                                                  : join->right_physical_table);
    DegreeSide deg{deg_key_out, deg_cnt_out, deg_validity,
                   counts->row_bound};
    maybe_compact_degree_side(plan, idx, catalog, counts_physical, ckey_c,
                              measure->row_bound, deg);

    // 2. PK-FK broadcast: build = degree (its group-end validity marks the one
    // valid row per key), probe = measure side; output bounded by |measure|.
    LoweredStep j;
    j.op = PhysicalOp::kOrqJoin;
    j.output = "fkfkjoin_v_" + std::to_string(idx++);
    j.orqjoin_left_key_inputs.push_back(deg.key);
    j.orqjoin_right_key_inputs.push_back(*mkey);
    j.orqjoin_left_validity_input = deg.validity;
    j.orqjoin_right_validity_input = measure->validity;
    j.orqjoin_row_bound = measure->row_bound;
    j.orqjoin_join_type = "inner";
    j.orqjoin_key_outputs.push_back("fkfkjoin_k_" + std::to_string(idx++));
    const std::string cnt_bcast = "fkfkjoin_cnt_" + std::to_string(idx++);
    j.orqjoin_left_payload_inputs.push_back(deg.cnt);
    j.orqjoin_left_payload_outputs.push_back(cnt_bcast);
    std::string measure_bcast;
    if (is_sum)
    {
        measure_bcast = "fkfkjoin_m_" + std::to_string(idx++);
        j.orqjoin_right_payload_inputs.push_back(measure_step);
        j.orqjoin_right_payload_outputs.push_back(measure_bcast);
    }
    const std::string join_validity = j.output;
    plan.steps.push_back(std::move(j));

    // 3. weighted = measure * degree (SUM) or just degree (COUNT(*)).
    std::string weighted = cnt_bcast;
    if (is_sum)
    {
        LoweredStep m;
        m.op = PhysicalOp::kArithMul;
        m.output = "fkfkw_" + std::to_string(idx++);
        m.input = measure_bcast;
        m.input_b = cnt_bcast;
        weighted = m.output;
        plan.steps.push_back(std::move(m));
    }

    // 4. Masked scalar SUM over the joined (measure-sized) relation.
    LoweredStep s;
    s.op = PhysicalOp::kMaskedSum;
    s.output = "sum_0";
    s.input = join_validity;
    s.input_b = weighted;
    s.bit_width = std::max(measure_bw, 64);
    plan.steps.push_back(std::move(s));
    plan.results.push_back({"sum_0", agg->result_alias});
    plan.is_aggregate = true;
    return plan;
}

// Flatten a (possibly nested) inner-join tree into its leaf relations (the
// non-join subtrees) and the join edges connecting them.
void flatten_join_tree(const SecIrNode& node,
                       std::vector<const SecIrNode*>& leaves,
                       std::vector<const SecJoin*>& edges)
{
    const SecJoin* j = std::get_if<SecJoin>(&node);
    if (!j)
    {
        leaves.push_back(&node);
        return;
    }
    edges.push_back(j);
    flatten_join_tree(*j->left_child, leaves, edges);
    flatten_join_tree(*j->right_child, leaves, edges);
}

// SUM over a multi-way FK-FK star join whose leaves all share one join key
// (e.g. SUM(a.x) over tables a, b and c, all joined on the same key k).
// Such a join's cardinality factorizes per key as the product of the sibling
// degrees, so SUM(measure) = sum over measure rows of measure * PROD_sibling
// degree_sibling(key). It reduces to pre-aggregating each non-measure sibling by
// the shared key (per-key COUNT = degree) and broadcasting each degree into the
// measure rows via chained PK-FK joins, then a degree-weighted masked sum. The
// single-sibling (2-leaf) case is handled by lower_orq_fkfk_degree_ir.
bool fkfk_multi_sibling_degree_applicable(const SecIrNode& root,
                                          const Catalog* catalog)
{
    const SecAggregate* a = std::get_if<SecAggregate>(&root);
    if (!a || a->distinct || a->expression) return false;
    if (a->kind != AggregateKind::kSum) return false;  // needs a measure column
    if (!std::get_if<SecJoin>(a->child.get())) return false;

    std::vector<const SecIrNode*> leaves;
    std::vector<const SecJoin*> edges;
    flatten_join_tree(*a->child, leaves, edges);
    if (leaves.size() < 3) return false;  // 2-leaf case: single degree pushdown

    // Every edge must be an inner FK-FK join, and each table must participate via
    // exactly one distinct key column. With a connected join graph (guaranteed by
    // the query builder) this makes all keys transitively equal -- a star on one
    // shared key, so the per-key degree product is well defined.
    std::map<std::string, std::string> keycol;
    for (const SecJoin* e : edges)
    {
        if (e->kind != SecJoinKind::kInner) return false;
        if (!join_is_fkfk(*e, catalog)) return false;
        const std::pair<std::string, std::string> ends[2] = {
            {e->left_table, e->left_column}, {e->right_table, e->right_column}};
        for (const auto& [t, c] : ends)
        {
            auto it = keycol.find(t);
            if (it == keycol.end()) keycol[t] = c;
            else if (it->second != c) return false;  // table joins on two keys
        }
    }
    return true;
}

// Degree pushdown for SUM over a multi-way shared-key FK-FK star. Chains one
// (group-aggregate COUNT -> PK-FK broadcast -> multiply) block per non-measure
// sibling, threading the running measure key / degree-weighted value / validity
// through each PK-FK join (whose output stays measure-sized and aligned), then a
// masked scalar SUM. Reuses the PK-FK kOrqJoin's tolerance of a validity-masked
// build so each per-key COUNT result feeds the join without oblivious compaction.
LoweredPlan lower_orq_multi_sibling_degree_ir(const SecIrNode& root,
                                              const Catalog* catalog,
                                              std::string& error)
{
    LoweredPlan plan;
    error.clear();
    int idx = 0;

    const SecAggregate* agg = std::get_if<SecAggregate>(&root);
    std::vector<const SecIrNode*> leaves;
    std::vector<const SecJoin*> edges;
    flatten_join_tree(*agg->child, leaves, edges);

    std::map<std::string, std::string> keycol;  // shared key column per table
    for (const SecJoin* e : edges)
    {
        keycol[e->left_table] = e->left_column;
        keycol[e->right_table] = e->right_column;
    }

    // Lower every leaf relation; each is a single scanned (aliased) table.
    std::vector<GeneralRelation> rels;
    std::vector<std::string> rel_table;
    std::vector<std::string> rel_physical;
    rels.reserve(leaves.size());
    for (const SecIrNode* leaf : leaves)
    {
        GeneralRelation rel = lower_general_relation(*leaf, plan, idx,
                                                     ExecutionRoute::kOrq,
                                                     catalog, error);
        if (!error.empty()) return plan;
        std::string t;
        if (!rel.columns.empty()) t = rel.columns.begin()->first.first;
        rels.push_back(std::move(rel));
        rel_table.push_back(t);
        const SecScan* scan = find_bottom_scan(leaf);
        rel_physical.push_back(
            scan == nullptr ? t
            : scan->physical_table.empty() ? scan->table
                                           : scan->physical_table);
    }

    // Measure leaf = the one holding the SUM column; the rest are degree factors.
    int measure_i = -1;
    for (size_t i = 0; i < rels.size(); ++i)
    {
        if (find_relation_column(rels[i], agg->table, agg->column).has_value())
        {
            measure_i = static_cast<int>(i);
            break;
        }
    }
    if (measure_i < 0)
    {
        error = "multi-sibling degree pushdown: measure column '" + agg->table
              + "." + agg->column + "' not found in any join leaf";
        return plan;
    }

    GeneralRelation& measure = rels[measure_i];
    const std::string& measure_table = rel_table[measure_i];
    auto mk_it = keycol.find(measure_table);
    if (mk_it == keycol.end())
    {
        error = "multi-sibling degree pushdown: measure table '" + measure_table
              + "' does not carry the shared join key";
        return plan;
    }
    auto measure_key = find_relation_column(measure, measure_table, mk_it->second);
    auto measure_val = find_relation_column(measure, agg->table, agg->column);
    const IrColumn* measure_meta =
        find_relation_meta(measure, agg->table, agg->column);
    if (!measure_key || !measure_val || !measure_meta)
    {
        error = "multi-sibling degree pushdown: measure key/value not found";
        return plan;
    }

    // State threaded through the chain, kept aligned to the running (measure-
    // sized) relation: shared key, degree-weighted measure value, validity.
    std::string running_key = *measure_key;
    std::string running_weight = *measure_val;
    std::string running_validity = measure.validity;  // empty => all valid
    const int64_t running_bound = measure.row_bound;
    const int weight_bw = std::max(measure_meta->bit_width, 64);

    for (size_t i = 0; i < rels.size(); ++i)
    {
        if (static_cast<int>(i) == measure_i) continue;
        GeneralRelation& sib = rels[i];
        const std::string& s_table = rel_table[i];
        auto sk_it = keycol.find(s_table);
        if (sk_it == keycol.end())
        {
            error = "multi-sibling degree pushdown: sibling table '" + s_table
                  + "' does not carry the shared join key";
            return plan;
        }
        auto s_key = find_relation_column(sib, s_table, sk_it->second);
        if (!s_key)
        {
            error = "multi-sibling degree pushdown: sibling key not found";
            return plan;
        }

        // 1. Per-key COUNT on the sibling = its degree (unique on the key).
        LoweredStep g;
        g.op = PhysicalOp::kOrqGroupAggregate;
        g.output = "msdeg_v_" + std::to_string(idx++);
        g.orqgroup_validity_input = sib.validity;
        const std::string deg_key = "msdeg_k_" + std::to_string(idx++);
        g.orqgroup_key_inputs.push_back(*s_key);
        g.orqgroup_key_outputs.push_back(deg_key);
        const std::string deg_cnt = "msdeg_cnt_" + std::to_string(idx++);
        g.orqgroup_aggregate_kinds.push_back(PhysicalAggregateKind::kCount);
        g.orqgroup_aggregate_inputs.push_back("");
        g.orqgroup_aggregate_outputs.push_back(deg_cnt);
        const std::string deg_validity = g.output;
        plan.steps.push_back(std::move(g));

        // 1b. Bounded compaction of the sibling's degree relation (no-op
        // unless the shared key's declared domain is materially narrower
        // than the sibling).
        DegreeSide deg{deg_key, deg_cnt, deg_validity, sib.row_bound};
        maybe_compact_degree_side(plan, idx, catalog, rel_physical[i],
                                  sk_it->second, running_bound, deg);

        // 2. PK-FK broadcast: build = degree (group-end validity marks the one
        // valid row per key), probe = running measure rows; output stays
        // measure-sized and carries the threaded key / weight through aligned.
        LoweredStep j;
        j.op = PhysicalOp::kOrqJoin;
        j.output = "msjoin_v_" + std::to_string(idx++);
        j.orqjoin_left_key_inputs.push_back(deg.key);
        j.orqjoin_right_key_inputs.push_back(running_key);
        j.orqjoin_left_validity_input = deg.validity;
        j.orqjoin_right_validity_input = running_validity;
        j.orqjoin_row_bound = running_bound;
        j.orqjoin_join_type = "inner";
        const std::string join_key = "msjoin_k_" + std::to_string(idx++);
        j.orqjoin_key_outputs.push_back(join_key);
        const std::string cnt_bcast = "msjoin_cnt_" + std::to_string(idx++);
        j.orqjoin_left_payload_inputs.push_back(deg.cnt);
        j.orqjoin_left_payload_outputs.push_back(cnt_bcast);
        const std::string weight_out = "msjoin_w_" + std::to_string(idx++);
        j.orqjoin_right_payload_inputs.push_back(running_weight);
        j.orqjoin_right_payload_outputs.push_back(weight_out);
        const std::string join_validity = j.output;
        plan.steps.push_back(std::move(j));

        // 3. Fold this degree factor into the running weighted measure.
        const std::string weighted = "msw_" + std::to_string(idx++);
        LoweredStep m;
        m.op = PhysicalOp::kArithMul;
        m.output = weighted;
        m.input = weight_out;
        m.input_b = cnt_bcast;
        plan.steps.push_back(std::move(m));

        running_key = join_key;
        running_weight = weighted;
        running_validity = join_validity;
    }

    // Masked scalar SUM over the fully degree-weighted measure rows.
    LoweredStep s;
    s.op = PhysicalOp::kMaskedSum;
    s.output = "sum_0";
    s.input = running_validity;
    s.input_b = running_weight;
    s.bit_width = weight_bw;
    plan.steps.push_back(std::move(s));
    plan.results.push_back({"sum_0", agg->result_alias});
    plan.is_aggregate = true;
    return plan;
}

LoweredPlan lower_general_join_ir(const SecIrNode& root,
                                  const Catalog* catalog,
                                  ExecutionRoute route,
                                  std::string& error)
{
    // A scalar aggregate whose WHERE carries a scalar subquery (a SecFilterTree
    // sits between the aggregate and the join) or that has a post-aggregate
    // divisor routes through the general-relation path, whose FilterTree branch
    // runs the subquery transform. The specialized join-aggregate fast paths
    // below all assume Aggregate directly over SecJoin. AVG, MIN, MAX,
    // COUNT(DISTINCT) and SUM of an expression take the general pipeline below.
    const SecAggregate* scalar = std::get_if<SecAggregate>(&root);
    const bool plain_sum_or_count = scalar && !scalar->distinct && !scalar->expression
        && (scalar->kind == AggregateKind::kSum || scalar->kind == AggregateKind::kCount
            || scalar->kind == AggregateKind::kCountStar);
    if (route == ExecutionRoute::kOrq && scalar
        && ((plain_sum_or_count && ir_has_scalar_subquery(root))
            || scalar_aggregate_post_div(root) != 1))
    {
        return lower_orq_scalar_relation_ir(root, catalog, error);
    }

    // FK-FK SUM / COUNT(*) must be checked before the fused matched-pair path
    // (orq_join_agg_applicable), which assumes a unique build side.
    if (route == ExecutionRoute::kOrq && fkfk_degree_applicable(root, catalog))
    {
        return lower_orq_fkfk_degree_ir(root, catalog, error);
    }
    if (route == ExecutionRoute::kOrq
        && fkfk_multi_sibling_degree_applicable(root, catalog))
    {
        return lower_orq_multi_sibling_degree_ir(root, catalog, error);
    }
    if (route == ExecutionRoute::kOrq && orq_join_agg_applicable(root))
    {
        return lower_orq_general_join_aggregate_ir(root, catalog, error);
    }

    LoweredPlan plan;
    error.clear();
    int idx = 0;

    const SecAggregate* aggregate = std::get_if<SecAggregate>(&root);
    const SecProject* project = std::get_if<SecProject>(&root);
    const SecGroupAggregate* group = std::get_if<SecGroupAggregate>(&root);
    const SecIrNode* rel_root = &root;
    if (aggregate)
    {
        rel_root = aggregate->child.get();
    }
    else if (project)
    {
        rel_root = project->child.get();
    }
    else if (group)
    {
        if (route != ExecutionRoute::kOrq)
        {
            error = "GROUP BY over general joins is not supported on this route";
            return plan;
        }
        rel_root = group->child.get();
    }

    GeneralRelation rel = lower_general_relation(*rel_root, plan, idx, route,
                                                 catalog, error);
    if (!error.empty()) return plan;

    if (group)
    {
        plan.is_aggregate = false;

        // Two copies of a table have equal column names, so look keys up by table too.
        auto key_table = [&](size_t i)
        {
            return i < group->group_tables.size() ? group->group_tables[i] : std::string{};
        };

        // COUNT(DISTINCT) needs its own sort (group keys + distinct column), so
        // it cannot share the aggregation-network pass with other aggregates.
        bool has_distinct_count = false;
        for (const auto& agg : group->aggregates)
        {
            if (agg.distinct) has_distinct_count = true;
        }
        if (has_distinct_count)
        {
            if (group->aggregates.size() != 1)
            {
                error = "orq route supports COUNT(DISTINCT) only as the sole "
                        "aggregate in a GROUP BY";
                return plan;
            }
            const auto& agg = group->aggregates.front();
            auto col = find_relation_column(rel, agg.table, agg.column);
            const IrColumn* dmeta = find_relation_meta(rel, agg.table, agg.column);
            if (!col)
            {
                error = "COUNT(DISTINCT) column '" + agg.column
                      + "' not found in general relation";
                return plan;
            }
            // The distinct column is itself a sort key of the underlying
            // oblivious sort, so the 62-bit key limit applies to it too.
            if (dmeta && dmeta->bit_width > 62)
            {
                error = "COUNT(DISTINCT) column '" + agg.column
                      + "' exceeds the oblivious sort limit of 62 bits";
                return plan;
            }
            LoweredStep s;
            s.op = PhysicalOp::kOrqCountDistinct;
            s.output = "orqcd_v_" + std::to_string(idx++);
            s.orqcd_distinct_input = *col;
            s.orqcd_validity_input = rel.validity;
            for (size_t i = 0; i < group->group_columns.size(); ++i)
            {
                const std::string& gcol = group->group_columns[i];
                auto key_step = find_relation_column(rel, key_table(i), gcol);
                const IrColumn* meta = find_relation_meta(rel, key_table(i), gcol);
                if (!key_step || !meta)
                {
                    error = "group-by column '" + gcol
                          + "' not found in general relation";
                    return plan;
                }
                if (meta->bit_width > 62)
                {
                    error = "group key '" + gcol + "' exceeds the oblivious "
                            "sort limit of 62 bits under COUNT(DISTINCT)";
                    return plan;
                }
                const std::string out_name = "orqcd_k_" + gcol + "_"
                    + std::to_string(idx++);
                s.orqcd_key_inputs.push_back(*key_step);
                s.orqcd_key_outputs.push_back(out_name);
                plan.results.push_back({out_name, gcol, meta->table, gcol});
            }
            s.orqcd_output = "cntd_0";
            plan.results.push_back({"cntd_0", agg.result_alias});
            plan.validity_step = s.output;
            plan.steps.push_back(std::move(s));
            return plan;
        }

        LoweredStep s;
        s.op = PhysicalOp::kOrqGroupAggregate;
        s.output = "orqgroup_v_" + std::to_string(idx++);
        s.orqgroup_validity_input = rel.validity;

        // A group key that is functionally dependent on a same-table primary
        // key already in the GROUP BY (e.g. Q18's o_totalprice or o_orderdate
        // under o_orderkey) cannot change the grouping, so it is demoted to a
        // per-group MIN aggregate: every value inside a group is identical,
        // making MIN a plain "carry the value". This both lifts the oblivious
        // sort's 62-bit key limit for wide dependents and narrows the sort's
        // compare width — the sort pays per key bit, so grouping by the PK
        // and carrying the dependents is strictly cheaper than sorting on
        // them (Q18: [c_name, c_custkey, o_orderkey, o_orderdate] collapses
        // to [c_custkey, o_orderkey]).
        constexpr int kMaxSortKeyBits = 62;
        std::set<std::string> pk_key_tables;
        for (size_t i = 0; i < group->group_columns.size(); ++i)
        {
            const std::string& col = group->group_columns[i];
            const IrColumn* meta = find_relation_meta(rel, key_table(i), col);
            if (meta && relation_column_is_pk(catalog, meta->table, col))
            {
                pk_key_tables.insert(meta->table);
            }
        }

        // Group key columns become both the operator's keys and result columns.
        for (size_t i = 0; i < group->group_columns.size(); ++i)
        {
            const std::string& col = group->group_columns[i];
            auto key_step = find_relation_column(rel, key_table(i), col);
            const IrColumn* meta = find_relation_meta(rel, key_table(i), col);
            if (!key_step || !meta)
            {
                error = "group-by column '" + col
                      + "' not found in general relation";
                return plan;
            }
            const bool covered_by_pk =
                pk_key_tables.count(meta->table) != 0
                && !relation_column_is_pk(catalog, meta->table, col);
            if (covered_by_pk)
            {
                const std::string out_name = "orqgroup_dk_" + col + "_"
                    + std::to_string(idx++);
                s.orqgroup_aggregate_kinds.push_back(
                    PhysicalAggregateKind::kMin);
                s.orqgroup_aggregate_inputs.push_back(*key_step);
                s.orqgroup_aggregate_outputs.push_back(out_name);
                plan.results.push_back({out_name, col, meta->table, col});
                continue;
            }
            if (meta->bit_width > kMaxSortKeyBits)
            {
                error = "group key '" + col + "' has bit width "
                      + std::to_string(meta->bit_width)
                      + ", above the oblivious sort limit of 62, and no "
                        "same-table primary key in the GROUP BY covers it";
                return plan;
            }
            const std::string out_name = "orqgroup_k_" + col + "_"
                + std::to_string(idx++);
            s.orqgroup_key_inputs.push_back(*key_step);
            s.orqgroup_key_outputs.push_back(out_name);
            plan.results.push_back({out_name, col, meta->table, col});
        }

        // AVG per group is lowered to a per-group SUM and COUNT computed inside
        // the same aggregate operator (so both align with the group rows),
        // followed by an oblivious element-wise division. This mirrors ORQ
        // TPC-H q1's `Sum / Count` finalize, but keeps COUNT secret.
        struct PendingDiv
        {
            std::string sum_step;
            std::string count_step;
            std::string avg_output;
        };
        std::vector<PendingDiv> pending_divs;

        for (const auto& agg : group->aggregates)
        {
            if (agg.kind == AggregateKind::kAvg)
            {
                std::string measure;
                if (agg.expression)
                {
                    measure = emit_expression_steps(plan.steps, *agg.expression,
                                                    idx, &rel.columns);
                }
                else
                {
                    auto found = find_relation_column(rel, agg.table, agg.column);
                    if (!found)
                    {
                        error = "avg column '" + agg.column
                              + "' not found in general relation";
                        return plan;
                    }
                    measure = *found;
                }

                const std::string sum_out = "orqgroup_avs_"
                    + agg.result_alias + "_" + std::to_string(idx++);
                const std::string cnt_out = "orqgroup_avc_"
                    + agg.result_alias + "_" + std::to_string(idx++);
                const std::string avg_out = "orqgroup_a_"
                    + agg.result_alias + "_" + std::to_string(idx++);

                s.orqgroup_aggregate_kinds.push_back(PhysicalAggregateKind::kSum);
                s.orqgroup_aggregate_inputs.push_back(measure);
                s.orqgroup_aggregate_outputs.push_back(sum_out);

                s.orqgroup_aggregate_kinds.push_back(
                    PhysicalAggregateKind::kCount);
                s.orqgroup_aggregate_inputs.push_back("");
                s.orqgroup_aggregate_outputs.push_back(cnt_out);

                pending_divs.push_back({sum_out, cnt_out, avg_out});
                plan.results.push_back({avg_out, agg.result_alias});
                continue;
            }

            const std::string out_name = "orqgroup_a_" + agg.result_alias + "_"
                + std::to_string(idx++);
            if (agg.kind == AggregateKind::kCountStar
                || agg.kind == AggregateKind::kCount)
            {
                if (agg.expression)
                {
                    error = "orq route does not support COUNT over expressions";
                    return plan;
                }
                s.orqgroup_aggregate_kinds.push_back(
                    PhysicalAggregateKind::kCount);
                s.orqgroup_aggregate_inputs.push_back("");
            }
            else if (agg.kind == AggregateKind::kSum
                     || agg.kind == AggregateKind::kMin
                     || agg.kind == AggregateKind::kMax)
            {
                std::string measure;
                if (agg.expression)
                {
                    // MIN/MAX over a derived column would need the comparison
                    // network to run on the expression's domain; like the
                    // scalar aggregate path, this one supports only SUM.
                    if (agg.kind != AggregateKind::kSum)
                    {
                        error = "orq route does not support MIN/MAX over "
                                "expressions";
                        return plan;
                    }
                    // Materialize e.g. l_extendedprice * (1 - l_discount)
                    // against the joined relation's columns, then SUM the
                    // derived column. This is the core TPC-H aggregate shape
                    // (Q1/Q3/Q5/Q10).
                    measure = emit_expression_steps(plan.steps, *agg.expression,
                                                    idx, &rel.columns);
                }
                else
                {
                    auto found = find_relation_column(rel, agg.table, agg.column);
                    if (!found)
                    {
                        error = "aggregate column '" + agg.column
                              + "' not found in general relation";
                        return plan;
                    }
                    measure = *found;
                }
                s.orqgroup_aggregate_kinds.push_back(
                    agg.kind == AggregateKind::kSum
                        ? PhysicalAggregateKind::kSum
                        : (agg.kind == AggregateKind::kMin
                               ? PhysicalAggregateKind::kMin
                               : PhysicalAggregateKind::kMax));
                s.orqgroup_aggregate_inputs.push_back(measure);
            }
            else
            {
                error = "orq route GROUP BY supports only COUNT, SUM, MIN and "
                        "MAX";
                return plan;
            }
            s.orqgroup_aggregate_outputs.push_back(out_name);
            plan.results.push_back({out_name, agg.result_alias});
        }

        // The servers reject a group step without an aggregate and end the job
        // (query_protocol.cpp), so refuse the query here.
        if (s.orqgroup_aggregate_kinds.empty())
        {
            error = "GROUP BY needs an aggregate in the SELECT list; add COUNT(*)";
            return plan;
        }

        plan.validity_step = s.output;
        plan.steps.push_back(std::move(s));

        // Divide each group's SUM by its COUNT. Runs after the aggregate step
        // so both operands are materialized in the value map.
        for (const auto& pd : pending_divs)
        {
            LoweredStep d;
            d.op = PhysicalOp::kArithDiv;
            d.input = pd.sum_step;
            d.input_b = pd.count_step;
            d.output = pd.avg_output;
            plan.steps.push_back(std::move(d));
        }
        return plan;
    }

    if (aggregate)
    {
        plan.is_aggregate = true;
        if (aggregate->kind == AggregateKind::kCount && aggregate->distinct)
        {
            if (route != ExecutionRoute::kOrq)
            {
                error = "COUNT(DISTINCT) over general joins requires the orq "
                        "route";
                return plan;
            }
            auto col = find_relation_column(rel, aggregate->table,
                                            aggregate->column);
            if (!col)
            {
                error = "COUNT(DISTINCT) column '" + aggregate->column
                      + "' not found in general relation";
                return plan;
            }
            const IrColumn* dmeta = find_relation_meta(rel, aggregate->table,
                                                       aggregate->column);
            if (dmeta && dmeta->bit_width > 62)
            {
                error = "COUNT(DISTINCT) column '" + aggregate->column
                      + "' exceeds the oblivious sort limit of 62 bits";
                return plan;
            }
            LoweredStep s;
            s.op = PhysicalOp::kOrqCountDistinct;
            s.output = "orqcd_v_0";
            s.orqcd_distinct_input = *col;
            s.orqcd_validity_input = rel.validity;
            s.orqcd_output = "cntd_0";
            plan.steps.push_back(std::move(s));
            plan.is_aggregate = false;
            plan.validity_step = "orqcd_v_0";
            plan.results.push_back({"cntd_0", aggregate->result_alias});
            return plan;
        }
        if (aggregate->kind == AggregateKind::kCountStar
            || aggregate->kind == AggregateKind::kCount)
        {
            if (rel.validity.empty())
            {
                LoweredStep s;
                s.op = PhysicalOp::kCountStar;
                s.output = "count_0";
                s.static_value = rel.row_bound;
                plan.steps.push_back(std::move(s));
                plan.results.push_back({"count_0", aggregate->result_alias});
            }
            else
            {
                LoweredStep s;
                s.op = PhysicalOp::kCount;
                s.output = "count_0";
                s.input = rel.validity;
                plan.steps.push_back(std::move(s));
                plan.results.push_back({"count_0", aggregate->result_alias});
            }
            return plan;
        }

        std::string measure;
        int bit_width = 64;
        if (aggregate->expression)
        {
            measure = emit_expression_steps(plan.steps, *aggregate->expression,
                                            idx, &rel.columns);
            bit_width = 64;
        }
        else
        {
            auto found = find_relation_column(rel, aggregate->table,
                                              aggregate->column);
            const IrColumn* meta = find_relation_meta(rel, aggregate->table,
                                                      aggregate->column);
            if (!found || !meta)
            {
                error = "aggregate column '" + aggregate->table + "."
                      + aggregate->column + "' not found in general relation";
                return plan;
            }
            measure = *found;
            bit_width = meta->bit_width;
        }

        if (aggregate->kind == AggregateKind::kMin
            || aggregate->kind == AggregateKind::kMax)
        {
            if (route != ExecutionRoute::kOrq)
            {
                error = "MIN/MAX over general joins requires the orq route";
                return plan;
            }
            if (aggregate->expression)
            {
                error = "orq route does not support MIN/MAX over expressions";
                return plan;
            }
            if (rel.validity.empty())
            {
                error = "orq route MIN/MAX requires a validity mask "
                        "(join/filter output)";
                return plan;
            }
            // Scalar reduction: one group over all valid rows.
            LoweredStep s;
            s.op = PhysicalOp::kOrqGroupAggregate;
            s.output = "orqgroup_v_0";
            s.orqgroup_validity_input = rel.validity;
            s.orqgroup_aggregate_kinds.push_back(
                aggregate->kind == AggregateKind::kMin
                    ? PhysicalAggregateKind::kMin
                    : PhysicalAggregateKind::kMax);
            s.orqgroup_aggregate_inputs.push_back(measure);
            const std::string out_name =
                aggregate->kind == AggregateKind::kMin ? "min_0" : "max_0";
            s.orqgroup_aggregate_outputs.push_back(out_name);
            plan.steps.push_back(std::move(s));
            plan.is_aggregate = false;
            plan.validity_step = "orqgroup_v_0";
            plan.results.push_back({out_name, aggregate->result_alias});
            return plan;
        }

        if (aggregate->kind == AggregateKind::kSum)
        {
            LoweredStep s;
            s.op = rel.validity.empty() ? PhysicalOp::kSum
                                        : PhysicalOp::kMaskedSum;
            s.output = rel.validity.empty() ? "sum_0" : "msum_0";
            s.input = rel.validity.empty() ? measure : rel.validity;
            s.input_b = rel.validity.empty() ? "" : measure;
            s.bit_width = bit_width;
            plan.steps.push_back(std::move(s));
            plan.results.push_back({plan.steps.back().output,
                                    aggregate->result_alias});
            return plan;
        }

        if (aggregate->kind == AggregateKind::kAvg)
        {
            LoweredStep sum;
            sum.op = rel.validity.empty() ? PhysicalOp::kSumSecret
                                          : PhysicalOp::kMaskedSumSecret;
            sum.output = "sum_secret_0";
            sum.input = rel.validity.empty() ? measure : rel.validity;
            sum.input_b = rel.validity.empty() ? "" : measure;
            sum.bit_width = bit_width;
            plan.steps.push_back(std::move(sum));

            LoweredStep cnt;
            cnt.op = rel.validity.empty() ? PhysicalOp::kCountStar
                                          : PhysicalOp::kCountSecret;
            cnt.output = "count_secret_0";
            cnt.input = rel.validity;
            cnt.static_value = rel.row_bound;
            plan.steps.push_back(std::move(cnt));

            LoweredStep avg;
            avg.op = PhysicalOp::kAvgFinalize;
            avg.output = "avg_0";
            avg.input = "sum_secret_0";
            avg.input_b = "count_secret_0";
            plan.steps.push_back(std::move(avg));
            plan.results.push_back({"avg_0", aggregate->result_alias});
            return plan;
        }

        error = "unsupported aggregate over general join";
        return plan;
    }

    if (project)
    {
        plan.is_aggregate = false;
        for (size_t i = 0; i < project->columns.size(); ++i)
        {
            const std::string& col = project->columns[i];
            const std::string table =
                i < project->tables.size() ? project->tables[i] : std::string{};
            auto found = find_relation_column(rel, table, col);
            if (!found)
            {
                error = "projected column '" + table + "." + col
                      + "' not found in general relation";
                return plan;
            }
            std::string result_step = *found;
            if (!rel.validity.empty())
            {
                LoweredStep s;
                s.op = PhysicalOp::kArithMul;
                s.output = "pmask_" + std::to_string(idx++);
                s.input = rel.validity;
                s.input_b = *found;
                plan.steps.push_back(std::move(s));
                result_step = plan.steps.back().output;
            }
            plan.results.push_back({result_step, col, table, col});
        }
        plan.validity_step = rel.validity;
        return plan;
    }

    error = "bare general join without aggregate or projection is not supported";
    return plan;
}

/// Extract the bottom fact scan from a chain of filters / filter trees.
const SecScan* find_bottom_scan(const SecIrNode* node)
{
    while (node)
    {
        if (auto* scan = std::get_if<SecScan>(node)) return scan;
        if (auto* f = std::get_if<SecFilter>(node))
        {
            node = f->child.get();
            continue;
        }
        if (auto* ft = std::get_if<SecFilterTree>(node))
        {
            node = ft->child.get();
            continue;
        }
        break;
    }
    return nullptr;
}

// Does a predicate tree carry an uncorrelated scalar-subquery atom?
bool predicate_has_subquery(const SecPredicate& p)
{
    if (p.kind == SecPredKind::kAtom) return static_cast<bool>(p.subquery);
    for (const auto& c : p.children)
    {
        if (c && predicate_has_subquery(*c)) return true;
    }
    return false;
}

// Does a single-table IR chain (aggregate / filter / project over a scan) carry
// a scalar-subquery predicate anywhere? Used to route such queries through the
// general-relation lowering, which understands scalar subqueries.
bool ir_has_scalar_subquery(const SecIrNode& node)
{
    return std::visit([](const auto& n) -> bool
    {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, SecFilterTree>)
        {
            if (n.predicate && predicate_has_subquery(*n.predicate)) return true;
            return n.child && ir_has_scalar_subquery(*n.child);
        }
        else if constexpr (std::is_same_v<T, SecAggregate>
                           || std::is_same_v<T, SecFilter>
                           || std::is_same_v<T, SecProject>
                           || std::is_same_v<T, SecGroupAggregate>)
        {
            return n.child && ir_has_scalar_subquery(*n.child);
        }
        else
        {
            return false;
        }
    }, node);
}

// Does a single-table IR chain carry a SecFilterTree? build_ir emits one for
// every WHERE that is not a flat AND of atoms (OR / NOT anywhere, or a scalar
// subquery). collect_ir_components rejects the node, so such a chain must take
// the general-relation path, which evaluates the whole tree as masks, or be
// refused (WHERE contract of build_ir(query, error) in secure_ir.cpp).
bool ir_has_filter_tree(const SecIrNode& node)
{
    return std::visit([](const auto& n) -> bool
    {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, SecFilterTree>)
        {
            return true;
        }
        else if constexpr (std::is_same_v<T, SecAggregate>
                           || std::is_same_v<T, SecFilter>
                           || std::is_same_v<T, SecProject>
                           || std::is_same_v<T, SecGroupAggregate>)
        {
            return n.child && ir_has_filter_tree(*n.child);
        }
        else
        {
            return false;
        }
    }, node);
}

// Lower a single-table scalar aggregate whose WHERE is a SecFilterTree (a
// scalar subquery, or an OR / NOT) or that has a post-aggregate divisor,
// through the general-relation path (which evaluates the tree as masks over all
// rows and broadcasts an inner secret scalar). Supports SUM / COUNT scalar outer
// aggregates; anything else is an explicit error.
LoweredPlan lower_orq_scalar_relation_ir(const SecIrNode& root,
                                         const Catalog* catalog,
                                         std::string& error)
{
    LoweredPlan plan;
    error.clear();
    int idx = 0;

    const SecAggregate* agg = std::get_if<SecAggregate>(&root);
    if (!agg || agg->expression)
    {
        error = "scalar-subquery outer must be a plain scalar aggregate";
        return plan;
    }

    GeneralRelation rel = lower_general_relation(*agg->child, plan, idx,
                                                 ExecutionRoute::kOrq, catalog,
                                                 error);
    if (!error.empty()) return plan;

    // Post-aggregate divisor: keep the aggregate secret, floor-divide by the
    // public constant, then reveal (Q17's `sum(l_extendedprice) / 7.0`).
    auto emit_div_reveal = [&](const std::string& secret_scalar)
    {
        LoweredStep d;
        d.op = PhysicalOp::kArithDivConst;
        d.output = "postdiv_0";
        d.input = secret_scalar;
        d.static_value = agg->post_div;
        d.bit_width = 64;
        plan.steps.push_back(std::move(d));
        LoweredStep r;
        r.op = PhysicalOp::kRevealScalar;
        r.output = "reveal_0";
        r.input = "postdiv_0";
        plan.steps.push_back(std::move(r));
        plan.results.push_back({"reveal_0", agg->result_alias});
        plan.is_aggregate = true;
    };

    if (agg->kind == AggregateKind::kSum)
    {
        auto measure = find_relation_column(rel, agg->table, agg->column);
        const IrColumn* meta = find_relation_meta(rel, agg->table, agg->column);
        if (!measure || !meta)
        {
            error = "scalar-subquery outer SUM column '" + agg->column
                  + "' not found";
            return plan;
        }
        const bool divide = agg->post_div != 1;
        LoweredStep s;
        if (divide)
        {
            s.op = rel.validity.empty() ? PhysicalOp::kSumSecret
                                        : PhysicalOp::kMaskedSumSecret;
        }
        else
        {
            s.op = rel.validity.empty() ? PhysicalOp::kSum
                                        : PhysicalOp::kMaskedSum;
        }
        s.output = rel.validity.empty() ? "sum_0" : "msum_0";
        s.input = rel.validity.empty() ? *measure : rel.validity;
        s.input_b = rel.validity.empty() ? "" : *measure;
        s.bit_width = std::max(meta->bit_width, 64);
        plan.steps.push_back(std::move(s));
        if (divide)
        {
            emit_div_reveal(plan.steps.back().output);
        }
        else
        {
            plan.results.push_back({plan.steps.back().output,
                                    agg->result_alias});
            plan.is_aggregate = true;
        }
        return plan;
    }
    if (agg->kind == AggregateKind::kCount
        || agg->kind == AggregateKind::kCountStar)
    {
        const bool divide = agg->post_div != 1;
        LoweredStep s;
        if (rel.validity.empty())
        {
            s.op = PhysicalOp::kCountStar;
            s.output = "cnt_0";
            // Public row bound: the division is public arithmetic.
            s.static_value = divide ? rel.row_bound / agg->post_div
                                    : rel.row_bound;
            plan.steps.push_back(std::move(s));
            plan.results.push_back({plan.steps.back().output,
                                    agg->result_alias});
            plan.is_aggregate = true;
            return plan;
        }
        s.op = divide ? PhysicalOp::kCountSecret : PhysicalOp::kCount;
        s.output = "cnt_0";
        s.input = rel.validity;
        plan.steps.push_back(std::move(s));
        if (divide)
        {
            emit_div_reveal(plan.steps.back().output);
        }
        else
        {
            plan.results.push_back({plan.steps.back().output,
                                    agg->result_alias});
            plan.is_aggregate = true;
        }
        return plan;
    }

    error = "scalar aggregate over a scalar-subquery or OR / NOT WHERE (or with a "
            "post-aggregate divisor) supports only SUM / COUNT, not AVG / MIN / MAX";
    return plan;
}

} // anonymous namespace

void set_bucket_join_sort_cost_ratio(double c_q_over_c_row)
{
    if (c_q_over_c_row > 0.0)
    {
        g_bucket_join_sort_cost_ratio = c_q_over_c_row;
    }
}

void set_degree_compact_cost_ratio(double c_compact_over_c_row)
{
    if (c_compact_over_c_row > 0.0)
    {
        g_degree_compact_cost_ratio = c_compact_over_c_row;
    }
}

// -----------------------------------------------------------------------
// lower_ir (with Catalog) — handles index-aware and supported multi-table IR
// -----------------------------------------------------------------------

namespace
{

/// One lowering pass of `root` on `route`. On the orq route every bucket-join
/// site takes the member tl_bucket_family.choice names for it (plain when the
/// driver below is not enumerating).
LoweredPlan lower_ir_single(const SecIrNode& root,
                            const Catalog* catalog,
                            ExecutionRoute route,
                            std::string& error)
{
    // Post-aggregate division is implemented on the orq general-relation path only.
    if (route != ExecutionRoute::kOrq && scalar_aggregate_post_div(root) != 1)
    {
        error = "aggregate division (sum(..)/const) requires the orq route";
        return LoweredPlan{};
    }

    if (contains_sec_join(root))
    {
        return lower_general_join_ir(root, catalog, route, error);
    }

    // A joinless SecGroupAggregate (single-table GROUP BY) lowers on the orq
    // route through the same general-relation group path as group-over-join;
    // lower_general_join_ir does not require a join below the group node.
    if (route == ExecutionRoute::kOrq && std::get_if<SecGroupAggregate>(&root))
    {
        return lower_general_join_ir(root, catalog, route, error);
    }

    // A single-table scalar aggregate whose WHERE carries a scalar subquery, an
    // OR / NOT (both arrive as a SecFilterTree) or a post-aggregate divisor must
    // route through the general-relation path (which evaluates the tree as
    // masks, broadcasts the inner secret scalar / divides before the reveal);
    // the base single-table path only understands literal predicates.
    if (route == ExecutionRoute::kOrq && std::get_if<SecAggregate>(&root)
        && (ir_has_filter_tree(root)
            || scalar_aggregate_post_div(root) != 1))
    {
        return lower_orq_scalar_relation_ir(root, catalog, error);
    }

    // WHERE contract: a single-table projection, or a scalar aggregate on
    // a non-orq route, has no lowering that evaluates a SecFilterTree and is
    // refused by name.
    if ((std::get_if<SecAggregate>(&root) || std::get_if<SecProject>(&root))
        && ir_has_filter_tree(root))
    {
        error = std::string("single-table ")
              + (std::get_if<SecProject>(&root) ? "projection" : "scalar aggregate")
              + " whose WHERE has OR / NOT or a scalar subquery is not supported on the "
              + execution_route_name(route)
              + " route (only SUM / COUNT scalar aggregates on the orq route evaluate "
                "such a WHERE)";
        return LoweredPlan{};
    }

    // Any remaining shape is single-table: all real joins lower through
    // lower_general_join_ir above. Delegate to the single-table builder; error
    // otherwise.
    IrComponents parts;
    if (collect_ir_components(root, parts))
    {
        return lower_ir(root, error);
    }
    error = "unsupported IR shape for lowering";
    return LoweredPlan{};
}

/// Largest bucket count of the plan family; also bounds plan size.
constexpr int64_t kMaxBucketJoinK = 32;
/// Join trees with at most this many bucket-join sites enumerate the product
/// of per-site members; deeper ones take one shared member at every site.
constexpr int kMaxProductBucketSites = 2;

/// The members of the family at one site: plain, then each K in {1, 2, 4, ..., 32}.
std::vector<int64_t> bucket_family_site_options()
{
    std::vector<int64_t> options{0};
    for (int64_t k = 1; k <= kMaxBucketJoinK; k *= 2) options.push_back(k);
    return options;
}

std::string bucket_choice_label(const std::vector<int64_t>& choice)
{
    std::string label;
    for (const int64_t k : choice)
    {
        if (!label.empty()) label += "/";
        label += k > 0 ? "K" + std::to_string(k) : "plain";
    }
    return label;
}

/// Bucket-join plan-family driver (the paper's property (ii), cost-based plan
/// choice). Pass 0 lowers every bucket-join site plain; it discovers the sites
/// (their number and visit order are a deterministic function of the IR, the
/// catalog and the design's public geometry) and is itself the all-plain
/// member. Every other member pins each site to plain or to a bucketed grid
/// with K in {1, 2, 4, ..., 32}; members are lowered in full, downstream
/// included, priced by price_lowered_plan with the thread's cost model, and the
/// cheapest is returned (strict <, so ties keep plain, then the smaller K).
/// Whichever member a database selects, the returned price is the family
/// minimum, and a minimum over a fixed family moves no more than its steepest
/// member.
LoweredPlan lower_ir_bucket_family(const SecIrNode& root,
                                   const Catalog* catalog,
                                   std::string& error)
{
    BucketFamilyState& st = tl_bucket_family;
    struct ResetOnExit
    {
        BucketFamilyState& state;
        ~ResetOnExit() { state = BucketFamilyState{}; }
    } reset{st};
    st.enumerating = true;

    if (tl_bucket_member_override != nullptr)
    {
        // One pinned member (BucketFamilyMemberScope): lower it alone.
        LoweredPlan pinned = lower_ir_single(root, catalog, ExecutionRoute::kOrq, error);
        tl_last_bucket_family = {st.next_site, !st.infeasible};
        return pinned;
    }

    st.choice.clear();
    st.next_site = 0;
    st.infeasible = false;
    LoweredPlan all_plain = lower_ir_single(root, catalog, ExecutionRoute::kOrq, error);
    const int sites = st.next_site;
    tl_last_bucket_family = {sites, true};
    if (!error.empty() || sites == 0) return all_plain;

    const std::vector<int64_t> options = bucket_family_site_options();
    const std::vector<std::vector<int64_t>> members = bucket_family_members(sites);

    const Catalog& price_catalog = catalog != nullptr ? *catalog : Catalog::instance();
    const PlanCostModel model = active_cost_model();
    const double plain_price = price_lowered_plan(all_plain, price_catalog, model);
    LoweredPlan best;
    std::vector<int64_t> best_choice;
    double best_price = std::numeric_limits<double>::infinity();
    std::vector<int64_t> best_bucketed_choice;
    double best_bucketed_price = std::numeric_limits<double>::infinity();
    int member_errors = 0;
    std::string first_member_error;
    for (const auto& member : members)
    {
        const bool is_all_plain =
            std::all_of(member.begin(), member.end(), [](int64_t k) { return k == 0; });
        LoweredPlan candidate;
        if (is_all_plain)
        {
            candidate = all_plain;
        }
        else
        {
            st.choice = member;
            st.next_site = 0;
            st.infeasible = false;
            std::string member_error;
            candidate = lower_ir_single(root, catalog, ExecutionRoute::kOrq, member_error);
            if (!member_error.empty())
            {
                // Member lowering errors are structural (the same columns and
                // shapes at every database), so skipping the member keeps the
                // family public.
                if (member_errors++ == 0)
                {
                    first_member_error = bucket_choice_label(member) + ": " + member_error;
                }
                continue;
            }
            if (st.infeasible) continue;
            if (st.next_site != sites)
            {
                error = "bucket-join plan family: member " + bucket_choice_label(member)
                        + " visited " + std::to_string(st.next_site)
                        + " join sites, the all-plain pass " + std::to_string(sites);
                return LoweredPlan{};
            }
        }
        const double price = is_all_plain
                                 ? plain_price
                                 : price_lowered_plan(candidate, price_catalog, model);
        if (!std::isfinite(price))
        {
            error = "bucket-join plan family: member " + bucket_choice_label(member)
                    + " has a non-finite price (a pairing-class operator on the orq"
                      " route, or a cost model without c_pair)";
            return LoweredPlan{};
        }
        if (!is_all_plain && price < best_bucketed_price)
        {
            best_bucketed_price = price;
            best_bucketed_choice = member;
        }
        if (price < best_price)
        {
            best_price = price;
            best_choice = member;
            best = std::move(candidate);
        }
    }
    if (member_errors > 0)
    {
        std::cerr << "[planner] bucket-join plan family: " << member_errors
                  << " member(s) failed to lower and were skipped; first: "
                  << first_member_error << "\n";
    }

    std::string summary = "price-min over {";
    for (size_t i = 0; i < options.size(); ++i)
    {
        if (i > 0) summary += ",";
        summary += options[i] > 0 ? "K" + std::to_string(options[i]) : "plain";
    }
    summary += "}: " + bucket_choice_label(best_choice) + " price "
               + std::to_string(std::llround(best_price)) + " vs plain "
               + std::to_string(std::llround(plain_price));
    if (!best_bucketed_choice.empty())
    {
        summary += "; best bucketed " + bucket_choice_label(best_bucketed_choice) + " price "
                   + std::to_string(std::llround(best_bucketed_price));
    }
    // Each site keeps its own member line (plain, or the bucketed K with the
    // number of buckets it emitted) followed by the family summary.
    for (auto& rw : best.auxiliary_rewrites)
    {
        if (rw.kind == "bucket_join") rw.reason += "; " + summary;
    }
    return best;
}

} // anonymous namespace

std::vector<std::vector<int64_t>> bucket_family_members(int sites)
{
    const std::vector<int64_t> options = bucket_family_site_options();
    std::vector<std::vector<int64_t>> members;
    if (sites <= 0) return members;
    if (sites <= kMaxProductBucketSites)
    {
        members.emplace_back();
        for (int site = 0; site < sites; ++site)
        {
            std::vector<std::vector<int64_t>> next;
            for (const auto& prefix : members)
            {
                for (const int64_t option : options)
                {
                    next.push_back(prefix);
                    next.back().push_back(option);
                }
            }
            members = std::move(next);
        }
        return members;
    }
    for (const int64_t option : options)
    {
        members.emplace_back(static_cast<size_t>(sites), option);
    }
    return members;
}

LoweredPlan lower_ir(const SecIrNode& root,
                     const Catalog* catalog,
                     ExecutionRoute route,
                     std::string& error)
{
    if (route == ExecutionRoute::kOrq && !tl_bucket_family.enumerating)
    {
        return lower_ir_bucket_family(root, catalog, error);
    }
    return lower_ir_single(root, catalog, route, error);
}

// -----------------------------------------------------------------------
// lowered_plan_dump — human-readable plan text
// -----------------------------------------------------------------------

std::string lowered_plan_dump(const LoweredPlan& plan)
{
    std::ostringstream os;
    os << "LoweredPlan (" << plan.steps.size() << " steps, "
       << (plan.is_aggregate ? "aggregate" : "columnar") << ")\n";

    for (size_t i = 0; i < plan.steps.size(); ++i)
    {
        const auto& s = plan.steps[i];
        os << "  [" << i << "] " << physical_op_str(s.op)
           << " -> " << s.output;

        switch (s.op)
        {
        case PhysicalOp::kScan:
            os << "  table=" << s.table << " column=" << s.column;
            break;
        case PhysicalOp::kFilterEq:
        case PhysicalOp::kFilterLess:
            os << "  input=" << s.input
               << " literal=" << s.literal
               << " w=" << s.bit_width;
            break;
        case PhysicalOp::kProject:
            os << "  input=" << s.input;
            break;
        case PhysicalOp::kCount:
        case PhysicalOp::kCountSecret:
            os << "  input=" << s.input;
            break;
        case PhysicalOp::kCountStar:
            os << "  static=" << s.static_value;
            break;
        case PhysicalOp::kSum:
        case PhysicalOp::kSumSecret:
            os << "  input=" << s.input << " w=" << s.bit_width;
            break;
        case PhysicalOp::kMaskedSum:
        case PhysicalOp::kMaskedSumSecret:
            os << "  mask=" << s.input << " col=" << s.input_b
               << " w=" << s.bit_width;
            break;
        case PhysicalOp::kRevealScalar:
            os << "  input=" << s.input;
            break;
        case PhysicalOp::kMaskAnd:
            os << "  a=" << s.input << " b=" << s.input_b;
            break;
        case PhysicalOp::kBoolNot:
            os << "  input=" << s.input;
            break;
        case PhysicalOp::kAvgFinalize:
            os << "  sum=" << s.input << " count=" << s.input_b;
            break;
        case PhysicalOp::kArithAdd:
        case PhysicalOp::kArithSub:
        case PhysicalOp::kArithMul:
        case PhysicalOp::kArithEqual:
        case PhysicalOp::kArithLess:
            os << "  a=" << s.input << " b=" << s.input_b
               << " w=" << s.bit_width;
            break;
        case PhysicalOp::kArithDivConst:
            os << "  a=" << s.input << " c=" << s.static_value;
            break;
        case PhysicalOp::kArithDiv:
        case PhysicalOp::kMaskOr:
            os << "  a=" << s.input << " b=" << s.input_b;
            break;
        case PhysicalOp::kIndexGather:
        {
            // `windows` is the number of disjoint runs, `rows` the number of rows
            // read.
            int64_t gather_rows = 0;
            for (const auto& w : s.windows)
            {
                gather_rows += w.second;
            }
            os << "  aux=" << s.auxiliary_name
               << " base=" << s.table
               << " windows=" << s.windows.size()
               << " rows=" << gather_rows
               << " cols=[";
            for (size_t i = 0; i < s.gather_columns.size(); ++i)
            {
                if (i > 0) os << ",";
                os << s.gather_columns[i] << "->" << s.gather_outputs[i];
            }
            os << "]";
            break;
        }
        case PhysicalOp::kMaterializedJoinEq:
            os << "  left_v=" << (s.left_validity_input.empty()
                                      ? "<all-1>"
                                      : s.left_validity_input)
               << " left_key=" << s.left_key_input
               << " right_v=" << (s.right_validity_input.empty()
                                       ? "<all-1>"
                                       : s.right_validity_input)
               << " right_key=" << s.right_key_input
               << " row_bound=" << s.join_row_bound
               << " left_payload=[";
            for (size_t i = 0; i < s.left_payload_inputs.size(); ++i)
            {
                if (i > 0) os << ",";
                os << s.left_payload_inputs[i] << "->"
                   << s.left_payload_outputs[i];
            }
            os << "] right_payload=[";
            for (size_t i = 0; i < s.right_payload_inputs.size(); ++i)
            {
                if (i > 0) os << ",";
                os << s.right_payload_inputs[i] << "->"
                   << s.right_payload_outputs[i];
            }
            os << "]";
            break;
        case PhysicalOp::kOrqJoinAgg:
            os << "  left_v=" << (s.left_validity_input.empty()
                                      ? "<all-1>"
                                      : s.left_validity_input)
               << " left_key=" << s.left_key_input
               << " right_v=" << (s.right_validity_input.empty()
                                       ? "<all-1>"
                                       : s.right_validity_input)
               << " right_key=" << s.right_key_input
               << " left_payload=[";
            for (size_t i = 0; i < s.orq_left_payload_inputs.size(); ++i)
            {
                if (i > 0) os << ",";
                os << s.orq_left_payload_inputs[i] << "->"
                   << s.orq_left_payload_outputs[i];
            }
            os << "] aggs=[";
            for (size_t i = 0; i < s.orq_aggregate_kinds.size(); ++i)
            {
                if (i > 0) os << ",";
                os << (s.orq_aggregate_kinds[i]
                       == PhysicalAggregateKind::kCount ? "count" : "sum")
                   << "(" << s.orq_aggregate_inputs[i] << ")->"
                   << s.orq_aggregate_outputs[i];
            }
            os << "]";
            break;
        case PhysicalOp::kOrqJoin:
            os << "  keys=[";
            for (size_t i = 0; i < s.orqjoin_left_key_inputs.size(); ++i)
            {
                if (i > 0) os << ",";
                os << s.orqjoin_left_key_inputs[i] << "="
                   << s.orqjoin_right_key_inputs[i];
            }
            os << "] row_bound=" << s.orqjoin_row_bound
               << " left_payload=[";
            for (size_t i = 0; i < s.orqjoin_left_payload_inputs.size(); ++i)
            {
                if (i > 0) os << ",";
                os << s.orqjoin_left_payload_inputs[i] << "->"
                   << s.orqjoin_left_payload_outputs[i];
            }
            os << "] right_payload=[";
            for (size_t i = 0; i < s.orqjoin_right_payload_inputs.size(); ++i)
            {
                if (i > 0) os << ",";
                os << s.orqjoin_right_payload_inputs[i] << "->"
                   << s.orqjoin_right_payload_outputs[i];
            }
            os << "]";
            break;
        case PhysicalOp::kOrqGroupAggregate:
            os << "  keys=[";
            for (size_t i = 0; i < s.orqgroup_key_inputs.size(); ++i)
            {
                if (i > 0) os << ",";
                os << s.orqgroup_key_inputs[i] << "->"
                   << s.orqgroup_key_outputs[i];
            }
            os << "] valid=" << (s.orqgroup_validity_input.empty()
                                     ? "<all-1>"
                                     : s.orqgroup_validity_input)
               << " aggs=[";
            for (size_t i = 0; i < s.orqgroup_aggregate_kinds.size(); ++i)
            {
                if (i > 0) os << ",";
                os << (s.orqgroup_aggregate_kinds[i]
                       == PhysicalAggregateKind::kCount ? "count" : "sum")
                   << "(" << s.orqgroup_aggregate_inputs[i] << ")->"
                   << s.orqgroup_aggregate_outputs[i];
            }
            os << "]";
            break;
        case PhysicalOp::kOrqCountDistinct:
            os << "  keys=[";
            for (size_t i = 0; i < s.orqcd_key_inputs.size(); ++i)
            {
                if (i > 0) os << ",";
                os << s.orqcd_key_inputs[i] << "->" << s.orqcd_key_outputs[i];
            }
            os << "] distinct=" << s.orqcd_distinct_input
               << " valid=" << (s.orqcd_validity_input.empty()
                                    ? "<all-1>" : s.orqcd_validity_input)
               << " ->" << s.orqcd_output;
            break;
        case PhysicalOp::kOrqCompact:
            os << "  valid=" << s.orqcompact_validity_input
               << " limit=" << s.orqcompact_limit
               << " carries=[";
            for (size_t i = 0; i < s.orqcompact_carry_inputs.size(); ++i)
            {
                if (i > 0) os << ",";
                os << s.orqcompact_carry_inputs[i] << "->"
                   << s.orqcompact_carry_outputs[i];
            }
            os << "]";
            break;
        case PhysicalOp::kConcatBool:
            os << "  parts=[";
            for (size_t i = 0; i < s.concat_inputs.size(); ++i)
            {
                if (i > 0) os << ",";
                os << s.concat_inputs[i];
            }
            os << "]";
            break;
        case PhysicalOp::kArithToBoolMask:
            os << "  input=" << s.input;
            break;
        case PhysicalOp::kBroadcastScalar:
            os << "  scalar=" << s.input << " shape=" << s.input_b;
            break;
        }
        os << "\n";
    }

    os << "  results:";
    for (const auto& r : plan.results)
    {
        os << " " << r.alias << "=" << r.step;
    }
    os << "\n";

    if (!plan.auxiliary_rewrites.empty())
    {
        os << "  auxiliary rewrites:\n";
        for (const auto& rw : plan.auxiliary_rewrites)
        {
            os << "    " << rw.dim_table << "." << rw.dim_column
               << " -> " << rw.auxiliary_name << " [" << rw.kind << "] "
               << (rw.applied ? "applied" : "skipped")
               << ": " << rw.reason << "\n";
        }
    }

    return os.str();
}

} // namespace privdex
