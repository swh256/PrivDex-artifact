#include "privdex/frontend/sql_frontend.h"

#include <algorithm>
#include <cctype>
#include <functional>
#include <iostream>
#include <numeric>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "privdex/planner/execution_route.h"

#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/parser/expression/between_expression.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/result_modifier.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"

namespace privdex
{

/// Impl stores registered table schemas for validation.
/// Parsing uses DuckDB's standalone Parser (no database instance needed).
struct SqlFrontend::Impl
{
    struct TableSchema
    {
        std::vector<std::pair<std::string, std::string>> columns;
        std::string role;
    };

    std::unordered_map<std::string, TableSchema> tables;
};

SqlFrontend& SqlFrontend::instance()
{
    static SqlFrontend f;
    return f;
}

SqlFrontend::SqlFrontend() : impl_(std::make_unique<Impl>())
{
}

SqlFrontend::~SqlFrontend() = default;

void SqlFrontend::register_table(
    const std::string& table_name,
    const std::vector<std::pair<std::string, std::string>>& columns,
    const std::string& role)
{
    impl_->tables[table_name] = {columns, role};
    std::cout << "[sql_frontend] registered table '" << table_name
              << "' with " << columns.size() << " columns\n";
}

namespace
{

/// Recursively collect table names and binding aliases from a TableRef tree.
void collect_table_refs(duckdb::TableRef* ref,
                        std::vector<BoundTableRef>& out,
                        bool* unread = nullptr)
{
    if (!ref)
    {
        return;
    }
    // A subquery or function in FROM, a sample and renamed columns are not read.
    if (unread
        && ((ref->type != duckdb::TableReferenceType::BASE_TABLE
             && ref->type != duckdb::TableReferenceType::JOIN
             && ref->type != duckdb::TableReferenceType::EMPTY_FROM)
            || ref->sample || !ref->column_name_alias.empty()))
    {
        *unread = true;
    }
    if (ref->type == duckdb::TableReferenceType::BASE_TABLE)
    {
        auto* base = dynamic_cast<duckdb::BaseTableRef*>(ref);
        if (base)
        {
            BoundTableRef tr;
            tr.table = base->table_name;
            // Empty when none was written; bind() then uses the table name.
            tr.alias = ref->alias;
            out.push_back(std::move(tr));
        }
    }
    else if (ref->type == duckdb::TableReferenceType::JOIN)
    {
        auto* join = dynamic_cast<duckdb::JoinRef*>(ref);
        if (join)
        {
            collect_table_refs(join->left.get(), out, unread);
            collect_table_refs(join->right.get(), out, unread);
        }
    }
}

} // anonymous namespace

namespace
{

using SchemaMap = std::unordered_map<std::string,
    std::vector<std::pair<std::string, std::string>>>;
using QualifierMap = std::unordered_map<std::string, std::string>;

// A scalar subquery pre-bound in bind()'s WHERE pre-pass. Uncorrelated: `inner`
// is a standalone scalar-aggregate query and the corr fields are empty.
// Correlated: `inner` is the decorrelated per-key form (GROUP BY the inner
// correlation column) and corr_outer_* names the outer probe column.
struct BoundScalarSubquery
{
    std::shared_ptr<BoundQuery> inner;
    std::string corr_outer_table;
    std::string corr_outer_column;
    // Rational scale written on the aggregate (Q17's `0.2 * avg(..)` -> 1/5).
    int64_t scale_num = 1;
    int64_t scale_den = 1;
};

// Maps a WHERE comparison node to the pre-bound scalar subquery appearing on
// one of its sides. Populated in a pre-pass in bind() and consulted while
// binding predicate atoms.
using ScalarSubqueryMap =
    std::unordered_map<const duckdb::ParsedExpression*, BoundScalarSubquery>;
static const ScalarSubqueryMap kNoScalarSubqueries;

std::string str_lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return s;
}

/// Return true if the logical_type string represents a numeric column.
bool is_numeric_type(const std::string& logical_type)
{
    return logical_type == "int32" || logical_type == "int64"
        || logical_type == "int16" || logical_type == "int8"
        || logical_type == "float" || logical_type == "double";
}

/// Look up a column by lower-cased name in a schema column list.
/// Returns a pointer to the (name, logical_type) pair, or nullptr.
const std::pair<std::string, std::string>*
find_column(const std::vector<std::pair<std::string, std::string>>& columns,
            const std::string& col_lower)
{
    for (const auto& c : columns)
    {
        if (str_lower(c.first) == col_lower)
        {
            return &c;
        }
    }
    return nullptr;
}

/// Try to extract a maybe-qualified column reference from a DuckDB expression.
bool extract_maybe_qualified(const duckdb::ParsedExpression* e,
                             std::string& tbl, std::string& col)
{
    if (!e || e->GetExpressionClass() != duckdb::ExpressionClass::COLUMN_REF)
    {
        return false;
    }
    auto* cr = dynamic_cast<const duckdb::ColumnRefExpression*>(e);
    if (!cr) return false;
    const auto& names = cr->column_names;
    if (names.size() == 1)
    {
        tbl.clear();
        col = names[0];
        return true;
    }
    if (names.size() == 2)
    {
        tbl = names[0];
        col = names[1];
        return true;
    }
    return false;
}

/// Try to extract a 64-bit integer from a constant expression.
bool extract_int_literal(const duckdb::ParsedExpression* expr, int64_t& value)
{
    if (!expr || expr->GetExpressionClass() != duckdb::ExpressionClass::CONSTANT)
    {
        return false;
    }
    auto* cst = dynamic_cast<const duckdb::ConstantExpression*>(expr);
    if (!cst || cst->value.IsNull())
    {
        return false;
    }
    auto tid = cst->value.type().id();
    if (tid == duckdb::LogicalTypeId::INTEGER
        || tid == duckdb::LogicalTypeId::BIGINT
        || tid == duckdb::LogicalTypeId::SMALLINT
        || tid == duckdb::LogicalTypeId::TINYINT
        || tid == duckdb::LogicalTypeId::INTEGER_LITERAL)
    {
        try
        {
            value = cst->value.GetValue<int64_t>();
            return true;
        }
        catch (...)
        {
            return false;
        }
    }
    return false;
}

/// Try to extract a string literal from a constant expression.
bool extract_string_literal(const duckdb::ParsedExpression* expr,
                            std::string& value)
{
    if (!expr || expr->GetExpressionClass() != duckdb::ExpressionClass::CONSTANT)
    {
        return false;
    }
    auto* cst = dynamic_cast<const duckdb::ConstantExpression*>(expr);
    if (!cst || cst->value.IsNull())
    {
        return false;
    }
    auto tid = cst->value.type().id();
    if (tid == duckdb::LogicalTypeId::VARCHAR)
    {
        try
        {
            value = cst->value.GetValue<std::string>();
            return true;
        }
        catch (...)
        {
            return false;
        }
    }
    return false;
}

// --- Plan-time date/interval constant folding ---------------------------
//
// Snapshots store date columns as YYYYMMDD integers, preserving chronological
// sort order, so a date predicate is just an integer comparison. Like ORQ,
// which resolves date arithmetic to a public integer at plan time rather than
// inside the secure engine, we fold `date '...' (± interval '...'
// day|month|year)` to a YYYYMMDD literal here. DuckDB's parser lowers such a
// literal to `subtract(CAST('1998-12-01' AS DATE), to_days(...))`, which we
// evaluate with DuckDB's date/interval utilities (no DB instance / extension
// needed).

// Evaluate an integer-valued constant sub-expression (an interval count),
// peeling the CAST / trunc wrappers the parser inserts around the literal.
bool eval_const_int(const duckdb::ParsedExpression* expr, int64_t& out)
{
    if (!expr) return false;
    if (auto* cst = dynamic_cast<const duckdb::ConstantExpression*>(expr))
    {
        if (cst->value.IsNull()) return false;
        try
        {
            out = cst->value.GetValue<int64_t>();
            return true;
        }
        catch (...)
        {
            try
            {
                out = std::stoll(cst->value.ToString());
                return true;
            }
            catch (...) { return false; }
        }
    }
    if (auto* ca = dynamic_cast<const duckdb::CastExpression*>(expr))
    {
        return eval_const_int(ca->child.get(), out);
    }
    if (auto* fn = dynamic_cast<const duckdb::FunctionExpression*>(expr))
    {
        if (fn->function_name == "trunc" && fn->children.size() == 1)
        {
            return eval_const_int(fn->children[0].get(), out);
        }
    }
    return false;
}

// Evaluate an `interval 'N' day|month|year` sub-expression (lowered by the
// parser to to_days / to_months / to_years) into a duckdb::interval_t.
bool eval_interval(const duckdb::ParsedExpression* expr, duckdb::interval_t& out)
{
    auto* fn = dynamic_cast<const duckdb::FunctionExpression*>(expr);
    if (!fn || fn->children.size() != 1) return false;
    int64_t n = 0;
    if (!eval_const_int(fn->children[0].get(), n)) return false;
    out = duckdb::interval_t{0, 0, 0};
    if (fn->function_name == "to_days")
    {
        out.days = static_cast<int32_t>(n);
    }
    else if (fn->function_name == "to_months")
    {
        out.months = static_cast<int32_t>(n);
    }
    else if (fn->function_name == "to_years")
    {
        out.months = static_cast<int32_t>(n * 12);
    }
    else
    {
        return false;
    }
    return true;
}

// Evaluate a date-valued constant expression into a duckdb::date_t.
bool eval_date(const duckdb::ParsedExpression* expr, duckdb::date_t& out)
{
    if (!expr) return false;
    // CAST('YYYY-MM-DD' AS DATE) — a bare `date '...'` literal. At the parser
    // stage the target type is UNBOUND (not yet resolved), so match on the
    // type name rather than the resolved LogicalTypeId.
    if (auto* ca = dynamic_cast<const duckdb::CastExpression*>(expr))
    {
        // At the parser stage the target is an UNBOUND type whose ToString is a
        // quoted identifier, e.g. "DATE"; strip quotes and upper-case to match.
        std::string type_name = ca->cast_type.ToString();
        type_name.erase(std::remove(type_name.begin(), type_name.end(), '"'),
                        type_name.end());
        std::transform(type_name.begin(), type_name.end(), type_name.begin(),
                       [](unsigned char c) { return std::toupper(c); });
        const bool is_date = ca->cast_type.id() == duckdb::LogicalTypeId::DATE
                          || type_name == "DATE";
        if (!is_date) return false;
        std::string s;
        if (!extract_string_literal(ca->child.get(), s)) return false;
        try
        {
            out = duckdb::Date::FromString(s);
            return true;
        }
        catch (...) { return false; }
    }
    // (date) ± interval
    if (auto* fn = dynamic_cast<const duckdb::FunctionExpression*>(expr))
    {
        if (fn->is_operator && fn->children.size() == 2
            && (fn->function_name == "-" || fn->function_name == "+"))
        {
            duckdb::date_t d{};
            duckdb::interval_t iv{};
            if (!eval_date(fn->children[0].get(), d)) return false;
            if (!eval_interval(fn->children[1].get(), iv)) return false;
            if (fn->function_name == "-") iv = duckdb::Interval::Invert(iv);
            out = duckdb::Interval::Add(d, iv);
            return true;
        }
    }
    return false;
}

// Fold a date constant expression to a YYYYMMDD integer; false if not a date.
bool fold_date_constant(const duckdb::ParsedExpression* expr, int64_t& yyyymmdd)
{
    duckdb::date_t d{};
    if (!eval_date(expr, d)) return false;
    int32_t y = 0;
    int32_t m = 0;
    int32_t day = 0;
    duckdb::Date::Convert(d, y, m, day);
    yyyymmdd = static_cast<int64_t>(y) * 10000 + static_cast<int64_t>(m) * 100
             + static_cast<int64_t>(day);
    return true;
}

/// Extract a typed literal (int, string, or folded date) from an expression.
bool extract_typed_literal(const duckdb::ParsedExpression* expr,
                           BoundLiteral& out)
{
    int64_t iv = 0;
    if (extract_int_literal(expr, iv))
    {
        out = BoundLiteral::make_int(iv);
        return true;
    }
    std::string sv;
    if (extract_string_literal(expr, sv))
    {
        out = BoundLiteral::make_string(std::move(sv));
        return true;
    }
    int64_t dv = 0;
    if (fold_date_constant(expr, dv))
    {
        out = BoundLiteral::make_int(dv);
        return true;
    }
    return false;
}

/// Map a DuckDB ExpressionType to our CompareOp.
bool map_compare_op(duckdb::ExpressionType et, CompareOp& op)
{
    switch (et)
    {
    case duckdb::ExpressionType::COMPARE_EQUAL:
        op = CompareOp::kEqual;
        return true;
    case duckdb::ExpressionType::COMPARE_NOTEQUAL:
        op = CompareOp::kNotEqual;
        return true;
    case duckdb::ExpressionType::COMPARE_LESSTHAN:
        op = CompareOp::kLess;
        return true;
    case duckdb::ExpressionType::COMPARE_LESSTHANOREQUALTO:
        op = CompareOp::kLessEqual;
        return true;
    case duckdb::ExpressionType::COMPARE_GREATERTHAN:
        op = CompareOp::kGreater;
        return true;
    case duckdb::ExpressionType::COMPARE_GREATERTHANOREQUALTO:
        op = CompareOp::kGreaterEqual;
        return true;
    default:
        return false;
    }
}

/// Resolve a column name (possibly qualified by a table hint) across the
/// currently-referenced tables.  Sets `resolved_table` and `col_entry` on
/// success.  On failure, populates `error`/`error_kind` and returns false.
bool resolve_column_in_tables(const std::string& col_name,
                              const std::string& table_hint,
                              const SchemaMap& all_tables,
                              std::string& resolved_table,
                              const std::pair<std::string, std::string>*& col_entry,
                              std::string& error,
                              BindErrorKind& error_kind)
{
    col_entry = nullptr;
    resolved_table.clear();

    if (!table_hint.empty())
    {
        auto it = all_tables.find(table_hint);
        if (it == all_tables.end())
        {
            error = "unknown table qualifier '" + table_hint + "'";
            error_kind = BindErrorKind::kUnknownTable;
            return false;
        }
        col_entry = find_column(it->second, str_lower(col_name));
        resolved_table = table_hint;
        return true;
    }

    for (const auto& [tname, tcols] : all_tables)
    {
        const auto* found = find_column(tcols, str_lower(col_name));
        if (found)
        {
            if (col_entry)
            {
                error = "ambiguous column '" + col_name
                      + "'; qualify with table name";
                error_kind = BindErrorKind::kUnknownColumn;
                return false;
            }
            col_entry = found;
            resolved_table = tname;
        }
    }
    return true;
}

std::string normalize_qualifier(const std::string& q,
                                const QualifierMap& qualifier_to_binding)
{
    if (q.empty()) return "";
    auto it = qualifier_to_binding.find(q);
    return it == qualifier_to_binding.end() ? q : it->second;
}

/// Bind a comparison between a column reference and a typed literal into
/// a single atom. Used both for plain predicates and BETWEEN lowering.
bool bind_atom_from_parts(const duckdb::ParsedExpression* col_expr,
                          CompareOp op,
                          const duckdb::ParsedExpression* lit_expr,
                          const SchemaMap& all_tables,
                          const QualifierMap& qualifier_to_binding,
                          BoundPredicate& out,
                          std::string& error,
                          BindErrorKind& error_kind)
{
    std::string col_name, table_qual;
    if (!extract_maybe_qualified(col_expr, table_qual, col_name))
    {
        error = "predicate LHS must be a column reference";
        error_kind = BindErrorKind::kUnsupportedSql;
        return false;
    }
    table_qual = normalize_qualifier(table_qual, qualifier_to_binding);

    BoundLiteral typed_lit;
    if (!extract_typed_literal(lit_expr, typed_lit))
    {
        error = "predicate RHS must be a literal";
        error_kind = BindErrorKind::kUnsupportedSql;
        return false;
    }

    std::string resolved_table;
    const std::pair<std::string, std::string>* col_entry = nullptr;
    if (!resolve_column_in_tables(col_name, table_qual, all_tables,
                                  resolved_table, col_entry,
                                  error, error_kind))
    {
        return false;
    }
    if (!col_entry)
    {
        error = "unknown column '" + col_name + "' in predicate";
        error_kind = BindErrorKind::kUnknownColumn;
        return false;
    }

    const bool col_numeric = is_numeric_type(col_entry->second);
    const bool col_string = (col_entry->second == "string");
    if (col_numeric && !typed_lit.is_int())
    {
        error = "column '" + col_name + "' has type '" + col_entry->second
              + "'; cannot compare with non-integer literal";
        error_kind = BindErrorKind::kTypeMismatch;
        return false;
    }
    if (col_string && !typed_lit.is_string())
    {
        error = "column '" + col_name + "' has type 'string'; "
                "cannot compare with non-string literal";
        error_kind = BindErrorKind::kTypeMismatch;
        return false;
    }
    if (!col_numeric && !col_string)
    {
        error = "column '" + col_name + "' has unsupported type '"
              + col_entry->second + "' for comparison";
        error_kind = BindErrorKind::kTypeMismatch;
        return false;
    }

    out = BoundPredicate{};
    // Store the binding identity (SQL alias); the physical name is recovered
    // later from BoundQuery::tables where the catalog is consulted.
    out.table = resolved_table;
    out.column = col_entry->first;
    out.op = op;
    out.logical_type = col_entry->second;
    out.typed_literal = typed_lit;
    // Integer-only field: populated only for integer literals, so code that
    // reads `literal` sees 0 for string predicates (they must be routed
    // through `typed_literal`).
    out.literal = typed_lit.is_int() ? typed_lit.int_value : 0;
    return true;
}

/// Bind a COMPARISON expression (col op literal, or literal op col) into
/// a single BoundPredicate atom.
bool bind_atom_from_comparison(const duckdb::ParsedExpression* expr,
                               const SchemaMap& all_tables,
                               const QualifierMap& qualifier_to_binding,
                               const ScalarSubqueryMap& subqueries,
                               BoundPredicate& out,
                               std::string& error,
                               BindErrorKind& error_kind)
{
    if (!expr || expr->GetExpressionClass() != duckdb::ExpressionClass::COMPARISON)
    {
        error = "expected comparison expression";
        error_kind = BindErrorKind::kUnsupportedSql;
        return false;
    }
    auto* cmp = dynamic_cast<const duckdb::ComparisonExpression*>(expr);
    if (!cmp)
    {
        error = "failed to cast ComparisonExpression";
        error_kind = BindErrorKind::kParseError;
        return false;
    }

    CompareOp op{};
    if (!map_compare_op(cmp->GetExpressionType(), op))
    {
        error = "unsupported comparison operator";
        error_kind = BindErrorKind::kUnsupportedSql;
        return false;
    }

    // `col op (scalar subquery)` — the subquery was pre-bound in bind() and
    // keyed by this comparison node. The column side keeps `op`; if the subquery
    // is the LHS, flip so the column stays on the left.
    auto sqit = subqueries.find(expr);
    if (sqit != subqueries.end())
    {
        const bool left_is_col =
            cmp->left
            && cmp->left->GetExpressionClass() == duckdb::ExpressionClass::COLUMN_REF;
        const duckdb::ParsedExpression* col_expr =
            left_is_col ? cmp->left.get() : cmp->right.get();
        CompareOp eff = op;
        if (!left_is_col)
        {
            switch (op)
            {
            case CompareOp::kLess:         eff = CompareOp::kGreater;      break;
            case CompareOp::kLessEqual:    eff = CompareOp::kGreaterEqual; break;
            case CompareOp::kGreater:      eff = CompareOp::kLess;         break;
            case CompareOp::kGreaterEqual: eff = CompareOp::kLessEqual;    break;
            default: break;
            }
        }
        std::string col_name, table_qual;
        if (!extract_maybe_qualified(col_expr, table_qual, col_name))
        {
            error = "scalar subquery comparison needs a column on the other side";
            error_kind = BindErrorKind::kUnsupportedSql;
            return false;
        }
        table_qual = normalize_qualifier(table_qual, qualifier_to_binding);
        std::string resolved_table;
        const std::pair<std::string, std::string>* col_entry = nullptr;
        if (!resolve_column_in_tables(col_name, table_qual, all_tables,
                                      resolved_table, col_entry, error,
                                      error_kind))
        {
            return false;
        }
        if (!col_entry)
        {
            error = "unknown column '" + col_name + "' in scalar subquery predicate";
            error_kind = BindErrorKind::kUnknownColumn;
            return false;
        }
        out = BoundPredicate{};
        out.table = resolved_table;
        out.column = col_entry->first;
        out.op = eff;
        out.logical_type = col_entry->second;
        out.subquery = sqit->second.inner;
        out.subquery_corr_outer_table = sqit->second.corr_outer_table;
        out.subquery_corr_outer_column = sqit->second.corr_outer_column;
        out.subquery_scale_num = sqit->second.scale_num;
        out.subquery_scale_den = sqit->second.scale_den;
        return true;
    }

    // col op <literal-or-foldable>. The RHS may be a plain CONSTANT or a date
    // expression (CAST/FUNCTION) that bind_atom_from_parts folds to an integer
    // literal; anything non-foldable fails there with a clear message.
    if (cmp->left && cmp->left->GetExpressionClass() == duckdb::ExpressionClass::COLUMN_REF
        && cmp->right && cmp->right->GetExpressionClass() != duckdb::ExpressionClass::COLUMN_REF)
    {
        return bind_atom_from_parts(cmp->left.get(), op, cmp->right.get(),
                                    all_tables, qualifier_to_binding, out,
                                    error, error_kind);
    }
    // <literal-or-foldable> op col  →  flip the operator
    if (cmp->right && cmp->right->GetExpressionClass() == duckdb::ExpressionClass::COLUMN_REF
        && cmp->left && cmp->left->GetExpressionClass() != duckdb::ExpressionClass::COLUMN_REF)
    {
        CompareOp flipped = op;
        switch (op)
        {
        case CompareOp::kLess:         flipped = CompareOp::kGreater;      break;
        case CompareOp::kLessEqual:    flipped = CompareOp::kGreaterEqual; break;
        case CompareOp::kGreater:      flipped = CompareOp::kLess;         break;
        case CompareOp::kGreaterEqual: flipped = CompareOp::kLessEqual;    break;
        default: break;
        }
        return bind_atom_from_parts(cmp->right.get(), flipped, cmp->left.get(),
                                    all_tables, qualifier_to_binding, out,
                                    error, error_kind);
    }

    error = "comparison must be between a column reference and a literal";
    error_kind = BindErrorKind::kUnsupportedSql;
    return false;
}

/// Extracted shape of an `<col> IN (SELECT <col> FROM <table> [WHERE ...])`
/// (or `NOT IN`) predicate. This is the uncorrelated semi/anti-join form; the
/// subquery must select exactly one column from exactly one base table.
struct InSubqueryInfo
{
    const duckdb::ParsedExpression* outer_col = nullptr;  // LHS of IN
    std::string inner_table;
    std::string inner_alias;   // FROM alias written in the query, empty when absent
    std::string inner_col;
    const duckdb::ParsedExpression* inner_where = nullptr;
    bool is_anti = false;                                 // NOT IN
    // Grouped form (TPC-H Q18): `IN (SELECT k FROM t GROUP BY k
    // [HAVING agg(col) cmp int-literal])`. The selected column must be the
    // group key; the HAVING masks failing groups on the build side.
    bool grouped = false;
    bool has_having = false;
    AggregateKind having_agg = AggregateKind::kSum;
    std::string having_col;
    CompareOp having_op = CompareOp::kGreater;
    int64_t having_literal = 0;
};

/// True if a subquery over one table has a clause that no subquery binder reads.
bool has_unread_clause(const duckdb::SelectNode& node)
{
    return !node.modifiers.empty() || node.qualify || node.sample
        || node.groups.grouping_sets.size() > 1
        || (node.from_table
            && (node.from_table->sample || !node.from_table->column_name_alias.empty()));
}

/// Detect an uncorrelated IN / NOT IN subquery. DuckDB parses `x IN (subquery)`
/// as a SubqueryExpression of type ANY with an equality comparison; `x NOT IN`
/// wraps that in an OPERATOR_NOT.
bool detect_in_subquery(const duckdb::ParsedExpression* e, InSubqueryInfo& out)
{
    const duckdb::ParsedExpression* node = e;
    bool negated = false;
    if (node && node->GetExpressionClass() == duckdb::ExpressionClass::OPERATOR
        && node->GetExpressionType() == duckdb::ExpressionType::OPERATOR_NOT)
    {
        auto* op = dynamic_cast<const duckdb::OperatorExpression*>(node);
        if (!op || op->children.size() != 1) return false;
        node = op->children[0].get();
        negated = true;
    }
    if (!node || node->GetExpressionClass() != duckdb::ExpressionClass::SUBQUERY)
    {
        return false;
    }
    auto* sq = dynamic_cast<const duckdb::SubqueryExpression*>(node);
    if (!sq || sq->subquery_type != duckdb::SubqueryType::ANY) return false;
    // IN carries a LHS child and an equality comparison; scalar/ANY(<) etc. are
    // out of scope.
    if (!sq->child
        || sq->comparison_type != duckdb::ExpressionType::COMPARE_EQUAL)
    {
        return false;
    }
    if (!sq->subquery || !sq->subquery->node) return false;
    auto* inner =
        dynamic_cast<const duckdb::SelectNode*>(sq->subquery->node.get());
    if (!inner || inner->select_list.size() != 1) return false;
    if (has_unread_clause(*inner)) return false;

    std::string itbl, icol;
    if (!extract_maybe_qualified(inner->select_list[0].get(), itbl, icol))
    {
        return false;
    }
    auto* base =
        dynamic_cast<const duckdb::BaseTableRef*>(inner->from_table.get());
    if (!base) return false;  // only a single base table is supported

    // Grouped inner (Q18). The GROUP BY key must be exactly the selected
    // column; HAVING must be a single `agg(col) cmp int-literal` comparison
    // (either operand order). Anything else is a bind error.
    bool grouped = false;
    bool has_having = false;
    AggregateKind having_agg = AggregateKind::kSum;
    std::string having_col;
    CompareOp having_op = CompareOp::kGreater;
    int64_t having_literal = 0;
    if (!inner->groups.group_expressions.empty())
    {
        if (inner->groups.group_expressions.size() != 1) return false;
        std::string gtbl, gcol;
        if (!extract_maybe_qualified(inner->groups.group_expressions[0].get(),
                                     gtbl, gcol))
        {
            return false;
        }
        if (str_lower(gcol) != str_lower(icol)) return false;
        grouped = true;
        if (inner->having)
        {
            auto* cmp = dynamic_cast<const duckdb::ComparisonExpression*>(
                inner->having.get());
            if (!cmp) return false;
            CompareOp hop{};
            if (!map_compare_op(cmp->GetExpressionType(), hop)) return false;
            const duckdb::ParsedExpression* aggside = cmp->left.get();
            const duckdb::ParsedExpression* litside = cmp->right.get();
            auto* fn =
                dynamic_cast<const duckdb::FunctionExpression*>(aggside);
            if (!fn)
            {
                // literal cmp agg -> flip the comparison.
                std::swap(aggside, litside);
                fn = dynamic_cast<const duckdb::FunctionExpression*>(aggside);
                switch (hop)
                {
                case CompareOp::kLess:         hop = CompareOp::kGreater; break;
                case CompareOp::kLessEqual:    hop = CompareOp::kGreaterEqual; break;
                case CompareOp::kGreater:      hop = CompareOp::kLess; break;
                case CompareOp::kGreaterEqual: hop = CompareOp::kLessEqual; break;
                default: break;
                }
            }
            if (!fn || fn->children.size() != 1 || fn->distinct || fn->filter) return false;
            const std::string fname = str_lower(fn->function_name);
            if (fname == "sum")        having_agg = AggregateKind::kSum;
            else if (fname == "min")   having_agg = AggregateKind::kMin;
            else if (fname == "max")   having_agg = AggregateKind::kMax;
            else if (fname == "count") having_agg = AggregateKind::kCount;
            else return false;
            std::string htbl;
            if (!extract_maybe_qualified(fn->children[0].get(), htbl,
                                         having_col))
            {
                return false;
            }
            BoundLiteral lit;
            if (!extract_typed_literal(litside, lit) || !lit.is_int())
            {
                return false;
            }
            has_having = true;
            having_op = hop;
            having_literal = lit.int_value;
        }
    }
    else if (inner->having)
    {
        return false;  // HAVING without GROUP BY is not a supported IN inner
    }

    out.outer_col = sq->child.get();
    out.inner_table = base->table_name;
    out.inner_alias = base->alias;
    out.inner_col = icol;
    out.inner_where = inner->where_clause.get();
    out.is_anti = negated;
    out.grouped = grouped;
    out.has_having = has_having;
    out.having_agg = having_agg;
    out.having_col = having_col;
    out.having_op = having_op;
    out.having_literal = having_literal;
    return true;
}

/// Extracted shape of a correlated `EXISTS (SELECT * FROM <table> WHERE ...)`
/// (or `NOT EXISTS`). The inner WHERE must carry exactly one correlation
/// equality (inner.col = outer.col); the remaining conjuncts are inner-local
/// predicates. Correlation extraction needs the outer scope, so it happens at
/// the call site; this only pulls out the inner table and WHERE.
struct ExistsSubqueryInfo
{
    std::string inner_table;
    std::string inner_alias;   // the table name when none was written
    const duckdb::ParsedExpression* inner_where = nullptr;
    bool is_anti = false;                                 // NOT EXISTS
};

/// Detect a correlated EXISTS / NOT EXISTS subquery. DuckDB tags the subquery
/// EXISTS or NOT_EXISTS; a leading SQL `NOT` also wraps it in OPERATOR_NOT.
bool detect_exists_subquery(const duckdb::ParsedExpression* e,
                            ExistsSubqueryInfo& out)
{
    const duckdb::ParsedExpression* node = e;
    bool negated = false;
    if (node && node->GetExpressionClass() == duckdb::ExpressionClass::OPERATOR
        && node->GetExpressionType() == duckdb::ExpressionType::OPERATOR_NOT)
    {
        auto* op = dynamic_cast<const duckdb::OperatorExpression*>(node);
        if (!op || op->children.size() != 1) return false;
        node = op->children[0].get();
        negated = true;
    }
    if (!node || node->GetExpressionClass() != duckdb::ExpressionClass::SUBQUERY)
    {
        return false;
    }
    auto* sq = dynamic_cast<const duckdb::SubqueryExpression*>(node);
    if (!sq) return false;
    if (sq->subquery_type == duckdb::SubqueryType::NOT_EXISTS)
    {
        negated = !negated;
    }
    else if (sq->subquery_type != duckdb::SubqueryType::EXISTS)
    {
        return false;
    }
    if (!sq->subquery || !sq->subquery->node) return false;
    auto* inner =
        dynamic_cast<const duckdb::SelectNode*>(sq->subquery->node.get());
    if (!inner || !inner->where_clause) return false;  // correlation required
    // LIMIT, grouping, HAVING and aggregates change which rows exist.
    if (has_unread_clause(*inner) || inner->having
        || !inner->groups.group_expressions.empty())
    {
        return false;
    }
    for (const auto& item : inner->select_list)
    {
        const auto item_class = item->GetExpressionClass();
        if (item_class != duckdb::ExpressionClass::STAR
            && item_class != duckdb::ExpressionClass::COLUMN_REF
            && item_class != duckdb::ExpressionClass::CONSTANT)
        {
            return false;
        }
    }
    auto* base =
        dynamic_cast<const duckdb::BaseTableRef*>(inner->from_table.get());
    if (!base) return false;  // only a single base table is supported

    out.inner_table = base->table_name;
    out.inner_alias = base->alias.empty() ? base->table_name : base->alias;
    out.inner_where = inner->where_clause.get();
    out.is_anti = negated;
    return true;
}

/// Detect a scalar subquery `(SELECT agg(col) FROM ...)` used as one side of a
/// comparison. Returns the SubqueryExpression (so the caller can re-bind its
/// inner SELECT text) or nullptr. Correlation is not checked here; the inner is
/// re-bound as a standalone query, which fails to resolve any outer column and
/// so naturally rejects correlated cases (the correlated binder in bind()
/// handles those).
const duckdb::SubqueryExpression* detect_scalar_subquery(
    const duckdb::ParsedExpression* e)
{
    if (!e || e->GetExpressionClass() != duckdb::ExpressionClass::SUBQUERY)
    {
        return nullptr;
    }
    auto* sq = dynamic_cast<const duckdb::SubqueryExpression*>(e);
    if (!sq || sq->subquery_type != duckdb::SubqueryType::SCALAR) return nullptr;
    return sq;
}

/// Parse a strictly positive numeric constant (integer or decimal literal)
/// into a reduced rational num/den (0.2 -> 1/5, 2 -> 2/1). Scaled-aggregate
/// comparisons are evaluated by multiplying the inequality through by the
/// denominator, which preserves the comparison only for positive scales.
bool parse_rational_constant(const duckdb::ParsedExpression* e,
                             int64_t& num, int64_t& den)
{
    if (!e || e->GetExpressionClass() != duckdb::ExpressionClass::CONSTANT)
    {
        return false;
    }
    auto* c = dynamic_cast<const duckdb::ConstantExpression*>(e);
    if (!c) return false;
    const std::string s = c->value.ToString();
    int64_t n = 0;
    int64_t d = 1;
    bool any_digit = false;
    size_t i = 0;
    for (; i < s.size() && s[i] >= '0' && s[i] <= '9'; ++i)
    {
        n = n * 10 + (s[i] - '0');
        any_digit = true;
    }
    if (i < s.size() && s[i] == '.')
    {
        ++i;
        for (; i < s.size() && s[i] >= '0' && s[i] <= '9'; ++i)
        {
            n = n * 10 + (s[i] - '0');
            d *= 10;
            any_digit = true;
        }
    }
    if (!any_digit || i != s.size() || n <= 0) return false;
    const int64_t g = std::gcd(n, d);
    num = n / g;
    den = d / g;
    return true;
}

/// Check whether a predicate is actually a join condition (col = col).
/// Returns true and fills the output parameters on success.
bool try_extract_join_condition(
    const duckdb::ParsedExpression* expr,
    const SchemaMap& all_tables,
    const QualifierMap& qualifier_to_binding,
    BoundJoinEdge& out)
{
    if (!expr || expr->GetExpressionClass() != duckdb::ExpressionClass::COMPARISON)
    {
        return false;
    }
    auto* cmp = dynamic_cast<const duckdb::ComparisonExpression*>(expr);
    if (!cmp || cmp->GetExpressionType() != duckdb::ExpressionType::COMPARE_EQUAL)
    {
        return false;
    }

    auto bind_join_column = [&](const duckdb::ParsedExpression* e,
                                BoundColumnRef& cref) -> bool
    {
        std::string tbl, col;
        if (!extract_maybe_qualified(e, tbl, col)) return false;
        tbl = normalize_qualifier(tbl, qualifier_to_binding);

        std::string resolved_table;
        const std::pair<std::string, std::string>* col_entry = nullptr;
        std::string ignored_error;
        BindErrorKind ignored_kind = BindErrorKind::kNone;
        if (!resolve_column_in_tables(col, tbl, all_tables,
                                      resolved_table, col_entry,
                                      ignored_error, ignored_kind))
        {
            return false;
        }
        if (!col_entry) return false;
        // Binding identity (alias), not physical name, so self-join arms stay
        // distinct in the join graph.
        cref.table = resolved_table;
        cref.column = col_entry->first;
        cref.logical_type = col_entry->second;
        return true;
    };

    BoundColumnRef left;
    BoundColumnRef right;
    if (!bind_join_column(cmp->left.get(), left)) return false;
    if (!bind_join_column(cmp->right.get(), right)) return false;
    if (left.table == right.table) return false;  // same-table equality is not a join

    out = BoundJoinEdge{};
    out.left = std::move(left);
    out.right = std::move(right);
    out.join_type = "inner";
    return true;
}

/// Recursively bind a boolean expression tree into a BoundPredicateExprPtr.
/// Handles COMPARISON (atom), CONJUNCTION_AND/OR, OPERATOR_NOT, BETWEEN.
BoundPredicateExprPtr bind_predicate_tree(
    const duckdb::ParsedExpression* expr,
    const SchemaMap& all_tables,
    const QualifierMap& qualifier_to_binding,
    const ScalarSubqueryMap& subqueries,
    std::string& error,
    BindErrorKind& error_kind)
{
    if (!expr) return nullptr;
    auto ec = expr->GetExpressionClass();

    if (ec == duckdb::ExpressionClass::COMPARISON)
    {
        BoundPredicate atom;
        if (!bind_atom_from_comparison(expr, all_tables,
                                       qualifier_to_binding, subqueries, atom,
                                       error, error_kind))
        {
            return nullptr;
        }
        return BoundPredicateExpr::make_atom(std::move(atom));
    }

    if (ec == duckdb::ExpressionClass::CONJUNCTION)
    {
        auto* conj = dynamic_cast<const duckdb::ConjunctionExpression*>(expr);
        if (!conj)
        {
            error = "failed to cast ConjunctionExpression";
            error_kind = BindErrorKind::kParseError;
            return nullptr;
        }
        std::vector<BoundPredicateExprPtr> kids;
        kids.reserve(conj->children.size());
        for (auto& child : conj->children)
        {
            auto k = bind_predicate_tree(child.get(), all_tables,
                                         qualifier_to_binding, subqueries, error,
                                         error_kind);
            if (!k) return nullptr;
            kids.push_back(std::move(k));
        }
        auto et = expr->GetExpressionType();
        if (et == duckdb::ExpressionType::CONJUNCTION_AND)
        {
            return BoundPredicateExpr::make_and(std::move(kids));
        }
        if (et == duckdb::ExpressionType::CONJUNCTION_OR)
        {
            return BoundPredicateExpr::make_or(std::move(kids));
        }
        error = "unsupported conjunction in WHERE";
        error_kind = BindErrorKind::kUnsupportedSql;
        return nullptr;
    }

    if (ec == duckdb::ExpressionClass::OPERATOR)
    {
        if (expr->GetExpressionType() == duckdb::ExpressionType::OPERATOR_NOT)
        {
            auto* op = dynamic_cast<const duckdb::OperatorExpression*>(expr);
            if (!op || op->children.size() != 1)
            {
                error = "NOT expects exactly one operand";
                error_kind = BindErrorKind::kUnsupportedSql;
                return nullptr;
            }
            auto k = bind_predicate_tree(op->children[0].get(), all_tables,
                                         qualifier_to_binding, subqueries,
                                         error, error_kind);
            if (!k) return nullptr;
            return BoundPredicateExpr::make_not(std::move(k));
        }
        error = "unsupported operator in WHERE: " + expr->ToString();
        error_kind = BindErrorKind::kUnsupportedSql;
        return nullptr;
    }

    if (ec == duckdb::ExpressionClass::BETWEEN)
    {
        auto* bet = dynamic_cast<const duckdb::BetweenExpression*>(expr);
        if (!bet || !bet->input || !bet->lower || !bet->upper)
        {
            error = "malformed BETWEEN expression";
            error_kind = BindErrorKind::kParseError;
            return nullptr;
        }
        BoundPredicate lo_atom;
        if (!bind_atom_from_parts(bet->input.get(), CompareOp::kGreaterEqual,
                                  bet->lower.get(), all_tables,
                                  qualifier_to_binding,
                                  lo_atom, error, error_kind))
        {
            return nullptr;
        }
        BoundPredicate hi_atom;
        if (!bind_atom_from_parts(bet->input.get(), CompareOp::kLessEqual,
                                  bet->upper.get(), all_tables,
                                  qualifier_to_binding,
                                  hi_atom, error, error_kind))
        {
            return nullptr;
        }
        std::vector<BoundPredicateExprPtr> kids;
        kids.push_back(BoundPredicateExpr::make_atom(std::move(lo_atom)));
        kids.push_back(BoundPredicateExpr::make_atom(std::move(hi_atom)));
        return BoundPredicateExpr::make_and(std::move(kids));
    }

    error = "unsupported WHERE expression: " + expr->ToString();
    error_kind = BindErrorKind::kUnsupportedSql;
    return nullptr;
}

/// If the tree is a pure AND-of-atomic-predicates with integer literals,
/// flatten it into a list and return true. Strings and non-AND nodes are
/// rejected so code that reads `predicates` can rely on its int-only
/// invariant.
bool try_flatten_int_conjunction(const BoundPredicateExpr* node,
                                 std::vector<BoundPredicate>& out)
{
    if (!node) return false;
    if (node->kind == BoundPredicateExpr::Kind::kAtom)
    {
        if (node->atom.subquery) return false;  // scalar-subquery RHS, not a literal
        if (!node->atom.typed_literal.is_int()) return false;
        out.push_back(node->atom);
        return true;
    }
    if (node->kind == BoundPredicateExpr::Kind::kAnd)
    {
        for (const auto& c : node->children)
        {
            if (!try_flatten_int_conjunction(c.get(), out)) return false;
        }
        return true;
    }
    return false;
}

// Build a binary scalar node, folding constant operands and applying algebraic
// identities. The arithmetic operators take at least one column operand, so the
// constant sub-expressions that the CASE/boolean rewrites below create, such as
// `1 - 0` or `0 + x`, are folded here.
BoundScalarExprPtr fold_binary(BoundScalarExpr::Kind k,
                               BoundScalarExprPtr l,
                               BoundScalarExprPtr r)
{
    using K = BoundScalarExpr::Kind;
    const bool l_lit = l->kind == K::kLiteral && l->literal.is_int();
    const bool r_lit = r->kind == K::kLiteral && r->literal.is_int();
    const int64_t lv = l_lit ? l->literal.int_value : 0;
    const int64_t rv = r_lit ? r->literal.int_value : 0;

    if (l_lit && r_lit && !(k == K::kDiv && rv == 0))
    {
        int64_t v = 0;
        switch (k)
        {
            case K::kAdd: v = lv + rv; break;
            case K::kSub: v = lv - rv; break;
            case K::kMul: v = lv * rv; break;
            case K::kEq:  v = (lv == rv) ? 1 : 0; break;
            case K::kLt:  v = (lv < rv) ? 1 : 0; break;
            case K::kDiv:
                // Floor division, matching sec_arith_div_const at runtime.
                v = lv / rv;
                if ((lv % rv != 0) && ((lv < 0) != (rv < 0))) --v;
                break;
            default: break;
        }
        return BoundScalarExpr::make_literal(BoundLiteral::make_int(v),
                                             "int64");
    }
    switch (k)
    {
        case K::kAdd:
            if (l_lit && lv == 0) return r;
            if (r_lit && rv == 0) return l;
            break;
        case K::kSub:
            if (r_lit && rv == 0) return l;
            break;
        case K::kMul:
            if ((l_lit && lv == 0) || (r_lit && rv == 0))
                return BoundScalarExpr::make_literal(BoundLiteral::make_int(0),
                                                     "int64");
            if (l_lit && lv == 1) return r;
            if (r_lit && rv == 1) return l;
            break;
        case K::kDiv:
            if (r_lit && rv == 1) return l;
            break;
        default:
            break;
    }
    return BoundScalarExpr::make_binary(k, std::move(l), std::move(r), "int64");
}

BoundScalarExprPtr bind_scalar_expr(
    const duckdb::ParsedExpression* expr,
    const SchemaMap& all_tables,
    const QualifierMap& qualifier_to_binding,
    std::string& error,
    BindErrorKind& error_kind)
{
    if (!expr)
    {
        error = "null scalar expression";
        error_kind = BindErrorKind::kParseError;
        return nullptr;
    }
    auto ec = expr->GetExpressionClass();

    if (ec == duckdb::ExpressionClass::COLUMN_REF)
    {
        std::string tbl, col;
        extract_maybe_qualified(expr, tbl, col);
        tbl = normalize_qualifier(tbl, qualifier_to_binding);
        std::string resolved_table;
        const std::pair<std::string, std::string>* col_entry = nullptr;
        if (!resolve_column_in_tables(col, tbl, all_tables,
                                      resolved_table, col_entry,
                                      error, error_kind))
        {
            return nullptr;
        }
        if (!col_entry)
        {
            error = "unknown column '" + col + "' in scalar expression";
            error_kind = BindErrorKind::kUnknownColumn;
            return nullptr;
        }
        // Binding identity (alias); physical name is recovered downstream.
        return BoundScalarExpr::make_column(
            resolved_table, col_entry->first, col_entry->second);
    }

    if (ec == duckdb::ExpressionClass::CONSTANT)
    {
        BoundLiteral lit;
        if (!extract_typed_literal(expr, lit))
        {
            error = "unsupported constant in scalar expression";
            error_kind = BindErrorKind::kUnsupportedSql;
            return nullptr;
        }
        std::string lt = lit.is_int() ? "int64" : "string";
        return BoundScalarExpr::make_literal(std::move(lit), lt);
    }

    if (ec == duckdb::ExpressionClass::FUNCTION)
    {
        auto* fn = dynamic_cast<const duckdb::FunctionExpression*>(expr);
        if (!fn || !fn->is_operator || fn->children.size() != 2)
        {
            error = "unsupported scalar function: " + expr->ToString();
            error_kind = BindErrorKind::kUnsupportedSql;
            return nullptr;
        }
        BoundScalarExpr::Kind k;
        const auto name = str_lower(fn->function_name);
        if (name == "+")      k = BoundScalarExpr::Kind::kAdd;
        else if (name == "-") k = BoundScalarExpr::Kind::kSub;
        else if (name == "*") k = BoundScalarExpr::Kind::kMul;
        else if (name == "/") k = BoundScalarExpr::Kind::kDiv;
        else
        {
            error = "unsupported scalar operator '" + fn->function_name + "'";
            error_kind = BindErrorKind::kUnsupportedSql;
            return nullptr;
        }
        auto lhs = bind_scalar_expr(fn->children[0].get(), all_tables,
                                    qualifier_to_binding, error, error_kind);
        if (!lhs) return nullptr;
        auto rhs = bind_scalar_expr(fn->children[1].get(), all_tables,
                                    qualifier_to_binding, error, error_kind);
        if (!rhs) return nullptr;
        // Arithmetic on numeric columns is promoted to int64 to sidestep
        // overflow during downstream lowering.  Non-numeric operands are
        // rejected.
        if (!is_numeric_type(lhs->logical_type)
            || !is_numeric_type(rhs->logical_type))
        {
            error = "scalar arithmetic requires numeric operands";
            error_kind = BindErrorKind::kTypeMismatch;
            return nullptr;
        }
        // The planner lowers division by a public positive constant only.
        if (k == BoundScalarExpr::Kind::kDiv)
        {
            if (rhs->kind != BoundScalarExpr::Kind::kLiteral
                || !rhs->literal.is_int() || rhs->literal.int_value <= 0)
            {
                error = "division is only supported by a positive constant";
                error_kind = BindErrorKind::kUnsupportedSql;
                return nullptr;
            }
        }
        return fold_binary(k, std::move(lhs), std::move(rhs));
    }

    // Comparison producing an arithmetic 0/1, for use inside CASE / boolean
    // sub-expressions of an aggregate. Following ORQ (q12 evaluates predicates
    // as 0/1 columns), `a = b` lowers to the kArithEqual op and `a <> b` to
    // `1 - (a == b)`. Only equality is supported here.
    if (ec == duckdb::ExpressionClass::COMPARISON)
    {
        using K = BoundScalarExpr::Kind;
        using ET = duckdb::ExpressionType;
        auto* cmp = dynamic_cast<const duckdb::ComparisonExpression*>(expr);
        const auto et = cmp->GetExpressionType();
        if (et != ET::COMPARE_EQUAL && et != ET::COMPARE_NOTEQUAL
            && et != ET::COMPARE_LESSTHAN && et != ET::COMPARE_GREATERTHAN
            && et != ET::COMPARE_LESSTHANOREQUALTO
            && et != ET::COMPARE_GREATERTHANOREQUALTO)
        {
            error = "unsupported comparison operator in scalar expression";
            error_kind = BindErrorKind::kUnsupportedSql;
            return nullptr;
        }
        auto lhs = bind_scalar_expr(cmp->left.get(), all_tables,
                                    qualifier_to_binding, error, error_kind);
        if (!lhs) return nullptr;
        auto rhs = bind_scalar_expr(cmp->right.get(), all_tables,
                                    qualifier_to_binding, error, error_kind);
        if (!rhs) return nullptr;

        const bool is_eq = (et == ET::COMPARE_EQUAL
                            || et == ET::COMPARE_NOTEQUAL);
        // Dictionary-encoded string equality (e.g. `CASE WHEN o_orderpriority =
        // '1-URGENT'`): allowed only for = / <> since surrogate codes do not
        // preserve string order. The IR encodes the literal to its code.
        const bool string_eq =
            is_eq
            && ((lhs->kind == K::kColumn && rhs->kind == K::kLiteral
                 && rhs->literal.is_string())
                || (rhs->kind == K::kColumn && lhs->kind == K::kLiteral
                    && lhs->literal.is_string()));
        if (!string_eq
            && (!is_numeric_type(lhs->logical_type)
                || !is_numeric_type(rhs->logical_type)))
        {
            error = "scalar comparison requires numeric operands (string "
                    "operands are only allowed with = / <>)";
            error_kind = BindErrorKind::kTypeMismatch;
            return nullptr;
        }

        auto one = []()
        {
            return BoundScalarExpr::make_literal(BoundLiteral::make_int(1),
                                                 "int64");
        };
        // = / <> reuse kEq; the four inequalities normalize onto a single kLt
        // primitive (a>b == b<a, a<=b == 1-(b<a), a>=b == 1-(a<b)).
        if (et == ET::COMPARE_EQUAL || et == ET::COMPARE_NOTEQUAL)
        {
            auto eq = fold_binary(K::kEq, std::move(lhs), std::move(rhs));
            if (et == ET::COMPARE_EQUAL) return eq;
            return fold_binary(K::kSub, one(), std::move(eq));
        }
        if (et == ET::COMPARE_LESSTHAN)
        {
            return fold_binary(K::kLt, std::move(lhs), std::move(rhs));
        }
        if (et == ET::COMPARE_GREATERTHAN)
        {
            return fold_binary(K::kLt, std::move(rhs), std::move(lhs));
        }
        if (et == ET::COMPARE_LESSTHANOREQUALTO)
        {
            auto gt = fold_binary(K::kLt, std::move(rhs), std::move(lhs));
            return fold_binary(K::kSub, one(), std::move(gt));
        }
        // COMPARE_GREATERTHANOREQUALTO: a >= b == 1 - (a < b)
        auto lt = fold_binary(K::kLt, std::move(lhs), std::move(rhs));
        return fold_binary(K::kSub, one(), std::move(lt));
    }

    // Boolean conjunction of 0/1 sub-expressions: AND -> product, OR -> a+b-a*b.
    if (ec == duckdb::ExpressionClass::CONJUNCTION)
    {
        auto* conj = dynamic_cast<const duckdb::ConjunctionExpression*>(expr);
        const bool is_and =
            conj->GetExpressionType() == duckdb::ExpressionType::CONJUNCTION_AND;
        BoundScalarExprPtr acc;
        for (auto& child : conj->children)
        {
            auto c = bind_scalar_expr(child.get(), all_tables,
                                      qualifier_to_binding, error, error_kind);
            if (!c) return nullptr;
            if (!acc) { acc = std::move(c); continue; }
            if (is_and)
            {
                acc = fold_binary(BoundScalarExpr::Kind::kMul, std::move(acc),
                                  std::move(c));
            }
            else
            {
                auto prod = fold_binary(BoundScalarExpr::Kind::kMul, acc, c);
                auto sum = fold_binary(BoundScalarExpr::Kind::kAdd,
                                       std::move(acc), std::move(c));
                acc = fold_binary(BoundScalarExpr::Kind::kSub, std::move(sum),
                                  std::move(prod));
            }
        }
        return acc;
    }

    // NOT c == 1 - c (c is a 0/1 sub-expression).
    if (expr->GetExpressionType() == duckdb::ExpressionType::OPERATOR_NOT)
    {
        auto* op = dynamic_cast<const duckdb::OperatorExpression*>(expr);
        if (!op || op->children.size() != 1)
        {
            error = "malformed NOT expression";
            error_kind = BindErrorKind::kUnsupportedSql;
            return nullptr;
        }
        auto c = bind_scalar_expr(op->children[0].get(), all_tables,
                                  qualifier_to_binding, error, error_kind);
        if (!c) return nullptr;
        return fold_binary(
            BoundScalarExpr::Kind::kSub,
            BoundScalarExpr::make_literal(BoundLiteral::make_int(1), "int64"),
            std::move(c));
    }

    // CASE WHEN c THEN v ... [ELSE e]. Rewritten to nested
    // `acc + c*(v - acc)` (acc starts at the ELSE value, default 0), mirroring
    // how ORQ q12 turns CASE into arithmetic over 0/1 predicate columns.
    if (ec == duckdb::ExpressionClass::CASE)
    {
        auto* ce = dynamic_cast<const duckdb::CaseExpression*>(expr);
        BoundScalarExprPtr acc;
        if (ce->else_expr)
        {
            acc = bind_scalar_expr(ce->else_expr.get(), all_tables,
                                   qualifier_to_binding, error, error_kind);
            if (!acc) return nullptr;
        }
        else
        {
            acc = BoundScalarExpr::make_literal(BoundLiteral::make_int(0),
                                                "int64");
        }
        for (auto it = ce->case_checks.rbegin(); it != ce->case_checks.rend();
             ++it)
        {
            auto cond = bind_scalar_expr(it->when_expr.get(), all_tables,
                                         qualifier_to_binding,
                                         error, error_kind);
            if (!cond) return nullptr;
            auto then_v = bind_scalar_expr(it->then_expr.get(), all_tables,
                                           qualifier_to_binding, error,
                                           error_kind);
            if (!then_v) return nullptr;
            auto diff = fold_binary(BoundScalarExpr::Kind::kSub,
                                    std::move(then_v), acc);
            auto scaled = fold_binary(BoundScalarExpr::Kind::kMul,
                                      std::move(cond), std::move(diff));
            acc = fold_binary(BoundScalarExpr::Kind::kAdd, std::move(acc),
                              std::move(scaled));
        }
        return acc;
    }

    error = "unsupported scalar expression: " + expr->ToString();
    error_kind = BindErrorKind::kUnsupportedSql;
    return nullptr;
}

} // anonymous namespace (bind helpers)

