// privdex_mux_test
//
// Requires MPI (mpirun -np 3).
//
// Covers:
//   - mpc_backend::arith_mux  (wrapper over ArithMutexBatchOperator)
//   - mpc_backend::bool_mux   (wrapper over BoolMutexBatchOperator)
//   - mpc_backend::*_mux_bidir (Parsec sort-style compare-swap)
//   - mpc_backend::*_refresh  (domain-aware output share refresh)
//   - The per-op call counters of these primitives.
//
// Semantics asserted: mux(sel, a, b) returns shares of `sel ? a : b`,
// where `sel` is a 1-bit bool share and `a`, `b` share the operator's
// domain. The test pins Parsec's `Mutex(xs, ys, conds) = conds ? xs : ys`
// convention via the wrapper's argument order; if Parsec ever flips it,
// this is where the failure surfaces.
//
// On success the gateway prints a single PASS line and exits 0.

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "privdex/mpc/backend.h"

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

constexpr int kArithWidth = 64;
constexpr int kBoolWidth = 32;

std::vector<int64_t> bool_share_n(const std::vector<int64_t>& plaintext,
                                  int width)
{
    std::vector<int64_t> origins;
    if (mpc_backend::is_client())
    {
        origins = plaintext;
    }
    return mpc_backend::bool_share(origins, width);
}

std::vector<int64_t> arith_share_n(const std::vector<int64_t>& plaintext,
                                   int width)
{
    std::vector<int64_t> origins;
    if (mpc_backend::is_client())
    {
        origins = plaintext;
    }
    return mpc_backend::arith_share(origins, width);
}

void test_arith_mux_basic()
{
    const std::vector<int64_t> sel_pt = {1, 0, 1, 0, 1};
    const std::vector<int64_t> a_pt   = {100, 200, 300, 400, 500};
    const std::vector<int64_t> b_pt   = {  7,  11,  13,  17,  19};

    auto sel = bool_share_n(sel_pt, 1);
    auto a   = arith_share_n(a_pt, kArithWidth);
    auto b   = arith_share_n(b_pt, kArithWidth);

    mpc_backend::reset_call_counters();
    auto out_shares = mpc_backend::arith_mux(sel, a, b, kArithWidth);
    REQUIRE(mpc_backend::arith_mux_call_count() == 1,
            "arith_mux.counter_incremented");

    auto recon = mpc_backend::arith_reconstruct(out_shares, kArithWidth);
    if (mpc_backend::is_client())
    {
        const std::vector<int64_t> expected = {100, 11, 300, 17, 500};
        REQUIRE(recon == expected, "arith_mux.basic_select_match");
        if (recon != expected)
        {
            std::cerr << "  expected = ";
            for (auto v : expected) std::cerr << v << " ";
            std::cerr << "\n  actual   = ";
            for (auto v : recon) std::cerr << v << " ";
            std::cerr << "\n";
        }
    }
    ++g_test_count;
}

void test_bool_mux_basic()
{
    const std::vector<int64_t> sel_pt = {0, 1, 1, 0};
    const std::vector<int64_t> a_pt   = {0xAAAA, 0x1234, 0xFFFF, 0x0001};
    const std::vector<int64_t> b_pt   = {0x5555, 0x4321, 0x0000, 0x8000};

    auto sel = bool_share_n(sel_pt, 1);
    auto a   = bool_share_n(a_pt, kBoolWidth);
    auto b   = bool_share_n(b_pt, kBoolWidth);

    mpc_backend::reset_call_counters();
    auto out_shares = mpc_backend::bool_mux(sel, a, b, kBoolWidth);
    REQUIRE(mpc_backend::bool_mux_call_count() == 1,
            "bool_mux.counter_incremented");

    auto recon = mpc_backend::bool_reconstruct(out_shares, kBoolWidth);
    if (mpc_backend::is_client())
    {
        const std::vector<int64_t> expected = {0x5555, 0x1234, 0xFFFF, 0x8000};
        REQUIRE(recon == expected, "bool_mux.basic_select_match");
        if (recon != expected)
        {
            std::cerr << std::hex;
            std::cerr << "  expected = ";
            for (auto v : expected) std::cerr << v << " ";
            std::cerr << "\n  actual   = ";
            for (auto v : recon) std::cerr << v << " ";
            std::cerr << std::dec << "\n";
        }
    }
    ++g_test_count;
}

