#pragma once

#include <map>
#include <set>
#include <string>
#include <vector>

#include "privdex/advisor/advisor_params.h"
#include "privdex/advisor/advisor_types.h"
#include "privdex/advisor/schema_view.h"
#include "privdex/frontend/bound_query.h"

namespace privdex::advisor
{

/// Per-table clauses extracted from one bound query, with SQL aliases resolved
/// to physical table names. Filter and join attributes are kept SEPARATE: a
/// filter clause becomes a range index over co-filtered columns, while each
/// join key indexes a bucketed join on its own (a single-column IDX1).
struct QueryClauses
{
    std::map<std::string, std::set<std::string>> filter; // physical table -> cols
    std::map<std::string, std::set<std::string>> join;   // physical table -> cols
};

/// Extract per-table filter and join clauses from one bound query. Table
/// qualifiers in a bound query are binding identities (aliases); they are
/// resolved to physical table names via the query's FROM bindings (`q.tables`).
/// Hand-built fixtures that omit `tables` pass names through unchanged.
[[nodiscard]] QueryClauses extract_clauses(const BoundQuery& q);

/// "<table>.<column>" of the first string column WITHOUT a declared vocabulary
/// that `q` uses as a filter column or join key -- the columns extract_clauses
/// returns, plus those inside scalar subqueries and their correlation keys --
/// or "" if there is none. Such a column has no public encoding, so the advisor
/// refuses the query. Reads only the bound query and the public schema flags.
[[nodiscard]] std::string undeclared_vocabulary_column(const BoundQuery& q,
                                                       const SchemaView& schema);

/// Per-dimension grid bits a multi-dim candidate can actually be built with:
/// the requested per-family resolution (IDX2 -> params.hilbert_bits, IDX3 ->
/// params.idx6_hilbert_bits) adapted down so the layout fits the hilbert
/// builder's cell cap. Returns 0 when no resolution fits -- such a candidate
/// would be rejected by privdex_mkindex and must never survive generation.
/// `type` selects which family's knob is requested. Reads only public metadata.
[[nodiscard]] int64_t idx2_effective_bits(const std::vector<std::string>& attrs,
                                          const TableSchema& table,
                                          const AdvisorParams& params,
                                          IndexType type);

/// Convenience wrapper: idx2_effective_bits(...) >= 1.
[[nodiscard]] bool idx2_physically_feasible(const std::vector<std::string>& attrs,
                                            const TableSchema& table,
                                            const AdvisorParams& params,
                                            IndexType type);

/// Generate the candidate index set for the whole workload:
///   - only indexable attributes enter (ColumnInfo::indexable): ordered
///     columns, and categorical columns with a declared public vocabulary
///     (dict_sorted surrogates; equality -> point window). Other categorical
///     columns are excluded and their predicates run as secure post-filters;
///   - FILTER columns of a query form one clause (|clause|=1 -> IDX1, >=2 ->
///     IDX2), plus every pairwise clause merge on a table (union, always IDX2)
///     so one index can serve two queries under one-index-per-table selection;
///   - each JOIN key is its own single-column IDX1 candidate (a bucketed-join
///     index); join keys are never merged with filters or with each other;
///   - on tables with BOTH join and filter pressure, each join key K is
///     crossed with each filter clause variant into an IDX3 candidate
///     [K] + clause with K forced leading (order is semantic, never
///     re-sorted): bucketed join at IDX1 level plus per-bin filter
///     refinement, competing with the plain candidates for the table's slot;
///   - each multi-column filter clause variant is also offered as an IDX3 led
///     by each of its small-domain columns (at most kLexLeadEnumMaxBins values);
///   - tables with row_count < n_min are skipped;
///   - multi-dimensional candidates that overflow the builder's public safety
///     caps are dropped (idx2_physically_feasible; IDX3 shares the cap);
///   - flat (SPECIAL) singletons per filter column, then per join key, only
///     when candidate.families lists flat;
///   - last, one single-column IDX1 per ADMISSIBLE filter column of each usable
///     table, table then schema order (the paper's first clause kind: every
///     filter attribute alone). Column c of table t is admissible iff some
///     workload query has, on t, a comparison of c against a literal (no
///     scalar-subquery right-hand side) with an operator other than '<>' that
///     is EITHER (i) a top-level AND conjunct of the WHERE (nested ANDs and
///     BETWEEN halves included; EXISTS-local conjuncts are top-level after
///     binding) OR (ii) inside a positive single-column unit: a top-level
///     conjunct that is a kOr/kAnd tree of such atoms, all on the same binding
///     and column c, with no NOT and no '<>'. Atoms that occur only inside
///     cross-column or cross-table OR units (TPC-H Q19's p_size,
///     l_shipinstruct), only under NOT, only with '<>', or only inside scalar
///     subqueries admit nothing. The rule reads only the public query text.
///     These singletons do not enter the pairwise merges or the IDX3
///     crossings, and an IDX1 already offered (one-column clause, join key) is
///     not offered twice. They can be the only candidates of a table and then
///     add a round to the selection: R, the number of tables with a candidate,
///     is the number of rounds (eps_r = eps_sel / R, private_select.cpp). R is
///     a function of the query text, the schema and the params.
/// The order of the list decides which noise draw of the selection a candidate
/// gets.
/// Candidates are deduplicated by (table, type, attribute list); kIdx1/kIdx2
/// attributes are ordered by the public schema column order, so the output is
/// deterministic and independent of private data.
[[nodiscard]] std::vector<Candidate> generate_candidates(const Workload& workload,
                                                         const SchemaView& schema,
                                                         const AdvisorParams& params);

} // namespace privdex::advisor
