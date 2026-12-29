#pragma once

/// Secure Logical IR.
///
/// PrivDex's own logical representation sitting between the SQL bind phase
/// (BoundQuery) and the physical runtime.  Each node carries enough column/type
/// metadata to choose secure operators without falling back to SQL text.
///
/// Core single-table nodes:
///   SecScan, SecFilter, SecProject, SecAggregate
///
/// Grouping and join nodes:
///   SecGroupAggregate, SecJoin
///
/// General predicate, expression and filter-tree nodes:
///   SecExpr          — arithmetic expression tree over columns
///   SecPredicate     — boolean predicate tree (AND / OR / NOT / atom)
///   SecFilterTree    — apply a boolean predicate tree to the input

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "privdex/catalog/catalog.h"
#include "privdex/frontend/bound_query.h"

namespace privdex
{

// -----------------------------------------------------------------------
// Column descriptor carried on every IR node.
// -----------------------------------------------------------------------

/// Metadata about a single column flowing through the IR.
struct IrColumn
{
    std::string name;
    std::string logical_type;
    ShareDomain domain = ShareDomain::kBool;
    int bit_width = 32;
    std::string table;
};

// -----------------------------------------------------------------------
// Expression IR — arithmetic over secret columns.
// -----------------------------------------------------------------------

struct SecExpr;
using SecExprPtr = std::shared_ptr<SecExpr>;

enum class SecExprKind
{
    kColumnRef,
    kLiteral,
    kAdd,
    kSub,
    kMul,
    kEq,   // (left == right) ? 1 : 0, arithmetic 0/1 result
    kLt,   // (left < right) ? 1 : 0, arithmetic 0/1 result
    kDiv,  // floor(left / right); right must be a positive literal constant
};

struct SecExpr
{
    SecExprKind kind;

    // kColumnRef
    std::string table;
    std::string column;
    std::string logical_type;
    ShareDomain domain = ShareDomain::kBool;
    int bit_width = 32;

    // kLiteral
    int64_t literal_value = 0;

    // kAdd, kSub, kMul, kEq, kDiv (kDiv: right is a kLiteral)
    SecExprPtr left;
    SecExprPtr right;

    [[nodiscard]] static SecExprPtr make_column(const std::string& tbl,
                                                const std::string& col,
                                                const std::string& type,
                                                ShareDomain dom,
                                                int bw);
    [[nodiscard]] static SecExprPtr make_literal(int64_t val);
    [[nodiscard]] static SecExprPtr make_binary(SecExprKind op,
                                                SecExprPtr l,
                                                SecExprPtr r);
};

// -----------------------------------------------------------------------
// Boolean predicate tree — AND / OR / NOT / atom.
// -----------------------------------------------------------------------

struct SecPredicate;
using SecPredicatePtr = std::shared_ptr<SecPredicate>;

enum class SecPredKind
{
    kAtom,
    kAnd,
    kOr,
    kNot,
};

// -----------------------------------------------------------------------
// IR node types — concrete, no virtual dispatch.
// -----------------------------------------------------------------------

struct SecScan;
struct SecFilter;
struct SecProject;
struct SecAggregate;
struct SecGroupAggregate;
struct SecJoin;
struct SecFilterTree;

/// A secure logical IR node is one of the concrete types.
using SecIrNode = std::variant<SecScan, SecFilter, SecProject, SecAggregate,
                               SecGroupAggregate, SecJoin, SecFilterTree>;

/// Owning pointer to an IR node.
using SecIrNodePtr = std::unique_ptr<SecIrNode>;

/// Shared handle to an IR subplan (used where a node must be referenced from a
/// copyable value such as a predicate atom). shared_ptr tolerates the still
/// forward-declared variant members here.
using SecIrNodeShared = std::shared_ptr<SecIrNode>;

struct SecPredicate
{
    SecPredKind kind;

    // kAtom fields
    std::string table;
    std::string column;
    CompareOp op = CompareOp::kEqual;
    int64_t literal = 0;
    int bit_width = 32;

    /// Scalar-subquery right-hand side. When set (kAtom), the atom compares
    /// `table`.`column` `op` (secret result of this inner aggregate subplan)
    /// instead of `literal`. Uncorrelated: the subplan is a SecAggregate whose
    /// single scalar is broadcast across the outer relation. Correlated: the
    /// subplan is a SecGroupAggregate keyed by the inner correlation column,
    /// joined back to the outer on `subquery_corr_table.subquery_corr_column`
    /// (PK-FK broadcast; the per-key aggregate is unique on the key).
    SecIrNodeShared subquery;

    /// Correlated form only: outer probe column of the correlation equality.
    /// Empty for uncorrelated subqueries.
    std::string subquery_corr_table;
    std::string subquery_corr_column;

    /// Rational scale on the subquery aggregate (`col op (num/den)*agg(..)`,
    /// e.g. Q17's 0.2 = 1/5). Lowering multiplies the inequality through by
    /// the positive denominator (and by the per-key COUNT for AVG, whose
    /// subplan then carries SUM and COUNT aggregates), avoiding division.
    int64_t subquery_scale_num = 1;
    int64_t subquery_scale_den = 1;
    /// True when the correlated aggregate is AVG: the SecGroupAggregate
    /// subplan carries [SUM, COUNT] and the compare is den*cnt*col op num*sum.
    bool subquery_is_avg = false;

