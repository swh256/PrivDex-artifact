// privdex_sec_opac_test
//
// Requires MPI (mpirun -np 3).
//
// Covers `sec_opac` from include/privdex/execution/sec_opac.h.
// Cases:
//   1. Pure-truncate (target_size == N): valid rows move to the front,
//      payloads stay row-aligned with the new validity mask.
//   2. Shrink-to-num_valid (target_size < N but >= num_valid):
//      validity is all-1 in the output, every payload row corresponds
//      to a valid input row.
//   3. Multi-column payload (bool + arith) stays row-aligned with
//      validity.
//   4. All-invalid input: every output row has validity=0; payload
//      values are garbage (only validity matters here).
//   5. Determinism / data-independence: two inputs with the same
//      `(N_pad, num_valid)` but different valid positions issue the
//      same number of `bool_less` and `bool_mux` calls.
//
// On success the gateway prints a single PASS line and exits 0.

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "privdex/execution/sec_opac.h"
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

std::vector<int64_t> reconstruct_bool(const SecColumn& col)
{
    auto shares = col.shares;
    return mpc_backend::bool_reconstruct(shares, col.bit_width);
}

std::vector<int64_t> reconstruct_arith(const SecColumn& col)
{
    auto shares = col.shares;
    return mpc_backend::arith_reconstruct(shares, col.bit_width);
}

// Case 1: truncate to N; just sort valids to the front.
void test_truncate_to_n()
{
    // 4 valids, 4 invalids interleaved. target_size = N.
    const std::vector<int64_t> v_pt = {0, 1, 0, 1, 1, 0, 1, 0};
    const std::vector<int64_t> p_pt = {10, 11, 12, 13, 14, 15, 16, 17};

    auto v = make_bool_col("v", v_pt, 1);
    auto p = make_bool_col("p", p_pt, 32);

    auto out = sec_opac(v, {p}, /*target_size=*/8);
    REQUIRE(out.validity.row_count == 8, "trunc_n.validity_rc");
    REQUIRE(out.payloads.size() == 1, "trunc_n.payload_count");
    REQUIRE(out.payloads[0].row_count == 8, "trunc_n.payload_rc");

    auto rv = reconstruct_bool(out.validity);
    auto rp = reconstruct_bool(out.payloads[0]);
    if (mpc_backend::is_client())
    {
        // Front 4 rows must be valid; trailing 4 must be invalid.
        const std::vector<int64_t> expected_v = {1, 1, 1, 1, 0, 0, 0, 0};
        REQUIRE(rv == expected_v, "trunc_n.validity_front_loaded");

        // Front payloads must be the multiset of valid input payloads.
        std::multiset<int64_t> front_payloads(rp.begin(), rp.begin() + 4);
        std::multiset<int64_t> expected_front{p_pt[1], p_pt[3],
                                              p_pt[4], p_pt[6]};
        REQUIRE(front_payloads == expected_front,
                "trunc_n.front_payloads_match_valid_inputs");
    }
    ++g_test_count;
}

// Case 2: shrink target_size < N, with target_size >= num_valid.
void test_shrink_within_valid_count()
{
    const std::vector<int64_t> v_pt = {1, 0, 1, 0, 0, 1};   // num_valid = 3
    const std::vector<int64_t> p_pt = {100, 200, 300, 400, 500, 600};

    auto v = make_bool_col("v", v_pt, 1);
    auto p = make_arith_col("p", p_pt, 64);

    auto out = sec_opac(v, {p}, /*target_size=*/4);
    REQUIRE(out.validity.row_count == 4, "shrink.validity_rc");
    REQUIRE(out.payloads[0].row_count == 4, "shrink.payload_rc");
    REQUIRE(out.payloads[0].domain == ShareDomain::kArith,
            "shrink.payload_domain_preserved");

    auto rv = reconstruct_bool(out.validity);
    auto rp = reconstruct_arith(out.payloads[0]);
    if (mpc_backend::is_client())
    {
        // First 3 valid, the 4th invalid (only 3 valids in input,
        // target_size=4 leaves room for one trailing dummy).
        const std::vector<int64_t> expected_v = {1, 1, 1, 0};
        REQUIRE(rv == expected_v, "shrink.validity_layout");

        std::multiset<int64_t> front(rp.begin(), rp.begin() + 3);
        std::multiset<int64_t> expected_front{p_pt[0], p_pt[2], p_pt[5]};
        REQUIRE(front == expected_front,
                "shrink.front_payloads_match");
    }
    ++g_test_count;
}

