// privdex_sec_orq_ops_test
//
// Requires MPI (mpirun -np 3). Covers the ORQ-style relational primitives of
// the operator layer:
//   - sec_orq_table_sort
//   - sec_orq_distinct_sorted
//   - sec_orq_aggnet_sorted
//   - sec_orq_join_agg

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "privdex/execution/operators.h"
#include "privdex/mpc/backend.h"
#include "privdex/mpc/sec_column.h"

#include "utils/System.h"

namespace
{

int g_failures = 0;
int g_test_count = 0;

#define REQUIRE(cond, label)                                                   \
    do                                                                         \
    {                                                                          \
        if (!(cond))                                                           \
        {                                                                      \
            std::cerr << "FAIL [" << (label) << "] at " << __FILE__ << ":"     \
                      << __LINE__ << ": " #cond "\n";                          \
            ++g_failures;                                                      \
        }                                                                      \
    } while (0)

using namespace privdex;

SecColumn make_bool_col(const std::string& name,
                        const std::vector<int64_t>& plaintext,
                        int bit_width)
{
    SecColumn col;
    col.name = name;
    col.domain = ShareDomain::kBool;
    col.bit_width = bit_width;
    col.row_count = static_cast<int64_t>(plaintext.size());

    std::vector<int64_t> origins;
    if (mpc_backend::is_client())
    {
        origins = plaintext;
    }
    auto shares = mpc_backend::bool_share(origins, bit_width);
    if (mpc_backend::is_server())
    {
        col.shares = std::move(shares);
    }
    return col;
}

SecColumn make_arith_col(const std::string& name,
                         const std::vector<int64_t>& plaintext,
                         int bit_width)
{
    SecColumn col;
    col.name = name;
    col.domain = ShareDomain::kArith;
    col.bit_width = bit_width;
    col.row_count = static_cast<int64_t>(plaintext.size());

    std::vector<int64_t> origins;
    if (mpc_backend::is_client())
    {
        origins = plaintext;
    }
    auto shares = mpc_backend::arith_share(origins, bit_width);
    if (mpc_backend::is_server())
    {
        col.shares = std::move(shares);
    }
    return col;
}

SecColumn empty_bool_mask(const std::string& name)
{
    SecColumn col;
    col.name = name;
    col.domain = ShareDomain::kBool;
    col.bit_width = 1;
    col.row_count = 0;
    return col;
}

std::vector<int64_t> reveal_bool(const SecColumn& col)
{
    auto shares = col.shares;
    return mpc_backend::bool_reconstruct(shares, col.bit_width);
}

std::vector<int64_t> reveal_arith(const SecColumn& col)
{
    auto shares = col.shares;
    return mpc_backend::arith_reconstruct(shares, col.bit_width);
}

void test_sort_and_distinct()
{
    auto key = make_bool_col("key", {3, 1, 2, 1}, 8);
    auto payload = make_bool_col("payload", {30, 10, 20, 11}, 16);

    auto sorted = sec_orq_table_sort({key}, {OrqSortDirection::kAsc},
                                     {payload});
    auto rk = reveal_bool(sorted.keys[0]);
    auto rp = reveal_bool(sorted.payloads[0]);
    if (mpc_backend::is_client())
    {
        REQUIRE(rk == std::vector<int64_t>({1, 1, 2, 3}),
                "sort.keys_ascending");
        std::multiset<int64_t> first_group(rp.begin(), rp.begin() + 2);
        REQUIRE(first_group == std::multiset<int64_t>({10, 11}),
                "sort.payload_alignment_for_equal_key_group");
    }

    auto distinct = sec_orq_distinct_sorted(sorted.keys);
    auto rd = reveal_bool(distinct);
    if (mpc_backend::is_client())
    {
        REQUIRE(rd == std::vector<int64_t>({1, 0, 1, 1}),
                "distinct.sorted_group_starts");
    }

    ++g_test_count;
}

void test_aggnet_sorted()
{
    auto key = make_bool_col("agg_key", {1, 1, 2, 2, 2}, 8);
    auto valid = make_bool_col("agg_valid", {1, 1, 1, 1, 0}, 1);
    auto value = make_arith_col("agg_value", {5, 7, 10, 20, 100}, 64);

    OrqAggregationSpec count_spec;
    count_spec.kind = OrqAggregateKind::kCount;
    count_spec.output_name = "cnt";

    OrqAggregationSpec sum_spec;
    sum_spec.kind = OrqAggregateKind::kSum;
    sum_spec.input = value;
    sum_spec.output_name = "sum";

    auto out = sec_orq_aggnet_sorted({key}, valid, {count_spec, sum_spec});
    auto rv = reveal_bool(out.validity);
    auto rc = reveal_arith(out.outputs[0]);
    auto rs = reveal_arith(out.outputs[1]);
    if (mpc_backend::is_client())
    {
        REQUIRE(rv == std::vector<int64_t>({0, 1, 0, 1, 0}),
                "aggnet.group_end_validity");
        REQUIRE(rc[1] == 2 && rc[3] == 2, "aggnet.counts");
        REQUIRE(rs[1] == 12 && rs[3] == 30, "aggnet.sums");
    }
    ++g_test_count;
}

// Two group-key columns, pre-sorted by (k1, k2). k1 is constant, so grouping on
// a single column would merge all rows into one group; correct grouping needs
// the AND across both key columns. This exercises the batched multi-column
// equality fold that a single-key test cannot reach.
void test_aggnet_sorted_multi_key()
{
    auto key1 = make_bool_col("k1", {7, 7, 7, 7}, 8);
    auto key2 = make_bool_col("k2", {1, 1, 2, 2}, 8);
    auto valid = make_bool_col("mk_valid", {1, 1, 1, 1}, 1);
    auto value = make_arith_col("mk_value", {10, 20, 100, 200}, 64);

    OrqAggregationSpec count_spec;
    count_spec.kind = OrqAggregateKind::kCount;
    count_spec.output_name = "cnt";

    OrqAggregationSpec sum_spec;
    sum_spec.kind = OrqAggregateKind::kSum;
    sum_spec.input = value;
    sum_spec.output_name = "sum";

    auto out =
        sec_orq_aggnet_sorted({key1, key2}, valid, {count_spec, sum_spec});
    auto rv = reveal_bool(out.validity);
    auto rc = reveal_arith(out.outputs[0]);
    auto rs = reveal_arith(out.outputs[1]);
    if (mpc_backend::is_client())
    {
        // Groups (7,1)=rows{0,1} and (7,2)=rows{2,3}, each ending at its last
        // row. A single-key grouping would instead yield one group of 4.
        REQUIRE(rv == std::vector<int64_t>({0, 1, 0, 1}),
                "aggnet_multi.group_end_validity");
        REQUIRE(rc[1] == 2 && rc[3] == 2, "aggnet_multi.counts");
        REQUIRE(rs[1] == 30 && rs[3] == 300, "aggnet_multi.sums");
    }
    ++g_test_count;
}

void test_join_agg()
{
    auto left_key = make_bool_col("left_key", {2, 1, 3, 2}, 8);
    auto right_key = make_bool_col("right_key", {1, 2, 2, 4}, 8);
    auto right_value = make_arith_col("right_value", {5, 10, 20, 40}, 64);

    OrqAggregationSpec count_spec;
    count_spec.kind = OrqAggregateKind::kCount;
    count_spec.output_name = "join_cnt";

    OrqAggregationSpec sum_spec;
    sum_spec.kind = OrqAggregateKind::kSum;
    sum_spec.input = right_value;
    sum_spec.output_name = "join_sum";

    auto out = sec_orq_join_agg(left_key, empty_bool_mask("left_valid"),
                                right_key, empty_bool_mask("right_valid"), {},
                                {count_spec, sum_spec});

    auto rv = reveal_bool(out.validity);
    auto rk = reveal_bool(out.left_key);
    auto rc = reveal_arith(out.aggregates[0]);
    auto rs = reveal_arith(out.aggregates[1]);
    if (mpc_backend::is_client())
    {
        REQUIRE(rv == std::vector<int64_t>({1, 1, 1, 0}),
                "join_agg.validity_compacted");

        std::multiset<std::tuple<int64_t, int64_t, int64_t>> front;
        for (size_t i = 0; i < 3; ++i)
        {
            front.insert({rk[i], rc[i], rs[i]});
        }
        std::multiset<std::tuple<int64_t, int64_t, int64_t>> expected{
            {1, 1, 5},
            {2, 2, 30},
            {2, 2, 30},
        };
        REQUIRE(front == expected, "join_agg.front_rows");
    }
    ++g_test_count;
}

void test_join_agg_with_validity()
{
    auto left_key = make_bool_col("left_key_v", {2, 1, 3, 2, 4}, 8);
    auto left_valid = make_bool_col("left_valid_v", {1, 0, 1, 1, 1}, 1);
    auto right_key = make_bool_col("right_key_v", {1, 2, 2, 4, 4}, 8);
    auto right_valid = make_bool_col("right_valid_v", {1, 1, 0, 0, 1}, 1);
    auto right_value = make_arith_col("right_value_v", {5, 10, 20, 40, 7},
                                      64);

    OrqAggregationSpec count_spec;
    count_spec.kind = OrqAggregateKind::kCount;
    count_spec.output_name = "join_cnt_v";

    OrqAggregationSpec sum_spec;
    sum_spec.kind = OrqAggregateKind::kSum;
    sum_spec.input = right_value;
    sum_spec.output_name = "join_sum_v";

    auto out = sec_orq_join_agg(left_key, left_valid, right_key, right_valid, {},
                                {count_spec, sum_spec});

    auto rv = reveal_bool(out.validity);
    auto rk = reveal_bool(out.left_key);
    auto rc = reveal_arith(out.aggregates[0]);
    auto rs = reveal_arith(out.aggregates[1]);
    if (mpc_backend::is_client())
    {
        REQUIRE(rv == std::vector<int64_t>({1, 1, 1, 0, 0}),
                "join_agg.validity_masks_compacted");

        std::multiset<std::tuple<int64_t, int64_t, int64_t>> front;
        for (size_t i = 0; i < 3; ++i)
        {
            front.insert({rk[i], rc[i], rs[i]});
        }
        std::multiset<std::tuple<int64_t, int64_t, int64_t>> expected{
            {2, 1, 10},
            {2, 1, 10},
            {4, 1, 7},
        };
        REQUIRE(front == expected, "join_agg.validity_front_rows");
    }
    ++g_test_count;
}

void test_join_agg_carries_left_payload()
{
    auto left_key = make_bool_col("left_key_payload", {2, 1, 3, 2}, 8);
    auto left_value = make_arith_col("left_value_payload",
                                     {100, 50, 30, 200}, 64);
    auto right_key = make_bool_col("right_key_payload", {1, 2, 2, 4}, 8);

    OrqAggregationSpec count_spec;
    count_spec.kind = OrqAggregateKind::kCount;
    count_spec.output_name = "join_cnt_payload";

    auto out = sec_orq_join_agg(left_key, empty_bool_mask("left_valid"),
                                right_key, empty_bool_mask("right_valid"),
                                {left_value}, {count_spec});

    auto rv = reveal_bool(out.validity);
    auto rk = reveal_bool(out.left_key);
    auto lp = reveal_arith(out.left_payloads[0]);
    auto rc = reveal_arith(out.aggregates[0]);
    if (mpc_backend::is_client())
    {
        REQUIRE(rv == std::vector<int64_t>({1, 1, 1, 0}),
                "join_agg_left_payload.validity");
        std::multiset<std::tuple<int64_t, int64_t, int64_t>> front;
        for (size_t i = 0; i < 3; ++i)
        {
            front.insert({rk[i], lp[i], rc[i]});
        }
        std::multiset<std::tuple<int64_t, int64_t, int64_t>> expected{
            {1, 50, 1},
            {2, 100, 2},
            {2, 200, 2},
        };
        REQUIRE(front == expected, "join_agg_left_payload.front_rows");
    }
    ++g_test_count;
}

void test_orq_group_aggregate()
{
    // Unsorted input; the operator sorts internally. Group 1 -> {5,7}, group 2
    // -> {10,20} valid plus 100 invalid (dropped).
    auto key = make_bool_col("g_key", {2, 1, 2, 1, 2}, 8);
    auto val = make_arith_col("g_val", {10, 5, 20, 7, 100}, 64);
    auto valid = make_bool_col("g_valid", {1, 1, 1, 1, 0}, 1);

    OrqAggregationSpec count_spec;
    count_spec.kind = OrqAggregateKind::kCount;
    count_spec.output_name = "g_cnt";
    OrqAggregationSpec sum_spec;
    sum_spec.kind = OrqAggregateKind::kSum;
    sum_spec.input = val;
    sum_spec.output_name = "g_sum";

    auto out = sec_orq_group_aggregate({key}, valid, {count_spec, sum_spec});
    auto rv = reveal_bool(out.validity);
    auto rk = reveal_bool(out.group_keys[0]);
    auto rc = reveal_arith(out.aggregates[0]);
    auto rs = reveal_arith(out.aggregates[1]);
    if (mpc_backend::is_client())
    {
        std::multiset<std::tuple<int64_t, int64_t, int64_t>> groups;
        for (size_t i = 0; i < rv.size(); ++i)
        {
            if (rv[i] == 1) groups.insert({rk[i], rc[i], rs[i]});
        }
        std::multiset<std::tuple<int64_t, int64_t, int64_t>> expected{
            {1, 2, 12},
            {2, 2, 30},
        };
        REQUIRE(groups == expected, "orq_group.groups");
    }
    ++g_test_count;
}

void test_orq_group_min_max()
{
    // Grouped MIN/MAX. Group 1 -> {5,7} (min 5, max 7); group 2 -> {20,10}
    // valid plus 100 invalid (must be ignored by both min and max).
    auto key = make_bool_col("mm_key", {2, 1, 2, 1, 2}, 8);
    auto val = make_bool_col("mm_val", {20, 5, 10, 7, 100}, 32);
    auto valid = make_bool_col("mm_valid", {1, 1, 1, 1, 0}, 1);

    OrqAggregationSpec min_spec;
    min_spec.kind = OrqAggregateKind::kMin;
    min_spec.input = val;
    min_spec.output_name = "mm_min";
    OrqAggregationSpec max_spec;
    max_spec.kind = OrqAggregateKind::kMax;
    max_spec.input = val;
    max_spec.output_name = "mm_max";

    auto out = sec_orq_group_aggregate({key}, valid, {min_spec, max_spec});
    auto rv = reveal_bool(out.validity);
    auto rk = reveal_bool(out.group_keys[0]);
    auto rmin = reveal_bool(out.aggregates[0]);
    auto rmax = reveal_bool(out.aggregates[1]);
    if (mpc_backend::is_client())
    {
        std::multiset<std::tuple<int64_t, int64_t, int64_t>> groups;
        for (size_t i = 0; i < rv.size(); ++i)
        {
            if (rv[i] == 1) groups.insert({rk[i], rmin[i], rmax[i]});
        }
        std::multiset<std::tuple<int64_t, int64_t, int64_t>> expected{
            {1, 5, 7},
            {2, 10, 20},
        };
        REQUIRE(groups == expected, "orq_min_max.groups");
    }
    ++g_test_count;
}

void test_orq_count_distinct()
{
    // Scalar COUNT(DISTINCT acct): values {2,1,2,1,9}; row with 9 invalid.
    // Distinct valid values are {1,2} -> 2.
    auto acct = make_bool_col("cd_acct", {2, 1, 2, 1, 9}, 8);
    auto valid = make_bool_col("cd_valid", {1, 1, 1, 1, 0}, 1);
    auto scalar = sec_orq_count_distinct({}, acct, valid, "cd");
    auto sv = reveal_bool(scalar.validity);
    auto sc = reveal_arith(scalar.aggregates[0]);
    if (mpc_backend::is_client())
    {
        int64_t total = 0;
        for (size_t i = 0; i < sv.size(); ++i)
        {
            if (sv[i] == 1) total = sc[i];
        }
        REQUIRE(total == 2, "count_distinct.scalar");
    }
    ++g_test_count;

    // Grouped: group 1 -> acct {5,5,7} -> 2 distinct; group 2 -> {9,9} -> 1.
    auto gkey = make_bool_col("cd_g", {1, 1, 1, 2, 2}, 8);
    auto gacct = make_bool_col("cd_ga", {5, 5, 7, 9, 9}, 8);
    auto gvalid = make_bool_col("cd_gv", {1, 1, 1, 1, 1}, 1);
    auto grouped = sec_orq_count_distinct({gkey}, gacct, gvalid, "cd");
    auto gv = reveal_bool(grouped.validity);
    auto gk = reveal_bool(grouped.group_keys[0]);
    auto gc = reveal_arith(grouped.aggregates[0]);
    if (mpc_backend::is_client())
    {
        std::multiset<std::pair<int64_t, int64_t>> groups;
        for (size_t i = 0; i < gv.size(); ++i)
        {
            if (gv[i] == 1) groups.insert({gk[i], gc[i]});
        }
        std::multiset<std::pair<int64_t, int64_t>> expected{{1, 2}, {2, 1}};
        REQUIRE(groups == expected, "count_distinct.grouped");
    }
    ++g_test_count;

    // Invalid rows between the valid ones do not split a group, and a group
    // without a valid row gives no row.
    auto fkey = make_bool_col("cd_fg", {1, 1, 1, 1, 1, 2, 2, 3}, 8);
    auto facct = make_bool_col("cd_fa", {5, 6, 7, 5, 8, 9, 1, 4}, 8);
    auto fvalid = make_bool_col("cd_fv", {1, 0, 1, 1, 0, 1, 0, 0}, 1);
    auto filtered = sec_orq_count_distinct({fkey}, facct, fvalid, "cd");
    auto fv = reveal_bool(filtered.validity);
    auto fk = reveal_bool(filtered.group_keys[0]);
    auto fc = reveal_arith(filtered.aggregates[0]);
    if (mpc_backend::is_client())
    {
        std::multiset<std::pair<int64_t, int64_t>> groups;
        for (size_t i = 0; i < fv.size(); ++i)
        {
            if (fv[i] == 1) groups.insert({fk[i], fc[i]});
        }
        std::multiset<std::pair<int64_t, int64_t>> expected{{1, 2}, {2, 1}};
        REQUIRE(groups == expected, "count_distinct.filtered_groups");
    }
    ++g_test_count;
}

void test_orq_join_table_out()
{
    // Left = unique PK/dimension side (keys 1,2,3 with payload 10,20,30).
    // Right = FK/fact side; key 4 has no match and must be dropped.
    auto left_key = make_bool_col("l_key", {1, 2, 3}, 8);
    auto left_val = make_arith_col("l_val", {10, 20, 30}, 64);
    auto right_key = make_bool_col("r_key", {2, 2, 1, 4}, 8);
    auto right_val = make_arith_col("r_val", {100, 200, 300, 400}, 64);

    auto out = sec_orq_join({left_key}, empty_bool_mask("lv"), {left_val},
                            {right_key}, empty_bool_mask("rv"), {right_val});

    auto rv = reveal_bool(out.validity);
    // columns: [left_payload, key, right_payload]
    auto lp = reveal_arith(out.columns[0]);
    auto rk = reveal_bool(out.columns[1]);
    auto rp = reveal_arith(out.columns[2]);
    if (mpc_backend::is_client())
    {
        REQUIRE(out.validity.row_count == 4, "orq_join.bound_is_right_rows");
        REQUIRE(rv == std::vector<int64_t>({1, 1, 1, 0}), "orq_join.validity");
        std::multiset<std::tuple<int64_t, int64_t, int64_t>> front;
        for (size_t i = 0; i < 3; ++i)
        {
            front.insert({lp[i], rk[i], rp[i]});
        }
        std::multiset<std::tuple<int64_t, int64_t, int64_t>> expected{
            {20, 2, 100},
            {20, 2, 200},
            {10, 1, 300},
        };
        REQUIRE(front == expected, "orq_join.rows");
    }
    ++g_test_count;
}

void test_orq_join_with_validity()
{
    // Invalidate left key 2 and right row with key 1: those matches disappear.
    auto left_key = make_bool_col("l_key2", {1, 2, 3}, 8);
    auto left_val = make_arith_col("l_val2", {10, 20, 30}, 64);
    auto left_valid = make_bool_col("l_valid2", {1, 0, 1}, 1);
    auto right_key = make_bool_col("r_key2", {2, 2, 1, 4}, 8);
    auto right_val = make_arith_col("r_val2", {100, 200, 300, 400}, 64);
    auto right_valid = make_bool_col("r_valid2", {1, 1, 0, 1}, 1);

    auto out = sec_orq_join({left_key}, left_valid, {left_val},
                            {right_key}, right_valid, {right_val});

    auto rv = reveal_bool(out.validity);
    if (mpc_backend::is_client())
    {
        // key 2 left invalid -> right rows 0,1 drop; right row 2 (key 1) invalid;
        // key 4 unmatched. No valid output rows remain.
        REQUIRE(rv == std::vector<int64_t>({0, 0, 0, 0}),
                "orq_join_validity.all_dropped");
    }
    ++g_test_count;
}

void test_orq_join_semi()
{
    // Semi-join (existence test): keep right rows whose key matches a left row.
    // No left payload is supplied; only right columns survive. Keys 2,2,1 match
    // the left set {1,2,3}; key 4 does not.
    auto left_key = make_bool_col("ls_key", {1, 2, 3}, 8);
    auto right_key = make_bool_col("rs_key", {2, 2, 1, 4}, 8);
    auto right_val = make_arith_col("rs_val", {100, 200, 300, 400}, 64);

    auto out = sec_orq_join({left_key}, empty_bool_mask("lsv"), {},
                            {right_key}, empty_bool_mask("rsv"), {right_val},
                            OrqJoinType::kSemi);

    auto rv = reveal_bool(out.validity);
    // columns: [key, right_payload] (no left payload)
    auto rk = reveal_bool(out.columns[0]);
    auto rp = reveal_arith(out.columns[1]);
    if (mpc_backend::is_client())
    {
        REQUIRE(out.validity.row_count == 4, "orq_semi.bound_is_right_rows");
        REQUIRE(rv == std::vector<int64_t>({1, 1, 1, 0}), "orq_semi.validity");
        std::multiset<std::pair<int64_t, int64_t>> front;
        for (size_t i = 0; i < 3; ++i)
        {
            front.insert({rk[i], rp[i]});
        }
        std::multiset<std::pair<int64_t, int64_t>> expected{
            {2, 100}, {2, 200}, {1, 300}};
        REQUIRE(front == expected, "orq_semi.rows");
    }
    ++g_test_count;
}

void test_orq_join_anti()
{
    // Anti-join (NOT IN / NOT EXISTS): keep right rows with no matching left
    // key. Only key 4 has no match in left {1,2,3}.
    auto left_key = make_bool_col("la_key", {1, 2, 3}, 8);
    auto right_key = make_bool_col("ra_key", {2, 2, 1, 4}, 8);
    auto right_val = make_arith_col("ra_val", {100, 200, 300, 400}, 64);

    auto out = sec_orq_join({left_key}, empty_bool_mask("lav"), {},
                            {right_key}, empty_bool_mask("rav"), {right_val},
                            OrqJoinType::kAnti);

    auto rv = reveal_bool(out.validity);
    auto rk = reveal_bool(out.columns[0]);
    auto rp = reveal_arith(out.columns[1]);
    if (mpc_backend::is_client())
    {
        REQUIRE(rv == std::vector<int64_t>({1, 0, 0, 0}), "orq_anti.validity");
        REQUIRE(rk[0] == 4 && rp[0] == 400, "orq_anti.row");
    }
    ++g_test_count;
}

void test_orq_join_left_outer()
{
    // Left outer (R LEFT JOIN S): R is the probe/right side, S the unique left
    // side carrying a payload. All R rows survive; the left payload is filled
    // where a match exists and 0 (NULL) otherwise.
    auto left_key = make_bool_col("lo_key", {1, 2, 3}, 8);
    auto left_val = make_arith_col("lo_val", {10, 20, 30}, 64);
    auto right_key = make_bool_col("ro_key", {2, 2, 1, 4}, 8);
    auto right_val = make_arith_col("ro_val", {100, 200, 300, 400}, 64);

    auto out = sec_orq_join({left_key}, empty_bool_mask("lov"), {left_val},
                            {right_key}, empty_bool_mask("rov"), {right_val},
                            OrqJoinType::kLeftOuter);

    auto rv = reveal_bool(out.validity);
    // columns: [left_payload, key, right_payload]
    auto lp = reveal_arith(out.columns[0]);
    auto rk = reveal_bool(out.columns[1]);
    auto rp = reveal_arith(out.columns[2]);
    if (mpc_backend::is_client())
    {
        REQUIRE(rv == std::vector<int64_t>({1, 1, 1, 1}),
                "orq_left_outer.all_right_survive");
        std::multiset<std::tuple<int64_t, int64_t, int64_t>> rows;
        for (size_t i = 0; i < 4; ++i)
        {
            rows.insert({lp[i], rk[i], rp[i]});
        }
        std::multiset<std::tuple<int64_t, int64_t, int64_t>> expected{
            {20, 2, 100},
            {20, 2, 200},
            {10, 1, 300},
            {0, 4, 400},  // key 4 unmatched -> left payload NULL (0)
        };
        REQUIRE(rows == expected, "orq_left_outer.rows");
    }
    ++g_test_count;
}

} // namespace

int main(int argc, char** argv)
{
    System::init(argc, argv);

    test_sort_and_distinct();
    test_aggnet_sorted();
    test_aggnet_sorted_multi_key();
    test_join_agg();
    test_join_agg_with_validity();
    test_join_agg_carries_left_payload();
    test_orq_join_table_out();
    test_orq_join_with_validity();
    test_orq_join_semi();
    test_orq_join_anti();
    test_orq_join_left_outer();
    test_orq_group_aggregate();
    test_orq_group_min_max();
    test_orq_count_distinct();

    if (mpc_backend::is_client())
    {
        if (g_failures == 0)
        {
            std::cout << "[sec_orq_ops_test] PASS (" << g_test_count
                      << " ran)\n";
        }
        else
        {
            std::cout << "[sec_orq_ops_test] FAIL with " << g_failures
                      << " failure(s) across " << g_test_count
                      << " test cases\n";
        }
    }

    System::finalize();
    return g_failures == 0 ? 0 : 1;
}