    // kAnd / kOr: multiple children; kNot: single child
    std::vector<SecPredicatePtr> children;

    [[nodiscard]] static SecPredicatePtr make_atom(const std::string& tbl,
                                                   const std::string& col,
                                                   CompareOp op,
                                                   int64_t lit,
                                                   int bw);
    [[nodiscard]] static SecPredicatePtr make_subquery_atom(
        const std::string& tbl, const std::string& col, CompareOp op, int bw,
        SecIrNodeShared subquery);
    [[nodiscard]] static SecPredicatePtr make_and(std::vector<SecPredicatePtr> c);
    [[nodiscard]] static SecPredicatePtr make_or(std::vector<SecPredicatePtr> c);
    [[nodiscard]] static SecPredicatePtr make_not(SecPredicatePtr c);
};

/// Scan a base relation from the catalog.
///
/// `table` is the binding identity used to key columns downstream: it is the
/// SQL alias when one was written (so a self-join's two arms stay distinct),
/// and equals the physical name otherwise. `physical_table` is the catalog /
/// snapshot name to load from; it may differ from `table` under aliasing and
/// self-joins. When left empty it defaults to `table` (non-aliased callers and
/// hand-built IR need not set it).
struct SecScan
{
    std::string table;
    std::string physical_table;
    int64_t row_count = 0;
    std::vector<IrColumn> columns;
};

/// Apply a single comparison predicate to the input.
struct SecFilter
{
    SecIrNodePtr child;
    std::string column;
    CompareOp op = CompareOp::kEqual;
    int64_t literal = 0;
};

/// Select and possibly reorder output columns.
struct SecProject
{
    SecIrNodePtr child;
    std::vector<std::string> columns;
    std::vector<std::string> tables;
};

/// Compute an aggregate over the (optionally filtered) input.
struct SecAggregate
{
    SecIrNodePtr child;
    AggregateKind kind = AggregateKind::kCountStar;
    bool distinct = false;  // COUNT(DISTINCT column)
    std::string table;
    std::string column;
    SecExprPtr expression;  // Expression-valued measure (optional)
    std::string result_alias;
    /// Post-aggregate floor division by a positive integer constant (Q17's
    /// `sum(..) / 7.0`), applied to the secret scalar before the reveal.
    int64_t post_div = 1;
};

/// A single aggregate expression within a grouped aggregate.
struct AggregateExpr
{
    AggregateKind kind = AggregateKind::kCountStar;
    bool distinct = false;  // COUNT(DISTINCT column)
    std::string column;
    SecExprPtr expression;  // Expression-valued measure (optional)
    std::string result_alias;
    std::string table;      // binding name of `column`; empty if only one table has it
};

/// Grouped aggregation: GROUP BY with one or more aggregate expressions.
struct SecGroupAggregate
{
    SecIrNodePtr child;
    std::vector<std::string> group_columns;
    std::vector<AggregateExpr> aggregates;
    /// Binding names of `group_columns`, or empty if every name occurs once.
    std::vector<std::string> group_tables;
};

/// General inner equi-join node — the sole multi-table join representation.
/// Join flavor carried by a SecJoin. kInner is the ordinary equi-join;
/// kSemi/kAnti implement IN / NOT IN (subquery): the left child is the unique
/// build side (the subquery's key), the right child is the probe side whose
/// rows are emitted (kept when a match exists for kSemi, when absent for kAnti).
enum class SecJoinKind
{
    kInner,
    kSemi,
    kAnti,
    kLeftOuter,  // A LEFT JOIN B: build = edge.left (B, unique/optional),
                 // probe = edge.right (A, kept); every probe row is emitted once
};

struct SecJoin
{
    SecIrNodePtr left_child;
    SecIrNodePtr right_child;
    std::string left_table;
    std::string left_column;
    std::string right_table;
    std::string right_column;
    /// Physical catalog names behind `left_table` / `right_table` (which carry
    /// binding identities / aliases). Used by lowering for PK detection when a
    /// self-join makes the alias absent from the catalog. Empty for hand-built
    /// IR, in which case lowering falls back to the alias field.
    std::string left_physical_table;
    std::string right_physical_table;
    SecJoinKind kind = SecJoinKind::kInner;
    /// Public static output length for the materialized pair relation. It must
    /// not depend on the secret number of matching rows.
    int64_t row_bound = 0;
};

/// Apply a boolean predicate tree (AND / OR / NOT) to the input.
/// Used when predicates cannot be represented as a flat SecFilter chain.
struct SecFilterTree
{
    SecIrNodePtr child;
    SecPredicatePtr predicate;
};

// -----------------------------------------------------------------------
// Output schema query
// -----------------------------------------------------------------------

[[nodiscard]] std::vector<IrColumn> ir_output_columns(const SecIrNode& node);

// -----------------------------------------------------------------------
// IR builder: BoundQuery -> SecIrNode tree
// -----------------------------------------------------------------------

/// Single-table build.
[[nodiscard]] SecIrNodePtr build_ir(const BoundQuery& query, std::string& error);

/// Build with catalog metadata for index lookup and multi-table queries.
/// Multi-table queries always lower through the general `SecJoin` tree
/// (`build_general_join_ir`); the ORQ operator pipeline (`kOrqJoin` ->
/// aggregation network) consumes that general form.
[[nodiscard]] SecIrNodePtr build_ir(const BoundQuery& query,
                                    const Catalog* catalog,
                                    std::string& error);

} // namespace privdex
