#include "privdex/planner/secure_ir.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace privdex
{

// -----------------------------------------------------------------------
// SecExpr factory methods
// -----------------------------------------------------------------------

SecExprPtr SecExpr::make_column(const std::string& tbl,
                                const std::string& col,
                                const std::string& type,
                                ShareDomain dom,
                                int bw)
{
    auto e = std::make_shared<SecExpr>();
    e->kind = SecExprKind::kColumnRef;
    e->table = tbl;
    e->column = col;
    e->logical_type = type;
    e->domain = dom;
    e->bit_width = bw;
    return e;
}

SecExprPtr SecExpr::make_literal(int64_t val)
{
    auto e = std::make_shared<SecExpr>();
    e->kind = SecExprKind::kLiteral;
    e->literal_value = val;
    e->logical_type = "int64";
    e->domain = ShareDomain::kArith;
    e->bit_width = 64;
    return e;
}

SecExprPtr SecExpr::make_binary(SecExprKind op, SecExprPtr l, SecExprPtr r)
{
    auto e = std::make_shared<SecExpr>();
    e->kind = op;
    e->left = std::move(l);
    e->right = std::move(r);
    // Binary arithmetic output is int64 / arith / 64 by convention.
    e->logical_type = "int64";
    e->domain = ShareDomain::kArith;
    e->bit_width = 64;
    return e;
}

// -----------------------------------------------------------------------
// SecPredicate factory methods
// -----------------------------------------------------------------------

SecPredicatePtr SecPredicate::make_atom(const std::string& tbl,
                                        const std::string& col,
                                        CompareOp op,
                                        int64_t lit,
                                        int bw)
{
    auto p = std::make_shared<SecPredicate>();
    p->kind = SecPredKind::kAtom;
    p->table = tbl;
    p->column = col;
    p->op = op;
    p->literal = lit;
    p->bit_width = bw;
    return p;
}

SecPredicatePtr SecPredicate::make_subquery_atom(const std::string& tbl,
                                                 const std::string& col,
                                                 CompareOp op, int bw,
                                                 SecIrNodeShared subquery)
{
    auto p = std::make_shared<SecPredicate>();
    p->kind = SecPredKind::kAtom;
    p->table = tbl;
    p->column = col;
    p->op = op;
    p->bit_width = bw;
    p->subquery = std::move(subquery);
    return p;
}

SecPredicatePtr SecPredicate::make_and(std::vector<SecPredicatePtr> c)
{
    auto p = std::make_shared<SecPredicate>();
    p->kind = SecPredKind::kAnd;
    p->children = std::move(c);
    return p;
}

SecPredicatePtr SecPredicate::make_or(std::vector<SecPredicatePtr> c)
{
    auto p = std::make_shared<SecPredicate>();
    p->kind = SecPredKind::kOr;
    p->children = std::move(c);
    return p;
}

SecPredicatePtr SecPredicate::make_not(SecPredicatePtr c)
{
    auto p = std::make_shared<SecPredicate>();
    p->kind = SecPredKind::kNot;
    p->children = {std::move(c)};
    return p;
}

// -----------------------------------------------------------------------
// ir_output_columns — compute the output schema of an IR node
// -----------------------------------------------------------------------

namespace
{

/// Resolve the IrColumn for a named column in the child's output schema.
const IrColumn* find_ir_column(const std::vector<IrColumn>& cols,
                               const std::string& name)
{
    for (const auto& c : cols)
    {
        if (c.name == name)
        {
            return &c;
        }
    }
    return nullptr;
}

const IrColumn* find_ir_column_ref(const std::vector<IrColumn>& cols,
                                   const std::string& table,
                                   const std::string& name)
{
    for (const auto& c : cols)
    {
        if (c.name == name && (table.empty() || c.table == table))
        {
            return &c;
        }
    }
    return nullptr;
}

} // anonymous namespace

std::vector<IrColumn> ir_output_columns(const SecIrNode& node)
{
    return std::visit([](const auto& n) -> std::vector<IrColumn>
    {
        using T = std::decay_t<decltype(n)>;

        if constexpr (std::is_same_v<T, SecScan>)
        {
            return n.columns;
        }
        else if constexpr (std::is_same_v<T, SecFilter>)
        {
            // Filter passes through child columns unchanged.
            auto child_cols = ir_output_columns(*n.child);
            return child_cols;
        }
        else if constexpr (std::is_same_v<T, SecProject>)
        {
            auto child_cols = ir_output_columns(*n.child);
            std::vector<IrColumn> out;
            out.reserve(n.columns.size());
            for (size_t i = 0; i < n.columns.size(); ++i)
            {
                const auto& name = n.columns[i];
                const std::string table =
                    (i < n.tables.size()) ? n.tables[i] : std::string{};
                if (const auto* c = find_ir_column_ref(child_cols, table, name))
                {
                    out.push_back(*c);
                }
            }
            return out;
        }
        else if constexpr (std::is_same_v<T, SecAggregate>)
        {
            // Aggregation always produces a single scalar column.
            IrColumn out;
            out.name = n.result_alias.empty() ? "agg" : n.result_alias;
            out.logical_type = "int64";
            out.domain = ShareDomain::kArith;
            out.bit_width = 64;
            return {out};
        }
        else if constexpr (std::is_same_v<T, SecJoin>)
        {
            auto left_cols = ir_output_columns(*n.left_child);
            auto right_cols = ir_output_columns(*n.right_child);
            left_cols.insert(left_cols.end(), right_cols.begin(), right_cols.end());
            return left_cols;
        }
        else if constexpr (std::is_same_v<T, SecGroupAggregate>)
        {
            // Output: group-by columns + one column per aggregate expression.
            std::vector<IrColumn> out;
            auto child_cols = ir_output_columns(*n.child);
            for (const auto& gc : n.group_columns)
            {
                const auto* col = find_ir_column(child_cols, gc);
                if (col)
                {
                    out.push_back(*col);
                }
            }
            for (const auto& agg : n.aggregates)
            {
                IrColumn c;
                c.name = agg.result_alias.empty() ? "agg" : agg.result_alias;
                c.logical_type = "int64";
                c.domain = ShareDomain::kArith;
                c.bit_width = 64;
                out.push_back(std::move(c));
            }
            return out;
        }
        else if constexpr (std::is_same_v<T, SecFilterTree>)
        {
            return ir_output_columns(*n.child);
        }
        else
        {
            return {};
        }
    }, node);
}

/// Map SQL binding identities (aliases) to physical table names for a query.
/// Column-bearing structures carry the alias in their `.table` field so that a
/// self-join's two arms stay distinct; the catalog is keyed by physical name,
/// so lookups must translate through this map first.
using AliasToPhysical = std::map<std::string, std::string>;

static AliasToPhysical build_alias_to_physical(const BoundQuery& query)
{
    AliasToPhysical out;
    for (const auto& t : query.tables)
    {
        out[t.alias] = t.table;
    }
    return out;
}

/// Resolve a (possibly aliased) table identity to its catalog entry. Falls back
/// to treating `name` as a physical name when no alias map is supplied or the
/// name is not a known alias (the common non-aliased case).
static const TableEntry* find_aliased_table(const Catalog* catalog,
                                            const std::string& name,
                                            const AliasToPhysical* a2p)
{
    if (!catalog) return nullptr;
    if (a2p)
    {
        auto it = a2p->find(name);
        if (it != a2p->end()) return catalog->find_table(it->second);
    }
    return catalog->find_table(name);
}

// Defined later in this file; forward-declared so the single-table builder can
// resolve string-literal predicates (dictionary surrogate) and read predicates
// carried in `where_expression` when the flat int-only list is empty.
static int64_t resolve_predicate_literal(const BoundPredicate& pred,
                                         const Catalog* catalog,
                                         const AliasToPhysical* a2p = nullptr);
static bool is_flat_conjunction(const BoundPredicateExprPtr& bp);
static void collect_atoms(
    const BoundPredicateExprPtr& bp,
    std::unordered_map<std::string, std::vector<const BoundPredicate*>>& out);
static SecPredicatePtr convert_bound_predicate(const BoundPredicateExprPtr& bp,
                                               const Catalog* catalog,
                                               const AliasToPhysical* a2p);

/// Does a bound predicate tree carry an uncorrelated scalar-subquery atom?
static bool bound_expr_has_subquery(const BoundPredicateExprPtr& bp)
{
    if (!bp) return false;
    if (bp->kind == BoundPredicateExpr::Kind::kAtom)
    {
        return static_cast<bool>(bp->atom.subquery);
    }
    for (const auto& c : bp->children)
    {
        if (bound_expr_has_subquery(c)) return true;
    }
    return false;
}

// -----------------------------------------------------------------------
// build_ir — translate BoundQuery into an IR tree
// -----------------------------------------------------------------------

SecIrNodePtr build_ir(const BoundQuery& query, std::string& error)
{
    if (!query.valid)
    {
        error = "cannot build IR from invalid BoundQuery: " + query.error;
        return nullptr;
    }

    // `query.table` is a binding identity (alias); resolve it to the physical
    // catalog name. For unaliased single-table queries the two coincide.
    const AliasToPhysical a2p = build_alias_to_physical(query);
    const auto* table = find_aliased_table(&Catalog::instance(), query.table,
                                           &a2p);
    if (!table)
    {
        error = "table '" + query.table + "' not in catalog";
        return nullptr;
    }

    // --- Scan node ---
    SecScan scan;
    scan.table = query.table;
    scan.physical_table = table->name;
    scan.row_count = table->row_count;
    scan.columns.reserve(table->columns.size());
    for (const auto& cm : table->columns)
    {
        scan.columns.push_back({cm.name, cm.logical_type, cm.domain,
                                cm.bit_width, query.table});
    }

    SecIrNodePtr current = std::make_unique<SecIrNode>(std::move(scan));

    // WHERE contract: every WHERE predicate reaches the plan.
    // This builder serves every join-free, non-GROUP-BY query, the inner query
    // of an uncorrelated scalar subquery included (convert_bound_predicate
    // calls build_ir(sub, catalog, ...)). A WHERE is either a flat AND of atoms
    // (one SecFilter per atom, below) or anything else -- an OR / NOT anywhere,
    // or a scalar-subquery atom -- which becomes ONE SecFilterTree carrying the
    // FULL WHERE, every conjunct included. Lowering evaluates that tree exactly
    // (mask over all rows) or fails with an explicit error.
    const bool where_has_subquery =
        bound_expr_has_subquery(query.where_expression);
    const bool where_is_tree =
        where_has_subquery
        || (query.where_expression
            && !is_flat_conjunction(query.where_expression));
    if (where_is_tree)
    {
        auto sp = convert_bound_predicate(query.where_expression,
                                          &Catalog::instance(), &a2p);
        if (!sp)
        {
            error = where_has_subquery
                ? "failed to lower scalar-subquery WHERE predicate"
                : "failed to lower OR / NOT WHERE predicate";
            return nullptr;
        }
        SecFilterTree ft;
        ft.child = std::move(current);
        ft.predicate = std::move(sp);
        current = std::make_unique<SecIrNode>(std::move(ft));
    }

    // --- Collect the atomic predicates for this single table ---
    // Integer-literal predicates land in the flat `predicates` list; string
    // (and other typed) literals are carried only in `where_expression`. Pull
    // from whichever is populated. Non-flat trees (OR/NOT) were built as a
    // SecFilterTree above.
    std::vector<const BoundPredicate*> atoms;
    if (where_is_tree)
    {
        // Already lowered to a SecFilterTree above.
    }
    else if (!query.predicates.empty())
    {
        for (const auto& pred : query.predicates)
        {
            atoms.push_back(&pred);
        }
    }
    else if (query.where_expression
             && is_flat_conjunction(query.where_expression))
    {
        std::unordered_map<std::string, std::vector<const BoundPredicate*>>
            by_table;
        collect_atoms(query.where_expression, by_table);
        for (const auto& [tbl, preds] : by_table)
        {
            for (const auto* pred : preds)
            {
                atoms.push_back(pred);
            }
        }
    }

    // The single-table builder resolves literals against the global catalog
    // (string columns map the literal to its dictionary surrogate); the scan
    // above already relies on `Catalog::instance()`.
    const Catalog* catalog = &Catalog::instance();

    // --- Filter nodes (one per predicate) ---
    for (const auto* pred : atoms)
    {
        // Validate that the predicate column exists in the child output.
        auto child_cols = ir_output_columns(*current);
        if (!find_ir_column(child_cols, pred->column))
        {
            error = "predicate column '" + pred->column
                  + "' not found in scan output of '" + query.table + "'";
            return nullptr;
        }

        SecFilter filter;
        filter.child = std::move(current);
        filter.column = pred->column;
        filter.op = pred->op;
        filter.literal = resolve_predicate_literal(*pred, catalog, &a2p);

        current = std::make_unique<SecIrNode>(std::move(filter));
    }

    // --- Decide whether to add Project and/or Aggregate ---
    bool has_aggregate = false;
    bool has_plain_col = false;
    for (const auto& proj : query.projections)
    {
        if (proj.aggregate != AggregateKind::kNone)
        {
            has_aggregate = true;
        }
        else
        {
            has_plain_col = true;
        }
    }

    if (has_aggregate && has_plain_col)
    {
        error = "mixing aggregates and plain columns without GROUP BY "
                "is not supported";
        return nullptr;
    }

    if (has_aggregate)
    {
        // This builder only supports a single aggregate in the SELECT list.
        if (query.projections.size() != 1)
        {
            error = "multiple aggregates in a single query are not supported";
            return nullptr;
        }

        const auto& proj = query.projections[0];

        // Validate the aggregate column exists if it is not COUNT(*).
        if (proj.aggregate != AggregateKind::kCountStar)
        {
            auto child_cols = ir_output_columns(*current);
            if (!find_ir_column(child_cols, proj.column))
            {
                error = "aggregate column '" + proj.column
                      + "' not found in output of '" + query.table + "'";
                return nullptr;
            }
        }

        SecAggregate agg;
        agg.child = std::move(current);
        agg.kind = proj.aggregate;
        agg.table = proj.table;
        agg.column = proj.column;
        agg.post_div = proj.post_div;
        switch (proj.aggregate)
        {
        case AggregateKind::kCountStar:
        case AggregateKind::kCount:
            agg.result_alias = "cnt";
            break;
        case AggregateKind::kSum:
            agg.result_alias = "total";
            break;
        case AggregateKind::kAvg:
            agg.result_alias = "avg";
            break;
        default:
            agg.result_alias = "agg";
            break;
        }

        current = std::make_unique<SecIrNode>(std::move(agg));
    }
    else
    {
        // Plain column projection.
        auto child_cols = ir_output_columns(*current);
        for (const auto& proj : query.projections)
        {
            if (!find_ir_column(child_cols, proj.column))
            {
                error = "projected column '" + proj.column
                      + "' not found in output of '" + query.table + "'";
                return nullptr;
            }
        }

        SecProject project;
        project.child = std::move(current);
        project.columns.reserve(query.projections.size());
        for (const auto& proj : query.projections)
        {
            project.columns.push_back(proj.column);
            project.tables.push_back(proj.table);
        }

        current = std::make_unique<SecIrNode>(std::move(project));
    }

    error.clear();
    return current;
}

// -----------------------------------------------------------------------
// build_ir (with Catalog) — handles index-aware and supported multi-table paths
// -----------------------------------------------------------------------

/// Convert a BoundScalarExpr to a SecExpr tree.
/// Resolves column types from the catalog.
static SecExprPtr convert_bound_expr(const BoundScalarExprPtr& bexpr,
                                     const Catalog* catalog,
                                     const AliasToPhysical* a2p = nullptr)
{
    if (!bexpr) return nullptr;
    switch (bexpr->kind)
    {
        case BoundScalarExpr::Kind::kColumn:
        {
            ShareDomain dom = ShareDomain::kArith;
            int bw = 32;
            const auto* entry = find_aliased_table(catalog, bexpr->table, a2p);
            if (entry)
            {
                for (const auto& cm : entry->columns)
                {
                    if (cm.name == bexpr->column)
                    {
                        dom = cm.domain;
                        bw = cm.bit_width;
                        break;
                    }
                }
            }
            return SecExpr::make_column(bexpr->table, bexpr->column,
                                        bexpr->logical_type, dom, bw);
        }
        case BoundScalarExpr::Kind::kLiteral:
            return SecExpr::make_literal(bexpr->literal.int_value);
        case BoundScalarExpr::Kind::kAdd:
        case BoundScalarExpr::Kind::kSub:
        case BoundScalarExpr::Kind::kMul:
        case BoundScalarExpr::Kind::kEq:
        case BoundScalarExpr::Kind::kLt:
        case BoundScalarExpr::Kind::kDiv:
        {
            SecExprKind sk;
            switch (bexpr->kind)
            {
                case BoundScalarExpr::Kind::kAdd: sk = SecExprKind::kAdd; break;
                case BoundScalarExpr::Kind::kSub: sk = SecExprKind::kSub; break;
                case BoundScalarExpr::Kind::kEq:  sk = SecExprKind::kEq;  break;
                case BoundScalarExpr::Kind::kLt:  sk = SecExprKind::kLt;  break;
                case BoundScalarExpr::Kind::kDiv: sk = SecExprKind::kDiv; break;
                default:                          sk = SecExprKind::kMul; break;
            }
            const auto& lc = bexpr->children.at(0);
            const auto& rc = bexpr->children.at(1);

            // Dictionary-encoded string equality: `col = 'literal'` compares the
            // column's surrogate codes, so encode the string literal to its code
            // (mirroring resolve_predicate_literal for WHERE atoms).
            if (sk == SecExprKind::kEq && catalog)
            {
                using BK = BoundScalarExpr::Kind;
                const BoundScalarExprPtr* col_side = nullptr;
                const BoundScalarExprPtr* lit_side = nullptr;
                if (lc->kind == BK::kColumn && rc->kind == BK::kLiteral
                    && rc->literal.is_string())
                {
                    col_side = &lc;
                    lit_side = &rc;
                }
                else if (rc->kind == BK::kColumn && lc->kind == BK::kLiteral
                         && lc->literal.is_string())
                {
                    col_side = &rc;
                    lit_side = &lc;
                }
                if (col_side && lit_side)
                {
                    int64_t code = 0;
                    const auto* entry =
                        find_aliased_table(catalog, (*col_side)->table, a2p);
                    if (entry)
                    {
                        for (const auto& cm : entry->columns)
                        {
                            if (cm.name == (*col_side)->column
                                && cm.is_encoded_string())
                            {
                                code = cm.dictionary
                                           .encode((*lit_side)->literal
                                                       .string_value)
                                           .value_or(0);
                                break;
                            }
                        }
                    }
                    auto col_expr = convert_bound_expr(*col_side, catalog, a2p);
                    return SecExpr::make_binary(SecExprKind::kEq,
                                                std::move(col_expr),
                                                SecExpr::make_literal(code));
                }
            }

            auto l = convert_bound_expr(lc, catalog, a2p);
            auto r = convert_bound_expr(rc, catalog, a2p);
            return SecExpr::make_binary(sk, std::move(l), std::move(r));
        }
    }
    return nullptr;
}

/// Convert a BoundPredicateExpr tree to a SecPredicate tree.
static SecPredicatePtr convert_bound_predicate(const BoundPredicateExprPtr& bp,
                                               const Catalog* catalog,
                                               const AliasToPhysical* a2p = nullptr)
{
    if (!bp) return nullptr;
    switch (bp->kind)
    {
        case BoundPredicateExpr::Kind::kAtom:
        {
            int bw = 32;
            int64_t literal = bp->atom.literal;
            const auto* entry = find_aliased_table(catalog, bp->atom.table, a2p);
            if (entry)
            {
                for (const auto& cm : entry->columns)
                {
                    if (cm.name == bp->atom.column)
                    {
                        bw = cm.bit_width;
                        // Resolve string literals to dictionary surrogates.
                        if (bp->atom.typed_literal.is_string()
                            && cm.is_encoded_string())
                        {
                            auto enc = cm.dictionary.encode(
                                bp->atom.typed_literal.string_value);
                            literal = enc.value_or(0);
                        }
                        break;
                    }
                }
            }
            // Scalar-subquery RHS: attach the inner subplan. Uncorrelated: a
            // SecAggregate computed as a secret scalar and broadcast across the
            // outer relation. Correlated: a SecGroupAggregate keyed by the
            // inner correlation column (scan -> local filters -> GROUP BY k),
            // joined back to the outer probe column at lowering.
            if (bp->atom.subquery)
            {
                const BoundQuery& sub = *bp->atom.subquery;
                const bool correlated =
                    !bp->atom.subquery_corr_outer_column.empty();
                if (correlated && !sub.group_by.empty()
                    && sub.projections.size() == 1)
                {
                    const AliasToPhysical suba2p = build_alias_to_physical(sub);
                    const auto* sub_entry =
                        find_aliased_table(catalog, sub.table, &suba2p);
                    if (sub_entry)
                    {
                        SecScan scan;
                        scan.table = sub.table;
                        scan.physical_table = sub_entry->name;
                        scan.row_count = sub_entry->row_count;
                        for (const auto& cm : sub_entry->columns)
                        {
                            scan.columns.push_back({cm.name, cm.logical_type,
                                                    cm.domain, cm.bit_width,
                                                    sub.table});
                        }
                        SecIrNodePtr cur =
                            std::make_unique<SecIrNode>(std::move(scan));
                        if (sub.where_expression)
                        {
                            auto lp = convert_bound_predicate(
                                sub.where_expression, catalog, &suba2p);
                            // A failed conversion fails the whole predicate (WHERE
                            // contract).
                            if (!lp) return nullptr;
                            SecFilterTree ft;
                            ft.child = std::move(cur);
                            ft.predicate = std::move(lp);
                            cur = std::make_unique<SecIrNode>(std::move(ft));
                        }
                        SecGroupAggregate ga;
                        ga.child = std::move(cur);
                        ga.group_columns = sub.group_by;
                        const bool is_avg =
                            sub.projections[0].aggregate == AggregateKind::kAvg;
                        if (is_avg)
                        {
                            // AVG is carried as per-key SUM + COUNT; the
                            // comparison multiplies through by COUNT instead of
                            // dividing (TPC-H Q17).
                            AggregateExpr s;
                            s.kind = AggregateKind::kSum;
                            s.column = sub.projections[0].column;
                            s.result_alias = "subq_sum";
                            ga.aggregates.push_back(std::move(s));
                            AggregateExpr cnt;
                            cnt.kind = AggregateKind::kCount;
                            cnt.column = sub.projections[0].column;
                            cnt.result_alias = "subq_cnt";
                            ga.aggregates.push_back(std::move(cnt));
                        }
                        else
                        {
                            AggregateExpr ae;
                            ae.kind = sub.projections[0].aggregate;
                            ae.column = sub.projections[0].column;
                            ae.result_alias = "subq_agg";
                            ga.aggregates.push_back(std::move(ae));
                        }
                        auto p = SecPredicate::make_subquery_atom(
                            bp->atom.table, bp->atom.column, bp->atom.op, bw,
                            std::make_shared<SecIrNode>(std::move(ga)));
                        p->subquery_corr_table =
                            bp->atom.subquery_corr_outer_table;
                        p->subquery_corr_column =
                            bp->atom.subquery_corr_outer_column;
                        p->subquery_scale_num = bp->atom.subquery_scale_num;
                        p->subquery_scale_den = bp->atom.subquery_scale_den;
                        p->subquery_is_avg = is_avg;
                        return p;
                    }
                }
                else if (!correlated)
                {
                    std::string sub_err;
                    SecIrNodePtr sub_ir = build_ir(sub, catalog, sub_err);
                    if (sub_ir)
                    {
                        return SecPredicate::make_subquery_atom(
                            bp->atom.table, bp->atom.column, bp->atom.op, bw,
                            SecIrNodeShared(std::move(sub_ir)));
                    }
                }
                // The inner subplan could not be built (e.g. an inner join
                // graph that is not a tree). Fail the whole predicate: every
                // caller turns nullptr into an explicit error.
                return nullptr;
            }
            return SecPredicate::make_atom(bp->atom.table, bp->atom.column,
                                           bp->atom.op, literal, bw);
        }
        // A null child (failed subquery atom) fails its whole tree, so no
        // AND / OR / NOT is ever built over a missing operand.
        case BoundPredicateExpr::Kind::kAnd:
        {
            std::vector<SecPredicatePtr> children;
            for (const auto& c : bp->children)
            {
                auto child = convert_bound_predicate(c, catalog, a2p);
                if (!child) return nullptr;
                children.push_back(std::move(child));
            }
            return SecPredicate::make_and(std::move(children));
        }
        case BoundPredicateExpr::Kind::kOr:
        {
            std::vector<SecPredicatePtr> children;
            for (const auto& c : bp->children)
            {
                auto child = convert_bound_predicate(c, catalog, a2p);
                if (!child) return nullptr;
                children.push_back(std::move(child));
            }
            return SecPredicate::make_or(std::move(children));
        }
        case BoundPredicateExpr::Kind::kNot:
        {
            auto child = convert_bound_predicate(bp->children.at(0), catalog, a2p);
            if (!child) return nullptr;
            return SecPredicate::make_not(std::move(child));
        }
    }
    return nullptr;
}

/// Resolve the effective integer literal for a BoundPredicate, encoding
/// string literals via the catalog dictionary when applicable.
static int64_t resolve_predicate_literal(const BoundPredicate& pred,
                                         const Catalog* catalog,
                                         const AliasToPhysical* a2p)
{
    if (!pred.typed_literal.is_string() || !catalog) return pred.literal;
    const auto* entry = find_aliased_table(catalog, pred.table, a2p);
    if (!entry) return pred.literal;
    for (const auto& cm : entry->columns)
    {
        if (cm.name == pred.column && cm.is_encoded_string())
        {
            return cm.dictionary.encode(
                pred.typed_literal.string_value).value_or(0);
        }
    }
    return pred.literal;
}

/// Determine the single table referenced by all atoms in a predicate tree.
/// Returns the table name if all atoms reference exactly one table,
/// or "" if the tree is empty or atoms reference multiple tables.
static std::string predicate_single_table(const BoundPredicateExprPtr& bp)
{
    if (!bp) return "";
    if (bp->kind == BoundPredicateExpr::Kind::kAtom) return bp->atom.table;
    std::string result;
    for (const auto& c : bp->children)
    {
        auto t = predicate_single_table(c);
        if (t.empty()) return "";
        if (result.empty()) result = t;
        else if (result != t) return "";
    }
    return result;
}

static bool is_flat_conjunction(const BoundPredicateExprPtr& bp)
{
    if (!bp) return true;
    switch (bp->kind)
    {
        case BoundPredicateExpr::Kind::kAtom:
            return true;
        case BoundPredicateExpr::Kind::kAnd:
            for (const auto& c : bp->children)
            {
                if (!is_flat_conjunction(c)) return false;
            }
            return true;
        default:
            return false;
    }
}

/// Collect all atoms from a flat AND tree, partitioned by table.
static void collect_atoms(
    const BoundPredicateExprPtr& bp,
    std::unordered_map<std::string, std::vector<const BoundPredicate*>>& out)
{
    if (!bp) return;
    if (bp->kind == BoundPredicateExpr::Kind::kAtom)
    {
        out[bp->atom.table].push_back(&bp->atom);
    }
    else if (bp->kind == BoundPredicateExpr::Kind::kAnd)
    {
        for (const auto& c : bp->children)
        {
            collect_atoms(c, out);
        }
    }
}

/// Partition a predicate tree into per-table subtrees.  Returns a map from
/// table name to the SecPredicate subtree that only references that table.
/// Predicates that reference columns from multiple tables are placed under
/// the fact table.  Used for dimension-filter pushdown.
static void partition_predicate_tree(
    const BoundPredicateExprPtr& bp,
    const std::string& fact_table,
    const Catalog* catalog,
    std::unordered_map<std::string, std::vector<SecPredicatePtr>>& out,
    const AliasToPhysical* a2p = nullptr)
{
    if (!bp) return;

    if (bp->kind == BoundPredicateExpr::Kind::kAtom)
    {
        auto sp = convert_bound_predicate(bp, catalog, a2p);
        out[bp->atom.table].push_back(std::move(sp));
        return;
    }

    if (bp->kind == BoundPredicateExpr::Kind::kAnd)
    {
        for (const auto& c : bp->children)
        {
            partition_predicate_tree(c, fact_table, catalog, out, a2p);
        }
        return;
    }

    // OR / NOT: if all atoms reference a single table, route there.
    // Otherwise keep on the fact table.
    auto single_tbl = predicate_single_table(bp);
    auto sp = convert_bound_predicate(bp, catalog, a2p);
    out[single_tbl.empty() ? fact_table : single_tbl].push_back(std::move(sp));
}

static void collect_bound_expr_column_refs(
    const BoundScalarExprPtr& expr,
    std::map<std::string, std::set<std::string>>& required)
{
    if (!expr) return;
    if (expr->kind == BoundScalarExpr::Kind::kColumn)
    {
        required[expr->table].insert(expr->column);
        return;
    }
    for (const auto& child : expr->children)
    {
        collect_bound_expr_column_refs(child, required);
    }
}

static void collect_predicate_column_refs(
    const BoundPredicateExprPtr& expr,
    std::map<std::string, std::set<std::string>>& required)
{
    if (!expr) return;
    if (expr->kind == BoundPredicateExpr::Kind::kAtom)
    {
        required[expr->atom.table].insert(expr->atom.column);
        return;
    }
    for (const auto& child : expr->children)
    {
        collect_predicate_column_refs(child, required);
    }
}

static void collect_predicate_tables(
    const BoundPredicateExprPtr& expr,
    std::set<std::string>& tables)
{
    if (!expr) return;
    if (expr->kind == BoundPredicateExpr::Kind::kAtom)
    {
        tables.insert(expr->atom.table);
        return;
    }
    for (const auto& child : expr->children)
    {
        collect_predicate_tables(child, tables);
    }
}

static bool checked_mul_bound(int64_t a,
                              int64_t b,
                              int64_t& out,
                              std::string& error)
{
    if (a < 0 || b < 0)
    {
        error = "negative row count in public join bound";
        return false;
    }
    if (b != 0 && a > std::numeric_limits<int64_t>::max() / b)
    {
        error = "public join row_bound overflow";
        return false;
    }
    out = a * b;
    return true;
}

static SecIrNodePtr build_general_join_ir(const BoundQuery& query,
                                          const Catalog* catalog,
                                          std::string& error,
                                          bool reduce_fkfk_semi = false)
{
    if (query.join_edges.empty())
    {
        error = "general join IR requires join_edges";
        return nullptr;
    }

    // `tables` holds binding identities (aliases): join edges, predicates, and
    // projections all reference tables by alias, and catalog lookups translate
    // through `a2p`. This is what makes self-joins (same physical table under
    // two aliases) addressable as distinct relations.
    const AliasToPhysical a2p = build_alias_to_physical(query);

    std::vector<std::string> tables;
    if (!query.tables.empty())
    {
        for (const auto& t : query.tables)
        {
            tables.push_back(t.alias);
        }
    }
    else
    {
        tables.push_back(query.table);
        for (const auto& edge : query.join_edges)
        {
            if (std::find(tables.begin(), tables.end(), edge.left.table)
                == tables.end())
                tables.push_back(edge.left.table);
            if (std::find(tables.begin(), tables.end(), edge.right.table)
                == tables.end())
                tables.push_back(edge.right.table);
        }
    }

    if (query.join_edges.size() + 1 != tables.size())
    {
        error = "general joins support join trees only";
        return nullptr;
    }

    std::map<std::string, std::set<std::string>> required;
    for (const auto& edge : query.join_edges)
    {
        required[edge.left.table].insert(edge.left.column);
        required[edge.right.table].insert(edge.right.column);
    }
    for (const auto& pred : query.predicates)
    {
        required[pred.table].insert(pred.column);
    }
    collect_predicate_column_refs(query.where_expression, required);
    for (const auto& proj : query.projections)
    {
        if (proj.aggregate == AggregateKind::kNone)
        {
            required[proj.table].insert(proj.column);
        }
        else if (proj.aggregate == AggregateKind::kCountStar)
        {
            // No payload column required beyond join/filter keys.
        }
        else if (proj.expression)
        {
            collect_bound_expr_column_refs(proj.expression, required);
        }
        else if (!proj.column.empty())
        {
            required[proj.table].insert(proj.column);
        }
    }
    // Also the keys that the SELECT list leaves out.
    for (size_t i = 0; i < query.group_by_tables.size(); ++i)
    {
        required[query.group_by_tables[i]].insert(query.group_by[i]);
    }
    for (const auto& order : query.order_by)
    {
        if (!order.table.empty() && !order.column.empty())
        {
            required[order.table].insert(order.column);
        }
    }
    for (const auto& dt : query.derived_tables)
    {
        required[dt.table].insert(dt.group_column);
        if (dt.has_having) required[dt.table].insert(dt.having_column);
    }

    // Scalar-subquery conjuncts cannot be pushed into a single table's plan:
    // a correlated atom's probe key may live on ANOTHER table (Q17 compares a
    // lineitem column but correlates on part's key), and its lowering
    // transforms the relation rather than producing a mask. Split them out
    // here and apply them ABOVE the completed join chain; the rest of the
    // WHERE follows the ordinary per-table pushdown below.
    std::vector<BoundPredicateExprPtr> subquery_conjuncts;
    BoundPredicateExprPtr pushdown_where = query.where_expression;
    if (bound_expr_has_subquery(query.where_expression))
    {
        std::vector<BoundPredicateExprPtr> rest;
        std::function<bool(const BoundPredicateExprPtr&)> split =
            [&](const BoundPredicateExprPtr& n) -> bool
        {
            if (!n) return true;
            if (n->kind == BoundPredicateExpr::Kind::kAtom)
            {
                (n->atom.subquery ? subquery_conjuncts : rest).push_back(n);
                return true;
            }
            if (n->kind == BoundPredicateExpr::Kind::kAnd)
            {
                for (const auto& c : n->children)
                {
                    if (!split(c)) return false;
                }
                return true;
            }
            // OR / NOT subtree: fine as a pushdown unit only if subquery-free.
            if (!bound_expr_has_subquery(n))
            {
                rest.push_back(n);
                return true;
            }
            return false;
        };
        if (!split(query.where_expression))
        {
            error = "scalar subquery must be a top-level AND conjunct of the "
                    "WHERE";
            return nullptr;
        }
        if (rest.empty())
        {
            pushdown_where = nullptr;
        }
        else if (rest.size() == 1)
        {
            pushdown_where = rest.front();
        }
        else
        {
            pushdown_where = BoundPredicateExpr::make_and(std::move(rest));
        }
        // The above-join filter probes each atom's correlation key; keep those
        // columns alive through the per-table scans.
        for (const auto& sc : subquery_conjuncts)
        {
            if (!sc->atom.subquery_corr_outer_column.empty())
            {
                required[sc->atom.subquery_corr_outer_table].insert(
                    sc->atom.subquery_corr_outer_column);
            }
        }
    }

    // WHERE units whose atoms span multiple tables; applied as FilterTrees
    // above the completed join chain (their columns are kept alive through
    // `required`, which already collected the whole WHERE tree).
    std::vector<BoundPredicateExprPtr> cross_table_predicates;

    const bool flat = !query.predicates.empty()
        || !pushdown_where
        || is_flat_conjunction(pushdown_where);

    std::unordered_map<std::string, std::vector<const BoundPredicate*>>
        preds_by_table;
    std::unordered_map<std::string, std::vector<SecPredicatePtr>>
        pred_tree_by_table;
    if (flat)
    {
        if (!query.predicates.empty())
        {
            for (const auto& pred : query.predicates)
            {
                preds_by_table[pred.table].push_back(&pred);
            }
        }
        else
        {
            collect_atoms(pushdown_where, preds_by_table);
        }
    }
    else
    {
        // Split the WHERE tree at top-level AND: units whose atoms all live on
        // one table push down into that table's plan; units spanning multiple
        // tables (e.g. Q19's OR-of-AND arms over lineitem and part) apply as
        // one SecFilterTree above the completed join chain, where every
        // referenced column is present in the relation.
        std::vector<BoundPredicateExprPtr> units;
        std::function<void(const BoundPredicateExprPtr&)> flatten_and =
            [&](const BoundPredicateExprPtr& node)
        {
            if (!node) return;
            if (node->kind == BoundPredicateExpr::Kind::kAnd)
            {
                for (const auto& c : node->children) flatten_and(c);
                return;
            }
            units.push_back(node);
        };
        flatten_and(pushdown_where);
        for (const auto& unit : units)
        {
            std::set<std::string> unit_tables;
            collect_predicate_tables(unit, unit_tables);
            if (unit_tables.size() > 1)
            {
                cross_table_predicates.push_back(unit);
            }
            else
            {
                partition_predicate_tree(unit, query.table, catalog,
                                         pred_tree_by_table, &a2p);
            }
        }
    }

    // `table_name` is a binding identity (alias); the scan loads the physical
    // table, but every column stays keyed by the alias so self-join arms remain
    // distinct through the relation.
    auto make_table_plan = [&](const std::string& table_name) -> SecIrNodePtr
    {
        const auto* entry = find_aliased_table(catalog, table_name, &a2p);
        if (!entry)
        {
            error = "table '" + table_name + "' not in catalog";
            return nullptr;
        }

        SecScan scan;
        scan.table = table_name;
        scan.physical_table = entry->name;
        scan.row_count = entry->row_count;
        const auto req_it = required.find(table_name);
        const std::set<std::string> empty_req;
        const auto& req = req_it == required.end() ? empty_req : req_it->second;
        for (const auto& cm : entry->columns)
        {
            if (!req.empty() && req.count(cm.name) == 0) continue;
            scan.columns.push_back({cm.name, cm.logical_type, cm.domain,
                                    cm.bit_width, table_name});
        }
        if (scan.columns.empty())
        {
            error = "no live columns selected for table '" + table_name + "'";
            return nullptr;
        }

        SecIrNodePtr current = std::make_unique<SecIrNode>(std::move(scan));
        if (flat)
        {
            auto pit = preds_by_table.find(table_name);
            if (pit != preds_by_table.end())
            {
                for (const auto* pred : pit->second)
                {
                    auto child_cols = ir_output_columns(*current);
                    if (!find_ir_column_ref(child_cols, table_name,
                                            pred->column))
                    {
                        error = "predicate column '" + pred->column
                              + "' not found in scan output of '"
                              + table_name + "'";
                        return nullptr;
                    }
                    SecFilter filter;
                    filter.child = std::move(current);
                    filter.column = pred->column;
                    filter.op = pred->op;
                    filter.literal =
                        resolve_predicate_literal(*pred, catalog, &a2p);
                    current = std::make_unique<SecIrNode>(std::move(filter));
                }
            }
        }
        else
        {
            auto pit = pred_tree_by_table.find(table_name);
            if (pit != pred_tree_by_table.end())
            {
                for (auto& pred : pit->second)
                {
                    if (!pred)
                    {
                        error = "failed to lower per-table WHERE predicate of '"
                              + table_name + "'";
                        return nullptr;
                    }
                    SecFilterTree ft;
                    ft.child = std::move(current);
                    ft.predicate = std::move(pred);
                    current = std::make_unique<SecIrNode>(std::move(ft));
                }
            }
        }

        // Grouped IN build side (Q18): wrap the (filtered) scan in a per-key
        // aggregate and mask groups failing the HAVING predicate. Without a
        // HAVING the grouping is only DISTINCT, which the semi/anti join does
        // not require (it tolerates duplicate build keys), so skip the sort.
        for (const auto& dt : query.derived_tables)
        {
            if (dt.table != table_name || !dt.has_having) continue;
            SecGroupAggregate ga;
            ga.child = std::move(current);
            ga.group_columns = {dt.group_column};
            AggregateExpr ae;
            ae.kind = dt.having_aggregate;
            ae.column = dt.having_column;
            ae.result_alias = "subq_agg";
            ga.aggregates.push_back(std::move(ae));
            current = std::make_unique<SecIrNode>(std::move(ga));

            SecFilterTree ft;
            ft.child = std::move(current);
            ft.predicate = SecPredicate::make_atom(table_name, "subq_agg",
                                                   dt.having_op,
                                                   dt.having_literal, 64);
            current = std::make_unique<SecIrNode>(std::move(ft));
            break;
        }
        return current;
    };

    std::map<std::string, SecIrNodePtr> table_plans;
    std::map<std::string, int64_t> table_bounds;
    for (const auto& table : tables)
    {
        const auto* entry = find_aliased_table(catalog, table, &a2p);
        if (!entry)
        {
            error = "table '" + table + "' not in catalog";
            return nullptr;
        }
        table_bounds[table] = entry->row_count;
        auto plan = make_table_plan(table);
        if (!plan) return nullptr;
        table_plans[table] = std::move(plan);
    }

    // FK-FK -> semi-join reduction (ORQ route). A join whose keys are both
    // foreign (neither side is a catalog primary key) is a many-to-many join
    // whose materialized size is data-dependent (up to |L|x|R|). When the query
    // is a single idempotent scalar aggregate (MIN / MAX / COUNT(DISTINCT)) and
    // one side of such an edge contributes no output column, the multiplicity
    // that side introduces is irrelevant to the result, so the edge reduces to
    // an existence test: keep the output side, semi-join it against the other
    // (which must be a graph leaf, so no connective hub is dropped). This stays
    // bounded by the kept side and reuses the existing kSemi operator (which
    // does not require a unique build). Distributive aggregates (SUM / COUNT(*))
    // are multiplicity-sensitive and are handled by the degree pushdown instead.

    // Physical name behind an (aliased) join-key table, recorded on each SecJoin
    // so lowering can look up primary-key flags even under a self-join.
    auto physical_of = [&](const std::string& alias) -> std::string
    {
        auto it = a2p.find(alias);
        return it == a2p.end() ? alias : it->second;
    };

    // Catalog primary-key test for an (aliased) join endpoint. Mirrors the
    // build-side selection in lower_orq_join_relation so the IR chain bound
    // stays equal to the bound the orq join operator enforces at runtime.
    auto endpoint_is_pk = [&](const std::string& alias,
                              const std::string& column) -> bool
    {
        const auto* entry = find_aliased_table(catalog, alias, &a2p);
        if (!entry) return false;
        for (const auto& cm : entry->columns)
        {
            if (cm.name == column) return cm.is_primary_key;
        }
        return false;
    };

    std::set<std::string> output_tables;
    bool idempotent_scalar = reduce_fkfk_semi && query.group_by.empty()
                             && !query.projections.empty();
    if (idempotent_scalar)
    {
        for (const auto& proj : query.projections)
        {
            const bool ok = proj.aggregate == AggregateKind::kMin
                         || proj.aggregate == AggregateKind::kMax
                         || (proj.aggregate == AggregateKind::kCount
                             && proj.distinct);
            if (!ok)
            {
                idempotent_scalar = false;  // plain / SUM / COUNT(*): not reducible
                break;
            }
            if (proj.expression)
            {
                std::map<std::string, std::set<std::string>> refs;
                collect_bound_expr_column_refs(proj.expression, refs);
                for (const auto& [t, _] : refs) output_tables.insert(t);
            }
            else if (!proj.table.empty())
            {
                output_tables.insert(proj.table);
            }
        }
    }

    // The reduction folds a leaf as an existence test. A NOT IN / NOT EXISTS
    // edge tests the opposite, and an outer join keeps the rows without a match.
    for (const auto& edge : query.join_edges)
    {
        if (edge.join_type != "inner" && edge.join_type != "semi")
        {
            idempotent_scalar = false;
        }
    }

    // Conditions above the joins read these tables after the reduction.
    for (const auto& expr : cross_table_predicates) collect_predicate_tables(expr, output_tables);
    for (const auto& expr : subquery_conjuncts)
    {
        output_tables.insert(expr->atom.table);
        if (!expr->atom.subquery_corr_outer_table.empty())
        {
            output_tables.insert(expr->atom.subquery_corr_outer_table);
        }
    }

    // Degree of each table in the join graph (a leaf has degree 1). Existence
    // leaves can be semi-reduced into the relation without dropping any needed
    // connective hub.
    std::map<std::string, int> edge_degree;
    for (const auto& edge : query.join_edges)
    {
        edge_degree[edge.left.table]++;
        edge_degree[edge.right.table]++;
    }

    // Iterative existence-leaf reduction (idempotent scalar aggregate). Repeatedly
    // fold an existence-only leaf (current degree 1, contributes no output column)
    // into its sole neighbor as a semi-join: keep the neighbor (probe) and test it
    // exists-in the leaf (build). MIN / MAX / COUNT(DISTINCT) are insensitive to
    // the multiplicity the leaf would introduce, so this is exact. Reducing a leaf
    // drops its neighbor's degree, which can expose a NEW leaf -- this is what lets
    // a connective existence hub (a table of degree 2) be peeled once
    // its dangling existence child is removed. Iterating to a fixpoint
    // handles the whole multi-hop FK-FK chain with semi-joins alone. Output-bearing
    // tables and still-connective hubs are never folded, so no needed relation is
    // dropped; the chain build below runs over the residual graph. This subsumes
    // the multi-fact-dim case (one PK dim with several existence FK children).
    std::set<std::string> removed;
    std::set<size_t> consumed_edge;
    if (idempotent_scalar)
    {
        std::map<std::string, int> deg = edge_degree;  // mutable working copy
        bool progress = true;
        while (progress)
        {
            progress = false;
            for (size_t ei = 0; ei < query.join_edges.size(); ++ei)
            {
                if (consumed_edge.count(ei)) continue;
                const auto& edge = query.join_edges[ei];
                if (removed.count(edge.left.table)
                    || removed.count(edge.right.table))
                    continue;

                // Identify this edge's existence leaf endpoint (degree 1 after
                // prior reductions, no output column). deg==1 guarantees this is
                // the leaf's only active edge, so folding drops no other edge.
                const BoundColumnRef* leaf_ep = nullptr;
                const BoundColumnRef* keep_ep = nullptr;
                if (deg[edge.left.table] == 1
                    && !output_tables.count(edge.left.table))
                {
                    leaf_ep = &edge.left;
                    keep_ep = &edge.right;
                }
                else if (deg[edge.right.table] == 1
                         && !output_tables.count(edge.right.table))
                {
                    leaf_ep = &edge.right;
                    keep_ep = &edge.left;
                }
                if (!leaf_ep) continue;

                SecJoin join;
                join.kind = SecJoinKind::kSemi;
                join.left_child = std::move(table_plans[leaf_ep->table]);  // build
                join.right_child =
                    std::move(table_plans[keep_ep->table]);  // probe (kept)
                join.left_table = leaf_ep->table;
                join.left_column = leaf_ep->column;
                join.right_table = keep_ep->table;
                join.right_column = keep_ep->column;
                join.left_physical_table = physical_of(join.left_table);
                join.right_physical_table = physical_of(join.right_table);
                join.row_bound = table_bounds[keep_ep->table];  // probe unchanged
                table_plans[keep_ep->table] =
                    std::make_unique<SecIrNode>(std::move(join));

                removed.insert(leaf_ep->table);
                consumed_edge.insert(ei);
                deg[leaf_ep->table] = 0;
                deg[keep_ep->table]--;
                progress = true;
            }
        }
    }
    const size_t active_tables = tables.size() - removed.size();

    std::string start = query.table;
    if (!table_plans.count(start) || removed.count(start))
    {
        for (const auto& t : tables)
        {
            if (!removed.count(t)) { start = t; break; }
        }
    }
    // For an idempotent scalar aggregate, drive the chain from an output-bearing
    // table so `current` always carries the kept side. (After leaf reduction only
    // output-bearing tables and connective hubs remain; starting at an output
    // table keeps the residual chain rooted on the kept relation.)
    if (idempotent_scalar)
    {
        for (const auto& t : tables)
        {
            if (output_tables.count(t) && table_plans.count(t)
                && !removed.count(t))
            {
                start = t;
                break;
            }
        }
    }

    // In a left-deep chain only the FIRST join has two base-table children,
    // so it is the only join the bucketed-join rewrite (lowering) can fire
    // on. When an inner edge's endpoints both carry join-key-sorted
    // auxiliaries (dp_range_tree on the key, or lex_composite leading with
    // it) and one endpoint is a primary key — the rewrite's own
    // preconditions — root the chain at that edge and consume it first.
    // Inner equi-join trees are order-independent, so this only permutes
    // the join order. The order decides which intermediate results pass
    // through the later joins: chain_order_cost simulates the chain build
    // below for a given start/edge order and sums each join's sort input as
    // n*log2(n), the shape the lowering gate prices (constants cancel in a
    // comparison). The chain is rooted here only if this cost does not
    // increase. Every input is a public row bound, so the decision is
    // data-independent.
    auto chain_order_cost =
        [&](const std::string& start_table,
            const std::vector<size_t>& order) -> std::optional<double>
    {
        if (!table_plans.count(start_table) || removed.count(start_table))
        {
            return std::nullopt;
        }
        std::set<std::string> sim_joined{start_table};
        std::set<size_t> sim_consumed = consumed_edge;
        double bound = static_cast<double>(table_bounds[start_table]);
        double cost = 0.0;
        while (sim_joined.size() < active_tables)
        {
            bool advanced = false;
            for (size_t ei : order)
            {
                if (sim_consumed.count(ei)) continue;
                const auto& e = query.join_edges[ei];
                if (removed.count(e.left.table)
                    || removed.count(e.right.table))
                {
                    continue;
                }
                const bool left_joined = sim_joined.count(e.left.table) > 0;
                const bool right_joined = sim_joined.count(e.right.table) > 0;
                if (left_joined == right_joined) continue;

                const std::string& nt =
                    left_joined ? e.right.table : e.left.table;
                const double nrows = static_cast<double>(table_bounds[nt]);
                const double n = bound + nrows;
                if (n > 1.0) cost += n * std::log2(n);

                // Chain-bound update, mirroring the real loop below.
                const bool is_probe_output = (e.join_type == "semi"
                                              || e.join_type == "anti"
                                              || e.join_type == "left_outer");
                if (is_probe_output)
                {
                    bound = left_joined ? nrows : bound;
                }
                else
                {
                    const BoundColumnRef& cur_ep =
                        left_joined ? e.left : e.right;
                    const BoundColumnRef& new_ep =
                        left_joined ? e.right : e.left;
                    if (endpoint_is_pk(cur_ep.table, cur_ep.column))
                    {
                        bound = nrows;
                    }
                    else if (!endpoint_is_pk(new_ep.table, new_ep.column))
                    {
                        bound = bound * nrows;
                    }
                    // else: new side is PK, chain bound unchanged.
                }
                sim_consumed.insert(ei);
                sim_joined.insert(nt);
                advanced = true;
                break;
            }
            if (!advanced) return std::nullopt;
        }
        return cost;
    };

    std::optional<size_t> bucket_edge;
    if (!idempotent_scalar && catalog != nullptr)
    {
        auto endpoint_key_sorted = [&](const BoundColumnRef& ep)
        {
            for (const AuxEntry* aux :
                 catalog->find_auxiliaries_for_table(physical_of(ep.table)))
            {
                if (aux->kind == IndexKind::kDpRangeTree
                    || aux->kind == IndexKind::kSpecialIndex)
                {
                    if (aux->base_column == ep.column) return true;
                }
                else if (aux->kind == IndexKind::kLexComposite)
                {
                    const auto* d =
                        std::get_if<HilbertDescriptor>(&aux->descriptor);
                    if (d != nullptr && !d->ordered_columns.empty()
                        && d->ordered_columns[0] == ep.column)
                    {
                        return true;
                    }
                }
            }
            return false;
        };
        for (size_t ei = 0; ei < query.join_edges.size(); ++ei)
        {
            const auto& edge = query.join_edges[ei];
            if (consumed_edge.count(ei) != 0 || edge.join_type != "inner")
            {
                continue;
            }
            if (removed.count(edge.left.table) != 0
                || removed.count(edge.right.table) != 0)
            {
                continue;
            }
            if (!endpoint_is_pk(edge.left.table, edge.left.column)
                && !endpoint_is_pk(edge.right.table, edge.right.column))
            {
                continue;
            }
            if (endpoint_key_sorted(edge.left)
                && endpoint_key_sorted(edge.right))
            {
                // Keep the natural order unless rooting at this edge costs no
                // more under chain_order_cost.
                std::vector<size_t> natural_order;
                std::vector<size_t> rooted_order{ei};
                for (size_t k = 0; k < query.join_edges.size(); ++k)
                {
                    natural_order.push_back(k);
                    if (k != ei) rooted_order.push_back(k);
                }
                const auto natural_cost =
                    chain_order_cost(start, natural_order);
                const auto rooted_cost =
                    chain_order_cost(edge.left.table, rooted_order);
                if (natural_cost && rooted_cost
                    && *rooted_cost > *natural_cost)
                {
                    continue;
                }
                bucket_edge = ei;
                start = edge.left.table;
                break;
            }
        }
    }
    // Edge scan order for the chain build below: the bucket-rooted edge
    // first (so the first join is the bucketable pair), then original order.
    std::vector<size_t> edge_scan_order;
    edge_scan_order.reserve(query.join_edges.size());
    if (bucket_edge) edge_scan_order.push_back(*bucket_edge);
    for (size_t ei = 0; ei < query.join_edges.size(); ++ei)
    {
        if (!bucket_edge || ei != *bucket_edge) edge_scan_order.push_back(ei);
    }

    SecIrNodePtr current = std::move(table_plans[start]);
    std::set<std::string> joined{start};
    int64_t current_bound = table_bounds[start];

    while (joined.size() < active_tables)
    {
        const BoundJoinEdge* chosen = nullptr;
        std::string new_table;
        bool edge_left_is_current = true;
        for (size_t ei : edge_scan_order)
        {
            if (consumed_edge.count(ei)) continue;
            const auto& edge = query.join_edges[ei];
            if (removed.count(edge.left.table)
                || removed.count(edge.right.table))
                continue;
            const bool left_joined = joined.count(edge.left.table) > 0;
            const bool right_joined = joined.count(edge.right.table) > 0;
            if (left_joined == right_joined) continue;
            chosen = &edge;
            if (left_joined)
            {
                new_table = edge.right.table;
                edge_left_is_current = true;
            }
            else
            {
                new_table = edge.left.table;
                edge_left_is_current = false;
            }
            break;
        }
        if (!chosen || new_table.empty())
        {
            error = "join graph is disconnected during general IR build";
            return nullptr;
        }

        // Semi, anti, and left-outer joins all fix build = edge.left and
        // probe = edge.right, and emit one row per probe row (bounded by the
        // probe side, not the product). They differ only in the output-validity
        // rule, which the operator applies.
        const bool is_probe_output = (chosen->join_type == "semi"
                                      || chosen->join_type == "anti"
                                      || chosen->join_type == "left_outer");

        // Which side is the probe (edge.right)? If edge.left (build) is already
        // in `current`, the probe is `new_table`; otherwise the probe is
        // `current`.
        const bool probe_is_current = is_probe_output && !edge_left_is_current;
        const int64_t probe_bound =
            probe_is_current ? current_bound : table_bounds[new_table];

        int64_t next_bound = 0;
        if (is_probe_output)
        {
            next_bound = probe_bound;
        }
        else
        {
            // A PK-FK inner join emits at most one row per FK-side row, so
            // the chain bound stays at the FK side's bound; only a
            // many-to-many edge needs the product. Testing the current side
            // first mirrors lower_orq_join_relation (operator left = current),
            // which sizes its output by the opposite (FK) relation.
            const BoundColumnRef& cur_ep =
                edge_left_is_current ? chosen->left : chosen->right;
            const BoundColumnRef& new_ep =
                edge_left_is_current ? chosen->right : chosen->left;
            if (endpoint_is_pk(cur_ep.table, cur_ep.column))
            {
                next_bound = table_bounds[new_table];
            }
            else if (endpoint_is_pk(new_ep.table, new_ep.column))
            {
                next_bound = current_bound;
            }
            else if (!checked_mul_bound(current_bound,
                                        table_bounds[new_table],
                                        next_bound, error))
            {
                return nullptr;
            }
        }

        SecJoin join;
        if (is_probe_output)
        {
            // Build = edge.left, probe = edge.right (emitted). Semi/anti do not
            // require a unique build; left-outer does (checked in lowering).
            join.kind = (chosen->join_type == "anti") ? SecJoinKind::kAnti
                      : (chosen->join_type == "left_outer")
                            ? SecJoinKind::kLeftOuter
                            : SecJoinKind::kSemi;
            if (edge_left_is_current)
            {
                join.left_child = std::move(current);                 // build
                join.right_child = std::move(table_plans[new_table]); // probe
            }
            else
            {
                join.left_child = std::move(table_plans[new_table]);  // build
                join.right_child = std::move(current);                // probe
            }
            join.left_table = chosen->left.table;
            join.left_column = chosen->left.column;
            join.right_table = chosen->right.table;
            join.right_column = chosen->right.column;
        }
        else
        {
            join.left_child = std::move(current);
            join.right_child = std::move(table_plans[new_table]);
            if (edge_left_is_current)
            {
                join.left_table = chosen->left.table;
                join.left_column = chosen->left.column;
                join.right_table = chosen->right.table;
                join.right_column = chosen->right.column;
            }
            else
            {
                join.left_table = chosen->right.table;
                join.left_column = chosen->right.column;
                join.right_table = chosen->left.table;
                join.right_column = chosen->left.column;
            }
        }
        // Record the physical tables behind the (aliased) join-key tables so
        // lowering can look up primary-key flags even under a self-join.
        join.left_physical_table = physical_of(join.left_table);
        join.right_physical_table = physical_of(join.right_table);
        join.row_bound = next_bound;
        current = std::make_unique<SecIrNode>(std::move(join));
        joined.insert(new_table);
        current_bound = next_bound;
    }

    // Cross-table OR/NOT units filter the completed join relation, where all
    // referenced columns coexist.
    for (const auto& ct : cross_table_predicates)
    {
        auto sp = convert_bound_predicate(ct, catalog, &a2p);
        if (!sp)
        {
            error = "failed to lower cross-table WHERE predicate";
            return nullptr;
        }
        SecFilterTree ft;
        ft.child = std::move(current);
        ft.predicate = std::move(sp);
        current = std::make_unique<SecIrNode>(std::move(ft));
    }

    // Scalar-subquery conjuncts apply above the completed join, where both the
    // compare column and any correlation probe key are present in one relation.
    for (const auto& sc : subquery_conjuncts)
    {
        auto sp = convert_bound_predicate(sc, catalog, &a2p);
        if (!sp)
        {
            error = "failed to lower scalar-subquery WHERE predicate";
            return nullptr;
        }
        SecFilterTree ft;
        ft.child = std::move(current);
        ft.predicate = std::move(sp);
        current = std::make_unique<SecIrNode>(std::move(ft));
    }

    if (!query.group_by.empty())
    {
        SecGroupAggregate ga;
        ga.child = std::move(current);
        ga.group_columns = query.group_by;
        ga.group_tables = query.group_by_tables;
        for (const auto& proj : query.projections)
        {
            if (proj.aggregate == AggregateKind::kNone) continue;
            AggregateExpr ae;
            ae.kind = proj.aggregate;
            ae.table = proj.table;
            ae.distinct = proj.distinct;
            ae.column = proj.column;
            if (proj.expression)
            {
                ae.expression = convert_bound_expr(proj.expression, catalog, &a2p);
            }
            switch (proj.aggregate)
            {
            case AggregateKind::kCountStar:
            case AggregateKind::kCount: ae.result_alias = "cnt"; break;
            case AggregateKind::kSum:   ae.result_alias = "total"; break;
            case AggregateKind::kAvg:   ae.result_alias = "avg"; break;
            case AggregateKind::kMin:   ae.result_alias = "min"; break;
            case AggregateKind::kMax:   ae.result_alias = "max"; break;
            default:                    ae.result_alias = "agg"; break;
            }
            if (!proj.alias.empty()) ae.result_alias = proj.alias;
            ga.aggregates.push_back(std::move(ae));
        }
        return std::make_unique<SecIrNode>(std::move(ga));
    }

    bool has_agg = false;
    bool has_plain = false;
    for (const auto& proj : query.projections)
    {
        if (proj.aggregate == AggregateKind::kNone) has_plain = true;
        else has_agg = true;
    }
    if (has_agg && has_plain)
    {
        error = "mixing aggregates and plain columns without GROUP BY is not supported";
        return nullptr;
    }

    if (has_agg)
    {
        if (query.projections.size() != 1)
        {
            error = "multiple aggregates over general joins are not supported";
            return nullptr;
        }
        const auto& proj = query.projections.front();
        SecAggregate agg;
        agg.child = std::move(current);
        agg.kind = proj.aggregate;
        agg.distinct = proj.distinct;
        agg.table = proj.table;
        agg.column = proj.column;
        agg.post_div = proj.post_div;
        if (proj.expression)
        {
            agg.expression = convert_bound_expr(proj.expression, catalog, &a2p);
        }
        switch (proj.aggregate)
        {
        case AggregateKind::kCountStar:
        case AggregateKind::kCount: agg.result_alias = "cnt"; break;
        case AggregateKind::kSum:   agg.result_alias = "total"; break;
        case AggregateKind::kAvg:   agg.result_alias = "avg"; break;
        case AggregateKind::kMin:   agg.result_alias = "min"; break;
        case AggregateKind::kMax:   agg.result_alias = "max"; break;
        default:                    agg.result_alias = "agg"; break;
        }
        if (!proj.alias.empty()) agg.result_alias = proj.alias;
        return std::make_unique<SecIrNode>(std::move(agg));
    }

    SecProject project;
    project.child = std::move(current);
    for (const auto& proj : query.projections)
    {
        project.tables.push_back(proj.table);
        project.columns.push_back(proj.column);
    }
    return std::make_unique<SecIrNode>(std::move(project));
}

// Single-table GROUP BY for the orq route: SecGroupAggregate over the
// filtered scan, lowered by the same general-relation group path as
// GROUP-BY-over-join (kOrqGroupAggregate). The basic single-table builder
// does not support GROUP BY and rejects the aggregate/plain-column mix.
static SecIrNodePtr build_single_table_group_ir(const BoundQuery& query,
                                                const Catalog* catalog,
                                                std::string& error)
{
    const AliasToPhysical a2p = build_alias_to_physical(query);
    const auto* table = find_aliased_table(catalog, query.table, &a2p);
    if (!table)
    {
        error = "table '" + query.table + "' not in catalog";
        return nullptr;
    }
    if (bound_expr_has_subquery(query.where_expression))
    {
        error = "scalar subqueries are not supported with single-table GROUP BY";
        return nullptr;
    }

    // Live-column pruning: group keys, aggregate inputs (plain or expression),
    // predicate columns, and ORDER BY columns. Everything else stays out of
    // the scan.
    std::set<std::string> required;
    std::map<std::string, std::set<std::string>> required_by_table;
    for (const auto& g : query.group_by) required.insert(g);
    for (const auto& proj : query.projections)
    {
        if (proj.expression)
        {
            collect_bound_expr_column_refs(proj.expression, required_by_table);
        }
        else if (!proj.column.empty())
        {
            required.insert(proj.column);
        }
    }
    for (const auto& pred : query.predicates) required.insert(pred.column);
    collect_predicate_column_refs(query.where_expression, required_by_table);
    for (const auto& order : query.order_by)
    {
        if (!order.column.empty()) required.insert(order.column);
    }
    for (const auto& [t, cols] : required_by_table)
    {
        required.insert(cols.begin(), cols.end());
    }

    SecScan scan;
    scan.table = query.table;
    scan.physical_table = table->name;
    scan.row_count = table->row_count;
    for (const auto& cm : table->columns)
    {
        if (required.count(cm.name) == 0) continue;
        scan.columns.push_back({cm.name, cm.logical_type, cm.domain,
                                cm.bit_width, query.table});
    }
    if (scan.columns.empty())
    {
        error = "no live columns selected for table '" + query.table + "'";
        return nullptr;
    }
    SecIrNodePtr current = std::make_unique<SecIrNode>(std::move(scan));

    // Filters: flat conjunctions chain literal SecFilters; an OR/NOT tree
    // (single table by construction) lowers as one SecFilterTree.
    std::vector<const BoundPredicate*> atoms;
    std::unordered_map<std::string, std::vector<const BoundPredicate*>>
        atoms_by_table;
    if (!query.predicates.empty())
    {
        for (const auto& pred : query.predicates) atoms.push_back(&pred);
    }
    else if (query.where_expression
             && is_flat_conjunction(query.where_expression))
    {
        collect_atoms(query.where_expression, atoms_by_table);
        for (const auto& [tbl, preds] : atoms_by_table)
        {
            for (const auto* pred : preds) atoms.push_back(pred);
        }
    }
    else if (query.where_expression)
    {
        auto sp = convert_bound_predicate(query.where_expression, catalog,
                                          &a2p);
        if (!sp)
        {
            error = "failed to lower single-table GROUP BY WHERE predicate";
            return nullptr;
        }
        SecFilterTree ft;
        ft.child = std::move(current);
        ft.predicate = std::move(sp);
        current = std::make_unique<SecIrNode>(std::move(ft));
    }
    for (const auto* pred : atoms)
    {
        SecFilter filter;
        filter.child = std::move(current);
        filter.column = pred->column;
        filter.op = pred->op;
        filter.literal = resolve_predicate_literal(*pred, catalog, &a2p);
        current = std::make_unique<SecIrNode>(std::move(filter));
    }

    SecGroupAggregate ga;
    ga.child = std::move(current);
    ga.group_columns = query.group_by;
    for (const auto& proj : query.projections)
    {
        if (proj.aggregate == AggregateKind::kNone) continue;
        AggregateExpr ae;
        ae.kind = proj.aggregate;
        ae.distinct = proj.distinct;
        ae.column = proj.column;
        if (proj.expression)
        {
            ae.expression = convert_bound_expr(proj.expression, catalog, &a2p);
        }
        switch (proj.aggregate)
        {
        case AggregateKind::kCountStar:
        case AggregateKind::kCount: ae.result_alias = "cnt"; break;
        case AggregateKind::kSum:   ae.result_alias = "total"; break;
        case AggregateKind::kAvg:   ae.result_alias = "avg"; break;
        case AggregateKind::kMin:   ae.result_alias = "min"; break;
        case AggregateKind::kMax:   ae.result_alias = "max"; break;
        default:                    ae.result_alias = "agg"; break;
        }
        if (!proj.alias.empty()) ae.result_alias = proj.alias;
        ga.aggregates.push_back(std::move(ae));
    }
    return std::make_unique<SecIrNode>(std::move(ga));
}

SecIrNodePtr build_ir(const BoundQuery& query,
                      const Catalog* catalog,
                      std::string& error)
{
    const bool has_join_graph = !query.join_edges.empty();

    if (!has_join_graph)
    {
        // Single-table GROUP BY uses the general-relation group path; the
        // basic single-table builder does not support GROUP BY.
        if (!query.group_by.empty())
        {
            return build_single_table_group_ir(query, catalog, error);
        }
        return build_ir(query, error);
    }

    if (!catalog)
    {
        error = "multi-table queries require a Catalog reference";
        return nullptr;
    }
    if (!query.valid)
    {
        error = "cannot build IR from invalid BoundQuery: " + query.error;
        return nullptr;
    }

    // Multi-table queries build the general SecJoin tree, which the ORQ route
    // requires.
    return build_general_join_ir(query, catalog, error,
                                 /*reduce_fkfk_semi=*/true);
}

} // namespace privdex