// Case 3: multi-column payload (bool + arith) stays row-aligned.
void test_multi_column_alignment()
{
    const std::vector<int64_t> v_pt   = {0, 1, 1, 0, 1};
    const std::vector<int64_t> p1_pt  = {  7,  11,  13,  17,  19}; // bool
    const std::vector<int64_t> p2_pt  = {-1,  -2,  -3,  -4,  -5}; // arith

    auto v  = make_bool_col("v", v_pt, 1);
    auto p1 = make_bool_col("p1", p1_pt, 32);
    auto p2 = make_arith_col("p2", p2_pt, 64);

    auto out = sec_opac(v, {p1, p2}, /*target_size=*/5);
    REQUIRE(out.payloads.size() == 2, "multi.payload_count");
    REQUIRE(out.payloads[0].domain == ShareDomain::kBool,
            "multi.p1_domain");
    REQUIRE(out.payloads[1].domain == ShareDomain::kArith,
            "multi.p2_domain");

    auto rv  = reconstruct_bool(out.validity);
    auto rp1 = reconstruct_bool(out.payloads[0]);
    auto rp2 = reconstruct_arith(out.payloads[1]);
    if (mpc_backend::is_client())
    {
        // 3 valid rows expected at front.
        const std::vector<int64_t> expected_v = {1, 1, 1, 0, 0};
        REQUIRE(rv == expected_v, "multi.validity_front_loaded");

        // For every valid output row j, (rp1[j], rp2[j]) must be a
        // (p1, p2) pair from a valid input row.
        std::set<std::pair<int64_t, int64_t>> valid_input_pairs;
        for (size_t i = 0; i < v_pt.size(); ++i)
        {
            if (v_pt[i] == 1)
            {
                valid_input_pairs.insert({p1_pt[i], p2_pt[i]});
            }
        }
        std::set<std::pair<int64_t, int64_t>> output_pairs;
        for (size_t j = 0; j < 3; ++j)
        {
            output_pairs.insert({rp1[j], rp2[j]});
        }
        REQUIRE(output_pairs == valid_input_pairs,
                "multi.row_alignment_preserved");
    }
    ++g_test_count;
}

// Case 4: all-invalid input. Every output row must be invalid.
void test_all_invalid()
{
    const std::vector<int64_t> v_pt = {0, 0, 0, 0};
    const std::vector<int64_t> p_pt = {1, 2, 3, 4};
    auto v = make_bool_col("v", v_pt, 1);
    auto p = make_bool_col("p", p_pt, 32);

    auto out = sec_opac(v, {p}, /*target_size=*/4);
    auto rv = reconstruct_bool(out.validity);
    if (mpc_backend::is_client())
    {
        const std::vector<int64_t> expected_v = {0, 0, 0, 0};
        REQUIRE(rv == expected_v, "all_invalid.validity_all_zero");
    }
    ++g_test_count;
}

// Case 5: data-independence. Two inputs of the same length must issue
// the same number of comparator + mux calls.
void test_data_independence_op_counts()
{
    const std::vector<int64_t> v_a = {1, 0, 1, 0, 1, 0, 1, 0};
    const std::vector<int64_t> v_b = {0, 1, 1, 0, 0, 1, 1, 0};
    const std::vector<int64_t> p   = {1, 2, 3, 4, 5, 6, 7, 8};

    auto va = make_bool_col("va", v_a, 1);
    auto vb = make_bool_col("vb", v_b, 1);
    auto pa = make_bool_col("pa", p, 32);
    auto pb = make_bool_col("pb", p, 32);

    mpc_backend::reset_call_counters();
    (void)sec_opac(va, {pa}, /*target_size=*/8);
    const int64_t less_a = mpc_backend::bool_less_call_count();
    const int64_t mux_a  = mpc_backend::bool_mux_call_count();

    mpc_backend::reset_call_counters();
    (void)sec_opac(vb, {pb}, /*target_size=*/8);
    const int64_t less_b = mpc_backend::bool_less_call_count();
    const int64_t mux_b  = mpc_backend::bool_mux_call_count();

    REQUIRE(less_a == less_b, "data_indep.bool_less_match");
    REQUIRE(mux_a == mux_b, "data_indep.bool_mux_match");
    // Sanity: N_pad=8, levels = 1+2+3 = 6 (k=2/4/8 with k/2+...+1 inner
    // steps). One bool_less call per level. One bidirectional bool_mux
    // per column per level — we have 2 columns (validity + payload).
    // The final output refresh adds one bool_mux per output column.
    // So expected:
    //   bool_less = 6
    //   bool_mux  = 6 levels * 2 columns + 2 refreshes = 14
    REQUIRE(less_a == 6, "data_indep.bool_less_count_expected");
    REQUIRE(mux_a == 14, "data_indep.bool_mux_count_expected");

    ++g_test_count;
}