void test_arith_mux_bidir_basic()
{
    const std::vector<int64_t> sel_pt = {1, 0, 1, 0, 1};
    const std::vector<int64_t> a_pt   = {100, 200, 300, 400, 500};
    const std::vector<int64_t> b_pt   = {  7,  11,  13,  17,  19};

    auto sel = bool_share_n(sel_pt, 1);
    auto a   = arith_share_n(a_pt, kArithWidth);
    auto b   = arith_share_n(b_pt, kArithWidth);

    mpc_backend::reset_call_counters();
    auto out = mpc_backend::arith_mux_bidir(sel, a, b, kArithWidth);
    REQUIRE(mpc_backend::arith_mux_call_count() == 1,
            "arith_mux_bidir.counter_incremented_once");

    auto left = mpc_backend::arith_reconstruct(out.first, kArithWidth);
    auto right = mpc_backend::arith_reconstruct(out.second, kArithWidth);
    if (mpc_backend::is_client())
    {
        const std::vector<int64_t> expected_left = {100, 11, 300, 17, 500};
        const std::vector<int64_t> expected_right = {7, 200, 13, 400, 19};
        REQUIRE(left == expected_left, "arith_mux_bidir.left_match");
        REQUIRE(right == expected_right, "arith_mux_bidir.right_match");
    }
    ++g_test_count;
}

void test_bool_mux_bidir_basic()
{
    const std::vector<int64_t> sel_pt = {0, 1, 1, 0};
    const std::vector<int64_t> a_pt   = {0xAAAA, 0x1234, 0xFFFF, 0x0001};
    const std::vector<int64_t> b_pt   = {0x5555, 0x4321, 0x0000, 0x8000};

    auto sel = bool_share_n(sel_pt, 1);
    auto a   = bool_share_n(a_pt, kBoolWidth);
    auto b   = bool_share_n(b_pt, kBoolWidth);

    mpc_backend::reset_call_counters();
    auto out = mpc_backend::bool_mux_bidir(sel, a, b, kBoolWidth);
    REQUIRE(mpc_backend::bool_mux_call_count() == 1,
            "bool_mux_bidir.counter_incremented_once");

    auto left = mpc_backend::bool_reconstruct(out.first, kBoolWidth);
    auto right = mpc_backend::bool_reconstruct(out.second, kBoolWidth);
    if (mpc_backend::is_client())
    {
        const std::vector<int64_t> expected_left =
            {0x5555, 0x1234, 0xFFFF, 0x8000};
        const std::vector<int64_t> expected_right =
            {0xAAAA, 0x4321, 0x0000, 0x0001};
        REQUIRE(left == expected_left, "bool_mux_bidir.left_match");
        REQUIRE(right == expected_right, "bool_mux_bidir.right_match");
    }
    ++g_test_count;
}

void test_bool_refresh_preserves_plaintext()
{
    const std::vector<int64_t> pt = {0xAAAA, 0x1234, 0xFFFF, 0x0001};

    auto shares = bool_share_n(pt, kBoolWidth);

    mpc_backend::reset_call_counters();
    auto refreshed = mpc_backend::bool_refresh(shares, kBoolWidth);
    REQUIRE(mpc_backend::bool_mux_call_count() == 1,
            "bool_refresh.uses_one_mux");
    if (mpc_backend::is_server())
    {
        REQUIRE(refreshed != shares, "bool_refresh.local_shares_changed");
    }

    auto recon = mpc_backend::bool_reconstruct(refreshed, kBoolWidth);
    if (mpc_backend::is_client())
    {
        REQUIRE(recon == pt, "bool_refresh.plaintext_preserved");
    }
    ++g_test_count;
}

