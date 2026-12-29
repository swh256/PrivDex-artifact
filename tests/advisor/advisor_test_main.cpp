// privdex_advisor_test
//
// Unit coverage for the owner-side index advisor:
//   - advisor_params: budget split + range validation;
//   - cost_model: the public physical parameters of the indexes;
//   - candidate_gen: clause -> kind by arity, pairwise merges, n_min skip;
//   - emit_config: entries round-trip through parse_index_advisor_config;
//   - private_select: one slot per table, deterministic under a fixed seed, R
//     rounds, noise scale max(floor, per-round bound);
//   - whatif: the simulator prices what lowering would run, one replaced row
//     moves a window by at most one row, join phantoms;
//   - delta_bound / round_delta_bound: a one-row neighbour never moves a gain by
//     more than the bound.
//
// Exits 0 on success.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <random>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "privdex/advisor/candidate_gen.h"
#include "privdex/advisor/cost_model.h"
#include "privdex/advisor/emit_config.h"
#include "privdex/advisor/hypothetical.h"
#include "privdex/advisor/parallel_for.h"
#include "privdex/advisor/private_select.h"
#include "privdex/advisor/round_audit.h"
#include "privdex/advisor/whatif.h"
#include "privdex/dp/laplace.h"
#include "privdex/frontend/sql_frontend.h"
#include "privdex/planner/index_probe_dp_range_tree.h"
#include "privdex/planner/index_probe_hilbert.h"
#include "privdex/planner/index_probe_special_index.h"
#include "privdex/planner/lowering.h"
#include "privdex/planner/plan_price.h"
#include "privdex/planner/secure_ir.h"
#include "privdex/snapshot/hilbert_builder.h"
#include "privdex/snapshot/index_advisor_config.h"

using namespace privdex;
using namespace privdex::advisor;

namespace
{

int g_failures = 0;

#define REQUIRE(cond, label)                                                   \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::cerr << "FAIL [" << (label) << "] at " << __FILE__ << ":"     \
                      << __LINE__ << "\n";                                     \
            ++g_failures;                                                      \
        }                                                                      \
    } while (0)

/// Writes a file of the test into the working directory, which is the build tree
/// under ctest. A failed write shows up as a failed parse in the caller.
std::string write_temp(const std::string& name, const std::string& body)
{
    const std::string path = std::string("./") + name;
    std::ofstream out(path);
    out << body;
    out.close();
    return path;
}

void test_params()
{
    const std::string path = write_temp("advisor_params_test.json", R"({
      "privacy": { "epsilon_total": 1.0, "delta_total": 1.0e-5, "select_fraction": 0.2 },
      "selection": { "clip_bound": 100.0 },
      "candidate": { "n_min": 1024 },
      "cost_model": { "c_pair": 1.0, "c_row": 1.0, "c_q": 1.0 },
      "physical": {
        "idx1": { "rows_per_bin": 256 },
        "idx2": { "hilbert_bits": 10 },
        "idx6": { "hilbert_bits": 6 }
      }
    })");

    AdvisorParams p;
    std::string err;
    REQUIRE(parse_advisor_params(path, p, err), "params parse ok");
    REQUIRE(std::abs(p.eps_sel - 0.2) < 1e-12, "eps_sel = f*eps");
    REQUIRE(std::abs(p.eps_idx - 0.8) < 1e-12, "eps_idx = (1-f)*eps");
    REQUIRE(std::abs((p.eps_sel + p.eps_idx) - p.epsilon_total) < 1e-12, "budget splits");
    REQUIRE(p.rows_per_bin == 256, "idx1 rows_per_bin parsed");
    REQUIRE(p.hilbert_bits == 10, "hilbert_bits parsed");
    REQUIRE(p.idx6_hilbert_bits == 6, "idx6 hilbert_bits parsed");
    REQUIRE(p.clip_bound == 100.0, "clip_bound parsed");
    REQUIRE(p.sensitivity_margin == 10.0, "sensitivity_margin defaults to 10");
    REQUIRE(p.c_q == 1.0, "c_q parsed");

    // Out-of-range select_fraction is rejected.
    const std::string bad = write_temp("advisor_params_bad.json", R"({
      "privacy": { "epsilon_total": 1.0, "delta_total": 1.0e-5, "select_fraction": 1.5 },
      "selection": { "clip_bound": 100.0 },
      "candidate": { "n_min": 0 },
      "cost_model": { "c_pair": 1.0, "c_row": 1.0, "c_q": 1.0 },
      "physical": {
        "idx1": { "rows_per_bin": 256 },
        "idx2": { "hilbert_bits": 10 },
        "idx6": { "hilbert_bits": 6 }
      }
    })");
    AdvisorParams p2;
    REQUIRE(!parse_advisor_params(bad, p2, err), "reject select_fraction >= 1");

    // clip_bound is optional: absent means "derive from the no-index cost".
    const std::string auto_clip = write_temp("advisor_params_auto.json", R"({
      "privacy": { "epsilon_total": 1.0, "delta_total": 1.0e-5, "select_fraction": 0.2 },
      "selection": { "sensitivity_margin": 10.0 },
      "candidate": { "n_min": 1024 },
      "cost_model": { "c_pair": 1.0, "c_row": 1.0, "c_q": 1.0 },
      "physical": {
        "idx1": { "rows_per_bin": 256 },
        "idx2": { "hilbert_bits": 10 },
        "idx6": { "hilbert_bits": 6 }
      }
    })");
    AdvisorParams p3;
    REQUIRE(parse_advisor_params(auto_clip, p3, err), "absent clip_bound parses");
    REQUIRE(p3.clip_bound == 0.0, "absent clip_bound marks auto-derivation");
}

void test_physical_params()
{
    REQUIRE(derive_bin_width(0, 999, 10) == 100, "bin_width ceil");
    REQUIRE(derive_bin_width(0, 9, 0) == 1, "bin_width guards n=0");
    REQUIRE(hilbert_ordered_bin_width(0, 1023, 10) == 1, "hilbert bin width 2^10 cells");
    REQUIRE(idx1_block_count(0, 256) == 1, "block count empty table");
    REQUIRE(idx1_block_count(1000, 128) == 8, "N = ceil(n_rows/rows_per_bin)");
    REQUIRE(idx1_block_count(1024, 256) == 4, "block count scales with table");
    REQUIRE(idx1_block_count(100, 256) == 1, "small table clamps to >=1 block");

    // Per-dimension grid bits adapt to the builder's cell cap (2^20 default):
    // bits*d <= 20, so d=2 keeps 10, d=3 drops to 6, d=21 is infeasible.
    const int64_t cap = int64_t{1} << 20;
    REQUIRE(effective_hilbert_bits(10, 2, cap) == 10, "bits fit at d=2");
    REQUIRE(effective_hilbert_bits(10, 3, cap) == 6, "bits adapt at d=3");
    REQUIRE(effective_hilbert_bits(10, 4, cap) == 5, "bits adapt at d=4");
    REQUIRE(effective_hilbert_bits(10, 21, cap) == 0, "d=21 infeasible");
}

void test_candidate_gen()
{
    SchemaView view;
    TableSchema t;
    t.name = "orders";
    t.row_count = 100000;
    for (const char* c : {"orderdate", "shippriority", "custkey"})
    {
        ColumnInfo ci;
        ci.name = c;
        ci.is_ordered = true;
        ci.domain_min = 0;
        ci.domain_max = 1000;
        t.columns.push_back(ci);
    }
    {
        // Categorical (string) column: never indexable.
        ColumnInfo ci;
        ci.name = "orderstatus";
        ci.is_ordered = false;
        ci.is_string = true;
        ci.domain_min = 0;
        ci.domain_max = 5;
        t.columns.push_back(ci);
    }
    view.tables.push_back(t);

    AdvisorParams params;
    params.n_min = 1024;
    params.hilbert_bits = 10; // required for IDX2 physical feasibility

    // q1: filter on orderdate (single attr -> IDX1).
    // q2: filter on orderdate AND shippriority (two attrs -> IDX2).
    auto make_pred = [](const std::string& col)
    {
        BoundPredicate p;
        p.table = "orders";
        p.column = col;
        p.op = CompareOp::kEqual;
        p.typed_literal = BoundLiteral::make_int(1);
        return p;
    };

    Workload wl;
    {
        WorkloadQuery q;
        q.bound.valid = true;
        q.bound.table = "orders";
        q.bound.predicates = {make_pred("orderdate")};
        q.weight = 0.5;
        wl.push_back(q);
    }
    {
        WorkloadQuery q;
        q.bound.valid = true;
        q.bound.table = "orders";
        q.bound.predicates = {make_pred("orderdate"), make_pred("shippriority")};
        q.weight = 0.5;
        wl.push_back(q);
    }
    {
        // custkey + categorical orderstatus: the clause must collapse to the
        // ordered attribute only (categorical predicates post-filter).
        WorkloadQuery q;
        q.bound.valid = true;
        q.bound.table = "orders";
        q.bound.predicates = {make_pred("custkey"), make_pred("orderstatus")};
        q.weight = 0.0;
        wl.push_back(q);
    }
    {
        // Categorical-only clause: yields no candidate at all.
        WorkloadQuery q;
        q.bound.valid = true;
        q.bound.table = "orders";
        q.bound.predicates = {make_pred("orderstatus")};
        q.weight = 0.0;
        wl.push_back(q);
    }

    const auto cands = generate_candidates(wl, view, params);
    bool has_idx1_amount = false;
    bool has_idx2_amount_ksymbol = false;
    for (const auto& c : cands)
    {
        if (c.is_idx1() && c.attrs.size() == 1 && c.attrs[0] == "orderdate")
            has_idx1_amount = true;
        if (c.is_idx2() && c.attrs.size() == 2) has_idx2_amount_ksymbol = true;
    }
    REQUIRE(has_idx1_amount, "single-attr clause -> IDX1");
    REQUIRE(has_idx2_amount_ksymbol, "two-attr clause -> IDX2");
    bool has_idx1_account = false;
    bool any_categorical = false;
    for (const auto& c : cands)
    {
        if (c.is_idx1() && c.attrs.size() == 1 && c.attrs[0] == "custkey")
            has_idx1_account = true;
        for (const auto& a : c.attrs)
        {
            if (a == "orderstatus") any_categorical = true;
        }
    }
    REQUIRE(has_idx1_account,
            "mixed clause collapses to its ordered attribute (IDX1)");
    REQUIRE(!any_categorical, "categorical attributes never enter candidates");

    // n_min skip: tiny table yields no candidates.
    SchemaView small;
    TableSchema st = t;
    st.row_count = 10;
    small.tables.push_back(st);
    const auto none = generate_candidates(wl, small, params);
    REQUIRE(none.empty(), "n_min skips small table");
}

// candidate.families: absent keeps the default families; a listed subset is
// parsed exactly; malformed lists are rejected with a path-keyed error.
void test_params_candidate_families()
{
    auto parse_with = [](const std::string& candidate_json, AdvisorParams& p)
    {
        const std::string path = write_temp("advisor_params_families.json",
            R"({
      "privacy": { "epsilon_total": 1.0, "delta_total": 1.0e-5, "select_fraction": 0.2 },
      "selection": { "clip_bound": 100.0 },
      "candidate": )" + candidate_json + R"(,
      "cost_model": { "c_pair": 1.0, "c_row": 1.0, "c_q": 1.0 },
      "physical": {
        "idx1": { "rows_per_bin": 256 },
        "idx2": { "hilbert_bits": 10 },
        "idx6": { "hilbert_bits": 6 }
      }
    })");
        std::string err;
        return parse_advisor_params(path, p, err);
    };

    AdvisorParams all;
    REQUIRE(parse_with(R"({ "n_min": 0 })", all), "families absent parses");
    REQUIRE(all.families.idx1 && all.families.idx2 && all.families.idx6,
            "families absent = every family");

    AdvisorParams one;
    REQUIRE(parse_with(R"({ "n_min": 0, "families": ["idx1"] })", one),
            "families [idx1] parses");
    REQUIRE(one.families.idx1 && !one.families.idx2 && !one.families.idx6,
            "families [idx1] keeps only idx1");

    AdvisorParams two;
    REQUIRE(parse_with(R"({ "n_min": 0, "families": ["idx6", "idx2"] })", two),
            "families [idx6, idx2] parses");
    REQUIRE(!two.families.idx1 && two.families.idx2 && two.families.idx6,
            "families order does not matter");

    REQUIRE(!all.families.flat, "families absent leaves flat off");
    AdvisorParams flat;
    REQUIRE(parse_with(R"({ "n_min": 0, "families": ["flat"] })", flat),
            "families [flat] parses");
    REQUIRE(flat.families.flat && !flat.families.idx1 && !flat.families.idx2
                && !flat.families.idx6,
            "families [flat] keeps only flat");

    AdvisorParams bad;
    REQUIRE(!parse_with(R"({ "n_min": 0, "families": [] })", bad),
            "empty families rejected");
    REQUIRE(!parse_with(R"({ "n_min": 0, "families": ["idx1", "idx1"] })", bad),
            "duplicate family rejected");
    REQUIRE(!parse_with(R"({ "n_min": 0, "families": ["idx3"] })", bad),
            "unknown family rejected");
    REQUIRE(!parse_with(R"({ "n_min": 0, "families": "idx1" })", bad),
            "non-array families rejected");
    REQUIRE(!parse_with(R"({ "n_min": 0, "families": [1] })", bad),
            "non-string family rejected");
}

// candidate.families filters generation and never drives it: for every
// non-empty subset S of the families, the generated list is exactly the default
// list restricted to S, in the same order (the order feeds RNM, so it is
// part of the result). Flat entries sit after the tree families and BEFORE the
// kind-1 IDX1 block, so the list without that block is an exact ordered prefix
// for every S.
void test_candidate_gen_families()
{
    auto ordered_col = [](const char* name)
    {
        ColumnInfo ci;
        ci.name = name;
        ci.is_ordered = true;
        ci.domain_min = 0;
        ci.domain_max = 1000;
        return ci;
    };
    SchemaView view;
    TableSchema orders;
    orders.name = "orders";
    orders.row_count = 100000;
    orders.columns = {ordered_col("orderdate"), ordered_col("shippriority"),
                     ordered_col("custkey")};
    view.tables.push_back(orders);
    TableSchema customer;
    customer.name = "customer";
    customer.row_count = 100000;
    customer.columns = {ordered_col("custkey"), ordered_col("nationkey")};
    view.tables.push_back(customer);

    auto pred = [](const std::string& tbl, const std::string& col)
    {
        BoundPredicate p;
        p.table = tbl;
        p.column = col;
        p.op = CompareOp::kEqual;
        p.typed_literal = BoundLiteral::make_int(1);
        return p;
    };
    Workload wl;
    {
        WorkloadQuery q;
        q.bound.valid = true;
        q.bound.table = "orders";
        q.bound.predicates = {pred("orders", "orderdate"), pred("orders", "shippriority")};
        q.weight = 0.5;
        wl.push_back(q);
    }
    {
        WorkloadQuery q;
        q.bound.valid = true;
        q.bound.table = "orders";
        BoundTableRef tt;
        tt.table = "orders";
        BoundTableRef ta;
        ta.table = "customer";
        q.bound.tables = {tt, ta};
        q.bound.predicates = {pred("orders", "orderdate"),
                              pred("customer", "nationkey")};
        BoundJoinEdge edge;
        edge.left.table = "orders";
        edge.left.column = "custkey";
        edge.right.table = "customer";
        edge.right.column = "custkey";
        q.bound.join_edges = {edge};
        q.weight = 0.5;
        wl.push_back(q);
    }

    AdvisorParams params;
    params.n_min = 1024;
    params.rows_per_bin = 256;
    params.hilbert_bits = 10;
    params.idx6_hilbert_bits = 6;
    const auto all = generate_candidates(wl, view, params);
    bool has1 = false;
    bool has2 = false;
    bool has6 = false;
    for (const auto& c : all)
    {
        has1 = has1 || c.is_idx1();
        has2 = has2 || c.is_idx2();
        has6 = has6 || c.is_idx6();
    }
    REQUIRE(has1 && has2 && has6, "precondition: fixture yields all three families");

    REQUIRE(!std::any_of(all.begin(), all.end(), [](const Candidate& c) { return c.is_flat(); }),
            "default generation has no flat candidate");

    // Flat candidates: one single-column index per indexable FILTER column of
    // each table, then one per JOIN key (a flat join-key index serves a
    // bucket join, mirroring the IDX1 join-key candidates), appended after
    // every other family in table/schema order.
    const std::vector<Candidate> flat_list = {
        Candidate{IndexType::kFlat, "customer", {"nationkey"}},
        Candidate{IndexType::kFlat, "orders", {"orderdate"}},
        Candidate{IndexType::kFlat, "orders", {"shippriority"}},
        Candidate{IndexType::kFlat, "customer", {"custkey"}},
        Candidate{IndexType::kFlat, "orders", {"custkey"}},
    };
    // Kind-1 block: shippriority is filtered only inside the two-column clause, so
    // it gets the one new IDX1; orderdate and nationkey already have theirs
    // (one-column clauses), so re-adding them is a no-op.
    const std::vector<Candidate> kind1_list = {
        Candidate{IndexType::kIdx1, "orders", {"shippriority"}},
    };
    auto same_cand = [](const Candidate& a, const Candidate& b)
    { return a.type == b.type && a.table == b.table && a.attrs == b.attrs; };
    REQUIRE(all.size() > kind1_list.size()
                && std::equal(kind1_list.begin(), kind1_list.end(),
                              all.end() - static_cast<std::ptrdiff_t>(kind1_list.size()),
                              same_cand),
            "default list ends with the kind-1 IDX1 block");
    const std::vector<Candidate> pre_kind1(
        all.begin(), all.end() - static_cast<std::ptrdiff_t>(
                                     std::min(kind1_list.size(), all.size())));
    for (int mask = 1; mask < 16; ++mask)
    {
        AdvisorParams sub = params;
        sub.families.idx1 = (mask & 1) != 0;
        sub.families.idx2 = (mask & 2) != 0;
        sub.families.idx6 = (mask & 4) != 0;
        sub.families.flat = (mask & 8) != 0;
        std::vector<Candidate> expected;
        for (const auto& c : pre_kind1)
        {
            if ((c.is_idx1() && sub.families.idx1) || (c.is_idx2() && sub.families.idx2)
                || (c.is_idx6() && sub.families.idx6))
            {
                expected.push_back(c);
            }
        }
        if (sub.families.flat)
        {
            expected.insert(expected.end(), flat_list.begin(), flat_list.end());
        }
        if (sub.families.idx1)
        {
            expected.insert(expected.end(), kind1_list.begin(), kind1_list.end());
        }
        const auto got = generate_candidates(wl, view, sub);
        bool same = got.size() == expected.size();
        for (size_t i = 0; same && i < got.size(); ++i)
        {
            same = got[i].type == expected[i].type && got[i].table == expected[i].table
                   && got[i].attrs == expected[i].attrs;
        }
        REQUIRE(same, "families subset " + std::to_string(mask)
                          + " = default list restricted, same order");
    }
}

// Aliased joins: predicate/join table qualifiers are binding identities
// (aliases) and must resolve to physical tables, and a join key must become its
// own single-column IDX1 instead of being merged into a filter clause.
void test_candidate_gen_joins_aliases()
{
    auto ordered_col = [](const char* name)
    {
        ColumnInfo ci;
        ci.name = name;
        ci.is_ordered = true;
        ci.domain_min = 0;
        ci.domain_max = 100000;
        return ci;
    };
    SchemaView view;
    {
        TableSchema customer;
        customer.name = "customer";
        customer.row_count = 100000;
        customer.columns = {ordered_col("custkey"), ordered_col("nationkey")};
        view.tables.push_back(customer);

        TableSchema orders;
        orders.name = "orders";
        orders.row_count = 100000;
        ColumnInfo status;
        status.name = "orderstatus";
        status.is_ordered = false;
        status.is_string = true;
        status.domain_min = 0;
        status.domain_max = 5;
        orders.columns = {ordered_col("custkey"), status};
        view.tables.push_back(orders);
    }

    AdvisorParams params;
    params.n_min = 1024;
    params.hilbert_bits = 10;
    params.idx6_hilbert_bits = 10;

    // FROM customer a JOIN orders b ON a.custkey = b.custkey
    // WHERE a.nationkey = 18 AND b.orderstatus = 'F'
    WorkloadQuery wq;
    wq.bound.valid = true;
    wq.bound.table = "a";
    BoundTableRef ta;
    ta.table = "customer";
    ta.alias = "a";
    BoundTableRef tb;
    tb.table = "orders";
    tb.alias = "b";
    wq.bound.tables = {ta, tb};

    auto pred = [](const std::string& tbl, const std::string& col)
    {
        BoundPredicate p;
        p.table = tbl;
        p.column = col;
        p.op = CompareOp::kEqual;
        p.typed_literal = BoundLiteral::make_int(1);
        return p;
    };
    wq.bound.predicates = {pred("a", "nationkey"), pred("b", "orderstatus")};

    BoundJoinEdge edge;
    edge.left.table = "a";
    edge.left.column = "custkey";
    edge.right.table = "b";
    edge.right.column = "custkey";
    wq.bound.join_edges = {edge};
    wq.weight = 1.0;

    Workload wl;
    wl.push_back(wq);
    const auto cands = generate_candidates(wl, view, params);

    auto has_idx1 = [&](const std::string& table, const std::string& col)
    {
        for (const auto& c : cands)
            if (c.is_idx1() && c.table == table && c.attrs.size() == 1
                && c.attrs[0] == col)
                return true;
        return false;
    };
    // Alias resolved: a.nationkey -> customer.nationkey filter -> IDX1.
    REQUIRE(has_idx1("customer", "nationkey"),
            "aliased filter resolves to the physical table");
    // Join keys become their own single-column IDX1 candidates.
    REQUIRE(has_idx1("customer", "custkey"), "join key -> own IDX1 (customer)");
    REQUIRE(has_idx1("orders", "custkey"), "join key -> own IDX1 (orders)");
    // The join key never enters a filter hilbert (IDX2); the only sanctioned
    // combination is the order-semantic IDX3 [join key, filter...] on tables
    // carrying BOTH pressures.
    bool idx2_mixed = false;
    bool categorical = false;
    bool idx6_customer = false;
    bool idx6_orders = false;
    for (const auto& c : cands)
    {
        if (c.is_idx2() && c.attrs.size() >= 2) idx2_mixed = true;
        if (c.is_idx6() && c.table == "customer"
            && c.attrs == std::vector<std::string>({"custkey",
                                                    "nationkey"}))
        {
            idx6_customer = true;
        }
        if (c.is_idx6() && c.table == "orders") idx6_orders = true;
        for (const auto& a : c.attrs)
            if (a == "orderstatus") categorical = true;
    }
    REQUIRE(!idx2_mixed, "join key not merged into a filter hilbert");
    REQUIRE(idx6_customer,
            "join+filter table yields IDX3 with the join key leading");
    REQUIRE(!idx6_orders, "categorical-only filter table yields no IDX3");
    REQUIRE(!categorical, "categorical predicate never enters candidates");
}