// Case 6: non-power-of-two input exercises the padding-skip path
// (n_in=5 -> N_pad=8 with 3 synthetic pad rows) and truncation below
// n_in. Correctness must hold, and two validity layouts of the same
// n_in must issue identical secure-op call counts (the schedule depends
// only on the public row_count, never on the secret validity bits).
void test_padding_skip_non_pow2()
{
    const std::vector<int64_t> p_pt = {10, 20, 30, 40, 50};

    // Layout A: valid at indices {0, 2, 3} -> payloads {10, 30, 40}.
    const std::vector<int64_t> v_a = {1, 0, 1, 1, 0};
    // Layout B: valid at indices {1, 3, 4} -> payloads {20, 40, 50}.
    const std::vector<int64_t> v_b = {0, 1, 0, 1, 1};

    auto run_layout = [](const std::vector<int64_t>& v_pt,
                         const std::vector<int64_t>& p_pt,
                         const std::set<int64_t>& expected_front)
    {
        auto v = make_bool_col("v", v_pt, 1);
        auto p = make_bool_col("p", p_pt, 32);

        auto out = sec_opac(v, {p}, /*target_size=*/4);
        REQUIRE(out.validity.row_count == 4, "pad_skip.validity_rc");
        REQUIRE(out.payloads[0].row_count == 4, "pad_skip.payload_rc");

        auto rv = reconstruct_bool(out.validity);
        auto rp = reconstruct_bool(out.payloads[0]);
        if (mpc_backend::is_client())
        {
            const std::vector<int64_t> expected_v = {1, 1, 1, 0};
            REQUIRE(rv == expected_v, "pad_skip.validity_layout");
            std::set<int64_t> front(rp.begin(), rp.begin() + 3);
            REQUIRE(front == expected_front, "pad_skip.front_payloads_match");
        }
    };

    mpc_backend::reset_call_counters();
    run_layout(v_a, p_pt, {10, 30, 40});
    const int64_t less_a = mpc_backend::bool_less_call_count();
    const int64_t mux_a = mpc_backend::bool_mux_call_count();

    mpc_backend::reset_call_counters();
    run_layout(v_b, p_pt, {20, 40, 50});
    const int64_t less_b = mpc_backend::bool_less_call_count();
    const int64_t mux_b = mpc_backend::bool_mux_call_count();

    REQUIRE(less_a == less_b, "pad_skip.bool_less_data_independent");
    REQUIRE(mux_a == mux_b, "pad_skip.bool_mux_data_independent");

    ++g_test_count;
}

} // anonymous namespace

int main(int argc, char** argv)
{
    System::init(argc, argv);

    test_truncate_to_n();
    test_shrink_within_valid_count();
    test_multi_column_alignment();
    test_all_invalid();
    test_data_independence_op_counts();
    test_padding_skip_non_pow2();

    if (mpc_backend::is_client())
    {
        if (g_failures == 0)
        {
            std::cout << "[sec_opac_test] PASS (" << g_test_count
                      << " ran)\n";
        }
        else
        {
            std::cout << "[sec_opac_test] FAIL with " << g_failures
                      << " failure(s) across " << g_test_count
                      << " test cases\n";
        }
    }

    System::finalize();
    return g_failures == 0 ? 0 : 1;
}
