#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace privdex
{

/// Aggregate function recognized during SQL binding.
enum class AggregateKind
{
    kNone,          // plain column reference
    kCountStar,     // COUNT(*)
    kCount,         // COUNT(<col>)
    kSum,           // SUM(<col>)
    kAvg,           // AVG(<col>) — lowered to SUM/COUNT at plan time
    kMin,           // MIN(<col>)
    kMax,           // MAX(<col>)
};

/// Comparison operator in a bound predicate.
enum class CompareOp
{
    kEqual,
    kNotEqual,
    kLess,
    kLessEqual,
    kGreater,
    kGreaterEqual,
};

/// Error category produced by the SQL bind phase.
/// Downstream code can branch on the category without parsing error strings.
enum class BindErrorKind
{
    kNone,
    kParseError,        // DuckDB parser rejected the SQL
    kUnsupportedSql,    // valid SQL but outside the supported subset
    kUnknownTable,      // FROM references an unregistered table
    kUnknownColumn,     // predicate or projection references a missing column
    kTypeMismatch,      // e.g. comparing a string column to an integer literal
};

/// Typed literal carried by a predicate. Integer and string values are kept
/// apart.
struct BoundLiteral
{
    enum class Kind
    {
        kInt64,
        kString,
    };
    Kind kind = Kind::kInt64;
    int64_t int_value = 0;
    std::string string_value;

    static BoundLiteral make_int(int64_t v)
    {
        BoundLiteral lit;
        lit.kind = Kind::kInt64;
        lit.int_value = v;
        return lit;
    }
    static BoundLiteral make_string(std::string v)
    {
        BoundLiteral lit;
        lit.kind = Kind::kString;
        lit.string_value = std::move(v);
        return lit;
    }

    [[nodiscard]] bool is_int() const { return kind == Kind::kInt64; }
    [[nodiscard]] bool is_string() const { return kind == Kind::kString; }
};

/// A single simple predicate after binding: <column> <op> <literal>.
///
/// `typed_literal` carries the typed value; `literal` is its int64 form, 0 for
/// string-valued predicates.
struct BoundQuery;  // forward decl for the uncorrelated scalar-subquery RHS

struct BoundPredicate
{
    std::string table;          // source table (empty for single-table queries)
    std::string column;
    CompareOp op = CompareOp::kEqual;
    int64_t literal = 0;
    BoundLiteral typed_literal;
    std::string logical_type;   // resolved from catalog

    /// Scalar-subquery right-hand side. When set, the predicate is
    /// `column op (SELECT agg(..) FROM ..)`: the RHS is the inner query's
    /// secret scalar result rather than `literal`. Only single-aggregate inner
    /// queries are bound here.
    std::shared_ptr<BoundQuery> subquery;

    /// Correlated form: the outer-side column of the single correlation
    /// equality `inner.k = outer.k` inside the subquery's WHERE. The inner-side
    /// key is `subquery->group_by[0]`. Empty when the subquery is uncorrelated.
    std::string subquery_corr_outer_table;
    std::string subquery_corr_outer_column;

    /// Rational scale on the subquery aggregate: the predicate is
    /// `column op (num/den) * agg(...)` (TPC-H Q17's `0.2 * avg(...)`, with
    /// 0.2 parsed as 1/5). Comparisons are evaluated by multiplying the
    /// inequality through by the positive denominator (and by COUNT for AVG),
    /// so no secret division is ever needed. 1/1 when no scale was written.
    int64_t subquery_scale_num = 1;
    int64_t subquery_scale_den = 1;
};

/// Node of a boolean predicate expression tree. The binder always populates
/// this; the flat `predicates` list is populated only when the tree is a
/// flat conjunction of atomic predicates, for planner code that handles only
/// that shape.
struct BoundPredicateExpr;
using BoundPredicateExprPtr = std::shared_ptr<BoundPredicateExpr>;

struct BoundPredicateExpr
{
    enum class Kind
    {
        kAtom,      // leaf predicate
        kAnd,       // conjunction of children
        kOr,        // disjunction of children
        kNot,       // negation of the single child
    };

    Kind kind = Kind::kAtom;
    BoundPredicate atom;                          // valid iff kind == kAtom
    std::vector<BoundPredicateExprPtr> children;  // valid iff kind != kAtom

    static BoundPredicateExprPtr make_atom(BoundPredicate p)
    {
        auto n = std::make_shared<BoundPredicateExpr>();
        n->kind = Kind::kAtom;
        n->atom = std::move(p);
        return n;
    }
    static BoundPredicateExprPtr make_and(std::vector<BoundPredicateExprPtr> c)
    {
        auto n = std::make_shared<BoundPredicateExpr>();
        n->kind = Kind::kAnd;
        n->children = std::move(c);
        return n;
    }
    static BoundPredicateExprPtr make_or(std::vector<BoundPredicateExprPtr> c)
    {
        auto n = std::make_shared<BoundPredicateExpr>();
        n->kind = Kind::kOr;
        n->children = std::move(c);
        return n;
    }
    static BoundPredicateExprPtr make_not(BoundPredicateExprPtr c)
    {
        auto n = std::make_shared<BoundPredicateExpr>();
        n->kind = Kind::kNot;
        n->children = {std::move(c)};
        return n;
    }
};

/// Scalar arithmetic expression used by projection measures such as
/// `SUM(l_extendedprice * l_discount)`. Kept separate from the predicate tree
/// because the two have different operator sets and type discipline.
struct BoundScalarExpr;
using BoundScalarExprPtr = std::shared_ptr<BoundScalarExpr>;

struct BoundScalarExpr
{
    enum class Kind
    {
        kColumn,
        kLiteral,
        kAdd,
        kSub,
        kMul,
        kEq,  // (left == right) ? 1 : 0; comparisons/boolean/CASE are rewritten
              // into kAdd/kSub/kMul/kEq/kLt during binding (see
              // bind_scalar_expr).
        kLt,  // (left < right) ? 1 : 0; >, <=, >= are normalized to kLt (with
              // operand swap and/or 1 - x) during binding.
        kDiv, // floor(left / right); right must be a positive literal constant
              // (division is only ever by a public constant).
    };

    Kind kind = Kind::kColumn;
    std::string table;           // table qualifier when kind == kColumn
    std::string column;          // column name when kind == kColumn
    std::string logical_type;    // resolved type
    BoundLiteral literal;        // valid iff kind == kLiteral
    std::vector<BoundScalarExprPtr> children;

    static BoundScalarExprPtr make_column(std::string table,
                                          std::string column,
                                          std::string logical_type)
    {
        auto n = std::make_shared<BoundScalarExpr>();
        n->kind = Kind::kColumn;
        n->table = std::move(table);
        n->column = std::move(column);
        n->logical_type = std::move(logical_type);
        return n;
    }
    static BoundScalarExprPtr make_literal(BoundLiteral lit,
                                           std::string logical_type)
    {
        auto n = std::make_shared<BoundScalarExpr>();
        n->kind = Kind::kLiteral;
        n->literal = std::move(lit);
        n->logical_type = std::move(logical_type);
        return n;
    }
    static BoundScalarExprPtr make_binary(Kind k,
                                          BoundScalarExprPtr l,
                                          BoundScalarExprPtr r,
                                          std::string logical_type)
    {
        auto n = std::make_shared<BoundScalarExpr>();
        n->kind = k;
        n->logical_type = std::move(logical_type);
        n->children = {std::move(l), std::move(r)};
        return n;
    }
};

/// A single projected expression after binding.
///
/// When the projection is a non-trivial expression (e.g. SUM(a * b)),
/// `expression` carries the bound tree and `column` is empty.
struct BoundProjection
{
    AggregateKind aggregate = AggregateKind::kNone;
    bool distinct = false;      // COUNT(DISTINCT <col>)
    std::string table;          // source table (empty for single-table queries)
    std::string column;         // empty for COUNT(*) or for expression measures
    std::string logical_type;   // resolved from catalog; empty for COUNT(*)
    std::string alias;          // original SQL alias (e.g. "REVENUE")
    BoundScalarExprPtr expression;

    /// Post-aggregate division by a positive integer constant (TPC-H Q17's
    /// `sum(l_extendedprice) / 7.0`): the aggregate is computed as a secret
    /// scalar and floor-divided before the reveal. 1 means no division; only
    /// scalar (no GROUP BY) aggregates may carry it.
    int64_t post_div = 1;
};

/// A table reference after FROM binding. `alias` is the SQL binding name; it is
/// equal to `table` when no alias was written. Self-joins are allowed, so the
/// binding identity is `alias` (unique) while `table` (physical) may repeat;
/// the general join builder keys everything by alias.
struct BoundTableRef
{
    std::string table;
    std::string alias;
    /// True for synthesized bindings (e.g. an IN-subquery build side whose
    /// table also appears in the outer FROM). Hidden refs join the plan like
    /// any table but are excluded from outer-scope column resolution, so
    /// unqualified outer columns never bind to the subquery's instance.
    bool scope_hidden = false;
};

/// A resolved column reference used by general join edges.
struct BoundColumnRef
{
    std::string table;          // binding identity (alias); may repeat physically
    std::string column;
    std::string logical_type;
};

/// One equi-join edge of the query's join graph.
struct BoundJoinEdge
{
    BoundColumnRef left;
    BoundColumnRef right;
    std::string join_type = "inner";
};

/// ORDER BY direction as written in SQL.
enum class OrderDirection
{
    kAscending,
    kDescending,
};

/// One ORDER BY key. `column` may refer either to a physical column
/// (possibly qualified by `table`) or to a SELECT-list alias; binding does
/// not attempt to resolve which form the key is — later phases do.
struct BoundOrderKey
{
    std::string table;
    std::string column;
    OrderDirection direction = OrderDirection::kAscending;
};

/// A derived build-side relation produced by decorrelating an IN subquery with
/// GROUP BY / HAVING (TPC-H Q18's `o_orderkey in (select l_orderkey from
/// lineitem group by l_orderkey having sum(l_quantity) > 300)`): the subquery
/// table is grouped by `group_column`, groups failing the HAVING predicate are
/// masked out, and the result feeds the semi/anti join as its build side.
struct BoundDerivedTable
{
    std::string table;          // binding identity of the subquery table
    std::string group_column;   // GROUP BY key == the selected IN column
    bool has_having = false;
    AggregateKind having_aggregate = AggregateKind::kSum;
    std::string having_column;  // aggregate argument
    CompareOp having_op = CompareOp::kGreater;
    int64_t having_literal = 0;
};

/// Stable bound-query contract produced by the SQL frontend.
/// Replaces ad hoc string matching for downstream planning and execution.
struct BoundQuery
{
    std::string table;                       // primary (fact) table
    std::vector<BoundTableRef> tables;       // FROM tables with aliases
    std::vector<BoundJoinEdge> join_edges;   // canonical join graph
    std::vector<BoundDerivedTable> derived_tables;  // grouped IN build sides
    std::vector<std::string> group_by;       // GROUP BY column names
    std::vector<std::string> group_by_tables;  // binding of each GROUP BY column
    std::vector<BoundProjection> projections;

    /// Flat conjunction of atomic predicates, populated only when the WHERE
    /// tree is AND-of-atomics with integer literals. Empty for other queries;
    /// read `where_expression`.
    std::vector<BoundPredicate> predicates;

    /// Full boolean expression tree for the WHERE clause. Always populated
    /// (even when the query has no WHERE, in which case it is null).
    BoundPredicateExprPtr where_expression;

    /// ORDER BY keys in SQL order.
    std::vector<BoundOrderKey> order_by;

    /// LIMIT row count, or -1 when absent. Applied on the gateway after the
    /// plaintext result is decoded and sorted; the secure plan itself always
    /// computes the full result, so the limit leaks nothing extra.
    int64_t limit = -1;

    bool valid = false;
    BindErrorKind error_kind = BindErrorKind::kNone;
    std::string error;
};

} // namespace privdex