// Kind-1 candidates (the paper's first clause kind): one IDX1 per ADMISSIBLE
// filter column, appended after every other block (flat included). Admissible =
// a literal comparison other than '<>' that is a top-level AND conjunct
// (BETWEEN halves included) or sits inside a positive single-column OR unit.
// The fixture is bound from SQL so the OR / NOT / '<>' / BETWEEN /
// scalar-subquery shapes come from the real binder.
void test_candidate_gen_kind1()
{
    auto ordered_col = [](const char* name)
    {
        ColumnInfo ci;
        ci.name = name;
        ci.is_ordered = true;
        ci.domain_min = 0;
        ci.domain_max = 1000000; // span > kLexLeadEnumMaxBins: no filter-lex IDX3
        return ci;
    };
    SchemaView view;
    auto add_table = [&](const std::string& name, int64_t rows,
                         const std::vector<const char*>& cols)
    {
        TableSchema ts;
        ts.name = name;
        ts.row_count = rows;
        std::vector<std::pair<std::string, std::string>> fe;
        for (const char* c : cols)
        {
            ts.columns.push_back(ordered_col(c));
            fe.emplace_back(c, "int32");
        }
        view.tables.push_back(ts);
        SqlFrontend::instance().register_table(name, fe, "");
    };
    // k1s: single-table shapes (1M rows so a 10-column IDX2 fits the cell cap).
    add_table("k1s", 1000000,
              {"k1s_a", "k1s_b", "k1s_n", "k1s_ne", "k1s_or", "k1s_mix", "k1s_or2",
               "k1s_orne", "k1s_nor", "k1s_sq"});
    // k1f / k1d: a join query with a cross-table OR (TPC-H Q19 shape), a
    // single-column OR (TPC-H Q12 l_shipmode shape) and a BETWEEN.
    add_table("k1f", 100000, {"k1f_key", "k1f_c", "k1f_x", "k1f_or"});
    add_table("k1d", 100000, {"k1d_key", "k1d_y", "k1d_z"});

    Workload wl;
    auto add_query = [&wl](const std::string& sql)
    {
        BoundQuery q = SqlFrontend::instance().bind(sql);
        REQUIRE(q.valid, "kind-1 fixture query binds: " + sql + " (" + q.error + ")");
        wl.push_back(WorkloadQuery{std::move(q), 1.0 / 3.0});
    };
    // k1s_a, k1s_b: top-level conjuncts, but only inside a multi-column clause.
    // k1s_n: only under NOT. k1s_ne: only with '<>'. k1s_or: only inside a
    // positive single-column OR. k1s_mix: only inside a cross-column OR.
    // k1s_or2: a single-column OR whose arm is an AND on the same column.
    // k1s_orne: a single-column OR with a '<>' arm. k1s_nor: NOT(single-column
    // OR). k1s_sq: compared only against a scalar subquery.
    add_query("select count(*) from k1s where k1s_a >= 10 and k1s_b <= 20"
              " and not (k1s_n = 3) and k1s_ne <> 4 and (k1s_or = 1 or k1s_or = 2)"
              " and (k1s_mix = 1 or k1s_b = 2)"
              " and ((k1s_or2 >= 1 and k1s_or2 <= 3) or k1s_or2 = 9)"
              " and (k1s_orne = 1 or k1s_orne <> 2)"
              " and not (k1s_nor = 1 or k1s_nor = 2)"
              " and k1s_sq < (select sum(k1d_z) from k1d)");
    // k1f_x / k1d_y: only inside the cross-table OR. k1f_c: top-level.
    // k1f_or: single-column OR inside a join query. k1d_z: BETWEEN halves.
    add_query("select k1d_z, count(*) from k1f, k1d where k1f_key = k1d_key"
              " and (k1f_x = 1 or k1d_y = 2) and k1d_z between 5 and 9 and k1f_c = 3"
              " and (k1f_or = 1 or k1f_or = 2) group by k1d_z");
    // k1d_z also filtered alone: its IDX1 already exists, the kind-1 re-add is
    // a no-op.
    add_query("select count(*) from k1d where k1d_z = 4");
    if (wl.size() != 3) return;

    AdvisorParams params;
    params.n_min = 1024;
    params.rows_per_bin = 256;
    params.hilbert_bits = 10;
    params.idx6_hilbert_bits = 6;

    using IT = IndexType;
    // The list without the kind-1 block for this fixture, hand-derived from the
    // generation rules: per filter table (k1d, k1f, k1s) the clause candidates,
    // then the [join key] + clause IDX3 crossings; then the join-key IDX1s.
    // Must be an exact prefix.
    const std::vector<Candidate> base_list = {
        Candidate{IT::kIdx2, "k1d", {"k1d_y", "k1d_z"}},
        Candidate{IT::kIdx1, "k1d", {"k1d_z"}},
        Candidate{IT::kIdx6, "k1d", {"k1d_key", "k1d_y", "k1d_z"}},
        Candidate{IT::kIdx6, "k1d", {"k1d_key", "k1d_z"}},
        Candidate{IT::kIdx2, "k1f", {"k1f_c", "k1f_x", "k1f_or"}},
        Candidate{IT::kIdx6, "k1f", {"k1f_key", "k1f_c", "k1f_x", "k1f_or"}},
        Candidate{IT::kIdx2, "k1s",
                  {"k1s_a", "k1s_b", "k1s_n", "k1s_ne", "k1s_or", "k1s_mix", "k1s_or2",
                   "k1s_orne", "k1s_nor", "k1s_sq"}},
        Candidate{IT::kIdx1, "k1d", {"k1d_key"}},
        Candidate{IT::kIdx1, "k1f", {"k1f_key"}},
    };
    // The kind-1 block: admissible columns only, table then schema order.
    // k1d_z is admissible but its IDX1 is already in base_list.
    const std::vector<Candidate> kind1_block = {
        Candidate{IT::kIdx1, "k1f", {"k1f_c"}},
        Candidate{IT::kIdx1, "k1f", {"k1f_or"}},
        Candidate{IT::kIdx1, "k1s", {"k1s_a"}},
        Candidate{IT::kIdx1, "k1s", {"k1s_b"}},
        Candidate{IT::kIdx1, "k1s", {"k1s_or"}},
        Candidate{IT::kIdx1, "k1s", {"k1s_or2"}},
    };
    // Flat block (families include flat): every filter column of every clause
    // (NOT / '<>' / OR columns included, unlike in the kind-1 block), then
    // the join keys.
    const std::vector<Candidate> flat_block = {
        Candidate{IT::kFlat, "k1d", {"k1d_y"}},
        Candidate{IT::kFlat, "k1d", {"k1d_z"}},
        Candidate{IT::kFlat, "k1f", {"k1f_c"}},
        Candidate{IT::kFlat, "k1f", {"k1f_x"}},
        Candidate{IT::kFlat, "k1f", {"k1f_or"}},
        Candidate{IT::kFlat, "k1s", {"k1s_a"}},
        Candidate{IT::kFlat, "k1s", {"k1s_b"}},
        Candidate{IT::kFlat, "k1s", {"k1s_n"}},
        Candidate{IT::kFlat, "k1s", {"k1s_ne"}},
        Candidate{IT::kFlat, "k1s", {"k1s_or"}},
        Candidate{IT::kFlat, "k1s", {"k1s_mix"}},
        Candidate{IT::kFlat, "k1s", {"k1s_or2"}},
        Candidate{IT::kFlat, "k1s", {"k1s_orne"}},
        Candidate{IT::kFlat, "k1s", {"k1s_nor"}},
        Candidate{IT::kFlat, "k1s", {"k1s_sq"}},
        Candidate{IT::kFlat, "k1d", {"k1d_key"}},
        Candidate{IT::kFlat, "k1f", {"k1f_key"}},
    };
    auto same = [](const std::vector<Candidate>& a, const std::vector<Candidate>& b)
    {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i)
        {
            if (a[i].type != b[i].type || a[i].table != b[i].table
                || a[i].attrs != b[i].attrs)
            {
                return false;
            }
        }
        return true;
    };
    auto concat = [](std::vector<Candidate> a, const std::vector<Candidate>& b)
    {
        a.insert(a.end(), b.begin(), b.end());
        return a;
    };
    auto restrict_to = [](const std::vector<Candidate>& in, IT type)
    {
        std::vector<Candidate> out;
        for (const auto& c : in)
        {
            if (c.type == type) out.push_back(c);
        }
        return out;
    };
    auto has_idx1 = [](const std::vector<Candidate>& cands, const std::string& table,
                       const std::string& col)
    {
        return std::any_of(cands.begin(), cands.end(), [&](const Candidate& c)
                           { return c.is_idx1() && c.table == table
                                    && c.attrs == std::vector<std::string>{col}; });
    };

    // Default families (idx1, idx2, idx6).
    const auto got = generate_candidates(wl, view, params);
    REQUIRE(got.size() >= base_list.size()
                && same(std::vector<Candidate>(got.begin(),
                                               got.begin() + static_cast<std::ptrdiff_t>(
                                                                 base_list.size())),
                        base_list),
            "kind-1: the list without the block is an exact ordered prefix");
    REQUIRE(same(got, concat(base_list, kind1_block)),
            "kind-1: list = that prefix + kind-1 block, nothing else");

    // A column filtered only inside multi-column clauses gets its own IDX1.
    REQUIRE(has_idx1(got, "k1s", "k1s_a"), "kind-1: k1s_a (multi-column clause only) -> IDX1");
    REQUIRE(has_idx1(got, "k1s", "k1s_b"), "kind-1: k1s_b (multi-column clause only) -> IDX1");
    REQUIRE(has_idx1(got, "k1f", "k1f_c"), "kind-1: k1f_c (join query conjunct) -> IDX1");
    // Positive single-column OR (Q12 l_shipmode shape) admits, also inside a
    // join query and with an AND arm on the same column.
    REQUIRE(has_idx1(got, "k1s", "k1s_or"), "kind-1: single-column OR -> IDX1");
    REQUIRE(has_idx1(got, "k1f", "k1f_or"), "kind-1: single-column OR in a join query -> IDX1");
    REQUIRE(has_idx1(got, "k1s", "k1s_or2"), "kind-1: single-column OR with AND arm -> IDX1");
    // Not admissible: cross-table OR arm, cross-column OR arm, NOT, NOT(OR),
    // '<>', a '<>' arm, scalar-subquery comparison.
    REQUIRE(!has_idx1(got, "k1f", "k1f_x"), "kind-1: cross-table OR arm (k1f_x) -> no IDX1");
    REQUIRE(!has_idx1(got, "k1d", "k1d_y"), "kind-1: cross-table OR arm (k1d_y) -> no IDX1");
    REQUIRE(!has_idx1(got, "k1s", "k1s_mix"), "kind-1: cross-column OR arm -> no IDX1");
    REQUIRE(!has_idx1(got, "k1s", "k1s_n"), "kind-1: only under NOT -> no IDX1");
    REQUIRE(!has_idx1(got, "k1s", "k1s_nor"), "kind-1: NOT(single-column OR) -> no IDX1");
    REQUIRE(!has_idx1(got, "k1s", "k1s_ne"), "kind-1: only with '<>' -> no IDX1");
    REQUIRE(!has_idx1(got, "k1s", "k1s_orne"), "kind-1: OR with a '<>' arm -> no IDX1");
    REQUIRE(!has_idx1(got, "k1s", "k1s_sq"), "kind-1: scalar-subquery comparison -> no IDX1");
    // BETWEEN halves count as top-level conjuncts; k1d_z's IDX1 exists once.
    REQUIRE(std::count_if(got.begin(), got.end(), [](const Candidate& c)
                          { return c.is_idx1() && c.table == "k1d"
                                   && c.attrs == std::vector<std::string>{"k1d_z"}; }) == 1,
            "kind-1: an existing IDX1 is not offered twice");
    // The singletons never enter merges or crossings: every IDX2 / IDX3 is in
    // base_list, and no IDX2 holds a join key.
    for (size_t i = base_list.size(); i < got.size(); ++i)
    {
        REQUIRE(got[i].is_idx1() && got[i].attrs.size() == 1,
                "kind-1: the appended block holds single-column IDX1s only");
    }
    REQUIRE(std::none_of(got.begin(), got.end(), [](const Candidate& c)
                         { return c.is_idx2()
                                  && std::any_of(c.attrs.begin(), c.attrs.end(),
                                                 [](const std::string& a)
                                                 { return a == "k1f_key" || a == "k1d_key"; }); }),
            "kind-1: no IDX2 holds a join key");

    // families {idx1, idx2, idx6, flat}: the flat entries follow the tree
    // families; the kind-1 block follows them.
    AdvisorParams with_flat = params;
    with_flat.families.flat = true;
    REQUIRE(same(generate_candidates(wl, view, with_flat),
                 concat(concat(base_list, flat_block), kind1_block)),
            "kind-1: families {idx1,idx2,idx6,flat} = prefix + flat + kind-1");
    // families {idx1, flat}: same prefix property.
    AdvisorParams idx1_flat = with_flat;
    idx1_flat.families.idx2 = false;
    idx1_flat.families.idx6 = false;
    REQUIRE(same(generate_candidates(wl, view, idx1_flat),
                 concat(concat(restrict_to(base_list, IT::kIdx1), flat_block), kind1_block)),
            "kind-1: families {idx1,flat} keeps flat positions, kind-1 last");
    // Families without idx1 add nothing.
    AdvisorParams flat_only = params;
    flat_only.families.idx1 = false;
    flat_only.families.idx2 = false;
    flat_only.families.idx6 = false;
    flat_only.families.flat = true;
    REQUIRE(same(generate_candidates(wl, view, flat_only), flat_block),
            "kind-1: families [flat] adds nothing");
    AdvisorParams idx2_only = params;
    idx2_only.families.idx1 = false;
    idx2_only.families.idx6 = false;
    REQUIRE(same(generate_candidates(wl, view, idx2_only), restrict_to(base_list, IT::kIdx2)),
            "kind-1: families [idx2] (hilbert) adds nothing");
    AdvisorParams idx6_only = params;
    idx6_only.families.idx1 = false;
    idx6_only.families.idx2 = false;
    REQUIRE(same(generate_candidates(wl, view, idx6_only), restrict_to(base_list, IT::kIdx6)),
            "kind-1: families [idx6] adds nothing");
    // families [idx1] alone: base_list's IDX1s, then the kind-1 block.
    AdvisorParams idx1_only = idx2_only;
    idx1_only.families.idx1 = true;
    idx1_only.families.idx2 = false;
    REQUIRE(same(generate_candidates(wl, view, idx1_only),
                 concat(restrict_to(base_list, IT::kIdx1), kind1_block)),
            "kind-1: families [idx1] = prefix IDX1s + kind-1 block");
}

// Kind-1 admission rules not covered above, and the documented effect on R
// (candidate_gen.h): alias resolution, NOT inside a single-column OR unit, and
// a table whose FIRST candidate is a kind-1 IDX1.
void test_candidate_gen_kind1_alias_not_and_r()
{
    SchemaView view;
    auto add_table = [&](const std::string& name, const std::vector<const char*>& cols)
    {
        TableSchema ts;
        ts.name = name;
        ts.row_count = 100000;
        std::vector<std::pair<std::string, std::string>> fe;
        for (const char* c : cols)
        {
            ColumnInfo ci;
            ci.name = c;
            ci.is_ordered = true;
            ci.domain_min = 0;
            ci.domain_max = 1000000;
            ts.columns.push_back(ci);
            fe.emplace_back(c, "int32");
        }
        view.tables.push_back(ts);
        SqlFrontend::instance().register_table(name, fe, "");
    };
    add_table("k1a", {"k1a_p", "k1a_q"});
    add_table("k1n", {"k1n_x", "k1n_u"});
    add_table("k1r", {"k1r_a", "k1r_b"});

    auto bind_wl = [](const std::vector<std::string>& sqls)
    {
        Workload wl;
        for (const auto& sql : sqls)
        {
            BoundQuery q = SqlFrontend::instance().bind(sql);
            REQUIRE(q.valid, "kind-1 alias/not/R fixture binds: " + sql + " (" + q.error + ")");
            wl.push_back(WorkloadQuery{std::move(q), 1.0 / static_cast<double>(sqls.size())});
        }
        return wl;
    };
    auto has_idx1 = [](const std::vector<Candidate>& cands, const std::string& table,
                       const std::string& col)
    {
        return std::any_of(cands.begin(), cands.end(), [&](const Candidate& c)
                           { return c.is_idx1() && c.table == table
                                    && c.attrs == std::vector<std::string>{col}; });
    };
    auto tables_of = [](const std::vector<Candidate>& cands)
    {
        std::set<std::string> out;
        for (const auto& c : cands) out.insert(c.table);
        return out;
    };

    AdvisorParams params;
    params.n_min = 1024;
    params.rows_per_bin = 256;
    params.hilbert_bits = 10;
    params.idx6_hilbert_bits = 6;

    // (1) Alias: both columns sit only in a multi-column clause, written
    // through the alias t, so their IDX1s exist only if the kind-1 walk
    // resolves t -> k1a.
    {
        const auto got = generate_candidates(
            bind_wl({"select count(*) from k1a t where t.k1a_p >= 10 and t.k1a_q <= 20"}),
            view, params);
        REQUIRE(has_idx1(got, "k1a", "k1a_p"), "kind-1: aliased conjunct k1a_p -> IDX1");
        REQUIRE(has_idx1(got, "k1a", "k1a_q"), "kind-1: aliased conjunct k1a_q -> IDX1");
    }
    // (2) NOT inside a single-column OR unit makes the unit inadmissible;
    // the top-level atom on k1n_x in the same query still admits.
    {
        const auto got = generate_candidates(
            bind_wl({"select count(*) from k1n where k1n_x >= 5"
                     " and (k1n_u = 1 or not (k1n_u = 2 or k1n_u = 3))"}),
            view, params);
        REQUIRE(has_idx1(got, "k1n", "k1n_x"), "kind-1: top-level atom next to the unit -> IDX1");
        REQUIRE(!has_idx1(got, "k1n", "k1n_u"),
                "kind-1: (c = 1 OR NOT (c = 2 OR c = 3)) -> no IDX1 for c");
    }
    // (3) R: with families [idx1] a table whose only clause is multi-column
    // and that has no join key gets its first candidates from kind 1, so the
    // number R of tables with candidates is 2.
    {
        AdvisorParams idx1_only = params;
        idx1_only.families.idx2 = false;
        idx1_only.families.idx6 = false;
        idx1_only.families.flat = false;
        const auto got = generate_candidates(
            bind_wl({"select count(*) from k1a where k1a_p = 3",
                     "select count(*) from k1r where k1r_a >= 1 and k1r_b <= 2"}),
            view, idx1_only);
        const std::set<std::string> want_tables = {"k1a", "k1r"};
        REQUIRE(tables_of(got) == want_tables,
                "kind-1: families [idx1] -> a table with only a multi-column clause gets "
                "its first candidates (R 1 -> 2)");
        REQUIRE(got.size() == 3 && has_idx1(got, "k1a", "k1a_p") && has_idx1(got, "k1r", "k1r_a")
                    && has_idx1(got, "k1r", "k1r_b"),
                "kind-1: families [idx1] list = IDX1 k1a_p, then kind-1 IDX1 k1r_a, k1r_b");
        REQUIRE(got.size() == 3 && got[0].table == "k1a",
                "kind-1: the candidate outside the kind-1 block stays first (exact prefix)");
    }
}

void test_emit_roundtrip()
{
    SchemaView view;
    TableSchema t;
    t.name = "orders";
    t.row_count = 100000;
    for (const char* c : {"orderdate", "shippriority"})
    {
        ColumnInfo ci;
        ci.name = c;
        ci.is_ordered = true;
        ci.domain_min = 0;
        ci.domain_max = 1023;
        t.columns.push_back(ci);
    }
    view.tables.push_back(t);

    AdvisorParams params;
    params.eps_idx = 0.8;
    params.delta_total = 1e-5;
    params.rows_per_bin = 256;
    params.hilbert_bits = 10;
    params.idx6_hilbert_bits = 10;

    std::vector<Candidate> selected;
    selected.push_back(Candidate{IndexType::kIdx1, "orders", {"orderdate"}});
    selected.push_back(Candidate{IndexType::kIdx2, "orders", {"orderdate", "shippriority"}});
    // IDX3 with the join key (shippriority here) leading: deliberately NOT the
    // schema order, so the round trip proves the semantic order is preserved.
    selected.push_back(Candidate{IndexType::kIdx6, "orders", {"shippriority", "orderdate"}});

    IndexAdvisorConfig cfg;
    std::string err;
    REQUIRE(emit_config(selected, view, params, cfg, err), "emit ok");
    REQUIRE(cfg.entries.size() == 3, "three entries");
    REQUIRE(cfg.entries[0].kind == IndexKind::kDpRangeTree, "IDX1 -> dp_range_tree");
    REQUIRE(cfg.entries[1].kind == IndexKind::kHilbert, "IDX2 -> hilbert");
    REQUIRE(cfg.entries[1].ordered_columns.size() == 2, "hilbert ordered cols");
    REQUIRE(cfg.entries[2].kind == IndexKind::kLexComposite,
            "IDX3 -> lex_composite");
    REQUIRE(cfg.entries[2].ordered_columns
            == std::vector<std::string>({"shippriority", "orderdate"}),
            "IDX3 keeps the leading join key first");

    const std::string path = "advisor_emit_test.json";
    REQUIRE(write_config(cfg, path, err), "write ok");

    IndexAdvisorConfig parsed;
    REQUIRE(parse_index_advisor_config(path, parsed, err),
            "emitted config re-parses: " + err);
    REQUIRE(parsed.entries.size() == 3, "round-trip entry count");
    REQUIRE(parsed.entries[0].kind == IndexKind::kDpRangeTree, "round-trip IDX1 kind");
    REQUIRE(parsed.entries[1].kind == IndexKind::kHilbert, "round-trip IDX2 kind");
    REQUIRE(parsed.entries[2].kind == IndexKind::kLexComposite,
            "round-trip IDX3 kind");
    REQUIRE(parsed.entries[2].ordered_columns
            == std::vector<std::string>({"shippriority", "orderdate"}),
            "round-trip IDX3 column order");
}

// The advisor must never emit a hilbert layout privdex_mkindex would reject:
// grid bits adapt to the builder cell cap.
void test_idx2_builder_caps()
{
    TableSchema t;
    t.name = "wide";
    t.row_count = 100000;
    for (const char* c : {"a", "b", "c", "d"})
    {
        ColumnInfo ci;
        ci.name = c;
        ci.is_ordered = true;
        ci.domain_min = 0;
        ci.domain_max = 1023;
        t.columns.push_back(ci);
    }
    AdvisorParams params;
    params.eps_idx = 0.8;
    params.delta_total = 1e-5;
    params.rows_per_bin = 256;
    params.hilbert_bits = 10;

    // The table size caps the grid: cells <= idx1_block_count(100000, 256) = 391,
    // so total_bits = 8 (2^8 <= 391 < 2^9) and each dimension gets floor(8/d):
    // about rows_per_bin rows per cell, as in IDX1.
    REQUIRE(idx2_physically_feasible({"a", "b", "c", "d"}, t, params,
                                     IndexType::kIdx2),
            "4 ordered dims feasible via bits adaptation");
    SchemaView view;
    view.tables.push_back(t);
    std::vector<Candidate> sel = {
        Candidate{IndexType::kIdx2, "wide", {"a", "b", "c", "d"}}};
    IndexAdvisorConfig cfg;
    std::string err;
    REQUIRE(emit_config(sel, view, params, cfg, err), "emit 4-dim hilbert ok");
    // d=4 -> bits_eff = 8/4 = 2 -> bin width ceil(1024/4) = 256 per dimension.
    REQUIRE(cfg.entries[0].ordered_bin_widths == std::vector<int64_t>(4, 256),
            "bin widths derived from table-capped bits");

    // d=3 -> bits_eff = floor(8/3) = 2.
    REQUIRE(idx2_effective_bits({"a", "b", "c"}, t, params,
                                IndexType::kIdx2) == 2,
            "table size, not hilbert_bits, caps the grid");
}

/// Redirects std::cerr into a buffer for its lifetime and restores it on every
/// exit path (selection prints one round_scale line per round).
class CerrCapture
{
public:
    CerrCapture() : old_(std::cerr.rdbuf(buf_.rdbuf())) {}
    ~CerrCapture() { std::cerr.rdbuf(old_); }
    CerrCapture(const CerrCapture&) = delete;
    CerrCapture& operator=(const CerrCapture&) = delete;
    [[nodiscard]] std::string text() const { return buf_.str(); }

private:
    std::ostringstream buf_;
    std::streambuf* old_;
};