BoundQuery SqlFrontend::bind(const std::string& sql)
{
    BoundQuery result;

    // --- DuckDB parse phase ---
    duckdb::Parser parser;
    duckdb::SelectNode* sel = nullptr;
    try
    {
        parser.ParseQuery(sql);
    }
    catch (const std::exception& e)
    {
        result.error = e.what();
        result.error_kind = BindErrorKind::kParseError;
        return result;
    }

    if (parser.statements.empty())
    {
        result.error = "no statements found";
        result.error_kind = BindErrorKind::kParseError;
        return result;
    }
    if (parser.statements.size() > 1)
    {
        result.error = "multi-statement SQL is not supported";
        result.error_kind = BindErrorKind::kUnsupportedSql;
        return result;
    }

    auto& stmt = parser.statements[0];
    if (stmt->type != duckdb::StatementType::SELECT_STATEMENT)
    {
        result.error = "only SELECT statements are supported";
        result.error_kind = BindErrorKind::kUnsupportedSql;
        return result;
    }

    auto* select = dynamic_cast<duckdb::SelectStatement*>(stmt.get());
    if (!select || !select->node)
    {
        result.error = "failed to parse SELECT statement";
        result.error_kind = BindErrorKind::kParseError;
        return result;
    }

    if (select->node->type != duckdb::QueryNodeType::SELECT_NODE)
    {
        result.error = "only simple SELECT nodes are supported (no UNION, CTE, etc.)";
        result.error_kind = BindErrorKind::kUnsupportedSql;
        return result;
    }

    sel = dynamic_cast<duckdb::SelectNode*>(select->node.get());
    if (!sel)
    {
        result.error = "failed to cast to SelectNode";
        result.error_kind = BindErrorKind::kParseError;
        return result;
    }

    // HAVING is supported inside IN subqueries, which handle their own, and not on
    // the outer query.
    if (sel->having)
    {
        result.error = "HAVING on the outer query is not supported";
        result.error_kind = BindErrorKind::kUnsupportedSql;
        return result;
    }
    // Clauses outside the supported subset are refused.
    std::vector<BoundTableRef> table_refs_raw;
    bool unread = sel->qualify || sel->sample;
    collect_table_refs(sel->from_table.get(), table_refs_raw, &unread);
    if (unread)
    {
        result.error = "QUALIFY, SAMPLE, TABLESAMPLE, renamed columns and subqueries in FROM "
                       "are not supported";
        result.error_kind = BindErrorKind::kUnsupportedSql;
        return result;
    }
    if (sel->groups.grouping_sets.size() > 1)
    {
        result.error = "ROLLUP, CUBE and GROUPING SETS are not supported; "
                       "write one query per grouping";
        result.error_kind = BindErrorKind::kUnsupportedSql;
        return result;
    }

    // --- FROM: collect tables and aliases ---
    if (table_refs_raw.empty())
    {
        result.error = "query must reference at least one table";
        result.error_kind = BindErrorKind::kUnsupportedSql;
        return result;
    }

    // Pre-pass: an IN / NOT IN (subquery) in WHERE contributes a table that is
    // not named in FROM. Register it now (as the semi/anti-join build side) so
    // the scope maps below include it and the edge + subquery-local predicates
    // bind through the ordinary multi-table machinery.
    //
    // When the inner table also appears in the outer FROM (TPC-H Q18's
    // lineitem-in-lineitem), the build side gets a synthesized binding and is
    // hidden from the outer scope: SQL scoping keeps the two instances
    // separate, so outer unqualified columns must keep resolving to the FROM
    // instance alone. The chosen binding is recorded per subquery expression
    // for the IN handler below.
    std::unordered_map<const duckdb::ParsedExpression*, std::string>
        in_sub_binding;
    {
        auto ref_binding = [](const BoundTableRef& tr)
        {
            return tr.alias.empty() ? tr.table : tr.alias;
        };
        std::function<void(const duckdb::ParsedExpression*)> collect_sub =
            [&](const duckdb::ParsedExpression* e)
        {
            if (!e) return;
            InSubqueryInfo info;
            if (detect_in_subquery(e, info))
            {
                BoundTableRef tr;
                tr.table = info.inner_table;
                tr.alias = info.inner_alias.empty() ? info.inner_table
                                                    : info.inner_alias;
                // An explicit subquery alias is never visible to the outer
                // scope in SQL; only the bare-name, no-collision form shares
                // the outer scope.
                tr.scope_hidden = !info.inner_alias.empty();
                if (info.inner_alias.empty())
                {
                    bool collides = false;
                    for (const auto& prev : table_refs_raw)
                    {
                        if (ref_binding(prev) == tr.alias)
                        {
                            collides = true;
                            break;
                        }
                    }
                    if (collides)
                    {
                        int n = 1;
                        auto unique = [&](const std::string& cand)
                        {
                            for (const auto& prev : table_refs_raw)
                            {
                                if (ref_binding(prev) == cand) return false;
                            }
                            return true;
                        };
                        std::string cand;
                        do
                        {
                            cand = info.inner_table + "__in"
                                 + std::to_string(n++);
                        } while (!unique(cand));
                        tr.alias = cand;
                        tr.scope_hidden = true;
                    }
                }
                in_sub_binding[e] = tr.alias;
                table_refs_raw.push_back(std::move(tr));
                return;
            }
            ExistsSubqueryInfo exinfo;
            if (detect_exists_subquery(e, exinfo))
            {
                BoundTableRef tr;
                tr.table = exinfo.inner_table;
                tr.alias = exinfo.inner_alias;
                table_refs_raw.push_back(std::move(tr));
                return;
            }
            if (e->GetExpressionClass() == duckdb::ExpressionClass::CONJUNCTION)
            {
                auto* conj =
                    dynamic_cast<const duckdb::ConjunctionExpression*>(e);
                if (conj)
                {
                    for (const auto& child : conj->children)
                    {
                        collect_sub(child.get());
                    }
                }
            }
        };
        collect_sub(sel->where_clause.get());
    }

    std::vector<std::string> tables;
    tables.reserve(table_refs_raw.size());
    std::unordered_set<std::string> seen_aliases;
    QualifierMap qualifier_to_binding;     // qualifier text -> SQL binding name

    for (auto tr : table_refs_raw)
    {
        if (tr.alias.empty()) tr.alias = tr.table;
        if (seen_aliases.count(tr.alias))
        {
            result.error = "duplicate table alias '" + tr.alias + "'";
            result.error_kind = BindErrorKind::kUnsupportedSql;
            return result;
        }
        // Self-joins are allowed: the same physical table may appear under two
        // distinct aliases. The SQL alias is the binding identity everywhere
        // downstream (BoundColumnRef/predicate/projection `.table`), and the
        // physical name is recovered from BoundQuery::tables only where the
        // catalog is consulted (schema, dictionaries, snapshot load).
        // A query on one table is bound under the table's own name, by which the
        // single-table plans find columns and indexes; its alias is a qualifier.
        const std::string written_alias = tr.alias;
        if (table_refs_raw.size() == 1) tr.alias = tr.table;
        seen_aliases.insert(tr.alias);
        qualifier_to_binding[written_alias] = tr.alias;
        if (!tr.scope_hidden)
        {
            // A hidden ref must not capture its physical table's qualifier:
            // that name keeps designating the outer FROM instance. Nor does an
            // alias capture the name of a table that is listed without one.
            qualifier_to_binding.try_emplace(tr.table, tr.alias);
        }
        tables.push_back(tr.table);
        result.tables.push_back(std::move(tr));
    }

    // Validate all tables exist. Build lookup map: SQL binding name → columns.
    // Hidden refs are validated but stay out of the outer resolution scope.
    SchemaMap all_tables;
    for (const auto& tr : result.tables)
    {
        const auto& tname = tr.table;
        auto it = impl_->tables.find(tname);
        if (it == impl_->tables.end())
        {
            result.error = "unknown table '" + tname + "'";
            result.error_kind = BindErrorKind::kUnknownTable;
            return result;
        }
        if (!tr.scope_hidden)
        {
            all_tables[tr.alias] = it->second.columns;
        }
    }

    // A column qualifier may be the name of a table that has an alias. Map it
    // to the binding name, which keys `all_tables`.
    auto canonicalize_qualifier = [&](std::string& q)
    {
        if (q.empty()) return;
        if (all_tables.count(q)) return;
        q = normalize_qualifier(q, qualifier_to_binding);
    };

    // Prefer the unique table registered as the fact relation. If role
    // metadata is unavailable, fall back to the first table in FROM.
    // The primary is stored as the binding identity (alias), not the physical
    // name, so self-joins pick a distinct arm rather than an ambiguous name.
    result.table = result.tables[0].alias;
    size_t fact_count = 0;
    for (const auto& tr : result.tables)
    {
        // A hidden subquery instance of the fact table must not make fact
        // detection see "two facts" and drop to the first-table fallback.
        if (tr.scope_hidden) continue;
        auto it = impl_->tables.find(tr.table);
        if (it != impl_->tables.end() && it->second.role == "fact")
        {
            result.table = tr.alias;
            ++fact_count;
        }
    }
    if (fact_count != 1 && !result.tables.empty())
    {
        result.table = result.tables[0].alias;
    }

    // --- Extract explicit JOIN ON conditions from the parse tree ---
    std::function<bool(duckdb::TableRef*)> collect_join_conditions =
        [&](duckdb::TableRef* ref)
    {
        if (!ref || ref->type != duckdb::TableReferenceType::JOIN) return true;
        auto* join = dynamic_cast<duckdb::JoinRef*>(ref);
        if (!join) return true;

        if (!collect_join_conditions(join->left.get())) return false;
        if (!collect_join_conditions(join->right.get())) return false;

        const bool is_left_join =
            !join->is_implicit && join->type == duckdb::JoinType::LEFT;
        const bool is_right_join =
            !join->is_implicit && join->type == duckdb::JoinType::RIGHT;
        if (!join->is_implicit)
        {
            if (join->type != duckdb::JoinType::INNER
                && join->type != duckdb::JoinType::LEFT
                && join->type != duckdb::JoinType::RIGHT)
            {
                result.error = "only INNER, LEFT, and RIGHT JOIN are supported";
                result.error_kind = BindErrorKind::kUnsupportedSql;
                return false;
            }
            if (join->ref_type != duckdb::JoinRefType::REGULAR)
            {
                result.error = "only JOIN ... ON equality is supported";
                result.error_kind = BindErrorKind::kUnsupportedSql;
                return false;
            }
            if (!join->using_columns.empty())
            {
                result.error = "JOIN USING is not supported; use ON a = b";
                result.error_kind = BindErrorKind::kUnsupportedSql;
                return false;
            }
        }

        if (join->condition)
        {
            BoundJoinEdge edge;
            if (try_extract_join_condition(join->condition.get(), all_tables,
                                           qualifier_to_binding, edge))
            {
                if (is_left_join || is_right_join)
                {
                    // Outer join: keep every row of the "kept" operand (probe)
                    // and fill the optional operand where matched. A LEFT JOIN
                    // keeps the left operand (optional = right); A RIGHT JOIN
                    // keeps the right operand (optional = left). Both map to the
                    // same kLeftOuter operator, which keeps the probe side, so
                    // we only need to put the optional (build) table on
                    // edge.left. RIGHT JOIN A ON ... is thus B LEFT JOIN A.
                    duckdb::TableRef* optional_ref =
                        is_left_join ? join->right.get() : join->left.get();
                    std::vector<BoundTableRef> optional_refs;
                    collect_table_refs(optional_ref, optional_refs);
                    std::unordered_set<std::string> optional_tables;
                    for (const auto& r : optional_refs)
                    {
                        optional_tables.insert(r.alias.empty() ? r.table : r.alias);
                    }
                    const bool left_is_build =
                        optional_tables.count(edge.left.table) > 0;
                    const bool right_is_build =
                        optional_tables.count(edge.right.table) > 0;
                    if (left_is_build == right_is_build)
                    {
                        result.error = "OUTER JOIN ON must relate the two "
                                       "operands";
                        result.error_kind = BindErrorKind::kUnsupportedSql;
                        return false;
                    }
                    if (!left_is_build)
                    {
                        std::swap(edge.left, edge.right);
                    }
                    edge.join_type = "left_outer";
                }
                result.join_edges.push_back(std::move(edge));
            }
            else if (!join->is_implicit)
            {
                result.error = "JOIN condition must be an equality between "
                               "columns from two tables";
                result.error_kind = BindErrorKind::kUnsupportedSql;
                return false;
            }
        }
        else if (!join->is_implicit)
        {
            result.error = "explicit JOIN requires an ON equality condition";
            result.error_kind = BindErrorKind::kUnsupportedSql;
            return false;
        }
        return true;
    };
    if (!collect_join_conditions(sel->from_table.get()))
    {
        return result;
    }

    // --- WHERE clause ---
    // Top-level AND is peeled so join conditions (implicit joins in WHERE)
    // can be separated from filter predicates.  Each remaining conjunct is
    // then bound as a tree, preserving OR/NOT/BETWEEN structure.
    std::vector<const duckdb::ParsedExpression*> where_parts;
    if (sel->where_clause)
    {
        std::function<void(const duckdb::ParsedExpression*)> flatten_where =
            [&](const duckdb::ParsedExpression* e)
        {
            if (!e) return;
            if (e->GetExpressionClass() == duckdb::ExpressionClass::CONJUNCTION
                && e->GetExpressionType() == duckdb::ExpressionType::CONJUNCTION_AND)
            {
                auto* conj = dynamic_cast<const duckdb::ConjunctionExpression*>(e);
                if (conj)
                {
                    for (auto& child : conj->children)
                    {
                        flatten_where(child.get());
                    }
                    return;
                }
            }
            where_parts.push_back(e);
        };
        flatten_where(sel->where_clause.get());
    }

    // Correlated scalar subquery binder. Decorrelates
    //   (SELECT agg(y) FROM t WHERE t.k = outer.k [AND locals])
    // into the per-key form `SELECT agg(y) FROM t [WHERE locals] GROUP BY t.k`
    // plus the outer probe column of the correlation equality. The inner scope
    // is just `t`, so classification is by resolvability: a conjunct equating a
    // t-column with a non-t outer column is the correlation; everything else
    // must bind t-locally. Returns null with `why` set when the shape does not
    // fit (multi-table inner, several correlations, non-equi correlation, ...).
    auto bind_correlated_scalar =
        [&](const duckdb::SubqueryExpression* sq, std::string& corr_t,
            std::string& corr_c, int64_t& scale_num, int64_t& scale_den,
            std::string& why)
            -> std::shared_ptr<BoundQuery>
    {
        auto* inode =
            dynamic_cast<const duckdb::SelectNode*>(sq->subquery->node.get());
        if (!inode || !inode->where_clause)
        {
            why = "correlated scalar subquery requires a WHERE with a "
                  "correlation equality";
            return nullptr;
        }
        if (has_unread_clause(*inode) || inode->having
            || !inode->groups.group_expressions.empty())
        {
            why = "scalar subquery takes only SELECT, FROM and WHERE";
            return nullptr;
        }
        auto* base =
            dynamic_cast<const duckdb::BaseTableRef*>(inode->from_table.get());
        if (!base)
        {
            why = "scalar subquery FROM must be a single base table";
            return nullptr;
        }
        const std::string& phys = base->table_name;
        const std::string binding = base->alias.empty() ? phys : base->alias;
        auto tit = impl_->tables.find(phys);
        if (tit == impl_->tables.end())
        {
            why = "unknown table '" + phys + "' in scalar subquery";
            return nullptr;
        }

        SchemaMap inner_map;
        inner_map[binding] = tit->second.columns;
        QualifierMap inner_qual;
        inner_qual[binding] = binding;
        // A table listed in the outer query without an alias keeps its name here.
        if (!all_tables.count(phys)) inner_qual[phys] = binding;

        // SELECT list: exactly one aggregate over an inner column, optionally
        // scaled by a positive numeric constant (Q17: `0.2 * avg(l_quantity)`).
        // The scale is kept as a reduced rational; comparisons multiply the
        // inequality through by the denominator (and the per-key COUNT for
        // AVG), so no division is ever evaluated.
        if (inode->select_list.size() != 1)
        {
            why = "scalar subquery must select a single aggregate";
            return nullptr;
        }
        const duckdb::ParsedExpression* sel = inode->select_list[0].get();
        scale_num = 1;
        scale_den = 1;
        if (auto* mul = dynamic_cast<const duckdb::FunctionExpression*>(sel);
            mul && mul->function_name == "*" && mul->children.size() == 2)
        {
            if (parse_rational_constant(mul->children[0].get(), scale_num,
                                        scale_den))
            {
                sel = mul->children[1].get();
            }
            else if (parse_rational_constant(mul->children[1].get(), scale_num,
                                             scale_den))
            {
                sel = mul->children[0].get();
            }
            else
            {
                why = "scalar subquery scale must be a positive numeric "
                      "constant";
                return nullptr;
            }
        }
        auto* fn = dynamic_cast<const duckdb::FunctionExpression*>(sel);
        if (!fn || fn->children.size() != 1 || fn->distinct || fn->filter)
        {
            why = "scalar subquery must select a single non-distinct "
                  "aggregate over a column";
            return nullptr;
        }
        const std::string fname = str_lower(fn->function_name);
        AggregateKind agg_kind;
        if (fname == "sum")        agg_kind = AggregateKind::kSum;
        else if (fname == "min")   agg_kind = AggregateKind::kMin;
        else if (fname == "max")   agg_kind = AggregateKind::kMax;
        else if (fname == "avg")   agg_kind = AggregateKind::kAvg;
        else
        {
            // COUNT of no rows is 0, but the join below drops keys without a row.
            why = "correlated scalar subquery supports SUM/MIN/MAX/AVG";
            return nullptr;
        }
        std::string agg_qual, agg_col;
        if (!extract_maybe_qualified(fn->children[0].get(), agg_qual, agg_col))
        {
            why = "scalar subquery aggregate argument must be a column";
            return nullptr;
        }
        agg_qual = normalize_qualifier(agg_qual, inner_qual);
        std::string agg_table;
        const std::pair<std::string, std::string>* agg_entry = nullptr;
        std::string e_;
        BindErrorKind k_ = BindErrorKind::kNone;
        if (!resolve_column_in_tables(agg_col, agg_qual, inner_map, agg_table,
                                      agg_entry, e_, k_) || !agg_entry)
        {
            why = "aggregate column '" + agg_col + "' not in scalar subquery "
                  "table";
            return nullptr;
        }

        // Resolvability probes for classifying WHERE conjunct sides.
        auto resolve_inner = [&](const duckdb::ParsedExpression* e,
                                 std::string& col_out) -> bool
        {
            std::string q, c;
            if (!extract_maybe_qualified(e, q, c)) return false;
            q = normalize_qualifier(q, inner_qual);
            std::string rt;
            const std::pair<std::string, std::string>* ce = nullptr;
            std::string err2;
            BindErrorKind k2 = BindErrorKind::kNone;
            if (!resolve_column_in_tables(c, q, inner_map, rt, ce, err2, k2)
                || !ce)
            {
                return false;
            }
            col_out = ce->first;
            return true;
        };
        auto resolve_outer = [&](const duckdb::ParsedExpression* e,
                                 std::string& t_out,
                                 std::string& c_out) -> bool
        {
            std::string q, c;
            if (!extract_maybe_qualified(e, q, c)) return false;
            q = normalize_qualifier(q, qualifier_to_binding);
            std::string rt;
            const std::pair<std::string, std::string>* ce = nullptr;
            std::string err2;
            BindErrorKind k2 = BindErrorKind::kNone;
            if (!resolve_column_in_tables(c, q, all_tables, rt, ce, err2, k2)
                || !ce)
            {
                return false;
            }
            t_out = rt;  // binding identity of the outer table
            c_out = ce->first;
            return true;
        };

        // Split the inner WHERE into the correlation equality and locals.
        std::vector<const duckdb::ParsedExpression*> conjuncts;
        std::function<void(const duckdb::ParsedExpression*)> flat =
            [&](const duckdb::ParsedExpression* e)
        {
            if (!e) return;
            if (e->GetExpressionClass() == duckdb::ExpressionClass::CONJUNCTION
                && e->GetExpressionType()
                       == duckdb::ExpressionType::CONJUNCTION_AND)
            {
                auto* conj =
                    dynamic_cast<const duckdb::ConjunctionExpression*>(e);
                if (conj)
                {
                    for (const auto& ch : conj->children) flat(ch.get());
                    return;
                }
            }
            conjuncts.push_back(e);
        };
        flat(inode->where_clause.get());

        std::string inner_key;
        bool found_corr = false;
        std::vector<const duckdb::ParsedExpression*> locals;
        for (const auto* c : conjuncts)
        {
            if (c->GetExpressionClass() == duckdb::ExpressionClass::COMPARISON
                && c->GetExpressionType()
                       == duckdb::ExpressionType::COMPARE_EQUAL)
            {
                auto* eq =
                    dynamic_cast<const duckdb::ComparisonExpression*>(c);
                std::string ic_l, ic_r, ot, oc;
                const bool l_in = eq && resolve_inner(eq->left.get(), ic_l);
                const bool r_in = eq && resolve_inner(eq->right.get(), ic_r);
                if (eq && l_in && !r_in && resolve_outer(eq->right.get(), ot, oc))
                {
                    if (found_corr)
                    {
                        why = "scalar subquery supports a single correlation "
                              "equality";
                        return nullptr;
                    }
                    found_corr = true;
                    inner_key = ic_l;
                    corr_t = ot;
                    corr_c = oc;
                    continue;
                }
                if (eq && r_in && !l_in && resolve_outer(eq->left.get(), ot, oc))
                {
                    if (found_corr)
                    {
                        why = "scalar subquery supports a single correlation "
                              "equality";
                        return nullptr;
                    }
                    found_corr = true;
                    inner_key = ic_r;
                    corr_t = ot;
                    corr_c = oc;
                    continue;
                }
            }
            locals.push_back(c);
        }
        if (!found_corr)
        {
            why = "scalar subquery has no correlation equality "
                  "(inner.col = outer.col)";
            return nullptr;
        }

        std::vector<BoundPredicateExprPtr> local_nodes;
        for (const auto* c : locals)
        {
            std::string err2;
            BindErrorKind k2 = BindErrorKind::kNone;
            auto n = bind_predicate_tree(c, inner_map, inner_qual,
                                         kNoScalarSubqueries, err2, k2);
            if (!n)
            {
                why = err2.empty()
                          ? "unsupported scalar subquery predicate: "
                                + c->ToString()
                          : err2;
                return nullptr;
            }
            local_nodes.push_back(std::move(n));
        }

        auto q = std::make_shared<BoundQuery>();
        q->valid = true;
        q->table = binding;
        q->tables.push_back({phys, binding});
        q->group_by.push_back(inner_key);
        BoundProjection proj;
        proj.aggregate = agg_kind;
        proj.table = agg_table;
        proj.column = agg_entry->first;
        proj.logical_type = agg_entry->second;
        proj.alias = "subq_agg";
        q->projections.push_back(std::move(proj));
        if (local_nodes.size() == 1)
        {
            q->where_expression = std::move(local_nodes.front());
        }
        else if (local_nodes.size() > 1)
        {
            q->where_expression =
                BoundPredicateExpr::make_and(std::move(local_nodes));
        }
        return q;
    };

    // Pre-pass: bind each scalar subquery `col op (SELECT agg ..)`. First try
    // the uncorrelated form: the inner SELECT is re-bound as a standalone query
    // (a standalone bind cannot resolve any outer column, so a correlated inner
    // naturally fails and falls through to the correlated binder above).
    ScalarSubqueryMap scalar_subqueries;
    for (const auto* part : where_parts)
    {
        if (!part
            || part->GetExpressionClass() != duckdb::ExpressionClass::COMPARISON)
        {
            continue;
        }
        auto* cmp = dynamic_cast<const duckdb::ComparisonExpression*>(part);
        if (!cmp) continue;
        const duckdb::SubqueryExpression* sq = detect_scalar_subquery(cmp->left.get());
        if (!sq) sq = detect_scalar_subquery(cmp->right.get());
        if (!sq || !sq->subquery) continue;

        auto inner = std::make_shared<BoundQuery>(bind(sq->subquery->ToString()));
        if (inner->valid && inner->group_by.empty() && inner->limit < 0
            && inner->projections.size() == 1
            && inner->projections[0].aggregate != AggregateKind::kNone
            && !inner->projections[0].distinct
            && !inner->projections[0].expression)
        {
            scalar_subqueries[part] = {std::move(inner), "", ""};
            continue;
        }

        std::string corr_t, corr_c, why;
        int64_t scale_num = 1;
        int64_t scale_den = 1;
        auto corr_inner = bind_correlated_scalar(sq, corr_t, corr_c, scale_num,
                                                 scale_den, why);
        if (corr_inner)
        {
            scalar_subqueries[part] =
                {std::move(corr_inner), std::move(corr_t), std::move(corr_c),
                 scale_num, scale_den};
            continue;
        }
        result.error = "unsupported scalar subquery: "
                     + sq->subquery->ToString() + " (" + why + ")";
        result.error_kind = BindErrorKind::kUnsupportedSql;
        return result;
    }

    // A filter of the outer query and one of the subquery are both applied before
    // the anti join, but NOT IN and NOT EXISTS negate only the subquery.
    std::function<bool(const BoundPredicateExpr*, const std::string&)> reads_other_table =
        [&](const BoundPredicateExpr* node, const std::string& table)
    {
        if (node->kind == BoundPredicateExpr::Kind::kAtom) return node->atom.table != table;
        return std::any_of(node->children.begin(), node->children.end(),
                           [&](const BoundPredicateExprPtr& child)
                           { return reads_other_table(child.get(), table); });
    };
    const char* const kOuterFilterInAntiJoin =
        "NOT IN and NOT EXISTS take only conditions on the subquery's own table";

    std::vector<BoundPredicateExprPtr> filter_exprs;
    for (const auto* part : where_parts)
    {
        // 1) Join condition (implicit join in WHERE).
        BoundJoinEdge edge;
        if (tables.size() > 1
            && try_extract_join_condition(part, all_tables,
                                          qualifier_to_binding, edge))
        {
            result.join_edges.push_back(std::move(edge));
            continue;
        }

        // 1b) IN / NOT IN (subquery) -> semi / anti join edge. The subquery
        // table is the unique build side (edge.left); the outer column is the
        // probe side (edge.right). Subquery-local predicates become ordinary
        // filters on the (now in-scope) inner table.
        InSubqueryInfo sub;
        if (detect_in_subquery(part, sub))
        {
            std::string otbl, ocol;
            if (!extract_maybe_qualified(sub.outer_col, otbl, ocol))
            {
                result.error = "IN subquery left side must be a column";
                result.error_kind = BindErrorKind::kUnsupportedSql;
                return result;
            }
            otbl = normalize_qualifier(otbl, qualifier_to_binding);

            std::string o_resolved;
            const std::pair<std::string, std::string>* o_entry = nullptr;
            if (!resolve_column_in_tables(ocol, otbl, all_tables, o_resolved,
                                          o_entry, result.error,
                                          result.error_kind)
                || !o_entry)
            {
                if (result.error.empty())
                {
                    result.error = "IN subquery column '" + ocol
                                 + "' not found";
                    result.error_kind = BindErrorKind::kUnknownColumn;
                }
                return result;
            }

            // Build-side binding chosen by the pre-pass: the bare table name,
            // an explicit alias, or a synthesized hidden alias when the
            // inner table also appears in the outer FROM. Hidden bindings are
            // not in all_tables, so their schema comes from the registry.
            std::string in_binding = sub.inner_alias.empty()
                ? sub.inner_table : sub.inner_alias;
            if (auto bit = in_sub_binding.find(part);
                bit != in_sub_binding.end())
            {
                in_binding = bit->second;
            }
            const std::vector<std::pair<std::string, std::string>>*
                inner_cols = nullptr;
            if (auto inner_it = all_tables.find(in_binding);
                inner_it != all_tables.end())
            {
                inner_cols = &inner_it->second;
            }
            else if (auto pit = impl_->tables.find(sub.inner_table);
                     pit != impl_->tables.end())
            {
                inner_cols = &pit->second.columns;
            }
            else
            {
                result.error = "unknown subquery table '" + sub.inner_table + "'";
                result.error_kind = BindErrorKind::kUnknownTable;
                return result;
            }
            const bool in_hidden = !all_tables.count(in_binding);
            const auto* i_entry =
                find_column(*inner_cols, str_lower(sub.inner_col));
            if (!i_entry)
            {
                result.error = "subquery column '" + sub.inner_col
                             + "' not found in '" + sub.inner_table + "'";
                result.error_kind = BindErrorKind::kUnknownColumn;
                return result;
            }

            BoundJoinEdge sub_edge;
            sub_edge.left.table = in_binding;           // build side (unique key)
            sub_edge.left.column = i_entry->first;
            sub_edge.left.logical_type = i_entry->second;
            sub_edge.right.table = o_resolved;  // probe/outer (binding identity)
            sub_edge.right.column = o_entry->first;
            sub_edge.right.logical_type = o_entry->second;
            sub_edge.join_type = sub.is_anti ? "anti" : "semi";
            result.join_edges.push_back(std::move(sub_edge));

            // Grouped IN inner (Q18): record the derived build side. The IR
            // builder wraps the subquery table's plan in GROUP BY group_column
            // with the HAVING mask before the semi/anti join consumes it.
            if (sub.grouped)
            {
                BoundDerivedTable dt;
                dt.table = in_binding;
                dt.group_column = i_entry->first;
                if (sub.has_having)
                {
                    const auto* h_entry =
                        find_column(*inner_cols, str_lower(sub.having_col));
                    if (!h_entry)
                    {
                        result.error = "HAVING column '" + sub.having_col
                                     + "' not found in '" + sub.inner_table
                                     + "'";
                        result.error_kind = BindErrorKind::kUnknownColumn;
                        return result;
                    }
                    dt.has_having = true;
                    dt.having_aggregate = sub.having_agg;
                    dt.having_column = h_entry->first;
                    dt.having_op = sub.having_op;
                    dt.having_literal = sub.having_literal;
                }
                result.derived_tables.push_back(std::move(dt));
            }

            if (sub.inner_where)
            {
                // A hidden build side binds its locals in an inner-only
                // scope: the subquery sees its own instance, never the outer
                // FROM instance of the same table.
                const SchemaMap* scope = &all_tables;
                const QualifierMap* quals = &qualifier_to_binding;
                SchemaMap inner_scope;
                QualifierMap inner_quals;
                if (in_hidden)
                {
                    inner_scope[in_binding] = *inner_cols;
                    inner_quals[in_binding] = in_binding;
                    inner_quals[sub.inner_table] = in_binding;
                    scope = &inner_scope;
                    quals = &inner_quals;
                }
                auto inner_node = bind_predicate_tree(
                    sub.inner_where, *scope, *quals,
                    kNoScalarSubqueries, result.error, result.error_kind);
                if (!inner_node)
                {
                    if (result.error.empty())
                    {
                        result.error = "unsupported subquery predicate: "
                                     + sub.inner_where->ToString();
                        result.error_kind = BindErrorKind::kUnsupportedSql;
                    }
                    return result;
                }
                if (sub.is_anti && reads_other_table(inner_node.get(), in_binding))
                {
                    result.error = kOuterFilterInAntiJoin;
                    result.error_kind = BindErrorKind::kUnsupportedSql;
                    return result;
                }
                filter_exprs.push_back(std::move(inner_node));
            }
            continue;
        }

        // 1c) Correlated EXISTS / NOT EXISTS (subquery) -> semi / anti join.
        // The inner WHERE holds one correlation equality (inner.col = outer.col)
        // plus optional inner-local predicates. The correlation becomes the join
        // key (build = subquery table, probe = outer); locals become filters.
        ExistsSubqueryInfo ex;
        if (detect_exists_subquery(part, ex))
        {
            std::vector<const duckdb::ParsedExpression*> inner_parts;
            std::function<void(const duckdb::ParsedExpression*)> flat_inner =
                [&](const duckdb::ParsedExpression* ie)
            {
                if (!ie) return;
                if (ie->GetExpressionClass()
                        == duckdb::ExpressionClass::CONJUNCTION
                    && ie->GetExpressionType()
                        == duckdb::ExpressionType::CONJUNCTION_AND)
                {
                    auto* conj =
                        dynamic_cast<const duckdb::ConjunctionExpression*>(ie);
                    if (conj)
                    {
                        for (const auto& c : conj->children)
                        {
                            flat_inner(c.get());
                        }
                        return;
                    }
                }
                inner_parts.push_back(ie);
            };
            flat_inner(ex.inner_where);

            BoundJoinEdge corr;
            bool found_corr = false;
            std::vector<const duckdb::ParsedExpression*> local_parts;
            for (const auto* ipart : inner_parts)
            {
                BoundJoinEdge e2;
                if (try_extract_join_condition(ipart, all_tables,
                                               qualifier_to_binding, e2))
                {
                    if (found_corr)
                    {
                        result.error = "EXISTS supports a single correlation "
                                       "predicate";
                        result.error_kind = BindErrorKind::kUnsupportedSql;
                        return result;
                    }
                    corr = std::move(e2);
                    found_corr = true;
                }
                else
                {
                    local_parts.push_back(ipart);
                }
            }
            if (!found_corr)
            {
                result.error = "EXISTS requires a correlation predicate "
                               "(inner.col = outer.col)";
                result.error_kind = BindErrorKind::kUnsupportedSql;
                return result;
            }

            // Orient the edge so the subquery table is the build (left) side.
            BoundJoinEdge sub_edge;
            if (corr.left.table == ex.inner_alias)
            {
                sub_edge.left = corr.left;
                sub_edge.right = corr.right;
            }
            else if (corr.right.table == ex.inner_alias)
            {
                sub_edge.left = corr.right;
                sub_edge.right = corr.left;
            }
            else
            {
                result.error = "EXISTS correlation must reference the subquery "
                               "table '" + ex.inner_table + "'";
                result.error_kind = BindErrorKind::kUnsupportedSql;
                return result;
            }
            sub_edge.join_type = ex.is_anti ? "anti" : "semi";
            result.join_edges.push_back(std::move(sub_edge));

            for (const auto* lp : local_parts)
            {
                auto lnode = bind_predicate_tree(lp, all_tables,
                                                 qualifier_to_binding,
                                                 kNoScalarSubqueries,
                                                 result.error,
                                                 result.error_kind);
                if (!lnode)
                {
                    if (result.error.empty())
                    {
                        result.error = "unsupported EXISTS predicate: "
                                     + lp->ToString();
                        result.error_kind = BindErrorKind::kUnsupportedSql;
                    }
                    return result;
                }
                if (ex.is_anti && reads_other_table(lnode.get(), ex.inner_alias))
                {
                    result.error = kOuterFilterInAntiJoin;
                    result.error_kind = BindErrorKind::kUnsupportedSql;
                    return result;
                }
                filter_exprs.push_back(std::move(lnode));
            }
            continue;
        }

        // 2) Filter predicate — bind as a (possibly non-trivial) tree.
        auto node = bind_predicate_tree(part, all_tables,
                                        qualifier_to_binding,
                                        scalar_subqueries,
                                        result.error, result.error_kind);
        if (!node)
        {
            if (result.error.empty())
            {
                result.error = "unsupported WHERE predicate: " + part->ToString();
                result.error_kind = BindErrorKind::kUnsupportedSql;
            }
            return result;
        }
        filter_exprs.push_back(std::move(node));
    }

    // Compose the final WHERE tree.
    if (filter_exprs.size() == 1)
    {
        result.where_expression = std::move(filter_exprs.front());
    }
    else if (filter_exprs.size() > 1)
    {
        result.where_expression = BoundPredicateExpr::make_and(std::move(filter_exprs));
    }

    // Populate the flat predicates list whenever the tree is a pure
    // conjunction of integer-literal atoms.  Richer WHERE shapes (OR, NOT,
    // string atoms, BETWEEN-on-string) leave this empty; where_expression
    // carries them.
    if (result.where_expression)
    {
        std::vector<BoundPredicate> flat;
        if (try_flatten_int_conjunction(result.where_expression.get(), flat))
        {
            result.predicates = std::move(flat);
        }
    }

    for (const auto& edge : result.join_edges)
    {
        if (edge.left.logical_type != edge.right.logical_type)
        {
            result.error = "join column type mismatch: " + edge.left.table
                         + "." + edge.left.column + " ("
                         + edge.left.logical_type + ") vs "
                         + edge.right.table + "." + edge.right.column
                         + " (" + edge.right.logical_type + ")";
            result.error_kind = BindErrorKind::kTypeMismatch;
            return result;
        }
    }

    // For multi-table queries, the canonical join graph must be connected.
    if (tables.size() > 1)
    {
        if (result.join_edges.empty())
        {
            result.error = "multi-table query requires an equi-join condition";
            result.error_kind = BindErrorKind::kUnsupportedSql;
            return result;
        }

        // The graph is keyed by binding identity (alias), matching the join
        // edges, so a self-join's two arms are distinct connectable nodes.
        std::vector<std::string> nodes;
        nodes.reserve(result.tables.size());
        for (const auto& tr : result.tables) nodes.push_back(tr.alias);

        std::unordered_map<std::string, std::string> parent;
        for (const auto& t : nodes) parent[t] = t;
        std::function<std::string(const std::string&)> find_root =
            [&](const std::string& t) -> std::string
        {
            auto it = parent.find(t);
            if (it == parent.end()) return t;
            if (it->second == t) return t;
            it->second = find_root(it->second);
            return it->second;
        };
        auto unite = [&](const std::string& a, const std::string& b)
        {
            auto ra = find_root(a);
            auto rb = find_root(b);
            if (ra != rb) parent[rb] = ra;
        };
        for (const auto& edge : result.join_edges)
        {
            unite(edge.left.table, edge.right.table);
        }
        const auto root = find_root(nodes.front());
        for (const auto& t : nodes)
        {
            if (find_root(t) != root)
            {
                result.error = "join graph is disconnected; table '" + t
                             + "' is not connected by an equi-join";
                result.error_kind = BindErrorKind::kUnsupportedSql;
                return result;
            }
        }

        // SQL bind owns only the canonical join graph (join_edges); the IR
        // builder consumes it directly.
    }

    // --- SELECT list ---
    if (sel->select_list.empty())
    {
        result.error = "empty SELECT list";
        result.error_kind = BindErrorKind::kParseError;
        return result;
    }

    for (auto& expr : sel->select_list)
    {
        auto ec = expr->GetExpressionClass();
        const std::string sql_alias = expr->GetAlias();

        if (ec == duckdb::ExpressionClass::FUNCTION)
        {
            auto* fn = dynamic_cast<duckdb::FunctionExpression*>(expr.get());
            if (!fn)
            {
                result.error = "unsupported expression: " + expr->ToString();
                result.error_kind = BindErrorKind::kUnsupportedSql;
                return result;
            }
            if (fn->filter)
            {
                result.error = "FILTER (WHERE ...) is not supported; use WHERE";
                result.error_kind = BindErrorKind::kUnsupportedSql;
                return result;
            }

            std::string fname = str_lower(fn->function_name);

            if (fname == "count_star")
            {
                BoundProjection proj;
                proj.aggregate = AggregateKind::kCountStar;
                proj.alias = sql_alias;
                result.projections.push_back(std::move(proj));
                continue;
            }

            if (fname == "count" || fname == "sum" || fname == "avg"
                || fname == "min" || fname == "max")
            {
                if (fn->children.size() != 1)
                {
                    result.error = fname + "() requires exactly one argument";
                    result.error_kind = BindErrorKind::kUnsupportedSql;
                    return result;
                }

                // Argument can be a bare column ref or a scalar expression
                // (e.g. SUM(a - b), SUM(a * b)).
                auto* arg = fn->children[0].get();
                if (arg
                    && arg->GetExpressionClass() == duckdb::ExpressionClass::COLUMN_REF)
                {
                    std::string col_tbl, col_name;
                    extract_maybe_qualified(arg, col_tbl, col_name);
                    canonicalize_qualifier(col_tbl);

                    std::string resolved_table;
                    const std::pair<std::string, std::string>* col_entry = nullptr;
                    if (!resolve_column_in_tables(col_name, col_tbl, all_tables,
                                                  resolved_table, col_entry,
                                                  result.error, result.error_kind))
                    {
                        return result;
                    }
                    if (!col_entry)
                    {
                        result.error = "unknown column '" + col_name + "' in "
                                     + fname + "()";
                        result.error_kind = BindErrorKind::kUnknownColumn;
                        return result;
                    }

                    if ((fname == "sum" || fname == "avg" || fname == "min"
                         || fname == "max")
                        && !is_numeric_type(col_entry->second))
                    {
                        result.error = fname + "() on non-numeric column '"
                                     + col_name + "' (type '" + col_entry->second
                                     + "')";
                        result.error_kind = BindErrorKind::kTypeMismatch;
                        return result;
                    }

                    if (fn->distinct && fname != "count")
                    {
                        result.error = "DISTINCT is only supported in COUNT()";
                        result.error_kind = BindErrorKind::kUnsupportedSql;
                        return result;
                    }

                    BoundProjection proj;
                    if (fname == "count")      proj.aggregate = AggregateKind::kCount;
                    else if (fname == "sum")   proj.aggregate = AggregateKind::kSum;
                    else if (fname == "min")   proj.aggregate = AggregateKind::kMin;
                    else if (fname == "max")   proj.aggregate = AggregateKind::kMax;
                    else                       proj.aggregate = AggregateKind::kAvg;
                    proj.distinct = fn->distinct;
                    proj.table = resolved_table;
                    proj.column = col_entry->first;
                    proj.logical_type = col_entry->second;
                    proj.alias = sql_alias;
                    result.projections.push_back(std::move(proj));
                    continue;
                }

                if (fn->distinct)
                {
                    result.error = "DISTINCT is only supported in COUNT(col)";
                    result.error_kind = BindErrorKind::kUnsupportedSql;
                    return result;
                }

                // Non-trivial scalar expression as argument — allowed for
                // SUM/AVG, not for COUNT.
                if (fname == "count")
                {
                    result.error = "COUNT() argument must be a column or '*'";
                    result.error_kind = BindErrorKind::kUnsupportedSql;
                    return result;
                }
                if (fname == "min" || fname == "max")
                {
                    result.error = fname + "() argument must be a column";
                    result.error_kind = BindErrorKind::kUnsupportedSql;
                    return result;
                }
                auto scalar = bind_scalar_expr(arg, all_tables,
                                               qualifier_to_binding,
                                               result.error, result.error_kind);
                if (!scalar)
                {
                    if (result.error.empty())
                    {
                        result.error = "unsupported " + fname + "() argument";
                        result.error_kind = BindErrorKind::kUnsupportedSql;
                    }
                    return result;
                }
                if (!is_numeric_type(scalar->logical_type))
                {
                    result.error = fname
                                 + "() requires a numeric scalar expression";
                    result.error_kind = BindErrorKind::kTypeMismatch;
                    return result;
                }

                if (scalar->kind == BoundScalarExpr::Kind::kLiteral)
                {
                    result.error = fname + "() of a constant is not supported; "
                                   "use COUNT(*)";
                    result.error_kind = BindErrorKind::kUnsupportedSql;
                    return result;
                }

                BoundProjection proj;
                proj.aggregate = (fname == "sum")
                    ? AggregateKind::kSum : AggregateKind::kAvg;
                proj.logical_type = scalar->logical_type;
                proj.alias = sql_alias;
                proj.expression = std::move(scalar);
                result.projections.push_back(std::move(proj));
                continue;
            }

            // Post-aggregate division by a positive integer-valued constant
            // (Q17's `sum(l_extendedprice) / 7.0`). The aggregate stays a
            // secret scalar and is floor-divided before the reveal; only
            // scalar (no GROUP BY) queries may carry it (checked below).
            if (fname == "/" && fn->children.size() == 2)
            {
                int64_t dnum = 1;
                int64_t dden = 1;
                auto* aggfn = dynamic_cast<const duckdb::FunctionExpression*>(
                    fn->children[0].get());
                const std::string aname =
                    aggfn ? str_lower(aggfn->function_name) : std::string();
                if (aggfn && (aname == "sum" || aname == "count")
                    && aggfn->children.size() == 1 && !aggfn->distinct && !aggfn->filter
                    && parse_rational_constant(fn->children[1].get(), dnum,
                                               dden)
                    && dden == 1)
                {
                    std::string col_tbl, col_name;
                    if (!extract_maybe_qualified(aggfn->children[0].get(),
                                                 col_tbl, col_name))
                    {
                        result.error = "aggregate argument in '" + fname
                                     + "' projection must be a column";
                        result.error_kind = BindErrorKind::kUnsupportedSql;
                        return result;
                    }
                    canonicalize_qualifier(col_tbl);
                    std::string resolved_table;
                    const std::pair<std::string, std::string>* col_entry =
                        nullptr;
                    if (!resolve_column_in_tables(col_name, col_tbl, all_tables,
                                                  resolved_table, col_entry,
                                                  result.error,
                                                  result.error_kind)
                        || !col_entry)
                    {
                        if (result.error.empty())
                        {
                            result.error = "unknown column '" + col_name
                                         + "' in aggregate";
                            result.error_kind = BindErrorKind::kUnknownColumn;
                        }
                        return result;
                    }
                    BoundProjection proj;
                    proj.aggregate = (aname == "sum") ? AggregateKind::kSum
                                                      : AggregateKind::kCount;
                    proj.table = resolved_table;
                    proj.column = col_entry->first;
                    proj.logical_type = col_entry->second;
                    proj.alias = sql_alias;
                    proj.post_div = dnum;
                    result.projections.push_back(std::move(proj));
                    continue;
                }
                result.error = "aggregate division supports "
                               "SUM(col)/positive-integer-constant or "
                               "COUNT(col)/constant only";
                result.error_kind = BindErrorKind::kUnsupportedSql;
                return result;
            }

            result.error = "unsupported function '" + fn->function_name + "'";
            result.error_kind = BindErrorKind::kUnsupportedSql;
            return result;
        }
        else if (ec == duckdb::ExpressionClass::COLUMN_REF)
        {
            std::string col_tbl, col_name;
            if (!extract_maybe_qualified(expr.get(), col_tbl, col_name))
            {
                result.error = "failed to extract column name from projection";
                result.error_kind = BindErrorKind::kParseError;
                return result;
            }
            canonicalize_qualifier(col_tbl);

            std::string resolved_table;
            const std::pair<std::string, std::string>* col_entry = nullptr;
            if (!resolve_column_in_tables(col_name, col_tbl, all_tables,
                                          resolved_table, col_entry,
                                          result.error, result.error_kind))
            {
                return result;
            }
            if (!col_entry)
            {
                result.error = "unknown column '" + col_name + "' in projection";
                result.error_kind = BindErrorKind::kUnknownColumn;
                return result;
            }

            BoundProjection proj;
            proj.aggregate = AggregateKind::kNone;
            proj.table = resolved_table;
            proj.column = col_entry->first;
            proj.logical_type = col_entry->second;
            proj.alias = sql_alias;
            result.projections.push_back(std::move(proj));
        }
        else if (ec == duckdb::ExpressionClass::STAR)
        {
            result.error = "SELECT * is not supported; list columns explicitly";
            result.error_kind = BindErrorKind::kUnsupportedSql;
            return result;
        }
        else
        {
            result.error = "unsupported expression in SELECT: " + expr->ToString();
            result.error_kind = BindErrorKind::kUnsupportedSql;
            return result;
        }
    }

    // --- GROUP BY ---
    // Resolved binding per group key, parallel to result.group_by. The plan
    // reads each key from its own table, and the projection consistency check
    // below must not conflate same-named columns from different bindings.
    std::vector<std::string>& group_by_tables = result.group_by_tables;
    for (auto& gexpr : sel->groups.group_expressions)
    {
        std::string col_tbl, col_name;
        if (!extract_maybe_qualified(gexpr.get(), col_tbl, col_name))
        {
            result.error = "GROUP BY expression must be a column reference";
            result.error_kind = BindErrorKind::kUnsupportedSql;
            return result;
        }
        canonicalize_qualifier(col_tbl);

        std::string resolved_table;
        const std::pair<std::string, std::string>* col_entry = nullptr;
        if (!resolve_column_in_tables(col_name, col_tbl, all_tables,
                                      resolved_table, col_entry,
                                      result.error, result.error_kind))
        {
            return result;
        }
        if (!col_entry)
        {
            result.error = "unknown column '" + col_name + "' in GROUP BY";
            result.error_kind = BindErrorKind::kUnknownColumn;
            return result;
        }

        result.group_by.push_back(col_entry->first);
        group_by_tables.push_back(resolved_table);
    }

    // --- ORDER BY / LIMIT ---
    // The gateway sorts the decoded output relation, so every ORDER BY key
    // must name an output column: a SELECT alias, a projected column, or a
    // group key. Keys are validated and normalized to the output name here;
    // an unknown key is a bind error.
    // LIMIT must be a plain integer constant; it is applied on the gateway
    // after decode+sort, never inside the secure plan.

    // Output-column name lowering assigns to an unaliased aggregate
    // projection (see build_general_join_ir / result_alias).
    auto default_aggregate_output_name = [](AggregateKind k) -> std::string
    {
        switch (k)
        {
        case AggregateKind::kCountStar:
        case AggregateKind::kCount: return "cnt";
        case AggregateKind::kSum:   return "total";
        case AggregateKind::kAvg:   return "avg";
        case AggregateKind::kMin:   return "min";
        case AggregateKind::kMax:   return "max";
        default:                    return "agg";
        }
    };

    for (const auto& modifier : select->node->modifiers)
    {
        if (modifier
            && modifier->type == duckdb::ResultModifierType::LIMIT_MODIFIER)
        {
            auto* lm = dynamic_cast<duckdb::LimitModifier*>(modifier.get());
            if (!lm) continue;
            if (lm->offset)
            {
                result.error = "OFFSET is not supported";
                result.error_kind = BindErrorKind::kUnsupportedSql;
                return result;
            }
            BoundLiteral lit;
            if (!lm->limit || !extract_typed_literal(lm->limit.get(), lit)
                || !lit.is_int() || lit.int_value < 0)
            {
                result.error = "LIMIT must be a non-negative integer constant";
                result.error_kind = BindErrorKind::kUnsupportedSql;
                return result;
            }
            result.limit = lit.int_value;
            continue;
        }
        if (!modifier) continue;
        if (modifier->type != duckdb::ResultModifierType::ORDER_MODIFIER)
        {
            result.error = "SELECT DISTINCT and LIMIT with a percentage are not "
                           "supported; use GROUP BY and LIMIT n";
            result.error_kind = BindErrorKind::kUnsupportedSql;
            return result;
        }
        auto* om = dynamic_cast<duckdb::OrderModifier*>(modifier.get());
        if (!om) continue;
        for (const auto& node : om->orders)
        {
            BoundOrderKey key;
            key.direction = (node.type == duckdb::OrderType::DESCENDING)
                ? OrderDirection::kDescending
                : OrderDirection::kAscending;

            const auto oec = node.expression
                ? node.expression->GetExpressionClass()
                : duckdb::ExpressionClass::INVALID;

            if (oec == duckdb::ExpressionClass::COLUMN_REF)
            {
                std::string tbl, col;
                extract_maybe_qualified(node.expression.get(), tbl, col);
                canonicalize_qualifier(tbl);

                const std::string want = str_lower(col);
                std::string resolved;
                // An alias goes before a column name; a qualified name is no alias.
                for (const auto& p : result.projections)
                {
                    if (tbl.empty() && !p.alias.empty() && str_lower(p.alias) == want)
                    {
                        // A plain column keeps its own name in the output, so
                        // its alias must normalize to the column name.
                        resolved = p.aggregate == AggregateKind::kNone
                            ? p.column
                            : p.alias;
                        break;
                    }
                }
                for (const auto& p : result.projections)
                {
                    if (!resolved.empty()) break;
                    if (p.aggregate == AggregateKind::kNone)
                    {
                        if (str_lower(p.column) == want
                            && (tbl.empty() || p.table == tbl))
                        {
                            resolved = p.column;
                            break;
                        }
                    }
                    else if (p.alias.empty() && tbl.empty()
                             && str_lower(default_aggregate_output_name(
                                    p.aggregate)) == want)
                    {
                        resolved = default_aggregate_output_name(p.aggregate);
                        break;
                    }
                }
                if (resolved.empty())
                {
                    for (size_t gi = 0; gi < result.group_by.size(); ++gi)
                    {
                        if (str_lower(result.group_by[gi]) != want)
                        {
                            continue;
                        }
                        // A qualifier must name the binding the key resolved
                        // to; a bogus or wrong-binding qualifier is an error,
                        // not a match (self-join same-named keys).
                        if (!tbl.empty() && tbl != group_by_tables[gi])
                        {
                            continue;
                        }
                        resolved = result.group_by[gi];
                        break;
                    }
                }
                if (resolved.empty())
                {
                    result.error = "ORDER BY key '" + col
                                 + "' does not match any output column";
                    result.error_kind = BindErrorKind::kUnknownColumn;
                    return result;
                }
                key.table = tbl;
                key.column = resolved;
                result.order_by.push_back(std::move(key));
                continue;
            }

            // ORDER BY on an aggregate function (e.g. `ORDER BY COUNT(x)`) with
            // no SELECT-list alias. Match it to the matching SELECT projection
            // and order by that projection's result column, whose name is the
            // projection alias when present, else the default per-kind name that
            // lowering assigns (see build_general_join_ir / result_alias).
            if (oec == duckdb::ExpressionClass::FUNCTION)
            {
                auto* fn =
                    dynamic_cast<duckdb::FunctionExpression*>(
                        node.expression.get());
                const std::string fname =
                    fn ? str_lower(fn->function_name) : std::string{};

                AggregateKind kind = AggregateKind::kNone;
                if (fname == "count_star")   kind = AggregateKind::kCountStar;
                else if (fname == "count")   kind = AggregateKind::kCount;
                else if (fname == "sum")     kind = AggregateKind::kSum;
                else if (fname == "avg")     kind = AggregateKind::kAvg;
                else if (fname == "min")     kind = AggregateKind::kMin;
                else if (fname == "max")     kind = AggregateKind::kMax;

                if (kind == AggregateKind::kNone)
                {
                    result.error = "ORDER BY key must be a column reference, "
                                   "alias, or an aggregate from the SELECT list";
                    result.error_kind = BindErrorKind::kUnsupportedSql;
                    return result;
                }

                // Resolve the aggregate's argument column (empty for COUNT(*)).
                std::string arg_col;
                if (kind != AggregateKind::kCountStar
                    && fn && fn->children.size() == 1
                    && fn->children[0]->GetExpressionClass()
                        == duckdb::ExpressionClass::COLUMN_REF)
                {
                    std::string ct;
                    extract_maybe_qualified(fn->children[0].get(), ct, arg_col);
                    canonicalize_qualifier(ct);
                    std::string rt;
                    const std::pair<std::string, std::string>* ce = nullptr;
                    std::string ignore_err;
                    BindErrorKind ignore_kind = BindErrorKind::kNone;
                    if (resolve_column_in_tables(arg_col, ct, all_tables, rt, ce,
                                                 ignore_err, ignore_kind)
                        && ce)
                    {
                        arg_col = ce->first;
                    }
                }

                // An aggregate of an expression has no column name to compare. Every
                // item of the SELECT list has one projection.
                const bool by_text = kind != AggregateKind::kCountStar && arg_col.empty();
                const BoundProjection* match = nullptr;
                for (size_t i = 0; i < result.projections.size(); ++i)
                {
                    const BoundProjection& p = result.projections[i];
                    if (by_text || fn->filter)
                    {
                        if (!sel->select_list[i]->Equals(*node.expression)) continue;
                        match = &p;
                        break;
                    }
                    const bool same_kind = p.aggregate == kind
                        || (kind == AggregateKind::kCountStar
                            && p.aggregate == AggregateKind::kCount
                            && p.column.empty());
                    if (same_kind && p.column == arg_col && !p.expression
                        && p.distinct == fn->distinct)
                    {
                        match = &p;
                        break;
                    }
                }
                if (!match)
                {
                    result.error = "ORDER BY aggregate does not match any "
                                   "SELECT-list aggregate";
                    result.error_kind = BindErrorKind::kUnsupportedSql;
                    return result;
                }

                key.table.clear();  // aggregate results have no source table
                key.column = match->alias.empty()
                    ? default_aggregate_output_name(match->aggregate)
                    : match->alias;
                result.order_by.push_back(std::move(key));
                continue;
            }

            result.error = "ORDER BY key must be a column reference, alias, "
                           "or an aggregate from the SELECT list";
            result.error_kind = BindErrorKind::kUnsupportedSql;
            return result;
        }
    }

    // The gateway sorts by an output column's name, so one column only may have it.
    // The result of GROUP BY has all its keys, also those left out of the SELECT list.
    for (const auto& key : result.order_by)
    {
        std::set<std::string> plain_owners;
        for (size_t i = 0; i < result.group_by.size(); ++i)
        {
            if (result.group_by[i] == key.column) plain_owners.insert(group_by_tables[i]);
        }
        size_t aggregates = 0;
        for (const auto& p : result.projections)
        {
            if (p.aggregate == AggregateKind::kNone)
            {
                if (result.group_by.empty() && p.column == key.column)
                {
                    plain_owners.insert(p.table);
                }
            }
            else if ((p.alias.empty() ? default_aggregate_output_name(p.aggregate) : p.alias)
                     == key.column)
            {
                ++aggregates;
            }
        }
        if (plain_owners.size() + aggregates > 1)
        {
            result.error = "ORDER BY: more than one output column has the name '" + key.column
                         + (aggregates == 0 ? "', and plain columns keep their names"
                                            : "'; give the aggregates different aliases");
            result.error_kind = BindErrorKind::kUnsupportedSql;
            return result;
        }
    }

    // --- Validate projection/aggregate consistency ---
    bool has_aggregate = false;
    bool has_plain_column = false;
    for (const auto& proj : result.projections)
    {
        if (proj.aggregate == AggregateKind::kNone)
        {
            has_plain_column = true;
        }
        else
        {
            has_aggregate = true;
        }
    }

    if (has_aggregate && has_plain_column && result.group_by.empty())
    {
        result.error = "mixing aggregates and plain columns without "
                       "GROUP BY is not supported";
        result.error_kind = BindErrorKind::kUnsupportedSql;
        return result;
    }

    // With GROUP BY, plain columns must be group-by columns.
    if (!result.group_by.empty() && has_plain_column)
    {
        for (const auto& proj : result.projections)
        {
            if (proj.aggregate != AggregateKind::kNone) continue;
            bool in_group = false;
            for (size_t gi = 0; gi < result.group_by.size(); ++gi)
            {
                if (str_lower(proj.column) != str_lower(result.group_by[gi]))
                {
                    continue;
                }
                // Same-named columns from different bindings are distinct
                // keys (self-joins); require the same binding when known.
                if (!proj.table.empty() && !group_by_tables[gi].empty()
                    && proj.table != group_by_tables[gi])
                {
                    continue;
                }
                in_group = true;
                break;
            }
            if (!in_group)
            {
                result.error = "column '" + proj.column
                             + "' must appear in GROUP BY or be aggregated";
                result.error_kind = BindErrorKind::kUnsupportedSql;
                return result;
            }
        }
    }

    // Post-aggregate division applies to a single secret scalar, not to grouped
    // aggregates.
    for (const auto& proj : result.projections)
    {
        if (proj.post_div != 1 && !result.group_by.empty())
        {
            result.error = "aggregate division is not supported with GROUP BY";
            result.error_kind = BindErrorKind::kUnsupportedSql;
            return result;
        }
    }

    if (result.tables.size() == 1 && result.group_by.empty())
    {
        for (const auto& proj : result.projections)
        {
            if (proj.distinct)
            {
                result.error = "COUNT(DISTINCT) on one table needs GROUP BY; group by "
                               "the column and count the rows of the answer";
                result.error_kind = BindErrorKind::kUnsupportedSql;
                return result;
            }
        }
    }

    // The outer join keeps rows without a match, and a condition on the optional
    // table would have to remove them again after the join.
    std::function<bool(const BoundPredicateExpr*, const std::string&)> filters_on =
        [&](const BoundPredicateExpr* node, const std::string& table)
    {
        if (!node) return false;
        if (node->kind == BoundPredicateExpr::Kind::kAtom)
        {
            return node->atom.table == table || node->atom.subquery_corr_outer_table == table;
        }
        for (const auto& child : node->children)
        {
            if (filters_on(child.get(), table)) return true;
        }
        return false;
    };
    std::function<bool(const BoundScalarExprPtr&, const std::string&)> reads =
        [&](const BoundScalarExprPtr& node, const std::string& table)
    {
        if (!node) return false;
        if (node->kind == BoundScalarExpr::Kind::kColumn) return node->table == table;
        return std::any_of(node->children.begin(), node->children.end(),
                           [&](const BoundScalarExprPtr& child) { return reads(child, table); });
    };
    for (size_t i = 0; i < result.join_edges.size(); ++i)
    {
        const BoundJoinEdge& edge = result.join_edges[i];
        if (edge.join_type == "left_outer"
            && filters_on(result.where_expression.get(), edge.left.table))
        {
            result.error = "a WHERE condition on the optional table '" + edge.left.table
                         + "' of an outer join is not supported; use an inner join";
            result.error_kind = BindErrorKind::kUnsupportedSql;
            return result;
        }
        if (edge.join_type != "left_outer") continue;
        for (size_t k = 0; k < result.join_edges.size(); ++k)
        {
            const BoundJoinEdge& other = result.join_edges[k];
            if (k != i && (other.left.table == edge.left.table
                           || other.right.table == edge.left.table))
            {
                result.error = "a second join, IN or EXISTS on the optional table '"
                             + edge.left.table + "' of an outer join is not supported";
                result.error_kind = BindErrorKind::kUnsupportedSql;
                return result;
            }
        }
        // Rows without a match hold 0 in the optional table's columns, which SQL
        // leaves out of COUNT(col), AVG and MIN and groups under NULL.
        bool reads_missing = std::find(group_by_tables.begin(), group_by_tables.end(),
                                       edge.left.table) != group_by_tables.end();
        for (const auto& proj : result.projections)
        {
            reads_missing |= proj.table == edge.left.table
                          && (proj.aggregate == AggregateKind::kCount
                              || proj.aggregate == AggregateKind::kAvg
                              || proj.aggregate == AggregateKind::kMin
                              || proj.column == edge.left.column);
            reads_missing |= reads(proj.expression, edge.left.table);
        }
        if (reads_missing)
        {
            result.error = "COUNT(col), AVG, MIN, GROUP BY, expressions and the join key of the "
                           "optional table '" + edge.left.table
                         + "' of an outer join are not supported";
            result.error_kind = BindErrorKind::kUnsupportedSql;
            return result;
        }
    }

    // Single-table filtered projections are lowered to a masked, full-length
    // result that the client compacts after reconstruction (no oblivious
    // server-side compaction). See lower_ir's projection case.

    result.valid = true;
    return result;
}