void test_arith_refresh_preserves_plaintext()
{
    const std::vector<int64_t> pt = {-17, 0, 42, 123456789};

    auto shares = arith_share_n(pt, kArithWidth);

    mpc_backend::reset_call_counters();
    auto refreshed = mpc_backend::arith_refresh(shares, kArithWidth);
    REQUIRE(mpc_backend::arith_to_bool_call_count() == 1,
            "arith_refresh.uses_arith_to_bool");
    REQUIRE(mpc_backend::bool_mux_call_count() == 1,
            "arith_refresh.uses_bool_refresh_mux");
    REQUIRE(mpc_backend::bool_to_arith_call_count() == 1,
            "arith_refresh.uses_bool_to_arith");
    REQUIRE(mpc_backend::arith_mux_call_count() == 0,
            "arith_refresh.avoids_arith_identity_mux");
    if (mpc_backend::is_server())
    {
        REQUIRE(refreshed != shares, "arith_refresh.local_shares_changed");
    }

    auto recon = mpc_backend::arith_reconstruct(refreshed, kArithWidth);
    if (mpc_backend::is_client())
    {
        REQUIRE(recon == pt, "arith_refresh.plaintext_preserved");
    }
    ++g_test_count;
}

void test_counter_reset_and_aggregate()
{
    // After a fresh reset, all counters start at zero. Running an
    // arith_mux + a bool_mux should increment exactly their two
    // counters and leave the others alone. (bool_share / arith_share
    // inside the helpers do not advance these counters.)
    mpc_backend::reset_call_counters();
    REQUIRE(mpc_backend::arith_mux_call_count() == 0,
            "counters.reset_arith_mux");
    REQUIRE(mpc_backend::bool_mux_call_count() == 0,
            "counters.reset_bool_mux");

    const std::vector<int64_t> sel_pt = {1, 0};
    const std::vector<int64_t> a_pt = {42, 99};
    const std::vector<int64_t> b_pt = {-1, 7};

    auto sel = bool_share_n(sel_pt, 1);
    auto a_arith = arith_share_n(a_pt, kArithWidth);
    auto b_arith = arith_share_n(b_pt, kArithWidth);
    auto a_bool  = bool_share_n(a_pt, kBoolWidth);
    auto b_bool  = bool_share_n(b_pt, kBoolWidth);

    (void)mpc_backend::arith_mux(sel, a_arith, b_arith, kArithWidth);
    (void)mpc_backend::bool_mux(sel, a_bool, b_bool, kBoolWidth);

    REQUIRE(mpc_backend::arith_mux_call_count() == 1, "counters.arith_mux_one");
    REQUIRE(mpc_backend::bool_mux_call_count() == 1, "counters.bool_mux_one");
    REQUIRE(mpc_backend::bool_less_call_count() == 0,
            "counters.bool_less_untouched");
    REQUIRE(mpc_backend::bool_and_call_count() == 0,
            "counters.bool_and_untouched");
    ++g_test_count;
}

} // anonymous namespace

int main(int argc, char** argv)
{
    System::init(argc, argv);

    test_arith_mux_basic();
    test_bool_mux_basic();
    test_arith_mux_bidir_basic();
    test_bool_mux_bidir_basic();
    test_bool_refresh_preserves_plaintext();
    test_arith_refresh_preserves_plaintext();
    test_counter_reset_and_aggregate();

    if (mpc_backend::is_client())
    {
        if (g_failures == 0)
        {
            std::cout << "[mux_test] PASS (" << g_test_count << " ran)\n";
        }
        else
        {
            std::cout << "[mux_test] FAIL with " << g_failures
                      << " failure(s) across " << g_test_count
                      << " test cases\n";
        }
    }

    System::finalize();
    return g_failures == 0 ? 0 : 1;
}