void test_private_select()
{
    // Three candidates: two on table A, one on table B. Gain favors A2 and B1.
    std::vector<Candidate> cands = {
        Candidate{IndexType::kIdx1, "A", {"a1"}},
        Candidate{IndexType::kIdx2, "A", {"a1", "a2"}},
        Candidate{IndexType::kIdx1, "B", {"b1"}},
    };
    auto gain = [](const Candidate& c, const Design&) -> double
    {
        if (c.table == "A" && c.attrs.size() == 2) return 50.0;
        if (c.table == "A") return 10.0;
        return 30.0; // B
    };

    SelectionConfig cfg{0.2, 100.0, 100.0};
    // Per-round bound below the floor: the noise scales exactly as Delta = 100.
    const RoundDeltaFn below_floor = [](const Design&, const std::vector<const Candidate*>&)
    { return 10.0; };
    std::vector<Candidate> sel1;
    std::vector<Candidate> sel2;
    {
        const CerrCapture quiet; // round_scale lines
        dp::seed_dp_sampler(12345);
        sel1 = run_private_selection(cands, cfg, gain, below_floor);
        dp::seed_dp_sampler(12345);
        sel2 = run_private_selection(cands, cfg, gain, below_floor);
    }

    // R == number of distinct tables == 2.
    REQUIRE(sel1.size() == 2, "R rounds = distinct tables");
    // One slot per table.
    std::set<std::string> tables;
    for (const auto& c : sel1) tables.insert(c.table);
    REQUIRE(tables.size() == sel1.size(), "one index per table");
    REQUIRE(tables.count("A") && tables.count("B"), "both tables filled");

    // Deterministic under a fixed seed.
    REQUIRE(sel1.size() == sel2.size(), "fixed seed determinism size");
    bool same = true;
    for (size_t i = 0; i < sel1.size(); ++i)
    {
        if (sel1[i].table != sel2[i].table || sel1[i].attrs != sel2[i].attrs)
            same = false;
    }
    REQUIRE(same, "fixed seed determinism content");

    // --report-round-gaps reads the scores only: same seed, same design, and
    // one line per round with the noise-free top two (A2 50 vs B1 30 first).
    SelectionConfig report = cfg;
    report.report_round_gaps = true;
    std::ostringstream captured;
    std::streambuf* old_err = std::cerr.rdbuf(captured.rdbuf());
    dp::seed_dp_sampler(12345);
    const auto sel3 = run_private_selection(cands, report, gain, below_floor);
    std::cerr.rdbuf(old_err);
    bool same3 = sel3.size() == sel1.size();
    for (size_t i = 0; same3 && i < sel1.size(); ++i)
    {
        same3 = sel1[i].table == sel3[i].table && sel1[i].attrs == sel3[i].attrs;
    }
    REQUIRE(same3, "report_round_gaps leaves the selected design unchanged");
    const std::string text = captured.str();
    size_t lines = 0;
    for (size_t pos = 0; (pos = text.find("round_gap round=", pos)) != std::string::npos; ++pos)
    {
        ++lines;
    }
    REQUIRE(lines == sel1.size(), "one round_gap line per round");
    REQUIRE(text.find("round=1 of=2 feasible=3 b=2000 top1=IDX2:A(a1,a2) u1=50 "
                      "top2=IDX1:B(b1) u2=30 gap=20 gap_over_b=0.01") != std::string::npos,
            "round 1 reports the noise-free top two, gap and b = 2 Delta / eps_r");
}

// Each round scales its noise by max(floor, Delta_r(S)). A floor that binds
// reproduces the fixed-scale run bit for bit (same design, same Laplace stream
// position); a larger per-round bound scales that round only; the bound sees
// exactly the released prefix and the feasible pool that realized_rounds
// rebuilds; a missing or malformed bound is fatal.
void test_private_select_round_floor()
{
    std::vector<Candidate> cands = {
        Candidate{IndexType::kIdx1, "A", {"a1"}},
        Candidate{IndexType::kIdx2, "A", {"a1", "a2"}},
        Candidate{IndexType::kIdx1, "B", {"b1"}},
    };
    const GainFn gain = [](const Candidate& c, const Design& d) -> double
    {
        if (c.table == "A" && c.attrs.size() == 2) return 50.0;
        if (c.table == "A") return 10.0;
        return 30.0 + static_cast<double>(d.size());
    };
    auto same_design = [](const std::vector<Candidate>& x, const std::vector<Candidate>& y)
    {
        if (x.size() != y.size()) return false;
        for (size_t i = 0; i < x.size(); ++i)
        {
            if (x[i].table != y[i].table || x[i].type != y[i].type || x[i].attrs != y[i].attrs)
            {
                return false;
            }
        }
        return true;
    };
    // One selection run, then the next draw of the stream: equal next draws
    // mean the run consumed the stream identically.
    struct Run
    {
        std::vector<Candidate> selected;
        double next_draw = 0.0;
        std::string log;
    };
    auto run = [&](const SelectionConfig& cfg, const RoundDeltaFn& bound, uint64_t seed)
    {
        Run r;
        const CerrCapture captured;
        dp::seed_dp_sampler(seed);
        r.selected = run_private_selection(cands, cfg, gain, bound);
        r.next_draw = dp::sample_laplace(1.0);
        r.log = captured.text();
        return r;
    };
    SelectionConfig fixed{0.2, 100.0, 100.0};
    fixed.fixed_scale = true;
    SelectionConfig mpp{0.2, 100.0, 100.0};
    const RoundDeltaFn below = [](const Design&, const std::vector<const Candidate*>&)
    { return 9.99; };
    const RoundDeltaFn equal = [](const Design&, const std::vector<const Candidate*>&)
    { return 100.0; };
    const RoundDeltaFn above = [](const Design&, const std::vector<const Candidate*>&)
    { return 300.0; };

    bool floor_same = true;
    bool above_same = true;
    for (uint64_t seed = 1; seed <= 64; ++seed)
    {
        const Run ref = run(fixed, nullptr, seed);
        for (const RoundDeltaFn* b : {&below, &equal})
        {
            const Run m = run(mpp, *b, seed);
            floor_same = floor_same && same_design(m.selected, ref.selected)
                         && m.next_draw == ref.next_draw;
        }
        SelectionConfig fixed300 = fixed;
        fixed300.gain_sensitivity = 300.0;
        const Run ref300 = run(fixed300, nullptr, seed);
        const Run m300 = run(mpp, above, seed);
        above_same = above_same && same_design(m300.selected, ref300.selected)
                     && m300.next_draw == ref300.next_draw;
    }
    REQUIRE(floor_same, "round scale: a binding floor reproduces the fixed-scale run (64 seeds)");
    REQUIRE(above_same, "round scale: Delta_r above the floor = a fixed run at Delta_r (64 seeds)");

    // Round 2 only exceeds the floor: eps_r = 0.1, b_1 = 2000, b_2 = 6000.
    const RoundDeltaFn round2 = [](const Design& s, const std::vector<const Candidate*>&)
    { return s.empty() ? 10.0 : 300.0; };
    const Run r2 = run(mpp, round2, 7);
    REQUIRE(r2.log.find("round_scale round=1 of=2 feasible=3 delta_r=10 floor=100 "
                        "scale_from=floor b=2000\n") != std::string::npos,
            "round scale: round 1 scales from the floor");
    REQUIRE(r2.log.find("round_scale round=2 of=2 feasible=") != std::string::npos
                && r2.log.find("delta_r=300 floor=100 scale_from=round b=6000\n")
                       != std::string::npos,
            "round scale: round 2 scales from its own bound");
    const Run rf = run(fixed, nullptr, 7);
    REQUIRE(rf.log.find("delta_r=fixed floor=100 scale_from=fixed b=2000\n")
                != std::string::npos,
            "fixed_scale: the log says the scale is fixed");

    // The bound sees the released prefix and the feasible pool in candidate
    // order -- the inputs realized_rounds rebuilds for the audit of a run.
    std::vector<std::pair<Design, std::vector<const Candidate*>>> calls;
    const RoundDeltaFn record = [&calls](const Design& s, const std::vector<const Candidate*>& pool)
    {
        calls.emplace_back(s, pool);
        return 0.0;
    };
    const Run rec = run(mpp, record, 11);
    std::vector<const Candidate*> order;
    for (const Candidate& w : rec.selected)
    {
        for (const Candidate& c : cands)
        {
            if (c.table == w.table && c.type == w.type && c.attrs == w.attrs) order.push_back(&c);
        }
    }
    const std::vector<RoundDeltaInput> realized = realized_rounds(cands, order);
    bool inputs_match = order.size() == 2 && calls.size() == realized.size();
    for (size_t k = 0; inputs_match && k < calls.size(); ++k)
    {
        inputs_match = calls[k].first == realized[k].prefix && calls[k].second == realized[k].pool;
    }
    REQUIRE(inputs_match, "round scale: per-round bound inputs equal realized_rounds");

    // fixed_scale computes no bound.
    size_t bound_calls = 0;
    const RoundDeltaFn counting =
        [&bound_calls](const Design&, const std::vector<const Candidate*>&)
    {
        ++bound_calls;
        return 1e9;
    };
    const Run fx = run(fixed, counting, 3);
    REQUIRE(bound_calls == 0 && same_design(fx.selected, run(fixed, nullptr, 3).selected),
            "fixed_scale: the per-round bound is never called");

    // Fatal cases: no bound without fixed_scale, a non-finite or negative bound.
    auto throws = [&](const RoundDeltaFn& bound, bool want_invalid)
    {
        const CerrCapture quiet;
        bool ok = false;
        try
        {
            dp::seed_dp_sampler(5);
            (void)run_private_selection(cands, mpp, gain, bound);
        }
        catch (const std::invalid_argument&)
        {
            ok = want_invalid;
        }
        catch (const std::logic_error&)
        {
            ok = !want_invalid;
        }
        return ok;
    };
    REQUIRE(throws(nullptr, true), "round scale: a missing bound throws invalid_argument");
    REQUIRE(throws([](const Design&, const std::vector<const Candidate*>&)
                   { return std::numeric_limits<double>::quiet_NaN(); },
                   false),
            "round scale: a NaN bound throws logic_error");
    REQUIRE(throws([](const Design&, const std::vector<const Candidate*>&) { return -1.0; },
                   false),
            "round scale: a negative bound throws logic_error");
}

// Planner-aligned what-if: a candidate that serves a query's filter earns a
// positive gain; a candidate the engine cannot use (no predicate on its
// columns) earns none. Both scores come from lowering the real plan.
void test_whatif_planner_alignment()
{
    // One table, two int columns: `a` is filtered, `b` never is.
    SqlFrontend::instance().register_table(
        "wt", {{"a", "int32"}, {"b", "int32"}, {"m", "int32"}}, "fact");

    SchemaView view;
    TableSchema ts;
    ts.name = "wt";
    ts.row_count = 4096;
    for (const char* c : {"a", "b", "m"})
    {
        ColumnInfo ci;
        ci.name = c;
        ci.is_ordered = true;
        ci.domain_min = 0;
        ci.domain_max = 4095;
        ts.columns.push_back(ci);
    }
    view.tables.push_back(ts);

    DataStats stats;
    DataStats::Table t;
    t.row_count = 4096;
    std::vector<int64_t> a(4096), b(4096), m(4096);
    for (int64_t i = 0; i < 4096; ++i)
    {
        a[static_cast<size_t>(i)] = i;
        b[static_cast<size_t>(i)] = 4095 - i;
        m[static_cast<size_t>(i)] = i % 7;
    }
    t.columns["a"] = a;
    t.columns["b"] = b;
    t.columns["m"] = m;
    stats.tables.emplace("wt", std::move(t));

    AdvisorParams params;
    params.eps_idx = 0.8;
    params.delta_total = 1e-5;
    params.rows_per_bin = 256;
    params.hilbert_bits = 10;
    params.c_pair = 1.0;
    params.c_row = 1.0;
    params.c_q = 1.0;
    params.clip_bound = 1e9;

    Workload wl;
    BoundQuery q = SqlFrontend::instance().bind(
        "select sum(m) from wt where a < 64");
    REQUIRE(q.valid, "what-if fixture query binds");
    wl.push_back(WorkloadQuery{std::move(q), 1.0});

    WhatIf whatif(wl, view, stats, params);
    const Design empty;

    Candidate on_a{IndexType::kIdx1, "wt", {"a"}};
    Candidate on_b{IndexType::kIdx1, "wt", {"b"}};
    const double gain_a = whatif.gain(on_a, empty);
    const double gain_b = whatif.gain(on_b, empty);
    REQUIRE(gain_a > 0.0, "index on filtered column earns gain");
    REQUIRE(gain_b == 0.0, "index the engine cannot use earns zero gain");
    REQUIRE(gain_a > gain_b, "aligned ranking prefers the usable index");
}

// The what-if index grid is anchored on the declared domain: moving the extremal
// row leaves every bin in place and changes a probe window by at most one row. A
// missing declared domain is an error.
void test_whatif_declared_domain_anchor()
{
    TableSchema ts;
    ts.name = "anch";
    ts.row_count = 1000;
    {
        ColumnInfo ci;
        ci.name = "v";
        ci.is_ordered = true;
        ci.domain_min = 0;
        ci.domain_max = 9999;
        ts.columns.push_back(ci);
    }

    DataStats::Table data;
    data.row_count = 1000;
    std::vector<int64_t> v(1000);
    for (size_t i = 0; i < v.size(); ++i)
    {
        v[i] = 37 + static_cast<int64_t>(i) * 7; // observed min 37 != declared 0
    }
    data.columns["v"] = v;

    AdvisorParams params;
    params.eps_idx = 0.8;
    params.delta_total = 1e-5;
    params.rows_per_bin = 100;
    params.hilbert_bits = 10;

    Candidate cand{IndexType::kIdx1, "anch", {"v"}};
    AuxEntry aux_d;
    std::string err;
    REQUIRE(make_hypothetical_aux(cand, ts, data, params, aux_d, err),
            "declared-domain aux builds");
    const auto* dd = std::get_if<DpRangeTreeDescriptor>(&aux_d.descriptor);
    REQUIRE(dd != nullptr, "dp_range_tree descriptor present");
    REQUIRE(dd->domain_min == 0,
            "grid anchored on the declared domain, not the observed min");

    // Neighbour: the extremal row's value moves. The grid must not move, and
    // a fixed probe window may change by at most one row.
    DataStats::Table data_n = data;
    data_n.columns["v"][0] = 5000; // was 37, the observed minimum
    AuxEntry aux_n;
    REQUIRE(make_hypothetical_aux(cand, ts, data_n, params, aux_n, err),
            "neighbour aux builds");
    const auto* dn = std::get_if<DpRangeTreeDescriptor>(&aux_n.descriptor);
    REQUIRE(dn != nullptr, "neighbour descriptor present");
    REQUIRE(dn->domain_min == dd->domain_min && dn->bin_width == dd->bin_width
                && dn->num_bins == dd->num_bins,
            "grid geometry is data-independent");

    const auto wd = probe_dp_range_tree_range(*dd, 1000, 6000);
    const auto wn = probe_dp_range_tree_range(*dn, 1000, 6000);
    REQUIRE(wd.size() == 1 && wn.size() == 1, "range probe yields one window");
    REQUIRE(std::llabs(wd[0].second - wn[0].second) <= 1,
            "one-row change moves the window by at most one");

    // Missing declared domain is a hard error, never an observed fallback.
    TableSchema ts_bad = ts;
    ts_bad.columns[0].domain_min = 0;
    ts_bad.columns[0].domain_max = -1;
    AuxEntry aux_bad;
    REQUIRE(!make_hypothetical_aux(cand, ts_bad, data, params, aux_bad, err),
            "unknown declared domain is a hard error");
}

// Expectation-mode (what-if) probes price the unclamped prefix difference, so a
// window's size depends on the count of its own bins only.
void test_whatif_probe_unclamped_locality()
{
    TableSchema ts;
    ts.name = "loc";
    ts.row_count = 1000;
    {
        ColumnInfo ci;
        ci.name = "v";
        ci.is_ordered = true;
        ci.domain_min = 0;
        ci.domain_max = 9999;
        ts.columns.push_back(ci);
    }

    // One lone row far below the data mass keeps the expected lower prefix
    // of any high window negative, so a payload clamp would bind.
    DataStats::Table data;
    data.row_count = 1000;
    std::vector<int64_t> v(1000);
    v[0] = 100;
    for (size_t i = 1; i < v.size(); ++i)
    {
        v[i] = 8000 + (static_cast<int64_t>(i) * 37) % 2000;
    }
    data.columns["v"] = v;

    AdvisorParams params;
    params.eps_idx = 0.8;
    params.delta_total = 1e-5;
    params.rows_per_bin = 100; // 10 bins of width 1000 over [0, 9999]
    params.hilbert_bits = 10;

    Candidate cand{IndexType::kIdx1, "loc", {"v"}};
    AuxEntry aux_d;
    std::string err;
    REQUIRE(make_hypothetical_aux(cand, ts, data, params, aux_d, err),
            "what-if aux builds");
    const auto* dd = std::get_if<DpRangeTreeDescriptor>(&aux_d.descriptor);
    REQUIRE(dd != nullptr, "dp_range_tree descriptor present");
    REQUIRE(dd->expectation_mode,
            "hypothetical descriptor carries expectation_mode");

    const auto probe = [](const DpRangeTreeDescriptor& d)
    {
        const auto ws = probe_dp_range_tree_range(d, 8000, 8999);
        int64_t total = 0;
        for (const auto& [off, size] : ws)
        {
            (void)off;
            total += size;
        }
        return total;
    };
    const int64_t size_d = probe(*dd);

    // Neighbour 1: the lone low row jumps over the window (bin 0 -> bin 9).
    // Outside the probed bins on both sides, so the priced size must not
    // move.
    DataStats::Table data_out = data;
    data_out.columns["v"][0] = 9999;
    AuxEntry aux_out;
    REQUIRE(make_hypothetical_aux(cand, ts, data_out, params, aux_out, err),
            "out-of-window neighbour aux builds");
    const auto* dn = std::get_if<DpRangeTreeDescriptor>(&aux_out.descriptor);
    REQUIRE(dn != nullptr, "neighbour descriptor present");
    REQUIRE(probe(*dn) == size_d,
            "row outside the probed bins never moves the priced window");

    // Neighbour 2: a window row leaves (bin 8 -> bin 0); the priced size
    // must move by exactly one row.
    DataStats::Table data_in = data;
    data_in.columns["v"][1] = 100; // was 8037, inside [8000, 8999]
    AuxEntry aux_in;
    REQUIRE(make_hypothetical_aux(cand, ts, data_in, params, aux_in, err),
            "in-window neighbour aux builds");
    const auto* di = std::get_if<DpRangeTreeDescriptor>(&aux_in.descriptor);
    REQUIRE(di != nullptr, "in-window descriptor present");
    REQUIRE(size_d - probe(*di) == 1,
            "row leaving the probed bins moves the priced window by one");

    // Same invariant on the lex/hilbert probe (bucket-join windows): pinned
    // geometry, leading column constrained -> one contiguous key interval.
    HilbertBuilderInput hin;
    hin.linearization = HilbertLinearization::kLex;
    hin.epsilon = 0.8;
    hin.delta = 1e-5;
    hin.deterministic_expectation = true;
    std::vector<int64_t> u(1000);
    for (size_t i = 0; i < u.size(); ++i)
    {
        u[i] = (static_cast<int64_t>(i) * 7) % 10000;
    }
    hin.ordered_values = {v, u};
    hin.ordered_domain_min = {0, 0};
    hin.ordered_domain_max = {9999, 9999};
    hin.ordered_bin_widths = {625, 625}; // 16 bins per dim, bits = 4

    const auto lex_size = [&](const std::vector<std::vector<int64_t>>& cols)
    {
        HilbertBuilderInput in = hin;
        in.ordered_values = cols;
        HilbertBuilderOutput built;
        std::string berr;
        REQUIRE(build_hilbert(in, {"v", "u"}, built, berr), "lex aux builds");
        REQUIRE(built.descriptor.expectation_mode,
                "lex descriptor carries expectation_mode");
        std::vector<HilbertColumnRange> ranges(2);
        ranges[0] = HilbertColumnRange{true, 8000, 8999}; // bins 12..14
        const auto ws = probe_hilbert(built.descriptor, ranges, ScanPlannerPolicy::kEndpoint);
        int64_t total = 0;
        for (const auto& [off, size] : ws)
        {
            (void)off;
            total += size;
        }
        return total;
    };
    const int64_t lex_d = lex_size({v, u});
    std::vector<int64_t> v_out = v;
    v_out[0] = 9500; // bin 0 -> bin 15, over the probed bins 12..14
    REQUIRE(lex_size({v_out, u}) == lex_d,
            "lex: row outside the probed bins never moves the priced windows");
    std::vector<int64_t> v_in = v;
    v_in[1] = 100; // leaves the probed box
    REQUIRE(lex_d - lex_size({v_in, u}) == 1,
            "lex: row leaving the probed bins moves the priced windows by one");
}

// Expectation-mode hilbert windows with a negative expected offset are priced at
// their full size. Here the windows for k = 1 add up to more rows than the table,
// so the plan keeps the scan and the gain is 0; the 1-D tree on k has a positive
// gain.
void test_whatif_negative_offset_window_priced()
{
    SqlFrontend::instance().register_table(
        "negloc", {{"v", "int32"}, {"k", "int32"}, {"m", "int32"}}, "fact");

    SchemaView view;
    TableSchema ts;
    ts.name = "negloc";
    ts.row_count = 1000;
    for (const char* c : {"v", "k", "m"})
    {
        ColumnInfo ci;
        ci.name = c;
        ci.is_ordered = true;
        ci.domain_min = 0;
        ci.domain_max = (std::string(c) == "k") ? 4 : 9999;
        ts.columns.push_back(ci);
    }
    view.tables.push_back(ts);

    DataStats stats;
    DataStats::Table data;
    data.row_count = 1000;
    std::vector<int64_t> v(1000), k(1000), m(1000);
    for (size_t i = 0; i < v.size(); ++i)
    {
        v[i] = (static_cast<int64_t>(i) * 7) % 10000;
        k[i] = static_cast<int64_t>(i) % 5;
        m[i] = static_cast<int64_t>(i) % 3;
    }
    data.columns["v"] = v;
    data.columns["k"] = k;
    data.columns["m"] = m;
    stats.tables.emplace("negloc", data);

    AdvisorParams params;
    params.eps_idx = 8.0;
    params.delta_total = 1e-5;
    // rows_per_bin = 1 allows the finest grid, about one row per cell
    // (idx2_effective_bits caps the cells by the table size).
    params.rows_per_bin = 1;
    params.hilbert_bits = 10;
    params.c_pair = 1.0;
    params.c_row = 1.0;
    params.c_q = 1.0;
    params.clip_bound = 1e9;

    // Fixture preconditions on the raw hilbert probe: at least one window
    // starts at a negative expected offset, and the total exceeds the table, so
    // the cost gate must reject.
    Candidate hilbert_cand{IndexType::kIdx2, "negloc", {"v", "k"}};
    AuxEntry aux;
    std::string err;
    REQUIRE(make_hypothetical_aux(hilbert_cand, ts, data, params, aux, err),
            "negloc hilbert hypothetical builds");
    const auto* hd = std::get_if<HilbertDescriptor>(&aux.descriptor);
    REQUIRE(hd != nullptr, "negloc hilbert descriptor present");
    std::vector<HilbertColumnRange> ranges(2);
    ranges[1] = HilbertColumnRange{true, 1, 1}; // k = 1, v unconstrained
    const auto raw = probe_hilbert(*hd, ranges, ScanPlannerPolicy::kSnap);
    REQUIRE(!raw.empty(), "negloc raw hilbert probe returns windows");
    int64_t raw_total = 0;
    bool any_negative_offset = false;
    for (const auto& [off, size] : raw)
    {
        raw_total += size;
        any_negative_offset = any_negative_offset || off < 0;
    }
    REQUIRE(any_negative_offset,
            "fixture: a window starts at a negative expected offset");
    REQUIRE(raw_total >= ts.row_count,
            "fixture: window total reaches the cost-gate threshold");

    Workload wl;
    BoundQuery q = SqlFrontend::instance().bind(
        "select sum(m) from negloc where k = 1");
    REQUIRE(q.valid, "negloc query binds");
    wl.push_back(WorkloadQuery{std::move(q), 1.0});

    WhatIf whatif(wl, view, stats, params);
    const Design empty;
    const double hilbert_gain = whatif.gain(hilbert_cand, empty);
    REQUIRE(hilbert_gain == 0.0,
            "gate-rejected hilbert earns zero gain");

    Candidate tree_cand{IndexType::kIdx1, "negloc", {"k"}};
    const double tree_gain = whatif.gain(tree_cand, empty);
    REQUIRE(tree_gain > 0.0, "the 1-D tree earns a positive gain");
    REQUIRE(tree_gain > hilbert_gain,
            "selection prefers the 1-D tree");
}

