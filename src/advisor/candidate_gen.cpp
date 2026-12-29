#include "privdex/advisor/candidate_gen.h"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "privdex/advisor/cost_model.h"
#include "privdex/catalog/catalog.h"
#include "privdex/snapshot/hilbert_builder.h"

namespace privdex::advisor
{

namespace
{

/// Resolve a binding identity (SQL alias) to its physical table name. Unmapped
/// names -- already physical, or hand-built fixtures that omit `tables` -- pass
/// through unchanged.
std::string resolve_table(const std::map<std::string, std::string>& alias_to_table,
                          const std::string& binding)
{
    const auto it = alias_to_table.find(binding);
    return it != alias_to_table.end() ? it->second : binding;
}

/// Recursively collect (physical table, column) of every atomic WHERE predicate,
/// regardless of boolean structure. A column referenced anywhere in the WHERE
/// tree is a filter-key candidate; the conservative over-collection is harmless
/// because the cost model later decides whether an index actually helps. Atom
/// table qualifiers are binding identities (aliases), resolved via
/// `alias_to_table`.
void collect_filter_atoms(const BoundPredicateExprPtr& expr,
                          const std::string& primary_binding,
                          const std::map<std::string, std::string>& alias_to_table,
                          std::map<std::string, std::set<std::string>>& out)
{
    if (!expr) return;
    if (expr->kind == BoundPredicateExpr::Kind::kAtom)
    {
        const std::string& binding =
            expr->atom.table.empty() ? primary_binding : expr->atom.table;
        const std::string table = resolve_table(alias_to_table, binding);
        if (!table.empty() && !expr->atom.column.empty())
        {
            out[table].insert(expr->atom.column);
        }
        return;
    }
    for (const auto& child : expr->children)
    {
        collect_filter_atoms(child, primary_binding, alias_to_table, out);
    }
}

/// Append every atom of `expr` whose right-hand side is a scalar subquery.
void collect_subquery_atoms(const BoundPredicateExprPtr& expr,
                            std::vector<const BoundPredicate*>& out)
{
    if (!expr) return;
    if (expr->kind == BoundPredicateExpr::Kind::kAtom)
    {
        if (expr->atom.subquery) out.push_back(&expr->atom);
        return;
    }
    for (const auto& child : expr->children)
    {
        collect_subquery_atoms(child, out);
    }
}

/// Binding identity (alias) -> physical table of one query's FROM list.
std::map<std::string, std::string> alias_map(const BoundQuery& q)
{
    std::map<std::string, std::string> out;
    for (const auto& tref : q.tables)
    {
        if (!tref.alias.empty()) out[tref.alias] = tref.table;
    }
    return out;
}

/// Kind-1 admission atom: a comparison against a literal (no scalar-subquery
/// right-hand side) with an operator other than '<>'. A '<>' atom gives a probe
/// no pruning, so it never makes a column admissible.
bool kind1_probe_atom(const BoundPredicate& atom)
{
    return !atom.column.empty() && !atom.subquery && atom.op != CompareOp::kNotEqual;
}

/// True iff `expr` is a positive single-column unit: a tree of kOr/kAnd nodes
/// whose leaves are all kind-1 probe atoms on ONE (binding, column), with no
/// kNot anywhere. `key` carries the (binding, column) seen so far; it is set by
/// the first atom. Bindings, not physical tables, are compared, so an OR over
/// two aliases of one table (a self-join) is not a single-column unit.
bool single_column_unit(const BoundPredicateExprPtr& expr,
                        const std::string& primary_binding,
                        std::optional<std::pair<std::string, std::string>>& key)
{
    if (!expr) return false;
    if (expr->kind == BoundPredicateExpr::Kind::kAtom)
    {
        if (!kind1_probe_atom(expr->atom)) return false;
        std::pair<std::string, std::string> k{
            expr->atom.table.empty() ? primary_binding : expr->atom.table,
            expr->atom.column};
        if (!key)
        {
            key = std::move(k);
            return true;
        }
        return *key == k;
    }
    if (expr->kind == BoundPredicateExpr::Kind::kNot) return false;
    if (expr->children.empty()) return false;
    for (const auto& child : expr->children)
    {
        if (!single_column_unit(child, primary_binding, key)) return false;
    }
    return true;
}

/// Kind-1 admission walk over one WHERE tree (stricter than
/// collect_filter_atoms, which enters every OR and NOT subtree). Descends only
/// through top-level kAnd nodes (so nested ANDs and BETWEEN halves count as
/// top-level conjuncts). A conjunct admits its column when it is a kind-1 probe
/// atom, or when it is a positive single-column OR/AND unit (see
/// single_column_unit). Atoms only inside cross-column or cross-table OR units,
/// or only under NOT, admit nothing. Outputs (binding, column) pairs.
void collect_kind1_conjuncts(const BoundPredicateExprPtr& expr,
                             const std::string& primary_binding,
                             std::set<std::pair<std::string, std::string>>& out)
{
    if (!expr) return;
    switch (expr->kind)
    {
    case BoundPredicateExpr::Kind::kAtom:
        if (kind1_probe_atom(expr->atom))
        {
            out.emplace(expr->atom.table.empty() ? primary_binding : expr->atom.table,
                        expr->atom.column);
        }
        return;
    case BoundPredicateExpr::Kind::kAnd:
        for (const auto& child : expr->children)
        {
            collect_kind1_conjuncts(child, primary_binding, out);
        }
        return;
    case BoundPredicateExpr::Kind::kOr:
    {
        std::optional<std::pair<std::string, std::string>> key;
        if (single_column_unit(expr, primary_binding, key) && key) out.insert(*key);
        return;
    }
    case BoundPredicateExpr::Kind::kNot:
        return;
    }
}

/// Physical table -> columns admissible for a kind-1 IDX1 in one bound query
/// (public query text only). Reads both the flat conjunction list (each
/// entry is a top-level conjunct by contract) and the WHERE tree. Scalar
/// subqueries are not entered, matching extract_clauses.
void collect_kind1_admissible(const BoundQuery& q,
                              std::map<std::string, std::set<std::string>>& out)
{
    std::set<std::pair<std::string, std::string>> bound_cols;
    for (const auto& pred : q.predicates)
    {
        if (kind1_probe_atom(pred))
        {
            bound_cols.emplace(pred.table.empty() ? q.table : pred.table, pred.column);
        }
    }
    collect_kind1_conjuncts(q.where_expression, q.table, bound_cols);
    const std::map<std::string, std::string> alias_to_table = alias_map(q);
    for (const auto& [binding, column] : bound_cols)
    {
        const std::string table = resolve_table(alias_to_table, binding);
        if (!table.empty()) out[table].insert(column);
    }
}

/// Order an attribute set by the public schema column order so candidate
/// identity and emitted layout are deterministic. Columns absent from the
/// schema sort last, by name.
std::vector<std::string> order_by_schema(const std::set<std::string>& attrs,
                                         const TableSchema* table)
{
    std::vector<std::string> ordered(attrs.begin(), attrs.end());
    std::sort(ordered.begin(), ordered.end(),
              [table](const std::string& a, const std::string& b)
              {
                  auto idx = [table](const std::string& name) -> long
                  {
                      if (table == nullptr) return -1;
                      for (size_t i = 0; i < table->columns.size(); ++i)
                      {
                          if (table->columns[i].name == name)
                              return static_cast<long>(i);
                      }
                      return -1;
                  };
                  const long ia = idx(a);
                  const long ib = idx(b);
                  if (ia < 0 && ib < 0) return a < b;
                  if (ia < 0) return false; // a unknown -> after b
                  if (ib < 0) return true;
                  return ia < ib;
              });
    return ordered;
}

} // namespace

int64_t idx2_effective_bits(const std::vector<std::string>& attrs,
                            const TableSchema& table,
                            const AdvisorParams& params,
                            IndexType type)
{
    const HilbertBuilderInput caps; // builder's default safety limit
    // Each family requests its own grid resolution: a coarse lex grid (IDX3)
    // must not inherit the fine box-filter grid tuned for IDX2.
    const int64_t requested = (type == IndexType::kIdx6)
                                  ? params.idx6_hilbert_bits
                                  : params.hilbert_bits;
    // The grid scales with the table, as IDX1's block count does: the cell count
    // is capped at IDX1's block count ceil(n / rho), rho = rows_per_bin, which
    // keeps the noise small against the rows an index filters. The grid is the
    // largest 2^(bits*d) within the cap, so the AVERAGE cell holds
    // at least n / ceil(n / rho) rows (about rho) and, when this cap rather
    // than the requested bits binds, fewer than 2^d * rho rows (rounding down
    // to whole bits per dimension). Per-cell counts are data-dependent.
    const int64_t cells_cap = std::min<int64_t>(
        caps.max_hilbert_cells,
        std::max<int64_t>(2, idx1_block_count(table.row_count,
                                              params.rows_per_bin)));
    return effective_hilbert_bits(requested,
                                  static_cast<int64_t>(attrs.size()),
                                  cells_cap);
}

bool idx2_physically_feasible(const std::vector<std::string>& attrs,
                              const TableSchema& table,
                              const AdvisorParams& params,
                              IndexType type)
{
    return idx2_effective_bits(attrs, table, params, type) >= 1;
}

QueryClauses extract_clauses(const BoundQuery& q)
{
    QueryClauses out;

    // Binding identity (alias) -> physical table. Predicate and join-edge
    // `table` fields are aliases; index candidates live on physical tables.
    std::map<std::string, std::string> alias_to_table;
    for (const auto& tref : q.tables)
    {
        if (!tref.alias.empty()) alias_to_table[tref.alias] = tref.table;
    }

    // Filter attributes. Prefer the flat conjunction list; fall back to the
    // full expression tree, which is always populated for richer WHERE shapes.
    if (!q.predicates.empty())
    {
        for (const auto& pred : q.predicates)
        {
            const std::string& binding = pred.table.empty() ? q.table : pred.table;
            const std::string table = resolve_table(alias_to_table, binding);
            if (!table.empty() && !pred.column.empty())
            {
                out.filter[table].insert(pred.column);
            }
        }
    }
    else
    {
        collect_filter_atoms(q.where_expression, q.table, alias_to_table,
                             out.filter);
    }

    // Join attributes are kept SEPARATE from filters and never unioned into a
    // filter clause, so no IDX2 merge spends a dimension on a join key. A
    // join key becomes its own single-column IDX1 (and flat, when enabled)
    // and the leading column of IDX3 [K] + filter-clause composites (see
    // generate_candidates). Atoms inside scalar subqueries are not visited.
    for (const auto& edge : q.join_edges)
    {
        if (!edge.left.table.empty() && !edge.left.column.empty())
            out.join[resolve_table(alias_to_table, edge.left.table)]
                .insert(edge.left.column);
        if (!edge.right.table.empty() && !edge.right.column.empty())
            out.join[resolve_table(alias_to_table, edge.right.table)]
                .insert(edge.right.column);
    }
    return out;
}

std::string undeclared_vocabulary_column(const BoundQuery& q, const SchemaView& schema)
{
    const auto undeclared = [&schema](const std::string& table, const std::string& col)
    {
        const TableSchema* ts = schema.find(table);
        const ColumnInfo* ci = ts != nullptr ? ts->find(col) : nullptr;
        return ci != nullptr && ci->is_string && !ci->has_vocabulary;
    };
    const QueryClauses qc = extract_clauses(q);
    for (const auto* clauses : {&qc.filter, &qc.join})
    {
        for (const auto& [table, cols] : *clauses)
        {
            for (const auto& col : cols)
            {
                if (undeclared(table, col)) return table + "." + col;
            }
        }
    }

    // extract_clauses does not enter scalar subqueries; a correlated one also
    // equi-joins its outer column to the inner GROUP BY key.
    std::vector<const BoundPredicate*> subs;
    for (const auto& p : q.predicates)
    {
        if (p.subquery) subs.push_back(&p);
    }
    collect_subquery_atoms(q.where_expression, subs);
    for (const BoundPredicate* p : subs)
    {
        const BoundQuery& sub = *p->subquery;
        if (!p->subquery_corr_outer_column.empty())
        {
            const std::string outer = resolve_table(
                alias_map(q),
                p->subquery_corr_outer_table.empty() ? q.table : p->subquery_corr_outer_table);
            if (undeclared(outer, p->subquery_corr_outer_column))
            {
                return outer + "." + p->subquery_corr_outer_column;
            }
            const std::string inner = resolve_table(alias_map(sub), sub.table);
            if (!sub.group_by.empty() && undeclared(inner, sub.group_by.front()))
            {
                return inner + "." + sub.group_by.front();
            }
        }
        const std::string hit = undeclared_vocabulary_column(sub, schema);
        if (!hit.empty()) return hit;
    }
    return {};
}

std::vector<Candidate> generate_candidates(const Workload& workload,
                                           const SchemaView& schema,
                                           const AdvisorParams& params)
{
    // Filter clauses per table (each a distinct ordered filter-column list) and
    // join keys per table (each becomes its own single-column IDX1).
    std::map<std::string, std::set<std::vector<std::string>>> filter_clauses;
    std::map<std::string, std::set<std::string>> join_cols;
    // Columns admissible for a kind-1 IDX1 (physical table -> cols); read only
    // by the kind-1 block at the end (see candidate_gen.h).
    std::map<std::string, std::set<std::string>> kind1_cols;

    // A table is usable only if it exists in the schema and clears the size
    // floor; both checks read public metadata only.
    auto usable_table = [&](const std::string& table) -> const TableSchema*
    {
        const TableSchema* ts = schema.find(table);
        if (ts == nullptr) return nullptr;
        if (params.n_min > 0 && ts->row_count < params.n_min) return nullptr;
        return ts;
    };
    // Keep indexable attributes: ordered columns, plus categorical columns
    // whose declared public vocabulary makes their surrogates an ordered
    // domain (equality -> point window). Categorical columns WITHOUT a
    // declared vocabulary stay excluded and their predicates run as secure
    // post-filters.
    auto indexable_only = [](const TableSchema* ts,
                             const std::set<std::string>& attrs)
    {
        std::set<std::string> indexable;
        for (const auto& attr : attrs)
        {
            const ColumnInfo* col = ts->find(attr);
            if (col != nullptr && col->indexable()) indexable.insert(attr);
        }
        return indexable;
    };

    for (const auto& wq : workload)
    {
        const QueryClauses qc = extract_clauses(wq.bound);
        for (const auto& [table, attrs] : qc.filter)
        {
            const TableSchema* ts = usable_table(table);
            if (ts == nullptr) continue;
            const std::set<std::string> idx = indexable_only(ts, attrs);
            if (idx.empty()) continue;
            filter_clauses[table].insert(order_by_schema(idx, ts));
        }
        for (const auto& [table, cols] : qc.join)
        {
            const TableSchema* ts = usable_table(table);
            if (ts == nullptr) continue;
            for (const auto& col : indexable_only(ts, cols))
            {
                join_cols[table].insert(col);
            }
        }
        collect_kind1_admissible(wq.bound, kind1_cols);
    }

    std::vector<Candidate> candidates;
    // The dedup key carries a type tag: an IDX3 [K, F...] and an IDX2 merge
    // over the same columns are DIFFERENT indexes (linearization and
    // attribute-order semantics differ) and both deserve pricing.
    std::set<std::tuple<std::string, int, std::vector<std::string>>> seen;

    auto add_candidate = [&](const std::string& table,
                             const std::vector<std::string>& attrs,
                             IndexType type)
    {
        // candidate.families filters here and nowhere else, so the surviving
        // candidates keep the default generation order.
        const bool enabled = type == IndexType::kIdx1   ? params.families.idx1
                             : type == IndexType::kIdx2 ? params.families.idx2
                             : type == IndexType::kIdx6 ? params.families.idx6
                                                        : params.families.flat;
        if (!enabled) return;
        if (attrs.empty()) return;
        auto key = std::make_tuple(table, identity_tag(type), attrs);
        if (!seen.insert(key).second) return;
        Candidate c;
        c.table = table;
        c.attrs = attrs;
        c.type = type;
        if (!c.is_idx1() && !c.is_flat())
        {
            // IDX2 and IDX3 share the grid cell cap (d = attrs.size()) but
            // request their own resolution knob.
            const TableSchema* ts = schema.find(table);
            if (ts == nullptr
                || !idx2_physically_feasible(attrs, *ts, params, type))
            {
                return; // the builder would reject it; never a candidate
            }
        }
        candidates.push_back(std::move(c));
    };

    // Filter candidates: one per clause, plus pairwise clause merges. The union
    // of two distinct clauses has >= 2 attributes, so every merge is an IDX2 --
    // a single index serving two queries under the one-index-per-table rule.
    // Each merge is also offered as filter-lex composites (small-domain
    // attribute leading; see below), which serve probes of the leading attribute
    // as contiguous runs.
    // On tables that ALSO carry join pressure, every clause variant is
    // additionally crossed with each join key K into an IDX3 [K] + clause
    // (K forced leading -- the order is semantic, never re-sorted): one index
    // that serves the bucketed join at IDX1 level AND refines the filter box
    // inside each K bin, competing for the table's single slot.
    for (const auto& [table, clause_set] : filter_clauses)
    {
        const TableSchema* ts = schema.find(table);
        std::vector<std::vector<std::string>> variants(clause_set.begin(),
                                                       clause_set.end());
        const size_t n_single = variants.size();
        for (size_t i = 0; i < n_single; ++i)
        {
            for (size_t j = i + 1; j < n_single; ++j)
            {
                std::set<std::string> merged(variants[i].begin(),
                                             variants[i].end());
                merged.insert(variants[j].begin(), variants[j].end());
                variants.push_back(order_by_schema(merged, ts));
            }
        }
        for (const auto& v : variants)
        {
            add_candidate(table, v,
                          v.size() == 1 ? IndexType::kIdx1 : IndexType::kIdx2);

            // Filter-lex variants: a multi-attribute merge is ALSO offered as
            // a lex composite led by each small-declared-domain attribute.
            // With such a lead, a lex serves lead-only and lead+trailing
            // predicates as contiguous runs, and the trailing-only case stays
            // usable through the probe's bounded leading-bin enumeration
            // (kLexLeadEnumMaxBins) — one index covering the table's filter
            // mix from its single selection slot.
            if (v.size() >= 2 && ts != nullptr)
            {
                for (const auto& lead : v)
                {
                    const ColumnInfo* ci = ts->find(lead);
                    if (ci == nullptr || !ci->domain_known()) continue;
                    const int64_t span = ci->domain_max - ci->domain_min + 1;
                    if (span > kLexLeadEnumMaxBins) continue;
                    std::vector<std::string> attrs;
                    attrs.push_back(lead);
                    for (const auto& a : v)
                    {
                        if (a != lead) attrs.push_back(a);
                    }
                    add_candidate(table, attrs, IndexType::kIdx6);
                }
            }
        }

        const auto jit = join_cols.find(table);
        if (jit == join_cols.end()) continue;
        for (const auto& k : jit->second)
        {
            for (const auto& v : variants)
            {
                std::vector<std::string> attrs;
                attrs.push_back(k);
                for (const auto& a : v)
                {
                    if (a != k) attrs.push_back(a);
                }
                if (attrs.size() < 2) continue; // [K] alone is the IDX1 below
                add_candidate(table, attrs, IndexType::kIdx6);
            }
        }
    }

    // Join-key candidates: each ordered join column is its own single-column
    // IDX1 (a bucketed-join index), never merged with filters or each other.
    // These compete with the IDX3 composites above under private selection.
    for (const auto& [table, cols] : join_cols)
    {
        for (const auto& col : cols)
        {
            add_candidate(table, {col}, IndexType::kIdx1);
        }
    }

    // Flat (SPECIAL) candidates, only when candidate.families lists flat: one
    // single-column index per indexable filter column of each table, then one
    // per join key (a flat join-key index serves a bucket join, like the IDX1
    // join-key candidates above). A column that is both is offered once.
    if (params.families.flat)
    {
        for (const auto& [table, clause_set] : filter_clauses)
        {
            std::set<std::string> columns;
            for (const auto& clause : clause_set) columns.insert(clause.begin(), clause.end());
            for (const auto& col : order_by_schema(columns, schema.find(table)))
            {
                add_candidate(table, {col}, IndexType::kFlat);
            }
        }
        for (const auto& [table, cols] : join_cols)
        {
            for (const auto& col : cols)
            {
                add_candidate(table, {col}, IndexType::kFlat);
            }
        }
    }

    // Kind-1 candidates (the paper's first clause kind: every filter attribute
    // alone): one single-column IDX1 per ADMISSIBLE filter column of each
    // usable table, in table / schema order. Admissible = some query has a
    // kind-1 probe atom on it as a top-level conjunct or inside a positive
    // single-column OR unit (collect_kind1_admissible). The singletons do not
    // enter the pairwise merges or the IDX3 crossings above. add_candidate
    // dedups: an IDX1 already offered (one-column clause, join key) is a no-op.
    for (const auto& [table, clause_set] : filter_clauses)
    {
        const auto kit = kind1_cols.find(table);
        if (kit == kind1_cols.end()) continue;
        std::set<std::string> columns;
        for (const auto& clause : clause_set)
        {
            for (const auto& col : clause)
            {
                if (kit->second.count(col) != 0) columns.insert(col);
            }
        }
        for (const auto& col : order_by_schema(columns, schema.find(table)))
        {
            add_candidate(table, {col}, IndexType::kIdx1);
        }
    }

    return candidates;
}

} // namespace privdex::advisor