// -----------------------------------------------------------------------
// Execution route hint parser
// -----------------------------------------------------------------------
//
// Recognized syntax:
//
//     /*+ privdex:route=base */ SELECT ...
//
// Multiple `key=value` tokens separated by whitespace or commas are
// supported in a single hint block; the first recognized route wins.
// Unknown keys are ignored; an unknown route value emits a single-line
// stderr warning and is otherwise ignored.
//
// The hint is intentionally written as a SQL block comment (`/*+ ... */`)
// so DuckDB's parser strips it before bind. Callers therefore do not
// need to mutate the SQL text — they parse the hint, then forward the
// original string to `bind`.

namespace
{

/// Skip whitespace and commas. Used to separate hint key=value tokens.
void skip_hint_separators(const std::string& s, size_t& i)
{
    while (i < s.size() && (std::isspace(static_cast<unsigned char>(s[i]))
                            || s[i] == ','))
    {
        ++i;
    }
}

/// Read up to the next separator/`=`/end. Lower-cases the result so
/// matching is case-insensitive at the hint level (the surrounding SQL
/// text retains its original case).
std::string read_hint_token(const std::string& s, size_t& i, char stop_extra)
{
    std::string token;
    while (i < s.size())
    {
        char c = s[i];
        if (std::isspace(static_cast<unsigned char>(c)) || c == ','
            || c == '*' || c == stop_extra)
        {
            break;
        }
        token.push_back(static_cast<char>(
            std::tolower(static_cast<unsigned char>(c))));
        ++i;
    }
    return token;
}

/// Walk every `/*+ ... */` block in `sql` and invoke `on_kv(key, value)` for
/// each `key=value` token found. Keys and values are lower-cased. Anything
/// outside a hint block is ordinary SQL, so a stray `privdex:...` substring
/// inside string literals or column names cannot accidentally flip a mode.
/// All blocks are scanned: benchmark clients prepend their own hint comment,
/// so a hint is not necessarily in the first block.
void for_each_hint_kv(const std::string& sql,
                      const std::function<void(const std::string&,
                                               const std::string&)>& on_kv)
{
    size_t open = sql.find("/*+");
    while (open != std::string::npos)
    {
        const size_t close = sql.find("*/", open + 3);
        if (close == std::string::npos) return;

        const std::string body = sql.substr(open + 3, close - (open + 3));
        size_t i = 0;
        while (i < body.size())
        {
            skip_hint_separators(body, i);
            if (i >= body.size()) break;

            const std::string key = read_hint_token(body, i, '=');
            if (key.empty()) break;

            std::string value;
            if (i < body.size() && body[i] == '=')
            {
                ++i; // consume '='
                value = read_hint_token(body, i, '\0');
            }
            on_kv(key, value);
        }
        open = sql.find("/*+", close + 2);
    }
}

} // anonymous namespace

std::optional<ExecutionRoute> parse_execution_route_hint(const std::string& sql)
{
    std::optional<ExecutionRoute> result;
    for_each_hint_kv(sql, [&](const std::string& key, const std::string& value)
    {
        if (key != "privdex:route") return;

        if (value == "base")
        {
            if (!result) result = ExecutionRoute::kBase;
        }
        else if (value == "orq")
        {
            if (!result) result = ExecutionRoute::kOrq;
        }
        else
        {
            std::cerr << "[sql_frontend] ignoring unknown privdex:route hint value '" << value
                      << "' (expected 'base' or 'orq')\n";
        }
    });
    return result;
}

} // namespace privdex