// Bucketed-join pricing falls out of the planner alignment: a join-key IDX1
// earns nothing alone (the engine cannot bucket one side), but once the
// design holds the other side's join-key index, the what-if's lowering takes
// the bucket path and the marginal gain turns positive.
void test_whatif_join_key_bucket_gain()
{
    SqlFrontend::instance().register_table(
        "bwd", {{"id", "int32"}, {"cat", "int32"}}, "dimension");
    SqlFrontend::instance().register_table(
        "bwf", {{"did", "int32"}, {"val", "int32"}}, "fact");

    // Sizes and eps_idx are chosen so that the bucket plan is the cheaper one and
    // the gate passes deterministically.
    constexpr int64_t kDimRows = 16384;
    constexpr int64_t kFactRows = 65536;

    SchemaView view;
    {
        TableSchema d;
        d.name = "bwd";
        d.row_count = kDimRows;
        ColumnInfo id{"id"};
        id.domain_min = 0;
        id.domain_max = kDimRows - 1;
        id.is_primary_key = true;
        ColumnInfo cat{"cat"};
        cat.domain_min = 0;
        cat.domain_max = 3;
        d.columns = {id, cat};
        view.tables.push_back(std::move(d));

        TableSchema f;
        f.name = "bwf";
        f.row_count = kFactRows;
        ColumnInfo did{"did"};
        did.domain_min = 0;
        did.domain_max = kDimRows - 1;
        ColumnInfo val{"val"};
        val.domain_min = 0;
        val.domain_max = 1 << 20;
        f.columns = {did, val};
        view.tables.push_back(std::move(f));
    }

    DataStats stats;
    {
        DataStats::Table d;
        d.row_count = kDimRows;
        std::vector<int64_t> id(kDimRows), cat(kDimRows);
        for (int64_t i = 0; i < kDimRows; ++i)
        {
            id[static_cast<size_t>(i)] = i;
            cat[static_cast<size_t>(i)] = i % 4;
        }
        d.columns["id"] = id;
        d.columns["cat"] = cat;
        stats.tables.emplace("bwd", std::move(d));

        DataStats::Table f;
        f.row_count = kFactRows;
        std::vector<int64_t> did(kFactRows), val(kFactRows);
        for (int64_t i = 0; i < kFactRows; ++i)
        {
            did[static_cast<size_t>(i)] = i % kDimRows;
            val[static_cast<size_t>(i)] = i;
        }
        f.columns["did"] = did;
        f.columns["val"] = val;
        stats.tables.emplace("bwf", std::move(f));
    }

    AdvisorParams params;
    params.eps_idx = 500.0; // near-exact trees; see fixture note above
    params.delta_total = 1e-5;
    params.rows_per_bin = 256;
    params.hilbert_bits = 10;
    params.idx6_hilbert_bits = 10;
    params.c_pair = 1.0;
    params.c_row = 1.0;
    params.c_q = 1.0;
    params.clip_bound = 1e9;

    Workload wl;
    BoundQuery q = SqlFrontend::instance().bind(
        "select cat, sum(val) from bwf join bwd on did = id group by cat");
    REQUIRE(q.valid, "bucket-gain fixture query binds");
    wl.push_back(WorkloadQuery{std::move(q), 1.0});

    WhatIf whatif(wl, view, stats, params);

    Candidate on_pk{IndexType::kIdx1, "bwd", {"id"}};
    Candidate on_fk{IndexType::kIdx1, "bwf", {"did"}};

    const Design empty;
    const double alone = whatif.gain(on_pk, empty);
    Design with_fk;
    with_fk["bwf"] = &on_fk;
    const double paired = whatif.gain(on_pk, with_fk);

    REQUIRE(alone == 0.0, "join-key index alone earns nothing");
    REQUIRE(paired > 0.0, "join-key pair unlocks the bucketed join gain");

    // An IDX3 [did, val] on the FK side satisfies the same bucket contract
    // (leading column == join key), so pairing it with the PK-side IDX1 must
    // unlock a join gain through the identical what-if chain: hypothetical
    // lex build -> catalog -> bucket-join lowering -> plan pricing.
    Candidate on_fk_lex{IndexType::kIdx6, "bwf", {"did", "val"}};
    Design with_lex_fk;
    with_lex_fk["bwf"] = &on_fk_lex;
    const double paired_lex = whatif.gain(on_pk, with_lex_fk);
    REQUIRE(paired_lex > 0.0,
            "IDX3 FK side unlocks the bucketed join gain");

    // --- Join-phantom pricing (greedy pair bootstrap) ---
    // The first side of a join pair is priced with a temporary uniform histogram
    // on the counterpart; the completing side is priced with the pair itself.
    Candidate on_cat{IndexType::kIdx1, "bwd", {"cat"}};
    whatif.enable_join_phantoms({on_pk, on_fk, on_cat});
    const double fk_phantom = whatif.gain(on_fk, empty);
    REQUIRE(fk_phantom > 0.0,
            "phantom counterpart lets the FK-side join key score alone");
    REQUIRE(whatif.gain(on_pk, empty) > 0.0,
            "phantom counterpart lets the PK-side join key score alone");

    // No temporary histogram once the counterpart's slot is taken.
    Design dim_taken;
    dim_taken["bwd"] = &on_cat;
    REQUIRE(whatif.gain(on_fk, dim_taken) == 0.0,
            "no phantom once the counterpart slot is occupied");

    // The completing candidate is priced with the two-sided design: its
    // counterpart slot is occupied by the join key, so no temporary histogram
    // enters and the pair gain is the one computed above.
    REQUIRE(whatif.gain(on_pk, with_fk) == paired,
            "pair completion prices the real design, phantom-free");

    // A temporary histogram needs a candidate that could complete the pair;
    // without a PK-side candidate none is used.
    whatif.enable_join_phantoms({on_fk, on_cat});
    REQUIRE(whatif.gain(on_fk, empty) == 0.0,
            "no phantom without a pair-completing candidate");
}

// delta_bound (the floor of the noise scale, before the safety margin) must upper-bound what one
// replaced row can do to a gain of a one- or two-index design: it is computed once from public
// inputs, then random single-row value replacements must never move a gain by more than it.
void test_delta_bound_neighbors()
{
    SqlFrontend::instance().register_table(
        "nbd", {{"id", "int32"}, {"cat", "int32"}}, "dimension");
    SqlFrontend::instance().register_table(
        "nbf", {{"did", "int32"}, {"val", "int32"}}, "fact");

    constexpr int64_t kDimRows = 16384;
    constexpr int64_t kFactRows = 65536;
    constexpr int64_t kValDomain = 1 << 20;

    SchemaView view;
    {
        TableSchema d;
        d.name = "nbd";
        d.row_count = kDimRows;
        ColumnInfo id{"id"};
        id.domain_min = 0;
        id.domain_max = kDimRows - 1;
        id.is_primary_key = true;
        ColumnInfo cat{"cat"};
        cat.domain_min = 0;
        cat.domain_max = 3;
        d.columns = {id, cat};
        view.tables.push_back(std::move(d));

        TableSchema f;
        f.name = "nbf";
        f.row_count = kFactRows;
        ColumnInfo did{"did"};
        did.domain_min = 0;
        did.domain_max = kDimRows - 1;
        ColumnInfo val{"val"};
        val.domain_min = 0;
        val.domain_max = kValDomain - 1;
        f.columns = {did, val};
        view.tables.push_back(std::move(f));
    }

    DataStats stats;
    {
        DataStats::Table d;
        d.row_count = kDimRows;
        std::vector<int64_t> id(kDimRows), cat(kDimRows);
        for (int64_t i = 0; i < kDimRows; ++i)
        {
            id[static_cast<size_t>(i)] = i;
            cat[static_cast<size_t>(i)] = i % 4;
        }
        d.columns["id"] = id;
        d.columns["cat"] = cat;
        stats.tables.emplace("nbd", std::move(d));

        DataStats::Table f;
        f.row_count = kFactRows;
        std::vector<int64_t> did(kFactRows), val(kFactRows);
        for (int64_t i = 0; i < kFactRows; ++i)
        {
            did[static_cast<size_t>(i)] = i % kDimRows;
            val[static_cast<size_t>(i)] = (i * 37) % kValDomain;
        }
        f.columns["did"] = did;
        f.columns["val"] = val;
        stats.tables.emplace("nbf", std::move(f));
    }

    AdvisorParams params;
    params.eps_idx = 500.0; // near-exact trees, mirrors the bucket fixture
    params.delta_total = 1e-5;
    params.rows_per_bin = 256;
    params.hilbert_bits = 10;
    params.idx6_hilbert_bits = 10;
    params.c_pair = 1.0;
    params.c_row = 1.0;
    params.c_q = 1.0;
    params.clip_bound = 1e9;

    Workload wl;
    {
        BoundQuery q = SqlFrontend::instance().bind(
            "select cat, sum(val) from nbf join nbd on did = id group by cat");
        REQUIRE(q.valid, "neighbor fixture join query binds");
        wl.push_back(WorkloadQuery{std::move(q), 1.0});
        BoundQuery qf = SqlFrontend::instance().bind(
            "select sum(val) from nbf where val < 4096");
        REQUIRE(qf.valid, "neighbor fixture filter query binds");
        wl.push_back(WorkloadQuery{std::move(qf), 1.0});
    }

    std::vector<Candidate> cands = {
        Candidate{IndexType::kIdx1, "nbd", {"id"}},
        Candidate{IndexType::kIdx1, "nbf", {"did"}},
        Candidate{IndexType::kIdx1, "nbf", {"val"}},
    };

    WhatIf whatif(wl, view, stats, params);
    // Selection runs with join phantoms on, so the deployed bound must cover
    // the phantom-priced score branch too (nbf.did under the empty design).
    whatif.enable_join_phantoms(cands);
    const double delta = whatif.delta_bound(cands);
    REQUIRE(delta > 0.0, "delta_bound is positive on a window-carrying plan");

    // The bound must dominate the marginal of the widest sort the workload
    // can price: one extra row through a c_q * n * log2(n) sort at the public
    // width. (Sanity floor, not tightness.)
    const double alpha =
        params.c_q * std::log2(static_cast<double>(kFactRows + kDimRows));
    REQUIRE(delta >= alpha, "delta_bound dominates the single-sort marginal");

    // Neighbor perturbation: replace one fact-table value, rebuild the
    // hypothetical world, and check every candidate's gain under both the
    // empty design and the paired design that unlocks the bucketed join.
    const Design empty;
    Design with_pk;
    with_pk["nbd"] = &cands[0];
    std::vector<std::pair<const Candidate*, const Design*>> probes = {
        {&cands[0], &empty}, {&cands[1], &empty},   {&cands[2], &empty},
        {&cands[1], &with_pk}, {&cands[2], &with_pk},
    };
    std::vector<double> base_gain;
    base_gain.reserve(probes.size());
    for (const auto& [c, d] : probes) base_gain.push_back(whatif.gain(*c, *d));

    // The derived clip bound (2x no-index workload cost) must sit above every
    // realizable gain: gain <= C(S) <= C(empty) since the cost gates switch
    // plans only when strictly cheaper.
    const double derived_clip = 2.0 * whatif.baseline_workload_cost();
    REQUIRE(derived_clip > 0.0, "baseline workload cost is positive");
    for (const double g : base_gain)
    {
        REQUIRE(g <= derived_clip, "derived clip bound dominates every gain");
    }

    std::mt19937_64 rng(20260710);
    // 12 by default; PRIVDEX_NEIGHBOR_TRIALS raises it (same assertion, more
    // neighbors).
    const char* trials_env = std::getenv("PRIVDEX_NEIGHBOR_TRIALS");
    const int kTrials = trials_env ? std::atoi(trials_env) : 12;
    double worst = 0.0;
    for (int t = 0; t < kTrials; ++t)
    {
        DataStats stats_n = stats;
        auto& fact = stats_n.tables.at("nbf");
        const auto row = static_cast<size_t>(rng() % kFactRows);
        if (t % 2 == 0)
        {
            fact.columns.at("did")[row] =
                static_cast<int64_t>(rng() % kDimRows);
        }
        else
        {
            fact.columns.at("val")[row] =
                static_cast<int64_t>(rng() % kValDomain);
        }
        WhatIf neighbor(wl, view, stats_n, params);
        neighbor.enable_join_phantoms(cands);
        for (size_t i = 0; i < probes.size(); ++i)
        {
            const double moved =
                std::abs(neighbor.gain(*probes[i].first, *probes[i].second)
                         - base_gain[i]);
            worst = std::max(worst, moved);
            REQUIRE(moved <= delta * (1.0 + 1e-9),
                    "one replaced row never moves a gain past delta_bound");
        }
    }
    std::cout << "delta_bound=" << delta << " worst neighbor move=" << worst
              << "\n";
}

// Designs with indexes on three tables. Designs of any size are covered per round
// by round_delta_bound (test_round_delta_three_indexes); on these fixtures one
// replaced row also moves their gains by at most delta_bound. The test also
// drives a deterministic gate-boundary trial: a filter window sitting at
// N-1 rows crosses the "strictly fewer rows than a scan" gate when one
// replaced row makes the last non-matching row match.
void run_delta_bound_three_table_round3(bool deployed)
{
    SqlFrontend::instance().register_table(
        "n3a", {{"aid", "int32"}, {"ca", "int32"}}, "dimension");
    SqlFrontend::instance().register_table(
        "n3d", {{"did", "int32"}, {"cd", "int32"}}, "dimension");
    SqlFrontend::instance().register_table(
        "n3f", {{"fa", "int32"}, {"fd", "int32"}, {"val", "int32"}}, "fact");

    // The deployed profile has a larger fact table, so that some probe has a
    // positive gain (checked below).
    const int64_t kARows = 8192;
    const int64_t kDRows = 4096;
    const int64_t kFRows = deployed ? int64_t{1} << 19 : 65536;

    SchemaView view;
    {
        TableSchema a;
        a.name = "n3a";
        a.row_count = kARows;
        ColumnInfo aid{"aid"};
        aid.domain_min = 0;
        aid.domain_max = kARows - 1;
        aid.is_primary_key = true;
        ColumnInfo ca{"ca"};
        ca.domain_min = 0;
        ca.domain_max = 3;
        a.columns = {aid, ca};
        view.tables.push_back(std::move(a));

        TableSchema d;
        d.name = "n3d";
        d.row_count = kDRows;
        ColumnInfo did{"did"};
        did.domain_min = 0;
        did.domain_max = kDRows - 1;
        did.is_primary_key = true;
        ColumnInfo cd{"cd"};
        cd.domain_min = 0;
        cd.domain_max = 3;
        d.columns = {did, cd};
        view.tables.push_back(std::move(d));

        TableSchema f;
        f.name = "n3f";
        f.row_count = kFRows;
        ColumnInfo fa{"fa"};
        fa.domain_min = 0;
        fa.domain_max = kARows - 1;
        ColumnInfo fd{"fd"};
        fd.domain_min = 0;
        fd.domain_max = kDRows - 1;
        ColumnInfo val{"val"};
        val.domain_min = 0;
        val.domain_max = kFRows - 1;
        f.columns = {fa, fd, val};
        view.tables.push_back(std::move(f));
    }

    DataStats stats;
    {
        DataStats::Table a;
        a.row_count = kARows;
        std::vector<int64_t> aid(kARows), ca(kARows);
        for (int64_t i = 0; i < kARows; ++i)
        {
            aid[static_cast<size_t>(i)] = i;
            ca[static_cast<size_t>(i)] = i % 4;
        }
        a.columns["aid"] = aid;
        a.columns["ca"] = ca;
        stats.tables.emplace("n3a", std::move(a));

        DataStats::Table d;
        d.row_count = kDRows;
        std::vector<int64_t> did(kDRows), cd(kDRows);
        for (int64_t i = 0; i < kDRows; ++i)
        {
            did[static_cast<size_t>(i)] = i;
            cd[static_cast<size_t>(i)] = i % 4;
        }
        d.columns["did"] = did;
        d.columns["cd"] = cd;
        stats.tables.emplace("n3d", std::move(d));

        DataStats::Table f;
        f.row_count = kFRows;
        std::vector<int64_t> fa(kFRows), fd(kFRows), val(kFRows);
        for (int64_t i = 0; i < kFRows; ++i)
        {
            fa[static_cast<size_t>(i)] = i % kARows;
            fd[static_cast<size_t>(i)] = i % kDRows;
            val[static_cast<size_t>(i)] = i;
        }
        f.columns["fa"] = fa;
        f.columns["fd"] = fd;
        f.columns["val"] = val;
        stats.tables.emplace("n3f", std::move(f));
    }

    AdvisorParams params;
    // "unit-cost" profile: near-exact trees and unit constants (mirrors the
    // bucket fixture); "deployed": the paper's cost constants with eps_idx = 2
    // and delta = 1e-8.
    params.eps_idx = deployed ? 2.0 : 500.0;
    params.delta_total = deployed ? 1e-8 : 1e-5;
    params.rows_per_bin = 256;
    params.hilbert_bits = 10;
    params.idx6_hilbert_bits = deployed ? 6 : 10;
    params.c_pair = deployed ? 0.4329 : 1.0;
    params.c_row = 1.0;
    params.c_q = deployed ? 2.889 : 1.0;
    params.c_compact = deployed ? 4.85 : params.c_compact;
    params.clip_bound = 1e9;

    Workload wl;
    {
        BoundQuery q = SqlFrontend::instance().bind(
            "select ca, sum(val) from n3f join n3a on fa = aid "
            "join n3d on fd = did group by ca");
        REQUIRE(q.valid, "three-table fixture join query binds");
        wl.push_back(WorkloadQuery{std::move(q), 1.0});
        // Filter matching exactly N-1 rows: the probe window sits on the last
        // gate-open width, one replaced row away from the scan switch.
        BoundQuery qf = SqlFrontend::instance().bind(
            "select sum(fa) from n3f where val <= "
            + std::to_string(kFRows - 2));
        REQUIRE(qf.valid, "three-table fixture boundary filter binds");
        wl.push_back(WorkloadQuery{std::move(qf), 1.0});
    }

    std::vector<Candidate> cands = {
        Candidate{IndexType::kIdx1, "n3a", {"aid"}},
        Candidate{IndexType::kIdx1, "n3d", {"did"}},
        Candidate{IndexType::kIdx1, "n3f", {"fa"}},
        Candidate{IndexType::kIdx1, "n3f", {"fd"}},
        Candidate{IndexType::kIdx1, "n3f", {"val"}},
    };

    WhatIf whatif(wl, view, stats, params);
    whatif.enable_join_phantoms(cands);
    const double delta = whatif.delta_bound(cands);
    REQUIRE(delta > 0.0, "three-table delta_bound is positive");
    double worst_move = 0.0;

    // Probes whose `with` design spans three tables.
    Design both_dims;
    both_dims["n3a"] = &cands[0];
    both_dims["n3d"] = &cands[1];
    Design fact_and_dim;
    fact_and_dim["n3f"] = &cands[2];
    fact_and_dim["n3d"] = &cands[1];
    const Design empty;
    std::vector<std::pair<const Candidate*, const Design*>> probes = {
        {&cands[2], &both_dims},    // fact join key into a 2-dim design
        {&cands[0], &fact_and_dim}, // completing PK side into a 3-table pair
        {&cands[4], &empty},        // boundary filter candidate, solo
    };
    std::vector<double> base_gain;
    base_gain.reserve(probes.size());
    for (const auto& [c, d] : probes) base_gain.push_back(whatif.gain(*c, *d));
    REQUIRE(std::any_of(base_gain.begin(), base_gain.end(), [](double g) { return g > 0.0; }),
            "three-table fixture: some probed design has a positive gain (non-vacuous)");

    auto check_neighbor = [&](const DataStats& stats_n, const char* what)
    {
        WhatIf neighbor(wl, view, stats_n, params);
        neighbor.enable_join_phantoms(cands);
        for (size_t i = 0; i < probes.size(); ++i)
        {
            const double moved =
                std::abs(neighbor.gain(*probes[i].first, *probes[i].second)
                         - base_gain[i]);
            REQUIRE(moved <= delta * (1.0 + 1e-9), what);
            worst_move = std::max(worst_move, moved);
        }
    };

    // Deterministic gate-boundary neighbor: the single non-matching row of
    // the boundary filter flips to matching, pushing the window from N-1
    // onto the scan gate's threshold.
    {
        DataStats stats_n = stats;
        stats_n.tables.at("n3f").columns.at("val")[kFRows - 1] = 0;
        check_neighbor(stats_n,
                       "gate-boundary neighbor stays under delta_bound");
    }

    std::mt19937_64 rng(20260711);
    const char* trials_env = std::getenv("PRIVDEX_NEIGHBOR_TRIALS");
    const int kTrials = trials_env ? std::atoi(trials_env) : 12;
    for (int t = 0; t < kTrials; ++t)
    {
        DataStats stats_n = stats;
        auto& fact = stats_n.tables.at("n3f");
        const auto row = static_cast<size_t>(rng() % kFRows);
        switch (t % 3)
        {
            case 0:
                fact.columns.at("fa")[row] =
                    static_cast<int64_t>(rng() % kARows);
                break;
            case 1:
                fact.columns.at("fd")[row] =
                    static_cast<int64_t>(rng() % kDRows);
                break;
            default:
                fact.columns.at("val")[row] =
                    static_cast<int64_t>(rng() % kFRows);
                break;
        }
        check_neighbor(stats_n,
                       "three-table round-3 neighbor stays under "
                       "delta_bound");
    }

    std::cout << "three-table round-3 [" << (deployed ? "deployed" : "unit-cost")
              << "] delta_bound=" << delta << " worst neighbor move=" << worst_move
              << " base gains=";
    for (const double g : base_gain) std::cout << " " << g;
    std::cout << "\n";

    // Thread-count invariance: delta_bound and the batch scorer fan out
    // across worker threads, and any worker count must reproduce the
    // sequential values exactly (the merge is a max and pricing is
    // deterministic), so the selected design stays seed-reproducible.
    {
        std::vector<const Candidate*> all;
        all.reserve(cands.size());
        for (const Candidate& c : cands) all.push_back(&c);
        set_advisor_threads(1);
        const double delta_seq = whatif.delta_bound(cands);
        const std::vector<double> gains_seq = whatif.gains(all, empty);
        set_advisor_threads(8);
        const double delta_par = whatif.delta_bound(cands);
        const std::vector<double> gains_par = whatif.gains(all, empty);
        set_advisor_threads(0);
        REQUIRE(delta_seq == delta && delta_par == delta,
                "delta_bound is thread-count invariant");
        REQUIRE(gains_seq == gains_par, "gains are thread-count invariant");
    }
}

void test_delta_bound_three_table_round3()
{
    run_delta_bound_three_table_round3(false);
    run_delta_bound_three_table_round3(true);
}

