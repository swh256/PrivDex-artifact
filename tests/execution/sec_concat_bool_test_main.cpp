// privdex_sec_concat_bool_test
//
// Requires MPI (mpirun -np 3).
//
// Covers `sec_concat_bool`, which joins the per-bucket outputs of a bucket
// join. This is a server-local concat with no `mpc_backend::*` call,
// so the test focuses on metadata correctness, plaintext equivalence
// after reconstruction, and the precondition contract (mismatched
// widths / domains must throw).
//
// Cases:
//   1. zero parts            -> empty 1-bit bool SecColumn.
//   2. one part              -> identical to the input.
//   3. N parts (N=3)         -> concatenation in part order.
//   4. mismatched bit widths -> throws std::logic_error.
//   5. mixed domains         -> throws std::logic_error.
//   6. empty middle part     -> tolerated (no contribution).
//
// On success the gateway prints a single PASS line and exits 0.

#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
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

/// Produce a bool-domain SecColumn from a plaintext vector. Origins are
/// only meaningful on the gateway; servers pass an empty vector. The
/// caller must invoke this on every rank in lockstep — `bool_share` is
/// a collective.
SecColumn make_bool_secret(const std::string& name,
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

std::vector<int64_t> reconstruct_bool(const SecColumn& col)
{
    auto shares = col.shares;
    return mpc_backend::bool_reconstruct(shares, col.bit_width);
}

// ---------------------------------------------------------------------
// Case 1: zero parts.
// ---------------------------------------------------------------------
void test_zero_parts()
{
    auto out = sec_concat_bool({});
    REQUIRE(out.domain == ShareDomain::kBool, "zero.domain");
    REQUIRE(out.bit_width == 1, "zero.bit_width");
    REQUIRE(out.row_count == 0, "zero.row_count");
    if (mpc_backend::is_server())
    {
        REQUIRE(out.shares.empty(), "zero.empty_shares");
    }
    ++g_test_count;
}

// ---------------------------------------------------------------------
// Case 2: one part. The result must reconstruct identically.
// ---------------------------------------------------------------------
void test_single_part()
{
    const std::vector<int64_t> plaintext = {1, 0, 1, 1, 0};
    auto only = make_bool_secret("only", plaintext, 1);
    auto out = sec_concat_bool({only});

    REQUIRE(out.row_count == static_cast<int64_t>(plaintext.size()),
            "single.row_count");
    REQUIRE(out.bit_width == 1, "single.bit_width");

    auto recon = reconstruct_bool(out);
    if (mpc_backend::is_client())
    {
        REQUIRE(recon == plaintext, "single.reconstruct");
    }
    ++g_test_count;
}

// ---------------------------------------------------------------------
// Case 3: N=3 parts of varying lengths (1-bit).
// ---------------------------------------------------------------------
void test_multi_part_concat()
{
    const std::vector<int64_t> a = {1, 1, 0};
    const std::vector<int64_t> b = {0};
    const std::vector<int64_t> c = {1, 0, 0, 1};
    auto pa = make_bool_secret("a", a, 1);
    auto pb = make_bool_secret("b", b, 1);
    auto pc = make_bool_secret("c", c, 1);

    auto out = sec_concat_bool({pa, pb, pc});
    REQUIRE(out.row_count == 8, "multi.row_count");

    auto recon = reconstruct_bool(out);
    if (mpc_backend::is_client())
    {
        const std::vector<int64_t> expected = {1, 1, 0, 0, 1, 0, 0, 1};
        REQUIRE(recon == expected, "multi.reconstruct");
    }
    ++g_test_count;
}

// ---------------------------------------------------------------------
// Case 4: empty middle part is silently absorbed.
// ---------------------------------------------------------------------
void test_empty_middle_part()
{
    const std::vector<int64_t> a = {1, 0};
    const std::vector<int64_t> c = {0, 1};
    auto pa = make_bool_secret("a", a, 1);

    SecColumn empty;
    empty.name = "empty_middle";
    empty.domain = ShareDomain::kBool;
    empty.bit_width = 1;
    empty.row_count = 0; // shares stays empty on every rank by construction

    auto pc = make_bool_secret("c", c, 1);

    auto out = sec_concat_bool({pa, empty, pc});
    REQUIRE(out.row_count == 4, "empty_mid.row_count");

    auto recon = reconstruct_bool(out);
    if (mpc_backend::is_client())
    {
        const std::vector<int64_t> expected = {1, 0, 0, 1};
        REQUIRE(recon == expected, "empty_mid.reconstruct");
    }
    ++g_test_count;
}

// ---------------------------------------------------------------------
// Case 5: mismatched bit widths — must throw on every rank because the
// precondition is a public-metadata invariant.
// ---------------------------------------------------------------------
void test_mismatched_widths_throw()
{
    SecColumn one_bit;
    one_bit.name = "w1";
    one_bit.domain = ShareDomain::kBool;
    one_bit.bit_width = 1;
    one_bit.row_count = 0;

    SecColumn eight_bit;
    eight_bit.name = "w8";
    eight_bit.domain = ShareDomain::kBool;
    eight_bit.bit_width = 8;
    eight_bit.row_count = 0;

    bool threw = false;
    try
    {
        (void) sec_concat_bool({one_bit, eight_bit});
    }
    catch (const std::logic_error&)
    {
        threw = true;
    }
    REQUIRE(threw, "mismatch.threw");
    ++g_test_count;
}

// ---------------------------------------------------------------------
// Case 6: mixed domains (bool + arith) — must throw.
// ---------------------------------------------------------------------
void test_mixed_domain_throw()
{
    SecColumn b;
    b.name = "b";
    b.domain = ShareDomain::kBool;
    b.bit_width = 1;
    b.row_count = 0;

    SecColumn a;
    a.name = "a";
    a.domain = ShareDomain::kArith;
    a.bit_width = 1;
    a.row_count = 0;

    bool threw = false;
    try
    {
        (void) sec_concat_bool({b, a});
    }
    catch (const std::logic_error&)
    {
        threw = true;
    }
    REQUIRE(threw, "mixed_domain.threw");
    ++g_test_count;
}

} // anonymous namespace

int main(int argc, char** argv)
{
    System::init(argc, argv);

    test_zero_parts();
    test_single_part();
    test_multi_part_concat();
    test_empty_middle_part();
    test_mismatched_widths_throw();
    test_mixed_domain_throw();

    if (mpc_backend::is_client())
    {
        if (g_failures == 0)
        {
            std::cout << "[sec_concat_bool_test] PASS ("
                      << g_test_count << " test cases)\n";
        }
        else
        {
            std::cout << "[sec_concat_bool_test] FAIL with " << g_failures
                      << " failure(s) across " << g_test_count
                      << " test cases\n";
        }
    }

    System::finalize();
    return g_failures == 0 ? 0 : 1;
}