// The flat (special_index) what-if. The hypothetical flat aux prices the
// same unclamped expectation convention as IDX1 (window = bin-set count +
// public pad), delta_bound covers it through the forced-window hook, one
// replaced row never moves a flat gain past delta_bound -- including the
// scan-gate flip at window N-1 -> N -- flat candidates take no join phantoms,
// and an emitted flat entry round-trips with the priced bin width.
void test_whatif_flat()
{
    SqlFrontend::instance().register_table("flt", {{"v", "int32"}}, "fact");
    constexpr int64_t kRows = 16384;
    constexpr int64_t kDomain = 16384; // rows_per_bin 256 -> 64 bins of width 256

    SchemaView view;
    {
        TableSchema t;
        t.name = "flt";
        t.row_count = kRows;
        ColumnInfo v{"v"};
        v.domain_min = 0;
        v.domain_max = kDomain - 1;
        t.columns = {v};
        view.tables.push_back(std::move(t));
    }
    AdvisorParams params;
    params.eps_idx = 2.0;
    params.delta_total = 1e-8;
    params.rows_per_bin = 256;
    params.hilbert_bits = 10;
    params.idx6_hilbert_bits = 6;
    params.c_pair = 1.0;
    params.c_row = 1.0;
    params.c_q = 2.889;
    params.c_compact = 4.85;
    params.clip_bound = 1e12;
    const int64_t mu = privdex::dp::lap_pos_mu(params.eps_idx / 4.0, params.delta_total / 4.0);
    REQUIRE(mu >= 1, "precondition: public pad mu >= 1");

    // Bins 0..31 (v < 8192) hold exactly kRows - 1 - 32 * mu rows, so the
    // query's priced window is N - 1: the last gate-open window.
    const int64_t low_rows = kRows - 1 - 32 * mu;
    auto make_stats = [&](int64_t low)
    {
        DataStats stats;
        DataStats::Table t;
        t.row_count = kRows;
        std::vector<int64_t> v(static_cast<size_t>(kRows));
        for (int64_t i = 0; i < kRows; ++i)
        {
            v[static_cast<size_t>(i)] = i < low ? (i * 7) % 8192 : 8192 + (i * 13) % 8192;
        }
        t.columns["v"] = v;
        stats.tables.emplace("flt", std::move(t));
        return stats;
    };
    const DataStats stats = make_stats(low_rows);

    const Candidate flat{IndexType::kFlat, "flt", {"v"}};
    const Candidate idx1{IndexType::kIdx1, "flt", {"v"}};

    // Hypothetical aux: kind, expectation flag, grid of the emitted entry, and
    // the window formula (bins 0..31: count + 32 * mu = N - 1).
    AuxEntry aux;
    std::string err;
    REQUIRE(make_hypothetical_aux(flat, view.tables[0], stats.tables.at("flt"), params, aux, err),
            "flat hypothetical aux builds: " + err);
    REQUIRE(aux.kind == IndexKind::kSpecialIndex, "flat aux kind is special_index");
    const auto* sd = std::get_if<SpecialIndexDescriptor>(&aux.descriptor);
    REQUIRE(sd != nullptr && sd->expectation_mode, "flat aux is in expectation mode");
    if (sd != nullptr)
    {
        REQUIRE(sd->bin_width == 256 && sd->num_bins == 64, "flat grid = IDX1 grid");
        const auto w = probe_special_index_range(*sd, 0, 8191);
        REQUIRE(w.size() == 1 && w[0].second == kRows - 1,
                "flat window = bin-set count + public pad");
    }

    Workload wl;
    {
        BoundQuery q = SqlFrontend::instance().bind("select sum(v) from flt where v < 8192");
        REQUIRE(q.valid, "flat fixture query binds");
        wl.push_back(WorkloadQuery{std::move(q), 1.0});
    }
    const Design empty;
    WhatIf whatif(wl, view, stats, params);
    const double g_flat = whatif.gain(flat, empty);
    REQUIRE(g_flat > 0.0, "flat gain > 0 while the window is below N");

    // delta_bound prices flat through the forced-window hook: on a filter-only
    // single-table workload the forced plans ignore the kind, so the bound
    // must equal IDX1's.
    const double delta_flat = whatif.delta_bound({flat});
    const double delta_idx1 = whatif.delta_bound({idx1});
    REQUIRE(delta_flat > 0.0, "delta_bound covers flat");
    REQUIRE(delta_flat == delta_idx1, "flat delta_bound = IDX1 delta_bound (forced windows)");

    // Gate flip: one row moved into bins 0..31 makes the window N, the scan
    // gate closes and the gain falls to 0. That step must stay within Delta.
    {
        const DataStats flipped = make_stats(low_rows + 1);
        WhatIf neighbor(wl, view, flipped, params);
        const double g = neighbor.gain(flat, empty);
        REQUIRE(g == 0.0, "precondition: the neighbour closes the scan gate");
        REQUIRE(std::abs(g - g_flat) <= delta_flat * (1.0 + 1e-9),
                "gate flip moves the flat gain by at most delta_bound");
    }
    // Random single-row replacements anywhere in the domain.
    std::mt19937_64 rng(20261010);
    for (int t = 0; t < 12; ++t)
    {
        DataStats n = stats;
        auto& col = n.tables.at("flt").columns.at("v");
        col[static_cast<size_t>(rng() % kRows)] = static_cast<int64_t>(rng() % kDomain);
        WhatIf neighbor(wl, view, n, params);
        REQUIRE(std::abs(neighbor.gain(flat, empty) - g_flat) <= delta_flat * (1.0 + 1e-9),
                "one replaced row never moves a flat gain past delta_bound");
    }

    // Join phantoms follow the structure class: a flat candidate takes
    // only flat phantoms admitted by flat partner candidates, every other
    // candidate only IDX1 phantoms admitted by non-flat partners.
    {
        SqlFrontend::instance().register_table("fpa", {{"k", "int32"}}, "fact");
        SqlFrontend::instance().register_table("fpb", {{"k", "int32"}}, "dimension");
        SchemaView pv;
        DataStats ps;
        for (const char* name : {"fpa", "fpb"})
        {
            TableSchema t;
            t.name = name;
            t.row_count = 8192;
            ColumnInfo k{"k"};
            k.domain_min = 0;
            k.domain_max = 8191;
            t.columns = {k};
            pv.tables.push_back(t);
            DataStats::Table d;
            d.row_count = 8192;
            std::vector<int64_t> kv(8192);
            for (int64_t i = 0; i < 8192; ++i) kv[static_cast<size_t>(i)] = i;
            d.columns["k"] = kv;
            ps.tables.emplace(name, std::move(d));
        }
        Workload pw;
        BoundQuery q = SqlFrontend::instance().bind(
            "select count(*) from fpa join fpb on fpa.k = fpb.k where fpa.k < 512 and fpb.k < 512");
        REQUIRE(q.valid, "phantom fixture query binds");
        pw.push_back(WorkloadQuery{std::move(q), 1.0});
        const Candidate fa{IndexType::kFlat, "fpa", {"k"}};
        const Candidate ia{IndexType::kIdx1, "fpa", {"k"}};
        const Candidate fb{IndexType::kFlat, "fpb", {"k"}};
        const Candidate ib{IndexType::kIdx1, "fpb", {"k"}};
        WhatIf off(pw, pv, ps, params);
        // (a) The partner is IDX1-indexable, so a phantom would be admitted;
        // the flat candidate itself must not take it.
        WhatIf on_a(pw, pv, ps, params);
        on_a.enable_join_phantoms({fa, ib});
        REQUIRE(on_a.gain(ia, empty) != off.gain(ia, empty),
                "precondition: an IDX1 candidate does take the admitted phantom");
        REQUIRE(on_a.gain(fa, empty) == off.gain(fa, empty), "flat candidates take no join phantoms");
        // (b) A flat candidate on the partner must not admit a phantom for an
        // IDX1 candidate either: it completes no bucket join.
        WhatIf on_b(pw, pv, ps, params);
        on_b.enable_join_phantoms({ia, fb});
        REQUIRE(on_b.gain(ia, empty) == off.gain(ia, empty), "a flat partner admits no IDX1 phantom");
        // (c) A flat pair bootstraps through a FLAT phantom (a flat-only run
        // can only ever build a flat partner), admitted by the flat candidate on
        // the partner; it prices like a real flat partner on uniform data.
        WhatIf on_c(pw, pv, ps, params);
        on_c.enable_join_phantoms({fa, fb});
        REQUIRE(on_c.gain(fa, empty) != off.gain(fa, empty),
                "a flat candidate takes the flat phantom of a flat partner");
        // fpb.k is exactly the uniform placeholder (k = i over [0, 8191]), so
        // the flat phantom prices like a real flat index on fpb -- and not
        // like an IDX1 one (pins the phantom's structure class).
        const double with_flat_partner =
            off.estimate_cost({}) - off.estimate_cost({{"fpa", &fa}, {"fpb", &fb}});
        const double with_idx1_partner =
            off.estimate_cost({}) - off.estimate_cost({{"fpa", &fa}, {"fpb", &ib}});
        REQUIRE(on_c.gain(fa, empty) == with_flat_partner,
                "the flat phantom prices as a flat partner index");
        REQUIRE(with_flat_partner != with_idx1_partner,
                "precondition: a flat and an IDX1 partner price differently");
        REQUIRE(on_c.gain(ia, empty) == off.gain(ia, empty),
                "an IDX1 candidate takes no phantom admitted by flat partners");
    }

    // Emit: a flat entry is a special_index with the priced bin width (the
    // what-if grid and the mkindex grid then come from one derivation), and it
    // re-parses unchanged.
    {
        IndexAdvisorConfig cfg;
        REQUIRE(emit_config({flat}, view, params, cfg, err), "flat emit ok: " + err);
        REQUIRE(cfg.entries.size() == 1 && cfg.entries[0].kind == IndexKind::kSpecialIndex,
                "flat -> special_index");
        REQUIRE(cfg.entries[0].column == "v" && cfg.entries[0].bin_width == 256,
                "flat entry carries the priced bin width");
        const std::string path = "advisor_emit_flat_test.json";
        REQUIRE(write_config(cfg, path, err), "flat write ok");
        IndexAdvisorConfig parsed;
        REQUIRE(parse_index_advisor_config(path, parsed, err), "flat entry re-parses: " + err);
        REQUIRE(parsed.entries.size() == 1 && parsed.entries[0].kind == IndexKind::kSpecialIndex
                    && parsed.entries[0].bin_width == 256 && parsed.entries[0].rows_per_bin == 0
                    && parsed.entries[0].epsilon == params.eps_idx,
                "flat round trip keeps kind, bin width and epsilon");
    }
}

// The degree-compaction gate on an FK-FK SUM route reads the counts side's
// index window. The gate takes the cheaper of the two shapes and delta_bound
// prices both, so a one-row neighbor stays under the bound, at twice the key
// domain's width as well as at the price crossover.

// Fixture sizes and pricing constants of one degree-compaction run. The
// "unit-cost" profile (unit constants, near-exact trees) puts the price
// crossover near a 73-row window on a 64-value key; under the deployed constants
// the window's public pad alone exceeds that, so the "deployed" profile widens
// the key domain until the crossover is reachable.
struct DegreeCompactProfile
{
    const char* label;
    int64_t key_width;
    int64_t measure_rows;
    int64_t counts_rows;
    int64_t flag_domain; // counts_rows / rows_per_bin -> unit bins
    double eps_idx;
    double delta_total;
    double c_q;
    double c_compact;
    double c_pair;
    bool find_crossover; // sweep around the empirical gate switch (deployed)
};

void run_delta_bound_degree_compact_gate(const DegreeCompactProfile& p)
{
    SqlFrontend::instance().register_table(
        "dgm", {{"mkey", "int32"}, {"mval", "int32"}}, "fact");
    SqlFrontend::instance().register_table(
        "dgs", {{"skey", "int32"}, {"sflag", "int32"}}, "fact");

    const int64_t kKeyWidth = p.key_width;
    const int64_t kMeasureRows = p.measure_rows;
    const int64_t kCountsRows = p.counts_rows;
    const int64_t kFlagDomain = p.flag_domain;

    SchemaView view;
    {
        TableSchema m;
        m.name = "dgm";
        m.row_count = kMeasureRows;
        ColumnInfo mkey{"mkey"};
        mkey.domain_min = 0;
        mkey.domain_max = kKeyWidth - 1;
        ColumnInfo mval{"mval"};
        mval.domain_min = 0;
        mval.domain_max = 1023;
        m.columns = {mkey, mval};
        view.tables.push_back(std::move(m));

        TableSchema s;
        s.name = "dgs";
        s.row_count = kCountsRows;
        ColumnInfo skey{"skey"};
        skey.domain_min = 0;
        skey.domain_max = kKeyWidth - 1;
        ColumnInfo sflag{"sflag"};
        sflag.domain_min = 0;
        sflag.domain_max = kFlagDomain - 1;
        s.columns = {skey, sflag};
        view.tables.push_back(std::move(s));
    }

    // Counts table with exactly `matching` rows satisfying sflag < 4.
    auto make_stats = [&](int64_t matching)
    {
        DataStats stats;
        DataStats::Table m;
        m.row_count = kMeasureRows;
        std::vector<int64_t> mkey(kMeasureRows), mval(kMeasureRows);
        for (int64_t i = 0; i < kMeasureRows; ++i)
        {
            mkey[static_cast<size_t>(i)] = i % kKeyWidth;
            mval[static_cast<size_t>(i)] = i;
        }
        m.columns["mkey"] = mkey;
        m.columns["mval"] = mval;
        stats.tables.emplace("dgm", std::move(m));

        DataStats::Table s;
        s.row_count = kCountsRows;
        std::vector<int64_t> skey(kCountsRows), sflag(kCountsRows);
        for (int64_t i = 0; i < kCountsRows; ++i)
        {
            skey[static_cast<size_t>(i)] = i % kKeyWidth;
            sflag[static_cast<size_t>(i)] =
                i < matching ? (i % 4) : 4 + (i % (kFlagDomain - 4));
        }
        s.columns["skey"] = skey;
        s.columns["sflag"] = sflag;
        stats.tables.emplace("dgs", std::move(s));
        return stats;
    };

    AdvisorParams params;
    params.eps_idx = p.eps_idx;
    params.delta_total = p.delta_total;
    params.rows_per_bin = 256;
    params.hilbert_bits = 10;
    params.idx6_hilbert_bits = p.find_crossover ? 6 : 10;
    params.c_pair = p.c_pair;
    params.c_row = 1.0;
    params.c_q = p.c_q;
    params.c_compact = p.c_compact;
    params.clip_bound = 1e9;

    Workload wl;
    {
        BoundQuery q = SqlFrontend::instance().bind(
            "select sum(mval) from dgm join dgs on mkey = skey where sflag < 4");
        REQUIRE(q.valid, "degree-compact fixture query binds");
        wl.push_back(WorkloadQuery{std::move(q), 1.0});
    }
    std::vector<Candidate> cands = {
        Candidate{IndexType::kIdx1, "dgs", {"sflag"}},
    };

    const DataStats base_stats = make_stats(72);
    WhatIf whatif(wl, view, base_stats, params);
    const double delta = whatif.delta_bound(cands);
    REQUIRE(delta > 0.0, "degree-compact delta_bound is positive");

    // delta_bound must cover the un-compacted branch's endpoint step: the
    // filter op plus the group sort and the join sort of the full window
    // (the compacted branch's step is only c_compact past the domain bound,
    // which is what an endpoint probe alone would see).
    auto sort_step = [](double n)
    {
        return n * std::log2(n) - (n - 1.0) * std::log2(n - 1.0);
    };
    const double uncompacted_step =
        params.c_row
        + params.c_q * (sort_step(static_cast<double>(kCountsRows))
                        + sort_step(static_cast<double>(kCountsRows + kMeasureRows)));
    // Factor 4 = two moved window counts (leave, enter) times the two cost
    // terms of a gain (whatif.cpp, delta_bound); w_q = 1 here.
    REQUIRE(delta >= 4.0 * uncompacted_step * (1.0 - 1e-9),
            "delta_bound covers the un-compacted branch endpoint step");

    // One-row neighbors across the size window = 2 * width
    // and across the price crossover (keep = sort(w + 100) vs compact =
    // w + sort(64 + 100), which meet near w = 73 at unit constants).
    const Design empty;
    double worst = 0.0;
    std::vector<int64_t> starts = {2 * kKeyWidth - 3, int64_t{68}};
    int64_t sweep = 8;
    if (p.find_crossover)
    {
        // Does the lowered plan compact the degree side for `matching` rows?
        // (Same lowering the what-if prices: the hypothetical sflag index
        // registered in the catalog under this profile's cost model.)
        auto compacts = [&](int64_t matching)
        {
            const DataStats st = make_stats(matching);
            TableSchema ts = *view.find("dgs");
            AuxEntry aux;
            std::string e;
            REQUIRE(make_hypothetical_aux(cands[0], ts, st.tables.at("dgs"), params, aux, e),
                    "degree-compact sweep aux builds");
            auto& catalog = Catalog::instance();
            for (const auto& tsch : view.tables) catalog.register_table(make_hypothetical_table(tsch));
            catalog.register_auxiliary(aux);
            const PlannerCostScope cost(cost_model_of(params));
            auto ir = build_ir(wl[0].bound, &catalog, e);
            bool found = false;
            if (ir)
            {
                e.clear();
                const LoweredPlan plan = lower_ir(*ir, &catalog, ExecutionRoute::kOrq, e);
                found = std::any_of(plan.steps.begin(), plan.steps.end(), [](const LoweredStep& s)
                                    { return s.op == PhysicalOp::kOrqCompact; });
            }
            catalog.unregister_auxiliary(aux.name);
            return found;
        };
        int64_t lo = 0;
        int64_t hi = kCountsRows;
        REQUIRE(!compacts(lo) && compacts(hi),
                "deployed profile reaches both sides of the compaction gate");
        while (hi - lo > 1)
        {
            const int64_t mid = (lo + hi) / 2;
            (compacts(mid) ? hi : lo) = mid;
        }
        std::cout << "degree-compact [" << p.label << "] gate switches at matching=" << hi << "\n";
        starts = {std::max<int64_t>(0, hi - 16)};
        sweep = 32;
    }
    for (const int64_t lo : starts)
    {
        double prev = 0.0;
        for (int64_t c = lo; c <= lo + sweep; ++c)
        {
            const DataStats stats = make_stats(c);
            WhatIf w(wl, view, stats, params);
            const double g = w.gain(cands[0], empty);
            if (c > lo)
            {
                const double moved = std::abs(g - prev);
                worst = std::max(worst, moved);
                REQUIRE(moved <= delta * (1.0 + 1e-9),
                        "one replaced row never moves a gain past "
                        "delta_bound across the compaction gate (matching="
                            + std::to_string(c) + ")");
            }
            prev = g;
        }
    }
    std::cout << "degree-compact [" << p.label << "] delta_bound=" << delta
              << " worst neighbor move=" << worst << "\n";
}

void test_delta_bound_degree_compact_gate()
{
    run_delta_bound_degree_compact_gate(
        {"unit-cost", 64, 100, 4096, 16, 500.0, 1e-5, 1.0, 1.0, 1.0, false});
    // The paper's cost constants, eps_idx = 2, delta = 1e-8;
    // 16384 counts rows / 256 per bin -> 64 unit bins on sflag.
    run_delta_bound_degree_compact_gate(
        {"deployed", 1024, 100, 16384, 64, 2.0, 1e-8, 2.889, 4.85, 0.4329, true});
}

// public_window_pad_bound must dominate how far every expectation-mode
// probe's priced windows exceed the rows they count, for each index family,
// at the budget of the experiments (eps_idx = 2, delta = 1e-8).
void test_public_window_pad_bound()
{
    constexpr int64_t kRows = 1000;
    TableSchema ts;
    ts.name = "padt";
    ts.row_count = kRows;
    for (const char* name : {"v", "u"})
    {
        ColumnInfo ci;
        ci.name = name;
        ci.is_ordered = true;
        ci.domain_min = 0;
        ci.domain_max = 9999;
        ts.columns.push_back(ci);
    }
    DataStats::Table data;
    data.row_count = kRows;
    std::vector<int64_t> v(kRows), u(kRows);
    for (int64_t i = 0; i < kRows; ++i)
    {
        v[static_cast<size_t>(i)] = (i * i * 7) % 10000; // skewed, uneven bins
        u[static_cast<size_t>(i)] = (i * 37) % 10000;
    }
    data.columns["v"] = v;
    data.columns["u"] = u;

    AdvisorParams params;
    params.eps_idx = 2.0;
    params.delta_total = 1e-8;
    params.rows_per_bin = 50; // 20 IDX1/flat bins
    params.hilbert_bits = 4;
    params.idx6_hilbert_bits = 4;

    auto count_box = [&](int64_t vlo, int64_t vhi, int64_t ulo, int64_t uhi)
    {
        int64_t n = 0;
        for (int64_t i = 0; i < kRows; ++i)
        {
            const int64_t a = v[static_cast<size_t>(i)];
            const int64_t b = u[static_cast<size_t>(i)];
            if (a >= vlo && a <= vhi && b >= ulo && b <= uhi) ++n;
        }
        return n;
    };
    auto total = [](const std::vector<IndexWindow>& ws)
    {
        int64_t s = 0;
        for (const auto& [off, size] : ws)
        {
            (void)off;
            s += size;
        }
        return s;
    };
    std::string err;

    for (const IndexType type : {IndexType::kIdx1, IndexType::kFlat})
    {
        const Candidate cand{type, "padt", {"v"}};
        AuxEntry aux;
        REQUIRE(make_hypothetical_aux(cand, ts, data, params, aux, err), "1-D pad aux builds");
        const int64_t pad = public_window_pad_bound(aux);
        REQUIRE(pad > 0, "1-D pad bound is positive at eps_idx = 2");
        int64_t worst = std::numeric_limits<int64_t>::min();
        for (int64_t lo = 0; lo < 10000; lo += 500)
        {
            for (int64_t hi = lo + 499; hi < 10000; hi += 500)
            {
                std::vector<IndexWindow> ws;
                if (const auto* d = std::get_if<DpRangeTreeDescriptor>(&aux.descriptor))
                {
                    ws = probe_dp_range_tree_range(*d, lo, hi);
                }
                else if (const auto* s = std::get_if<SpecialIndexDescriptor>(&aux.descriptor))
                {
                    ws = probe_special_index_range(*s, lo, hi);
                }
                worst = std::max(worst, total(ws) - count_box(lo, hi, 0, 9999));
            }
        }
        REQUIRE(worst > 0, "1-D windows carry a positive pad somewhere");
        REQUIRE(worst <= pad, "1-D windows never exceed their count by more than the bound");
        std::cout << "pad bound " << (type == IndexType::kIdx1 ? "idx1" : "flat") << " worst="
                  << worst << " bound=" << pad << "\n";
    }

    for (const IndexType type : {IndexType::kIdx2, IndexType::kIdx6})
    {
        const Candidate cand{type, "padt", {"v", "u"}};
        AuxEntry aux;
        REQUIRE(make_hypothetical_aux(cand, ts, data, params, aux, err), "2-D pad aux builds");
        const auto* d = std::get_if<HilbertDescriptor>(&aux.descriptor);
        REQUIRE(d != nullptr, "2-D aux has a hilbert descriptor");
        if (d == nullptr) continue;
        const int64_t pad = public_window_pad_bound(aux);
        REQUIRE(pad > 0, "2-D pad bound is positive at eps_idx = 2");
        const int64_t side = int64_t{1} << d->hilbert_bits;
        const int64_t w0 = d->ordered_bin_widths[0];
        const int64_t w1 = d->ordered_bin_widths[1];
        int64_t worst = std::numeric_limits<int64_t>::min();
        int64_t worst_total = 0;
        for (int64_t a = 0; a < side; ++a)
        {
            for (int64_t b = a; b < side; b += 3)
            {
                for (int64_t c = 0; c < side; c += 5)
                {
                    const int64_t dd = std::min(side - 1, c + 6);
                    std::vector<HilbertColumnRange> r = {
                        {true, a * w0, (b + 1) * w0 - 1}, {true, c * w1, (dd + 1) * w1 - 1}};
                    for (const auto policy :
                         {ScanPlannerPolicy::kEndpoint, ScanPlannerPolicy::kSnap})
                    {
                        const int64_t got = total(probe_hilbert(*d, r, policy));
                        worst_total = std::max(worst_total, got);
                        worst = std::max(worst, got - count_box(r[0].lo, r[0].hi, r[1].lo,
                                                                r[1].hi));
                    }
                }
            }
        }
        // Read-through gaps add rows outside the box, so only the probe total is
        // bounded: <= N + pad (what the upper evaluation point needs).
        REQUIRE(worst_total <= kRows + pad, "2-D probe windows never price more than N + pad rows");
        std::cout << "pad bound " << (type == IndexType::kIdx2 ? "hilbert" : "lex")
                  << " worst excess over box=" << worst << " worst total=" << worst_total
                  << " N+bound=" << kRows + pad << "\n";
    }
}

// A property that the sensitivity bound uses: the index-apply gate (window <
// row_count) takes the cheaper of the indexed and scan branches, because the
// indexed plan reading a window of exactly N rows prices the same as the scan, and
// the indexed price grows with the window. This pins the identity on a filter and a
// filter + group-by.
void test_index_apply_gate_identity_at_n()
{
    SqlFrontend::instance().register_table("gid", {{"k", "int32"}, {"v", "int32"}}, "fact");
    constexpr int64_t kRows = 4096;
    TableSchema ts;
    ts.name = "gid";
    ts.row_count = kRows;
    for (const char* name : {"k", "v"})
    {
        ColumnInfo ci;
        ci.name = name;
        ci.is_ordered = true;
        ci.domain_min = 0;
        ci.domain_max = 9999;
        ts.columns.push_back(ci);
    }
    DataStats::Table data;
    data.row_count = kRows;
    std::vector<int64_t> k(kRows), v(kRows);
    for (int64_t i = 0; i < kRows; ++i)
    {
        k[static_cast<size_t>(i)] = i % 37;
        v[static_cast<size_t>(i)] = (i * 41) % 10000;
    }
    data.columns["k"] = k;
    data.columns["v"] = v;
    AdvisorParams params;
    params.eps_idx = 2.0;
    params.delta_total = 1e-8;
    params.rows_per_bin = 64;
    params.c_q = 4.3;
    auto& catalog = Catalog::instance();
    catalog.register_table(make_hypothetical_table(ts));
    AuxEntry aux;
    std::string err;
    REQUIRE(make_hypothetical_aux(Candidate{IndexType::kIdx1, "gid", {"v"}}, ts, data, params,
                                  aux, err),
            "gate-identity aux builds");
    if (auto* d = std::get_if<DpRangeTreeDescriptor>(&aux.descriptor)) d->forced_window_rows = kRows;
    catalog.register_auxiliary(aux);
    const PlanCostModel model = cost_model_of(params);
    for (const char* sql : {"select sum(v) from gid where v < 1000",
                            "select k, sum(v) from gid where v < 1000 group by k"})
    {
        BoundQuery q = SqlFrontend::instance().bind(sql);
        REQUIRE(q.valid, "gate-identity query binds");
        auto price_with = [&](bool force, bool& gathered)
        {
            const PlannerForceScope apply(PlannerForceScope::Flag::kIndexApply, force);
            const PlannerCostScope cost(model);
            std::string e;
            auto ir = build_ir(q, &catalog, e);
            REQUIRE(ir != nullptr, "gate-identity query builds IR");
            if (!ir) return 0.0;
            e.clear();
            const LoweredPlan plan = lower_ir(*ir, &catalog, ExecutionRoute::kOrq, e);
            REQUIRE(e.empty(), "gate-identity query lowers");
            gathered = std::any_of(plan.steps.begin(), plan.steps.end(), [](const LoweredStep& s)
                                   { return s.op == PhysicalOp::kIndexGather; });
            return price_lowered_plan(plan, catalog, model);
        };
        bool gathered_forced = false;
        bool gathered_real = true;
        const double forced = price_with(true, gathered_forced);
        const double real = price_with(false, gathered_real);
        REQUIRE(gathered_forced, "forced branch reads the index window");
        REQUIRE(!gathered_real, "real gate scans when the window holds all N rows");
        REQUIRE(forced == real, "indexed plan at window N prices exactly like the scan");
    }
    catalog.unregister_auxiliary(aux.name);
}

// WhatIf::lowering_flips compares, per scored shape and query, whether
// the workload lowers on a database and on its one-row neighbour. On the
// join + filter fixture no neighbour flips anything; a neighbour whose
// candidate column is missing (aux build fails) must be reported, which shows
// the comparison is live.
void test_lowering_flips_neighbour_fuzz()
{
    SqlFrontend::instance().register_table(
        "lfd", {{"id", "int32"}, {"cat", "int32"}}, "dimension");
    SqlFrontend::instance().register_table(
        "lff", {{"did", "int32"}, {"val", "int32"}}, "fact");
    constexpr int64_t kDimRows = 1024;
    constexpr int64_t kFactRows = 8192;
    constexpr int64_t kValDomain = 1 << 14;
    SchemaView view;
    {
        TableSchema d;
        d.name = "lfd";
        d.row_count = kDimRows;
        ColumnInfo id{"id"};
        id.domain_min = 0;
        id.domain_max = kDimRows - 1;
        id.is_primary_key = true;
        ColumnInfo cat{"cat"};
        cat.domain_min = 0;
        cat.domain_max = 3;
        d.columns = {id, cat};
        view.tables.push_back(std::move(d));
        TableSchema f;
        f.name = "lff";
        f.row_count = kFactRows;
        ColumnInfo did{"did"};
        did.domain_min = 0;
        did.domain_max = kDimRows - 1;
        ColumnInfo val{"val"};
        val.domain_min = 0;
        val.domain_max = kValDomain - 1;
        f.columns = {did, val};
        view.tables.push_back(std::move(f));
    }
    DataStats stats;
    {
        DataStats::Table d;
        d.row_count = kDimRows;
        std::vector<int64_t> id(kDimRows), cat(kDimRows);
        for (int64_t i = 0; i < kDimRows; ++i)
        {
            id[static_cast<size_t>(i)] = i;
            cat[static_cast<size_t>(i)] = i % 4;
        }
        d.columns["id"] = id;
        d.columns["cat"] = cat;
        stats.tables.emplace("lfd", std::move(d));
        DataStats::Table f;
        f.row_count = kFactRows;
        std::vector<int64_t> did(kFactRows), val(kFactRows);
        for (int64_t i = 0; i < kFactRows; ++i)
        {
            did[static_cast<size_t>(i)] = (i * 7) % kDimRows;
            val[static_cast<size_t>(i)] = (i * 37) % kValDomain;
        }
        f.columns["did"] = did;
        f.columns["val"] = val;
        stats.tables.emplace("lff", std::move(f));
    }
    AdvisorParams params;
    params.eps_idx = 2.0;
    params.delta_total = 1e-8;
    params.rows_per_bin = 64;
    params.hilbert_bits = 6;
    params.idx6_hilbert_bits = 6;
    params.c_q = 4.3;
    params.clip_bound = 1e9;
    Workload wl;
    for (const char* sql : {"select cat, sum(val) from lff join lfd on did = id group by cat",
                            "select sum(val) from lff where val < 4096",
                            "select count(*) from lff join lfd on did = id where cat = 2 and val < 9000"})
    {
        BoundQuery q = SqlFrontend::instance().bind(sql);
        REQUIRE(q.valid, "lowering-fuzz query binds");
        wl.push_back(WorkloadQuery{std::move(q), 1.0 / 3.0});
    }
    const std::vector<Candidate> cands = {
        Candidate{IndexType::kIdx1, "lfd", {"id"}},
        Candidate{IndexType::kIdx1, "lfd", {"cat"}},
        Candidate{IndexType::kIdx1, "lff", {"did"}},
        Candidate{IndexType::kIdx1, "lff", {"val"}},
        Candidate{IndexType::kFlat, "lff", {"val"}},
        Candidate{IndexType::kIdx6, "lff", {"did", "val"}},
    };
    WhatIf base(wl, view, stats, params);
    base.enable_join_phantoms(cands);
    base.prewarm_auxiliaries(cands);

    std::mt19937_64 rng(20261019);
    size_t shapes_total = 0;
    size_t flips_total = 0;
    for (int trial = 0; trial < 24; ++trial)
    {
        const bool fact = trial % 3 != 0;
        const std::string table = fact ? "lff" : "lfd";
        const std::string column = fact ? (trial % 2 ? "val" : "did") : (trial % 2 ? "cat" : "id");
        auto& values = stats.tables.at(table).columns.at(column);
        const size_t row = static_cast<size_t>(rng() % values.size());
        const int64_t old_value = values[row];
        const int64_t span = column == "val" ? kValDomain : column == "cat" ? 4 : kDimRows;
        values[row] = static_cast<int64_t>(rng() % static_cast<uint64_t>(span));
        size_t shapes = 0;
        {
            WhatIf neighbor(wl, view, stats, params);
            neighbor.enable_join_phantoms(cands);
            const auto flips = base.lowering_flips(neighbor, cands, table, &shapes);
            flips_total += flips.size();
            for (const auto& f : flips) std::cerr << "lowering flip: " << f << "\n";
        }
        values[row] = old_value;
        shapes_total += shapes;
    }
    REQUIRE(shapes_total > 0, "lowering fuzz compared some shapes");
    REQUIRE(flips_total == 0, "no one-row neighbour changes whether a query lowers");

    // Negative control: the neighbour has no plaintext for lff.val, so its
    // val candidates build no auxiliary; the comparison must report it.
    DataStats broken = stats;
    broken.tables.at("lff").columns.erase("val");
    WhatIf neighbor(wl, view, broken, params);
    neighbor.enable_join_phantoms(cands);
    const auto flips = base.lowering_flips(neighbor, cands, "lff");
    REQUIRE(std::any_of(flips.begin(), flips.end(), [](const std::string& f)
                        { return f.rfind("aux build lff(val)", 0) == 0; }),
            "a candidate whose auxiliary stops building is reported");
    std::cout << "lowering fuzz: " << shapes_total << " shapes over 24 neighbours, flips="
              << flips_total << "; negative control reports " << flips.size() << "\n";
}

// A string column without a declared vocabulary may appear in projections and
// GROUP BY, but not as a filter column or join key (its first-seen surrogates
// would make what-if prices data-dependent). Bound through the real SQL
// frontend so OR trees, aliases and scalar subqueries are covered.
void test_undeclared_vocabulary_check()
{
    SqlFrontend::instance().register_table(
        "vocline", {{"line_id", "int32"}, {"part_id", "int32"}, {"type", "string"}}, "fact");
    SqlFrontend::instance().register_table(
        "vocpart", {{"part_id", "int32"}, {"type", "string"}, {"tag", "string"}}, "dimension");
    auto int_col = [](const char* name)
    {
        ColumnInfo ci;
        ci.name = name;
        ci.is_ordered = true;
        ci.domain_min = 0;
        ci.domain_max = 1000;
        return ci;
    };
    auto str_col = [](const char* name, bool declared)
    {
        ColumnInfo ci;
        ci.name = name;
        ci.is_string = true;
        ci.has_vocabulary = declared;
        ci.domain_min = 0;
        ci.domain_max = 2;
        return ci;
    };
    SchemaView view;
    TableSchema line;
    line.name = "vocline";
    line.row_count = 1000;
    line.columns = {int_col("line_id"), int_col("part_id"), str_col("type", false)};
    TableSchema part;
    part.name = "vocpart";
    part.row_count = 1000;
    part.columns = {int_col("part_id"), str_col("type", true), str_col("tag", false)};
    view.tables = {line, part};

    auto check = [&view](const std::string& sql) -> std::string
    {
        const BoundQuery q = SqlFrontend::instance().bind(sql);
        REQUIRE(q.valid, "vocabulary fixture binds: " + sql + " -- " + q.error);
        return q.valid ? undeclared_vocabulary_column(q, view) : std::string("<unbound>");
    };
    const std::string join =
        "select count(*) from vocline c join vocpart d on c.part_id = d.part_id";
    REQUIRE(check(join + " where d.type = 'TIN'").empty(),
            "vocabulary: a declared-vocabulary filter passes");
    REQUIRE(check(join + " where d.type = 'TIN' or c.type = 'AIR'") == "vocline.type",
            "vocabulary: an undeclared filter inside an OR tree is caught, alias resolved");
    REQUIRE(check("select count(*) from vocline c join vocpart d on c.type = d.tag") != "",
            "vocabulary: an undeclared join key is caught");
    REQUIRE(check("select c.type, count(*) from vocline c group by c.type").empty(),
            "vocabulary: GROUP BY and projection of an undeclared column pass");
    REQUIRE(check("select count(*) from vocline c where c.line_id < "
                  "(select count(*) from vocline where type = 'AIR')")
                == "vocline.type",
            "vocabulary: an undeclared filter inside a scalar subquery is caught");
    // Correlated scalar subqueries: the binder consumes the correlation equality
    // (it is no local filter), so only the correlation branch can see its keys.
    REQUIRE(check("select count(*) from vocline c where c.line_id < "
                  "(select max(d.part_id) from vocpart d where d.tag = c.type)")
                == "vocline.type",
            "vocabulary: an undeclared outer correlation column is caught");
    REQUIRE(check("select count(*) from vocpart o where o.part_id < "
                  "(select max(i.part_id) from vocpart i where i.tag = o.type)")
                == "vocpart.tag",
            "vocabulary: an undeclared inner correlation key is caught");
}

// The service's default route is the one the advisor prices (orq).
// PlannerConfig{} is exactly what the gateway value-initializes at startup.
void test_default_route_is_orq()
{
    const char* saved = std::getenv("PRIVDEX_EXECUTION_ROUTE");
    const std::string saved_value = saved != nullptr ? saved : "";
    unsetenv("PRIVDEX_EXECUTION_ROUTE");
    REQUIRE(resolve_execution_route(std::nullopt, PlannerConfig{}) == ExecutionRoute::kOrq,
            "route: the runtime default resolves to orq");
    REQUIRE(resolve_execution_route(ExecutionRoute::kBase, PlannerConfig{})
                == ExecutionRoute::kBase,
            "route: an explicit base hint still selects base");
    if (saved != nullptr)
    {
        setenv("PRIVDEX_EXECUTION_ROUTE", saved_value.c_str(), 1);
    }
    REQUIRE(AdvisorParams{}.execution_route == PlannerConfig{}.default_execution_route,
            "route: the advisor prices the runtime default");
}

// On the orq route no lowered plan of any scored shape carries a materialized
// pairing join, and every price stays finite with c_pair = NaN; the base route
// (which pairs) is the negative control.
void test_route_violations_orq()
{
    SqlFrontend::instance().register_table("rvd", {{"id", "int32"}, {"cat", "int32"}}, "dimension");
    SqlFrontend::instance().register_table("rvf", {{"did", "int32"}, {"val", "int32"}}, "fact");
    constexpr int64_t kDimRows = 512;
    constexpr int64_t kFactRows = 4096;
    SchemaView view;
    {
        TableSchema d;
        d.name = "rvd";
        d.row_count = kDimRows;
        ColumnInfo id{"id"};
        id.domain_min = 0;
        id.domain_max = kDimRows - 1;
        id.is_primary_key = true;
        ColumnInfo cat{"cat"};
        cat.domain_min = 0;
        cat.domain_max = 3;
        d.columns = {id, cat};
        view.tables.push_back(std::move(d));
        TableSchema f;
        f.name = "rvf";
        f.row_count = kFactRows;
        ColumnInfo did{"did"};
        did.domain_min = 0;
        did.domain_max = kDimRows - 1;
        ColumnInfo val{"val"};
        val.domain_min = 0;
        val.domain_max = 9999;
        f.columns = {did, val};
        view.tables.push_back(std::move(f));
    }
    DataStats stats;
    {
        DataStats::Table d;
        d.row_count = kDimRows;
        std::vector<int64_t> id(kDimRows), cat(kDimRows);
        for (int64_t i = 0; i < kDimRows; ++i)
        {
            id[static_cast<size_t>(i)] = i;
            cat[static_cast<size_t>(i)] = i % 4;
        }
        d.columns["id"] = id;
        d.columns["cat"] = cat;
        stats.tables.emplace("rvd", std::move(d));
        DataStats::Table f;
        f.row_count = kFactRows;
        std::vector<int64_t> did(kFactRows), val(kFactRows);
        for (int64_t i = 0; i < kFactRows; ++i)
        {
            did[static_cast<size_t>(i)] = (i * 3) % kDimRows;
            val[static_cast<size_t>(i)] = (i * 41) % 10000;
        }
        f.columns["did"] = did;
        f.columns["val"] = val;
        stats.tables.emplace("rvf", std::move(f));
    }
    AdvisorParams params;
    params.eps_idx = 2.0;
    params.delta_total = 1e-8;
    params.rows_per_bin = 64;
    params.c_q = 2.889;
    params.c_compact = 4.85;
    params.c_pair = 0.4329;
    params.clip_bound = 1e9;
    Workload wl;
    for (const char* sql : {"select cat, sum(val) from rvf join rvd on did = id group by cat",
                            "select sum(val) from rvf where val < 2000",
                            "select count(*) from rvf join rvd on did = id where cat = 1"})
    {
        BoundQuery q = SqlFrontend::instance().bind(sql);
        REQUIRE(q.valid, "route-check query binds");
        wl.push_back(WorkloadQuery{std::move(q), 1.0 / 3.0});
    }
    const std::vector<Candidate> cands = {
        Candidate{IndexType::kIdx1, "rvd", {"id"}},
        Candidate{IndexType::kIdx1, "rvf", {"did"}},
        Candidate{IndexType::kIdx1, "rvf", {"val"}},
        Candidate{IndexType::kFlat, "rvf", {"did"}},
    };
    size_t checks = 0;
    {
        WhatIf orq(wl, view, stats, params);
        orq.enable_join_phantoms(cands);
        const auto v = orq.route_violations(cands, &checks);
        for (const auto& line : v) std::cerr << "route violation: " << line << "\n";
        REQUIRE(checks > 0, "route check lowered some plans");
        REQUIRE(v.empty(), "orq route: no pairing join and finite prices at c_pair = NaN");
    }
    AdvisorParams base_params = params;
    base_params.execution_route = ExecutionRoute::kBase;
    WhatIf base(wl, view, stats, base_params);
    base.enable_join_phantoms(cands);
    const auto bv = base.route_violations(cands);
    REQUIRE(!bv.empty(), "negative control: the base route's pairing join is reported");
    std::cout << "route check: orq " << checks << " plans clean; base route reports " << bv.size()
              << " violations\n";
}

// PRIVDEX_DELTA_EVAL moves delta_bound's evaluation point. With
// nondecreasing marginals (the paper's property (iv)) the step can only grow with the
// window, so frac:0.5 <= endpoint <= upper; "endpoint" equals unset bit for
// bit; malformed values throw.
void test_delta_eval_modes()
{
    SqlFrontend::instance().register_table(
        "e2d", {{"id", "int32"}, {"cat", "int32"}}, "dimension");
    SqlFrontend::instance().register_table(
        "e2f", {{"did", "int32"}, {"val", "int32"}}, "fact");
    constexpr int64_t kDimRows = 2048;
    constexpr int64_t kFactRows = 8192;
    constexpr int64_t kValDomain = 1 << 16;

    SchemaView view;
    {
        TableSchema d;
        d.name = "e2d";
        d.row_count = kDimRows;
        ColumnInfo id{"id"};
        id.domain_min = 0;
        id.domain_max = kDimRows - 1;
        id.is_primary_key = true;
        ColumnInfo cat{"cat"};
        cat.domain_min = 0;
        cat.domain_max = 3;
        d.columns = {id, cat};
        view.tables.push_back(std::move(d));
        TableSchema f;
        f.name = "e2f";
        f.row_count = kFactRows;
        ColumnInfo did{"did"};
        did.domain_min = 0;
        did.domain_max = kDimRows - 1;
        ColumnInfo val{"val"};
        val.domain_min = 0;
        val.domain_max = kValDomain - 1;
        f.columns = {did, val};
        view.tables.push_back(std::move(f));
    }
    DataStats stats;
    {
        DataStats::Table d;
        d.row_count = kDimRows;
        std::vector<int64_t> id(kDimRows), cat(kDimRows);
        for (int64_t i = 0; i < kDimRows; ++i)
        {
            id[static_cast<size_t>(i)] = i;
            cat[static_cast<size_t>(i)] = i % 4;
        }
        d.columns["id"] = id;
        d.columns["cat"] = cat;
        stats.tables.emplace("e2d", std::move(d));
        DataStats::Table f;
        f.row_count = kFactRows;
        std::vector<int64_t> did(kFactRows), val(kFactRows);
        for (int64_t i = 0; i < kFactRows; ++i)
        {
            did[static_cast<size_t>(i)] = i % kDimRows;
            val[static_cast<size_t>(i)] = (i * 37) % kValDomain;
        }
        f.columns["did"] = did;
        f.columns["val"] = val;
        stats.tables.emplace("e2f", std::move(f));
    }
    AdvisorParams params;
    params.eps_idx = 2.0;
    params.delta_total = 1e-8;
    params.rows_per_bin = 64;
    params.hilbert_bits = 6;
    params.idx6_hilbert_bits = 6;
    params.c_pair = 1.0;
    params.c_row = 1.0;
    params.c_q = 4.3;
    params.clip_bound = 1e9;

    Workload wl;
    {
        BoundQuery q = SqlFrontend::instance().bind(
            "select cat, sum(val) from e2f join e2d on did = id group by cat");
        REQUIRE(q.valid, "delta-eval join query binds");
        wl.push_back(WorkloadQuery{std::move(q), 0.5});
        BoundQuery qf = SqlFrontend::instance().bind("select sum(val) from e2f where val < 4096");
        REQUIRE(qf.valid, "delta-eval filter query binds");
        wl.push_back(WorkloadQuery{std::move(qf), 0.5});
    }
    const std::vector<Candidate> cands = {
        Candidate{IndexType::kIdx1, "e2d", {"id"}},
        Candidate{IndexType::kIdx1, "e2f", {"did"}},
        Candidate{IndexType::kIdx1, "e2f", {"val"}},
        Candidate{IndexType::kFlat, "e2f", {"val"}},
    };
    auto delta_at = [&](const char* mode)
    {
        if (mode == nullptr) unsetenv("PRIVDEX_DELTA_EVAL");
        else setenv("PRIVDEX_DELTA_EVAL", mode, 1);
        WhatIf whatif(wl, view, stats, params);
        whatif.enable_join_phantoms(cands);
        const double d = whatif.delta_bound(cands);
        unsetenv("PRIVDEX_DELTA_EVAL");
        return d;
    };
    const double unset = delta_at(nullptr);
    const double endpoint = delta_at("endpoint");
    const double half = delta_at("frac:0.5");
    const double upper = delta_at("upper");
    REQUIRE(unset > 0.0, "delta-eval fixture has a window-carrying plan");
    REQUIRE(endpoint == unset, "PRIVDEX_DELTA_EVAL=endpoint is the deployed bound bit for bit");
    REQUIRE(half <= endpoint * (1.0 + 1e-12), "step below the endpoint is no larger (iv)");
    REQUIRE(upper >= endpoint, "step at the public upper bound is no smaller (iv)");
    setenv("PRIVDEX_DELTA_SHAPES", "scored", 1);
    const double scored = delta_at(nullptr);
    const double scored_upper = delta_at("upper");
    unsetenv("PRIVDEX_DELTA_SHAPES");
    REQUIRE(scored >= endpoint, "scored shapes only add jobs: the bound can only grow");
    REQUIRE(scored_upper >= scored, "scored shapes: upper is no smaller than endpoint (iv)");
    REQUIRE(delta_at(nullptr) == unset, "unsetting PRIVDEX_DELTA_SHAPES restores the deployed bound");
    std::cout << "delta_eval scored endpoint=" << scored << " scored upper=" << scored_upper << "\n";
    setenv("PRIVDEX_DELTA_SHAPES", "all", 1);
    bool shape_threw = false;
    try
    {
        (void)delta_at(nullptr);
    }
    catch (const std::invalid_argument&)
    {
        shape_threw = true;
    }
    unsetenv("PRIVDEX_DELTA_SHAPES");
    REQUIRE(shape_threw, "unknown PRIVDEX_DELTA_SHAPES value is rejected");
    std::cout << "delta_eval frac0.5=" << half << " endpoint=" << endpoint << " upper=" << upper
              << "\n";
    bool threw = false;
    try
    {
        (void)delta_at("frac:1.5");
    }
    catch (const std::invalid_argument&)
    {
        threw = true;
    }
    REQUIRE(threw, "PRIVDEX_DELTA_EVAL=frac:1.5 is rejected");
    threw = false;
    try
    {
        (void)delta_at("top");
    }
    catch (const std::invalid_argument&)
    {
        threw = true;
    }
    REQUIRE(threw, "unknown PRIVDEX_DELTA_EVAL value is rejected");
    unsetenv("PRIVDEX_DELTA_EVAL");
}

// ---------------------------------------------------------------------------
// Per-round sensitivity: WhatIf::round_delta_bound prices exactly the designs
// one selection round scores, J_r(S) = {S} U {S + x + Phi(x, S) : x in
// pool_r(S)}, where Phi(x, S) are the join phantoms of candidate x.
// ---------------------------------------------------------------------------

/// Sets (nullptr: unsets) one environment variable for a scope and restores the
/// previous state on exit, so a diagnostic mode never leaks into the next test.
class ScopedEnv
{
public:
    ScopedEnv(const char* name, const char* value) : name_(name)
    {
        const char* old = std::getenv(name);
        had_old_ = old != nullptr;
        if (had_old_) old_ = old;
        if (value == nullptr) unsetenv(name);
        else setenv(name, value, 1);
    }
    ~ScopedEnv()
    {
        if (had_old_) setenv(name_, old_.c_str(), 1);
        else unsetenv(name_);
    }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

private:
    const char* name_;
    bool had_old_ = false;
    std::string old_;
};

/// Round input for `prefix`: the pool is every candidate whose table the prefix
/// leaves free, in candidate order (run_private_selection's feasible set).
RoundDeltaInput round_input(const Design& prefix, const std::vector<Candidate>& cands)
{
    RoundDeltaInput in;
    in.round = static_cast<int>(prefix.size()) + 1;
    in.prefix = prefix;
    for (const Candidate& c : cands)
    {
        if (!prefix.count(c.table)) in.pool.push_back(&c);
    }
    return in;
}

double max_round_delta(const std::vector<RoundDeltaResult>& rs)
{
    double m = 0.0;
    for (const auto& r : rs) m = std::max(m, r.delta);
    return m;
}

/// Pins the job set of one input whose every aux builds: S is probed on each
/// of its |S| tables and every S + x on all |S| + 1 of its tables (when T is
/// in S both score terms read T's windows), and every table of S
/// and of the pool gets a Delta_T.
void check_round_job_set(const RoundDeltaInput& in, const RoundDeltaResult& r,
                         const std::string& at)
{
    const size_t s = in.prefix.size();
    const size_t pool = in.pool.size();
    REQUIRE(r.aux_missing_prefix == 0 && r.aux_missing_pool == 0, at + ": every aux builds");
    REQUIRE(r.designs == 1 + pool, at + ": |J_r(S)| = 1 + |pool|");
    REQUIRE(r.jobs == s + (s + 1) * pool, at + ": jobs = |S| + (|S| + 1) |pool|");
    std::set<std::string> tables;
    for (const auto& [t, c] : in.prefix)
    {
        (void)c;
        tables.insert(t);
    }
    for (const Candidate* x : in.pool) tables.insert(x->table);
    std::set<std::string> keys;
    for (const auto& [t, d] : r.delta_by_table)
    {
        (void)d;
        keys.insert(t);
    }
    REQUIRE(keys == tables, at + ": a Delta_T for every prefix and pool table");
}

/// Inputs, data and candidates of one round-audit fixture. WhatIf keeps
/// references into it, so a fixture must not move once a WhatIf reads it.
struct RoundFixture
{
    SchemaView view;
    DataStats stats;
    AdvisorParams params;
    Workload wl;
    std::vector<Candidate> cands;
};

ColumnInfo round_column(const char* name, int64_t dmax, bool pk = false)
{
    ColumnInfo c{name};
    c.domain_min = 0;
    c.domain_max = dmax;
    c.is_primary_key = pk;
    return c;
}

void add_round_table(RoundFixture& f, const std::string& name, int64_t rows,
                     const std::vector<ColumnInfo>& cols,
                     const std::function<int64_t(size_t, int64_t)>& gen)
{
    TableSchema ts;
    ts.name = name;
    ts.row_count = rows;
    ts.columns = cols;
    f.view.tables.push_back(ts);
    DataStats::Table t;
    t.row_count = rows;
    for (size_t ci = 0; ci < cols.size(); ++ci)
    {
        std::vector<int64_t> v(static_cast<size_t>(rows));
        for (int64_t r = 0; r < rows; ++r) v[static_cast<size_t>(r)] = gen(ci, r);
        t.columns[cols[ci].name] = std::move(v);
    }
    f.stats.tables[name] = std::move(t);
}

void add_round_query(RoundFixture& f, const std::string& sql, double weight)
{
    BoundQuery q = SqlFrontend::instance().bind(sql);
    REQUIRE(q.valid, "round fixture query binds: " + sql);
    f.wl.push_back(WorkloadQuery{std::move(q), weight});
}

AdvisorParams deployed_round_params()
{
    AdvisorParams p;
    p.eps_idx = 2.0;
    p.delta_total = 1e-8;
    p.rows_per_bin = 64;
    p.hilbert_bits = 6;
    p.idx6_hilbert_bits = 6;
    p.c_pair = 1.0;
    p.c_row = 1.0;
    p.c_q = 4.3;
    p.clip_bound = 1e9;
    return p;
}

/// The "deployed" degree-compaction profile of
/// run_delta_bound_degree_compact_gate -- one FK-FK SUM query whose plans carry a
/// degree compaction (the suppress-compaction flavour), one candidate.
RoundFixture degree_compact_round_fixture()
{
    SqlFrontend::instance().register_table(
        "rcm", {{"mkey", "int32"}, {"mval", "int32"}}, "fact");
    SqlFrontend::instance().register_table(
        "rcs", {{"skey", "int32"}, {"sflag", "int32"}}, "fact");
    constexpr int64_t kKeyWidth = 1024;
    constexpr int64_t kCountsRows = 16384;
    constexpr int64_t kFlagDomain = 64;
    constexpr int64_t kMatching = 72;
    RoundFixture f;
    add_round_table(f, "rcm", 100,
                    {round_column("mkey", kKeyWidth - 1), round_column("mval", 1023)},
                    [](size_t c, int64_t r) { return c == 0 ? r % kKeyWidth : r; });
    add_round_table(f, "rcs", kCountsRows,
                    {round_column("skey", kKeyWidth - 1), round_column("sflag", kFlagDomain - 1)},
                    [](size_t c, int64_t r)
                    {
                        if (c == 0) return r % kKeyWidth;
                        return r < kMatching ? r % 4 : 4 + r % (kFlagDomain - 4);
                    });
    f.params.eps_idx = 2.0;
    f.params.delta_total = 1e-8;
    f.params.rows_per_bin = 256;
    f.params.hilbert_bits = 10;
    f.params.idx6_hilbert_bits = 6;
    f.params.c_pair = 0.4329;
    f.params.c_row = 1.0;
    f.params.c_q = 2.889;
    f.params.c_compact = 4.85;
    f.params.clip_bound = 1e9;
    add_round_query(f, "select sum(mval) from rcm join rcs on mkey = skey where sflag < 4", 1.0);
    f.cands = {Candidate{IndexType::kIdx1, "rcs", {"sflag"}}};
    return f;
}

/// One table, every index family, two filter queries, no joins.
RoundFixture one_table_round_fixture()
{
    SqlFrontend::instance().register_table(
        "rot", {{"ra", "int32"}, {"rb", "int32"}, {"rc", "int32"}}, "fact");
    constexpr int64_t kRows = 8192;
    RoundFixture f;
    add_round_table(f, "rot", kRows,
                    {round_column("ra", kRows - 1), round_column("rb", 4095),
                     round_column("rc", 1023)},
                    [](size_t c, int64_t r)
                    { return c == 0 ? r : c == 1 ? (r * 37) % 4096 : r % 1024; });
    f.params = deployed_round_params();
    add_round_query(f, "select sum(rc) from rot where ra < 3000 and rb < 1000", 0.5);
    add_round_query(f, "select count(*) from rot where rb < 500", 0.5);
    f.cands = {
        Candidate{IndexType::kIdx1, "rot", {"ra"}},
        Candidate{IndexType::kIdx1, "rot", {"rb"}},
        Candidate{IndexType::kIdx2, "rot", {"ra", "rb"}},
        Candidate{IndexType::kIdx6, "rot", {"ra", "rb"}},
        Candidate{IndexType::kFlat, "rot", {"rb"}},
    };
    return f;
}

/// A dimension `d` (id pk, cat) and a fact `f` (did -> d.id, val): the geometry
/// of test_delta_eval_modes. Queries are added by the caller.
RoundFixture two_table_round_fixture(const std::string& d, const std::string& fact)
{
    SqlFrontend::instance().register_table(d, {{"id", "int32"}, {"cat", "int32"}}, "dimension");
    SqlFrontend::instance().register_table(fact, {{"did", "int32"}, {"val", "int32"}}, "fact");
    constexpr int64_t kDimRows = 2048;
    constexpr int64_t kFactRows = 8192;
    constexpr int64_t kValDomain = 1 << 16;
    RoundFixture f;
    add_round_table(f, d, kDimRows,
                    {round_column("id", kDimRows - 1, true), round_column("cat", 3)},
                    [](size_t c, int64_t r) { return c == 0 ? r : r % 4; });
    add_round_table(f, fact, kFactRows,
                    {round_column("did", kDimRows - 1), round_column("val", kValDomain - 1)},
                    [](size_t c, int64_t r)
                    { return c == 0 ? r % kDimRows : (r * 37) % kValDomain; });
    f.params = deployed_round_params();
    f.cands = {
        Candidate{IndexType::kIdx1, d, {"id"}},
        Candidate{IndexType::kIdx1, fact, {"did"}},
        Candidate{IndexType::kIdx1, fact, {"val"}},
        Candidate{IndexType::kFlat, fact, {"val"}},
        Candidate{IndexType::kIdx6, fact, {"did", "val"}},
    };
    return f;
}

/// The three-table geometry of run_delta_bound_three_table_round3 ("unit-cost"
/// profile): fact `f` (fa -> a.aid, fd -> d.did, val), a 3-way join query and a
/// filter whose window sits one row below the scan gate. Candidates: a(aid),
/// d(did), f(fa), f(fd), f(val).
RoundFixture three_table_round_fixture(const std::string& a, const std::string& d,
                                       const std::string& fact)
{
    SqlFrontend::instance().register_table(a, {{"aid", "int32"}, {"ca", "int32"}}, "dimension");
    SqlFrontend::instance().register_table(d, {{"did", "int32"}, {"cd", "int32"}}, "dimension");
    SqlFrontend::instance().register_table(
        fact, {{"fa", "int32"}, {"fd", "int32"}, {"val", "int32"}}, "fact");
    constexpr int64_t kARows = 8192;
    constexpr int64_t kDRows = 4096;
    constexpr int64_t kFRows = 65536;
    RoundFixture f;
    add_round_table(f, a, kARows, {round_column("aid", kARows - 1, true), round_column("ca", 3)},
                    [](size_t c, int64_t r) { return c == 0 ? r : r % 4; });
    add_round_table(f, d, kDRows, {round_column("did", kDRows - 1, true), round_column("cd", 3)},
                    [](size_t c, int64_t r) { return c == 0 ? r : r % 4; });
    add_round_table(f, fact, kFRows,
                    {round_column("fa", kARows - 1), round_column("fd", kDRows - 1),
                     round_column("val", kFRows - 1)},
                    [](size_t c, int64_t r)
                    { return c == 0 ? r % kARows : c == 1 ? r % kDRows : r; });
    f.params.eps_idx = 500.0;
    f.params.delta_total = 1e-5;
    f.params.rows_per_bin = 256;
    f.params.hilbert_bits = 10;
    f.params.idx6_hilbert_bits = 10;
    f.params.c_pair = 1.0;
    f.params.c_row = 1.0;
    f.params.c_q = 1.0;
    f.params.clip_bound = 1e9;
    add_round_query(f, "select ca, sum(val) from " + fact + " join " + a + " on fa = aid join " + d
                           + " on fd = did group by ca",
                    1.0);
    add_round_query(
        f, "select sum(fa) from " + fact + " where val <= " + std::to_string(kFRows - 2), 1.0);
    f.cands = {
        Candidate{IndexType::kIdx1, a, {"aid"}},
        Candidate{IndexType::kIdx1, d, {"did"}},
        Candidate{IndexType::kIdx1, fact, {"fa"}},
        Candidate{IndexType::kIdx1, fact, {"fd"}},
        Candidate{IndexType::kIdx1, fact, {"val"}},
    };
    return f;
}

void check_round1_equals_delta_bound(RoundFixture& f, const std::string& label, bool round2)
{
    WhatIf whatif(f.wl, f.view, f.stats, f.params);
    whatif.enable_join_phantoms(f.cands);
    const std::vector<RoundDeltaInput> r1 = {round_input(Design{}, f.cands)};
    for (const char* mode : {static_cast<const char*>(nullptr), "endpoint", "frac:0.5", "upper"})
    {
        const ScopedEnv eval("PRIVDEX_DELTA_EVAL", mode);
        const std::string at = label + " [" + (mode ? mode : "unset") + "]";
        const double db = whatif.delta_bound(f.cands);
        REQUIRE(db > 0.0, at + ": fixture has a window-carrying plan");
        for (const bool top : {true, false})
        {
            const auto rd = whatif.round_delta_bound(r1, top);
            REQUIRE(rd.size() == 1, at + ": one result per input");
            if (rd.size() != 1) continue;
            REQUIRE(rd[0].delta == db, at + ": Delta_1(empty) == delta_bound, bit for bit");
            REQUIRE(rd[0].designs == 1 + f.cands.size(), at + ": |J_1| = 1 + |pool|");
            REQUIRE(rd[0].argmax_table == f.cands[0].table, at + ": argmax is the only table");
        }
        if (round2)
        {
            Design s;
            s[f.cands[0].table] = &f.cands[0];
            const auto rd2 = whatif.round_delta_bound({round_input(s, f.cands)});
            REQUIRE(rd2.size() == 1 && rd2[0].delta == db,
                    at + ": Delta_2({x}) == delta_bound (empty pool)");
            REQUIRE(rd2.size() == 1 && rd2[0].designs == 1 && rd2[0].jobs == 1,
                    at + ": round 2 prices the prefix alone");
        }
        std::cout << "round delta " << label << " [" << (mode ? mode : "unset")
                  << "] delta_bound=" << db << "\n";
    }
    const ScopedEnv eval("PRIVDEX_DELTA_EVAL", "upper");
    set_advisor_threads(1);
    const auto seq = whatif.round_delta_bound(r1);
    set_advisor_threads(8);
    const auto par = whatif.round_delta_bound(r1);
    set_advisor_threads(0);
    REQUIRE(seq == par, label + ": round_delta_bound is thread-count invariant");
}

// With every candidate on one table and no join phantoms, J_1(empty) is
// delta_bound's job set, so the two agree bit for bit in every evaluation mode
// (top_others has no non-probed table to move).
void test_round_delta_single_table_equals_delta_bound()
{
    RoundFixture compact = degree_compact_round_fixture();
    check_round1_equals_delta_bound(compact, "degree-compact", true);
    RoundFixture one = one_table_round_fixture();
    check_round1_equals_delta_bound(one, "one-table", false);
}

// With two tables and one usable query, J_1(empty) and the J_2({y}) together
// are exactly delta_bound's job set, so max(Delta_1, max_y Delta_2) ==
// delta_bound bit for bit at top_others = false in every mode. top_others raises
// the base of the other tables in the upper mode, which every round uses. Each
// input's job set is pinned (a max over all inputs would hide
// a probe missing from one input), each batched result equals its own
// single-input call, and the round-1 phantom designs are priced (the result
// differs from a WhatIf without phantoms).
void test_round_delta_two_table_exact()
{
    RoundFixture f = two_table_round_fixture("l2d", "l2f");
    add_round_query(f, "select cat, sum(val) from l2f join l2d on did = id where val < 4096 "
                       "group by cat",
                    1.0);
    WhatIf whatif(f.wl, f.view, f.stats, f.params);
    whatif.enable_join_phantoms(f.cands);
    WhatIf no_phantoms(f.wl, f.view, f.stats, f.params);
    std::vector<RoundDeltaInput> inputs = {round_input(Design{}, f.cands)};
    for (const Candidate& y : f.cands)
    {
        Design s;
        s[y.table] = &y;
        inputs.push_back(round_input(s, f.cands));
    }
    for (const char* mode : {static_cast<const char*>(nullptr), "frac:0.5", "upper"})
    {
        const ScopedEnv eval("PRIVDEX_DELTA_EVAL", mode);
        const std::string at = std::string("two-table [") + (mode ? mode : "unset") + "]";
        double db = 0.0;
        double db_scored = 0.0;
        {
            const ScopedEnv shapes("PRIVDEX_DELTA_SHAPES", nullptr);
            db = whatif.delta_bound(f.cands);
        }
        {
            const ScopedEnv shapes("PRIVDEX_DELTA_SHAPES", "scored");
            db_scored = whatif.delta_bound(f.cands);
        }
        REQUIRE(db > 0.0, at + ": fixture has a window-carrying plan");
        REQUIRE(db == db_scored, at + ": two tables, so the scored shapes add nothing");
        const auto flat = whatif.round_delta_bound(inputs, false);
        const auto top = whatif.round_delta_bound(inputs, true);
        REQUIRE(flat.size() == inputs.size() && top.size() == inputs.size(),
                at + ": one result per input");
        if (flat.size() != inputs.size() || top.size() != inputs.size()) continue;
        REQUIRE(max_round_delta(flat) == db,
                at + ": max over rounds 1-2 == delta_bound, bit for bit");
        const bool upper = mode != nullptr && std::string(mode) == "upper";
        bool some_round2_positive = false;
        bool some_top_strict = false;
        for (size_t k = 0; k < inputs.size(); ++k)
        {
            const std::string in_at = at + " input " + std::to_string(k);
            check_round_job_set(inputs[k], top[k], in_at);
            REQUIRE(flat[k].jobs == top[k].jobs && flat[k].designs == top[k].designs,
                    in_at + ": top_others does not change the job set");
            const auto single = whatif.round_delta_bound({inputs[k]}, true);
            REQUIRE(single.size() == 1 && single[0] == top[k],
                    in_at + ": a batched result equals its own single-input call");
            REQUIRE(flat[k].delta <= db, in_at + ": every round 1-2 value <= delta_bound");
            REQUIRE(top[k].delta >= flat[k].delta, in_at + ": top_others never lowers Delta_r");
            if (!upper)
            {
                REQUIRE(top[k] == flat[k], in_at + ": top_others is inert outside the upper mode");
            }
            if (top[k].delta > flat[k].delta) some_top_strict = true;
            if (k > 0 && flat[k].delta > 0.0) some_round2_positive = true;
        }
        REQUIRE(some_round2_positive, at + ": some round-2 prefix has a positive Delta_2");
        if (upper)
        {
            REQUIRE(some_top_strict, at + ": top_others raises some Delta_r strictly");
            REQUIRE(max_round_delta(top) > max_round_delta(flat),
                    at + ": top_others raises max_r Delta_r");
        }
        // Round 1 prices {x} + Phi(x, empty); without phantoms those designs
        // are plain solos, so the per-table steps must differ.
        const auto r1_plain = no_phantoms.round_delta_bound({inputs[0]}, true);
        REQUIRE(top[0].phantom_steps > 0, at + ": some round-1 step comes from a phantom design");
        REQUIRE(r1_plain.size() == 1 && r1_plain[0].phantom_steps == 0
                    && r1_plain[0].delta_by_table != top[0].delta_by_table,
                at + ": Phi(x, S) changes a round-1 Delta_T");
        std::cout << std::setprecision(17) << "round delta two-table [" << (mode ? mode : "unset")
                  << "] delta_bound=" << db << " max_r Delta_r(top_others)=" << max_round_delta(top)
                  << " r1 phantom_steps=" << top[0].phantom_steps << " r1 Delta_T(phantoms):";
        for (const auto& [t, d] : top[0].delta_by_table) std::cout << " " << t << "=" << d;
        std::cout << " (no phantoms):";
        for (const auto& [t, d] : r1_plain[0].delta_by_table) std::cout << " " << t << "=" << d;
        std::cout << std::setprecision(6) << "\n";
    }
}

// Three-table designs of round 3. Round-3 values are positive, rounds 1-2 stay
// under delta_bound at the upper point with the scored shapes
// (PRIVDEX_DELTA_SHAPES=scored) at top_others = false (no tolerance), top_others never
// lowers a value, and one-row neighbours of the very gains a round-3 prefix
// scores move by at most Delta_3. The job set is pinned, and every (design D of
// J_3(S), table T of D) term is checked against an independent single-design
// price: the input {D - T, pool {D[T]}} prices D on T as the pool candidate's
// own table, so its Delta_T is exactly 4 sum_q w_q A_q^D(T) (no J_3 design here
// carries a phantom: every join partner is in S) and Delta_T(S) must be at
// least that, bit for bit.
void test_round_delta_three_table_round3()
{
    RoundFixture f = three_table_round_fixture("r3a", "r3d", "r3f");
    WhatIf whatif(f.wl, f.view, f.stats, f.params);
    whatif.enable_join_phantoms(f.cands);
    const ScopedEnv eval("PRIVDEX_DELTA_EVAL", "upper");

    Design dims;
    dims["r3a"] = &f.cands[0];
    dims["r3d"] = &f.cands[1];
    Design fact_dim;
    fact_dim["r3f"] = &f.cands[2];
    fact_dim["r3d"] = &f.cands[1];
    const std::vector<RoundDeltaInput> r3_inputs = {round_input(dims, f.cands),
                                                    round_input(fact_dim, f.cands)};
    const auto r3 = whatif.round_delta_bound(r3_inputs, true);
    const auto r3_flat = whatif.round_delta_bound(r3_inputs, false);
    REQUIRE(r3.size() == 2 && r3_flat.size() == 2, "three-table: one result per round-3 input");
    if (r3.size() != 2 || r3_flat.size() != 2) return;
    for (size_t k = 0; k < r3.size(); ++k)
    {
        REQUIRE(r3[k].delta > 0.0, "three-table: Delta_3 is positive");
        REQUIRE(r3[k].delta >= r3_flat[k].delta, "three-table: top_others never lowers Delta_3");
        check_round_job_set(r3_inputs[k], r3[k], "three-table r3 input " + std::to_string(k));
        REQUIRE(r3[k].phantom_steps == 0, "three-table: no J_3 design carries a phantom");
    }
    REQUIRE(r3[0].jobs == 2 + 3 * 3 && r3[1].jobs == 2 + 3 * 1,
            "three-table: jobs = 11 (dims, pool 3) and 5 (fact+dim, pool 1)");

    // The oracle runs on a WhatIf without phantoms: {D - T} + D[T] could gain a
    // phantom that D itself does not carry. Every J_3 design here is
    // phantom-free (S never carries one, and x's join partners are all in S),
    // so both instances must price J_3 identically.
    WhatIf oracle(f.wl, f.view, f.stats, f.params);
    REQUIRE(oracle.round_delta_bound(r3_inputs, true) == r3,
            "three-table: J_3 priced without phantoms is identical (no J_3 phantom)");
    size_t oracle_checks = 0;
    size_t oracle_prefix_terms = 0;
    for (size_t k = 0; k < r3_inputs.size(); ++k)
    {
        const RoundDeltaInput& in = r3_inputs[k];
        std::vector<Design> js = {in.prefix};
        for (const Candidate* x : in.pool)
        {
            Design d = in.prefix;
            d[x->table] = x;
            js.push_back(d);
        }
        for (const Design& d : js)
        {
            for (const auto& [t, c] : d)
            {
                RoundDeltaInput single;
                single.round = 3;
                single.prefix = d;
                single.prefix.erase(t);
                single.pool = {c};
                const auto o = oracle.round_delta_bound({single}, true);
                REQUIRE(o.size() == 1, "three-table: one oracle result");
                if (o.size() != 1) continue;
                const double term = o[0].delta_by_table.at(t);
                ++oracle_checks;
                if (in.prefix.count(t) && d.size() > in.prefix.size() && term > 0.0)
                {
                    ++oracle_prefix_terms;
                }
                REQUIRE(r3[k].delta_by_table.at(t) >= term,
                        "three-table: Delta_T(S) >= the single-design term of every J_3 design");
            }
        }
    }
    REQUIRE(oracle_checks == (2 + 3 * 3) + (2 + 3 * 1),
            "three-table: one oracle term per (design, table) job");
    REQUIRE(oracle_prefix_terms > 0,
            "three-table: some S + x design has a positive step on a prefix table");

    std::vector<RoundDeltaInput> r12_inputs = {round_input(Design{}, f.cands)};
    for (const Candidate& y : f.cands)
    {
        Design s;
        s[y.table] = &y;
        r12_inputs.push_back(round_input(s, f.cands));
    }
    double scored_upper = 0.0;
    {
        const ScopedEnv shapes("PRIVDEX_DELTA_SHAPES", "scored");
        scored_upper = whatif.delta_bound(f.cands);
    }
    const auto r12_flat = whatif.round_delta_bound(r12_inputs, false);
    const auto r12_top = whatif.round_delta_bound(r12_inputs, true);
    for (size_t k = 0; k < r12_flat.size() && k < r12_top.size(); ++k)
    {
        REQUIRE(r12_flat[k].delta <= scored_upper,
                "three-table: Delta_r <= the scored delta_bound for |S| <= 1");
        REQUIRE(r12_top[k].delta >= r12_flat[k].delta,
                "three-table: top_others never lowers Delta_r");
    }

    // Every gain a round-3 prefix scores moves by at most Delta_3(S) under a
    // one-row neighbour.
    struct Probe
    {
        const Candidate* x;
        const Design* s;
        double bound;
        double base;
    };
    std::vector<Probe> probes;
    for (size_t k = 0; k < r3_inputs.size(); ++k)
    {
        for (const Candidate* x : r3_inputs[k].pool)
        {
            probes.push_back({x, &r3_inputs[k].prefix, r3[k].delta,
                              whatif.gain(*x, r3_inputs[k].prefix)});
        }
    }
    REQUIRE(std::any_of(probes.begin(), probes.end(), [](const Probe& p) { return p.base > 0.0; }),
            "three-table: some round-3 gain is positive (non-vacuous)");
    double worst_ratio = 0.0;
    auto check_neighbor = [&](const DataStats& stats_n, const char* what)
    {
        WhatIf neighbor(f.wl, f.view, stats_n, f.params);
        neighbor.enable_join_phantoms(f.cands);
        for (const Probe& p : probes)
        {
            const double moved = std::abs(neighbor.gain(*p.x, *p.s) - p.base);
            REQUIRE(moved <= p.bound * (1.0 + 1e-9), what);
            worst_ratio = std::max(worst_ratio, moved / p.bound);
        }
    };
    {
        DataStats stats_n = f.stats;
        stats_n.tables.at("r3f").columns.at("val")[65535] = 0;
        check_neighbor(stats_n, "three-table: gate-boundary neighbour stays under Delta_3");
    }
    std::mt19937_64 rng(20261101);
    for (int t = 0; t < 9; ++t)
    {
        DataStats stats_n = f.stats;
        auto& fact = stats_n.tables.at("r3f");
        const auto row = static_cast<size_t>(rng() % 65536);
        const char* col = t % 3 == 0 ? "fa" : t % 3 == 1 ? "fd" : "val";
        const int64_t span = t % 3 == 0 ? 8192 : t % 3 == 1 ? 4096 : 65536;
        fact.columns.at(col)[row] = static_cast<int64_t>(rng() % static_cast<uint64_t>(span));
        check_neighbor(stats_n, "three-table: random neighbour stays under Delta_3");
    }
    std::cout << "round delta three-table: Delta_3 dims=" << r3[0].delta
              << " fact+dim=" << r3[1].delta << " (top_others off " << r3_flat[0].delta << ", "
              << r3_flat[1].delta << ") scored delta_bound=" << scored_upper
              << " worst move/Delta_3=" << worst_ratio << "\n";
}

// A design of three indexes: a round-3 prefix {a, b} roots the subquery's chain so
// that t's filter window bounds every later join. In this round the per-round bound
// Delta_3({a, b}) is larger than the floor, so it sets the noise scale; it covers
// the gain change of a one-row neighbour.
void test_round_delta_three_indexes()
{
    constexpr int kP = 80;
    constexpr int64_t kX = 32768;
    constexpr int64_t kNT = 16384;
    constexpr int64_t kNB = 4096;
    constexpr int64_t kNA = 2048;
    constexpr int64_t kNZ = 512;
    constexpr int64_t kNO = 100;
    RoundFixture f;
    auto add = [&](const std::string& name, int64_t rows, std::vector<ColumnInfo> cols,
                   const std::function<int64_t(size_t, int64_t)>& gen)
    {
        std::vector<std::pair<std::string, std::string>> fe;
        for (const auto& c : cols) fe.push_back({c.name, c.bit_width == 64 ? "int64" : "int32"});
        SqlFrontend::instance().register_table(name, fe, "");
        add_round_table(f, name, rows, cols, gen);
    };
    add("t", kNT, {round_column("tbk", kNB - 1), round_column("tf", 1023),
                   round_column("tv", (1 << 20) - 1)},
        [](size_t c, int64_t r) -> int64_t
        { return c == 0 ? r % kNB : c == 1 ? (r * 31) % 1024 : r; });
    add("b", kNB, {round_column("bk", kNB - 1, true), round_column("bak", kNA - 1)},
        [](size_t c, int64_t r) -> int64_t { return c == 0 ? r : (r * 3) % kNA; });
    add("a", kNA, {round_column("ak", kNA - 1, true), round_column("ax1", kX - 1)},
        [](size_t c, int64_t r) -> int64_t { return c == 0 ? r : (r * 13) % kX; });
    for (int i = 1; i <= kP; ++i)
    {
        const std::string n = std::to_string(i);
        add("x" + n, kX, {round_column(("xk" + n).c_str(), kX - 1, true),
                          round_column(("xn" + n).c_str(), kX - 1)},
            [](size_t c, int64_t r) -> int64_t { return c == 0 ? r : (r * 7) % kX; });
    }
    add("z", kNZ, {round_column("zk", std::max(kNA, kNB) - 1, true)},
        [](size_t, int64_t r) -> int64_t { return r * 4; });
    ColumnInfo oc = round_column("oc", int64_t{1} << 50);
    oc.bit_width = 64;
    add("o", kNO, {oc}, [](size_t, int64_t r) -> int64_t { return r; });

    f.params.epsilon_total = 3.0;
    f.params.delta_total = 1e-8;
    f.params.select_fraction = 0.3333333333;
    f.params.eps_sel = f.params.select_fraction * f.params.epsilon_total;
    f.params.eps_idx = f.params.epsilon_total - f.params.eps_sel;
    f.params.sensitivity_margin = 10.0;
    f.params.n_min = 1024;
    f.params.c_pair = 0.4329;
    f.params.c_row = 1.0;
    f.params.c_q = 2.889;
    f.params.c_compact = 4.85;
    f.params.rows_per_bin = 256;
    f.params.hilbert_bits = 10;
    f.params.idx6_hilbert_bits = 6;
    f.params.clip_bound = 0.0;

    std::string inner = "select sum(tv) from ";
    for (int i = kP; i >= 1; --i) inner += "x" + std::to_string(i) + ", ";
    inner += "a, b, t where tbk = bk and bak = ak and ax1 = xk1";
    for (int i = 1; i < kP; ++i)
    {
        inner += " and xn" + std::to_string(i) + " = xk" + std::to_string(i + 1);
    }
    inner += " and tf < 100";
    add_round_query(f, "select count(*) from o where oc > (" + inner + ")", 0.25);
    add_round_query(f, "select count(*) from t where tf < 100", 0.25);
    add_round_query(f, "select count(*) from z, a where zk = ak", 0.25);
    add_round_query(f, "select count(*) from z, b where zk = bak", 0.25);
    f.cands = generate_candidates(f.wl, f.view, f.params);
    const Candidate* ct = nullptr;
    const Candidate* ca = nullptr;
    const Candidate* cb = nullptr;
    for (const Candidate& c : f.cands)
    {
        if (c.table == "t" && c.is_idx1() && c.attrs[0] == "tf") ct = &c;
        if (c.table == "a" && c.is_idx1() && c.attrs[0] == "ak") ca = &c;
        if (c.table == "b" && c.is_idx1() && c.attrs[0] == "bak") cb = &c;
    }
    REQUIRE(f.cands.size() == 3 && ct && ca && cb, "three indexes: candidates are t(tf), a(ak), b(bak)");
    if (!ct || !ca || !cb) return;

    WhatIf whatif(f.wl, f.view, f.stats, f.params);
    whatif.enable_join_phantoms(f.cands);
    double delta_hat = 0.0;
    {
        const ScopedEnv eval("PRIVDEX_DELTA_EVAL", nullptr);
        const ScopedEnv shapes("PRIVDEX_DELTA_SHAPES", nullptr);
        delta_hat = whatif.delta_bound(f.cands);
    }
    const double delta_dep = f.params.sensitivity_margin * delta_hat;
    REQUIRE(delta_hat > 0.0, "three indexes: delta-hat is positive");

    Design ab;
    ab["a"] = ca;
    ab["b"] = cb;
    std::vector<RoundDeltaResult> r3;
    std::vector<RoundDeltaResult> r3_flat;
    {
        const ScopedEnv eval("PRIVDEX_DELTA_EVAL", "upper");
        r3 = whatif.round_delta_bound({round_input(ab, f.cands)});
        r3_flat = whatif.round_delta_bound({round_input(ab, f.cands)}, false);
    }
    REQUIRE(r3.size() == 1 && r3_flat.size() == 1, "three indexes: one result");
    if (r3.size() != 1 || r3_flat.size() != 1) return;
    REQUIRE(r3[0].delta > delta_dep, "three indexes: the per-round bound sets the noise scale");
    REQUIRE(r3[0].argmax_table == "t", "three indexes: the step lives on t");
    // top_others moves the a/b windows (non-probed when t is probed) up one row.
    REQUIRE(r3[0].delta > r3_flat[0].delta, "three indexes: top_others raises Delta_3({a,b}) strictly");
    check_round_job_set(round_input(ab, f.cands), r3[0], "three indexes");

    // The selection's bound is round_delta_bound at (upper, top_others) bit
    // for bit whatever PRIVDEX_DELTA_EVAL says, at any thread count, and it
    // leaves delta_bound (the floor) untouched. Here it exceeds the floor, so
    // it raises this round's noise.
    const std::vector<const Candidate*> pool3 = round_input(ab, f.cands).pool;
    bool pinned = true;
    // "bogus" would throw if the pinned path read PRIVDEX_DELTA_EVAL at all.
    for (const char* mode :
         {static_cast<const char*>(nullptr), "endpoint", "frac:0.5", "upper", "bogus"})
    {
        const ScopedEnv eval("PRIVDEX_DELTA_EVAL", mode);
        pinned = pinned && whatif.selection_round_delta(ab, pool3) == r3[0].delta;
    }
    REQUIRE(pinned, "three indexes: selection_round_delta == round_delta_bound(upper, top_others), any env");
    {
        const ScopedEnv eval("PRIVDEX_DELTA_EVAL", nullptr);
        set_advisor_threads(1);
        const double seq = whatif.selection_round_delta(ab, pool3);
        set_advisor_threads(8);
        const double par = whatif.selection_round_delta(ab, pool3);
        set_advisor_threads(0);
        REQUIRE(seq == par && seq == r3[0].delta, "three indexes: selection_round_delta thread-invariant");
        const ScopedEnv shapes("PRIVDEX_DELTA_SHAPES", nullptr);
        REQUIRE(whatif.delta_bound(f.cands) == delta_hat,
                "three indexes: delta_bound unchanged after selection_round_delta");
    }

    // Neighbour: row 4 moves into the filter (tf 124 -> 5).
    const double base = whatif.gain(*ct, ab);
    DataStats stats_n = f.stats;
    auto& tf = stats_n.tables.at("t").columns.at("tf");
    REQUIRE(tf[4] == 124, "three indexes: neighbour row 4 holds tf = 124");
    tf[4] = 5;
    WhatIf neighbor(f.wl, f.view, stats_n, f.params);
    neighbor.enable_join_phantoms(f.cands);
    const double moved = std::abs(neighbor.gain(*ct, ab) - base);
    REQUIRE(moved > delta_dep, "three indexes: this neighbour needs the per-round bound");
    REQUIRE(moved <= r3[0].delta, "three indexes: the move stays under Delta_3");
    std::cout << std::setprecision(17) << "round delta three indexes p=" << kP << ": delta_hat=" << delta_hat
              << " floor=" << delta_dep << " Delta_3({a,b})=" << r3[0].delta
              << " (top_others off " << r3_flat[0].delta << ") move=" << moved
              << std::setprecision(6)
              << "\n";
}

// Realized designs map back to this run's candidates in round order (flat
// entries included, which candidates_from_config rejects); errors name
// the entry; realized_rounds rebuilds prefixes and feasible pools.
void test_round_audit_selection_order()
{
    RoundFixture f = two_table_round_fixture("sod", "sof");
    std::string err;
    auto through_file = [&](const std::vector<Candidate>& chosen, const char* name)
    {
        IndexAdvisorConfig cfg;
        REQUIRE(emit_config(chosen, f.view, f.params, cfg, err), "selection order: emit");
        const std::string path = write_temp(name, serialize_config(cfg) + "\n");
        IndexAdvisorConfig parsed;
        REQUIRE(parse_index_advisor_config(path, parsed, err), "selection order: parse");
        return parsed;
    };
    {
        const IndexAdvisorConfig cfg =
            through_file({f.cands[4], f.cands[0]}, "round_audit_order.json");
        std::vector<const Candidate*> order;
        REQUIRE(selection_order_from_config(cfg, f.cands, order, err),
                "selection order: IDX3 + IDX1 design maps");
        REQUIRE(order.size() == 2 && order[0] == &f.cands[4] && order[1] == &f.cands[0],
                "selection order: file order is kept");
        if (order.size() == 2)
        {
            const auto rounds = realized_rounds(f.cands, order);
            REQUIRE(rounds.size() == 2, "realized rounds: one per entry");
            if (rounds.size() == 2)
            {
                REQUIRE(rounds[0].round == 1 && rounds[0].prefix.empty()
                            && rounds[0].pool.size() == f.cands.size(),
                        "realized rounds: round 1 = empty prefix, every candidate");
                REQUIRE(rounds[1].round == 2 && rounds[1].prefix.size() == 1
                            && rounds[1].prefix.at("sof") == &f.cands[4]
                            && rounds[1].pool == std::vector<const Candidate*>{&f.cands[0]},
                        "realized rounds: round 2 pool = candidates on free tables, in order");
            }
        }
    }
    {
        const IndexAdvisorConfig cfg =
            through_file({f.cands[3], f.cands[0]}, "round_audit_flat.json");
        std::vector<const Candidate*> order;
        REQUIRE(selection_order_from_config(cfg, f.cands, order, err),
                "selection order: flat (special_index) entry maps");
        REQUIRE(order.size() == 2 && order[0] == &f.cands[3], "selection order: flat candidate");
        std::vector<Candidate> unused;
        REQUIRE(!candidates_from_config(cfg, f.view, unused, err),
                "candidates_from_config still rejects special_index");
    }
    {
        IndexAdvisorConfig cfg = through_file({f.cands[0]}, "round_audit_err.json");
        std::vector<const Candidate*> order;
        IndexAdvisorEntry unknown = cfg.entries[0];
        unknown.column = "cat";
        IndexAdvisorConfig bad{{unknown}};
        REQUIRE(!selection_order_from_config(bad, f.cands, order, err)
                    && err.find("indexes[0]") != std::string::npos,
                "selection order: an entry equal to no candidate is rejected");
        IndexAdvisorConfig twice = through_file({f.cands[1], f.cands[2]}, "round_audit_two.json");
        REQUIRE(!selection_order_from_config(twice, f.cands, order, err)
                    && err.find("indexes[1]") != std::string::npos,
                "selection order: a second entry on one table is rejected");
    }
    {
        // A selection run's own output maps back to its winners, in order.
        const SelectionConfig sc{1.0, 1e9, 1.0, false};
        const GainFn gain = [](const Candidate& c, const Design& d)
        { return 10.0 * static_cast<double>(c.attrs.size()) + static_cast<double>(d.size()); };
        dp::seed_dp_sampler(20261101);
        const RoundDeltaFn zero_bound = [](const Design&, const std::vector<const Candidate*>&)
        { return 0.0; };
        std::vector<Candidate> selected;
        {
            const CerrCapture quiet; // round_scale lines
            selected = run_private_selection(f.cands, sc, gain, zero_bound);
        }
        const IndexAdvisorConfig cfg = through_file(selected, "round_audit_selected.json");
        std::vector<const Candidate*> order;
        REQUIRE(selection_order_from_config(cfg, f.cands, order, err) && order.size() == 2,
                "selection order: a selection run's design maps");
        for (size_t i = 0; i < order.size() && i < selected.size(); ++i)
        {
            REQUIRE(order[i]->table == selected[i].table && order[i]->type == selected[i].type
                        && order[i]->attrs == selected[i].attrs,
                    "selection order: entry i is the round-i winner");
        }
    }
}

// Malformed inputs throw; non-buildable auxiliaries are counted apart for
// prefix members (an audit failure) and pool candidates (they price as no index).
void test_round_delta_input_validation()
{
    RoundFixture f = two_table_round_fixture("vad", "vaf");
    add_round_query(f, "select cat, sum(val) from vaf join vad on did = id group by cat", 0.5);
    add_round_query(f, "select sum(val) from vaf where val < 4096", 0.5);
    WhatIf whatif(f.wl, f.view, f.stats, f.params);
    whatif.enable_join_phantoms(f.cands);
    REQUIRE(whatif.round_delta_bound({}).empty(), "validation: no input, no result");
    auto throws = [&](const RoundDeltaInput& in)
    {
        try
        {
            (void)whatif.round_delta_bound({in});
        }
        catch (const std::invalid_argument&)
        {
            return true;
        }
        return false;
    };
    RoundDeltaInput null_slot;
    null_slot.prefix["vad"] = nullptr;
    REQUIRE(throws(null_slot), "validation: a null prefix slot throws");
    std::string lowering_what;
    try
    {
        (void)whatif.round_lowering_check({null_slot}, nullptr);
    }
    catch (const std::invalid_argument& e)
    {
        lowering_what = e.what();
    }
    REQUIRE(lowering_what.rfind("round_lowering_check: input 0", 0) == 0,
            "validation: round_lowering_check names itself in its errors");
    RoundDeltaInput wrong_key;
    wrong_key.prefix["vaf"] = &f.cands[0];
    REQUIRE(throws(wrong_key), "validation: a prefix slot keyed by another table throws");
    Design s;
    s["vad"] = &f.cands[0];
    RoundDeltaInput filled = round_input(s, f.cands);
    filled.pool.push_back(&f.cands[0]);
    REQUIRE(throws(filled), "validation: a pool candidate on a filled table throws");
    {
        const ScopedEnv eval("PRIVDEX_DELTA_EVAL", "top");
        REQUIRE(throws(round_input(Design{}, f.cands)),
                "validation: bad PRIVDEX_DELTA_EVAL throws");
    }

    DataStats broken = f.stats;
    broken.tables.at("vaf").columns.erase("val");
    WhatIf partial(f.wl, f.view, broken, f.params);
    partial.enable_join_phantoms(f.cands);
    const auto r1 = partial.round_delta_bound({round_input(Design{}, f.cands)});
    REQUIRE(r1.size() == 1 && r1[0].aux_missing_pool == 3 && r1[0].aux_missing_prefix == 0
                && r1[0].jobs == 2,
            "validation: three val candidates fail to build and price as no index");
    Design on_val;
    on_val["vaf"] = &f.cands[2];
    const auto r2 = partial.round_delta_bound({round_input(on_val, f.cands)});
    REQUIRE(r2.size() == 1 && r2[0].aux_missing_prefix == 2 && r2[0].aux_missing_pool == 0
                && r2[0].jobs == 1,
            "validation: a non-buildable prefix member is counted in every design");
}

// Two properties that the per-round bound uses: the forced pricing lowers exactly where the
// real plans lower; under one-row neighbours no J_r design changes whether a
// query lowers or which plan-family members run, and Delta_r is the identical
// value (it is public). A neighbour missing a column is the negative control
// for both comparisons.
void test_round_lowering_check()
{
    RoundFixture f = three_table_round_fixture("lca", "lcd", "lcf");
    WhatIf base(f.wl, f.view, f.stats, f.params);
    base.enable_join_phantoms(f.cands);
    const ScopedEnv eval("PRIVDEX_DELTA_EVAL", "upper");
    std::vector<RoundDeltaInput> inputs = {round_input(Design{}, f.cands)};
    for (const Candidate& y : f.cands)
    {
        Design s;
        s[y.table] = &y;
        inputs.push_back(round_input(s, f.cands));
    }
    Design dims;
    dims["lca"] = &f.cands[0];
    dims["lcd"] = &f.cands[1];
    inputs.push_back(round_input(dims, f.cands));
    Design fact_dim;
    fact_dim["lcf"] = &f.cands[4];
    fact_dim["lcd"] = &f.cands[1];
    inputs.push_back(round_input(fact_dim, f.cands));

    const auto stats = base.round_lowering_check(inputs, nullptr);
    REQUIRE(stats.size() == inputs.size(), "lowering check: one result per input");
    size_t designs = 0;
    size_t checks = 0;
    size_t forced_checks = 0;
    size_t mismatches = 0;
    for (const auto& s : stats)
    {
        designs += s.designs;
        checks += s.checks;
        forced_checks += s.forced_checks;
        mismatches += s.forced_mismatch + s.member_mismatch;
        for (const auto& m : s.mismatches) std::cerr << "lowering mismatch: " << m << "\n";
    }
    REQUIRE(designs > 0 && checks > 0 && forced_checks > 0, "lowering check: non-vacuous");
    REQUIRE(mismatches == 0, "lowering check: forced pricing lowers where the real plan lowers");
    // The base without top_others (delta_bound's) lowers the same way; the two must not be
    // confused, so both are checked with the base passed explicitly.
    size_t mismatches_top_off = 0;
    for (const auto& s : base.round_lowering_check(inputs, nullptr, false))
    {
        mismatches_top_off += s.forced_mismatch + s.member_mismatch;
    }
    REQUIRE(mismatches_top_off == 0, "lowering check: also in step at top_others = false");

    const auto base_delta = base.round_delta_bound(inputs);
    std::mt19937_64 rng(20261102);
    size_t flips = 0;
    for (int trial = 0; trial < 6; ++trial)
    {
        DataStats stats_n = f.stats;
        const bool fact = trial % 3 != 0;
        const std::string table = fact ? "lcf" : "lcd";
        const std::string column = fact ? (trial % 2 ? "val" : "fd") : "did";
        auto& values = stats_n.tables.at(table).columns.at(column);
        const int64_t span = column == "val" ? 65536 : 4096;
        values[static_cast<size_t>(rng() % values.size())] =
            static_cast<int64_t>(rng() % static_cast<uint64_t>(span));
        WhatIf neighbor(f.wl, f.view, stats_n, f.params);
        neighbor.enable_join_phantoms(f.cands);
        for (const auto& s : base.round_lowering_check(inputs, &neighbor))
        {
            flips += s.flips.size();
            for (const auto& line : s.flips) std::cerr << "round lowering flip: " << line << "\n";
        }
        REQUIRE(neighbor.round_delta_bound(inputs) == base_delta,
                "lowering check: Delta_r is identical on a one-row neighbour (public)");
    }
    REQUIRE(flips == 0, "lowering check: no neighbour changes whether a J_r design lowers");

    DataStats broken = f.stats;
    broken.tables.at("lcf").columns.erase("val");
    WhatIf neighbor(f.wl, f.view, broken, f.params);
    neighbor.enable_join_phantoms(f.cands);
    size_t control = 0;
    for (const auto& s : base.round_lowering_check(inputs, &neighbor)) control += s.flips.size();
    REQUIRE(control > 0, "lowering check: a neighbour whose aux stops building is reported");
    // The same control must also move Delta_r, or the fuzz's Delta_r
    // comparison could never report anything.
    REQUIRE(!(neighbor.round_delta_bound(inputs) == base_delta),
            "lowering check: the broken neighbour's Delta_r differs (comparison is live)");
    std::cout << "round lowering check: designs=" << designs << " checks=" << checks
              << " forced_checks=" << forced_checks << " mismatches=" << mismatches
              << " neighbour flips=" << flips << " negative control=" << control << "\n";
}

} // namespace

int main()
{
    test_params();
    test_physical_params();
    test_candidate_gen();
    test_params_candidate_families();
    test_candidate_gen_families();
    test_candidate_gen_joins_aliases();
    test_candidate_gen_kind1();
    test_candidate_gen_kind1_alias_not_and_r();
    test_emit_roundtrip();
    test_idx2_builder_caps();
    test_private_select();
    test_private_select_round_floor();
    test_whatif_planner_alignment();
    test_whatif_declared_domain_anchor();
    test_whatif_probe_unclamped_locality();
    test_whatif_negative_offset_window_priced();
    test_whatif_join_key_bucket_gain();
    test_delta_bound_neighbors();
    test_delta_bound_three_table_round3();
    test_delta_bound_degree_compact_gate();
    test_whatif_flat();
    test_public_window_pad_bound();
    test_delta_eval_modes();
    test_index_apply_gate_identity_at_n();
    test_lowering_flips_neighbour_fuzz();
    test_default_route_is_orq();
    test_undeclared_vocabulary_check();
    test_route_violations_orq();
    test_round_delta_single_table_equals_delta_bound();
    test_round_delta_two_table_exact();
    test_round_delta_three_table_round3();
    test_round_delta_three_indexes();
    test_round_audit_selection_order();
    test_round_delta_input_validation();
    test_round_lowering_check();

    if (g_failures == 0)
    {
        std::cout << "privdex_advisor_test: all checks passed\n";
        return 0;
    }
    std::cerr << "privdex_advisor_test: " << g_failures << " failure(s)\n";
    return 1;
}
