// privdex_operator_test
//
// Secure operator tests. Requires MPI (mpirun -np 3). Covers:
//   - MPC backend adapter: bool_share + bool_equal_xor_reduce + bool_reconstruct
//   - MPC backend adapter: bool_to_arith + arith_reconstruct
//   - Secure operators: sec_filter_eq on a synthetic column
//   - Secure operators: sec_filter_less on a synthetic column
//   - Secure operators: sec_mask_and combining two masks
//   - Secure operators: sec_count aggregating a mask
//   - Integration: sec_scan + sec_filter_eq + sec_count on fixture data
//
// Run with:
//   mpirun -np 3 ./build/privdex_operator_test
//
// On success the gateway rank prints a single PASS line and exits 0.
// On any mismatch the gateway rank prints a diagnostic and exits 1.

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <random>
#include <string>
#include <vector>

#include "privdex/catalog/catalog.h"
#include "privdex/snapshot/manifest.h"
#include "privdex/snapshot/snapshot_io.h"
#include "privdex/mpc/backend.h"
#include "privdex/execution/operators.h"
#include "privdex/mpc/sec_column.h"

// Parsec headers needed only for System::init/finalize — these two are
// the bootstrap/teardown calls that the adapter does not wrap because
// they are process-level singletons managed by main().
#include "conf/Conf.h"
#include "utils/System.h"

namespace
{

int g_failures = 0;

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

// -----------------------------------------------------------------------
// adapter rank queries
// -----------------------------------------------------------------------
void test_rank_queries()
{
    int r = mpc_backend::rank();
    REQUIRE(r >= 0 && r <= 2, "rank_queries: valid rank");
    if (r == 2)
    {
        REQUIRE(mpc_backend::is_client(), "rank_queries: rank 2 is client");
        REQUIRE(!mpc_backend::is_server(), "rank_queries: rank 2 not server");
    }
    else
    {
        REQUIRE(mpc_backend::is_server(), "rank_queries: rank 0/1 is server");
        REQUIRE(!mpc_backend::is_client(), "rank_queries: rank 0/1 not client");
    }
}

// -----------------------------------------------------------------------
// adapter XOR-reduce equality
// -----------------------------------------------------------------------
void test_adapter_bool_equal_xor_reduce()
{
    constexpr int kWidth = 64;

    std::vector<int64_t> origins_a;
    std::vector<int64_t> origins_b;
    std::vector<int64_t> expected;

    if (mpc_backend::is_client())
    {
        origins_a = {
            0,
            1,
            3,
            static_cast<int64_t>(uint64_t{1} << 40),
            static_cast<int64_t>(uint64_t{1} << 63),
            static_cast<int64_t>(0x5555555555555555ULL),
        };
        origins_b = {
            0,
            0,
            0,
            static_cast<int64_t>((uint64_t{1} << 40) | 3),
            static_cast<int64_t>(uint64_t{1} << 63),
            static_cast<int64_t>(0xAAAAAAAAAAAAAAAAULL),
        };
        expected.reserve(origins_a.size());
        for (size_t i = 0; i < origins_a.size(); ++i)
        {
            expected.push_back(origins_a[i] == origins_b[i] ? 1 : 0);
        }
    }

    auto shares_a = mpc_backend::bool_share(origins_a, kWidth);
    auto shares_b = mpc_backend::bool_share(origins_b, kWidth);
    auto eq_result = mpc_backend::bool_equal_xor_reduce(shares_a, shares_b,
                                                        kWidth);
    auto reconstructed = mpc_backend::bool_reconstruct(eq_result, 1);

    if (mpc_backend::is_client())
    {
        REQUIRE(reconstructed == expected, "adapter_bool_equal_xor_reduce");
    }

    std::vector<int64_t> small_a;
    std::vector<int64_t> small_b;
    std::vector<int64_t> small_expected;
    if (mpc_backend::is_client())
    {
        small_a = {0b10101, 0b00111, 0b11111, 0b01010};
        small_b = {0b10101, 0b00110, 0b01111, 0b01010};
        small_expected = {1, 0, 0, 1};
    }
    auto small_shares_a = mpc_backend::bool_share(small_a, 5);
    auto small_shares_b = mpc_backend::bool_share(small_b, 5);
    auto small_eq = mpc_backend::bool_equal_xor_reduce(small_shares_a,
                                                       small_shares_b, 5);
    auto small_reconstructed = mpc_backend::bool_reconstruct(small_eq, 1);

    if (mpc_backend::is_client())
    {
        REQUIRE(small_reconstructed == small_expected,
                "adapter_bool_equal_xor_reduce.width5");
    }
}

// -----------------------------------------------------------------------
// adapter bool_to_arith + arith_reconstruct
// -----------------------------------------------------------------------
void test_adapter_bool_to_arith()
{
    constexpr int kBatch = 32;
    constexpr int kMaskWidth = 1;
    constexpr int kArithWidth = 64;

    std::vector<int64_t> origins;
    int64_t expected_sum = 0;

    if (mpc_backend::is_client())
    {
        std::mt19937_64 rng(0x1234);
        origins.resize(kBatch);
        for (int i = 0; i < kBatch; ++i)
        {
            origins[i] = rng() & 1;
            expected_sum += origins[i];
        }
    }

    auto shares = mpc_backend::bool_share(origins, kMaskWidth);
    auto arith_shares = mpc_backend::bool_to_arith(shares, kArithWidth);

    // Sum locally on servers.
    std::vector<int64_t> partial;
    if (mpc_backend::is_server())
    {
        uint64_t acc = 0;
        for (int64_t v : arith_shares)
        {
            acc += static_cast<uint64_t>(v);
        }
        partial.push_back(static_cast<int64_t>(acc));
    }

    auto reconstructed = mpc_backend::arith_reconstruct(partial, kArithWidth);

    if (mpc_backend::is_client())
    {
        REQUIRE(!reconstructed.empty(), "adapter_b2a: non-empty");
        REQUIRE(reconstructed[0] == expected_sum, "adapter_b2a: sum");
    }
}

// -----------------------------------------------------------------------
// sec_filter_eq + sec_count on a synthetic column
// -----------------------------------------------------------------------
void test_sec_filter_eq_count()
{
    constexpr int kBatch = 16;
    constexpr int kWidth = 32;
    constexpr int64_t kTarget = 5;

    // Build a synthetic SecColumn from plaintext on the gateway.
    std::vector<int64_t> plaintext;
    int64_t expected_count = 0;
    if (mpc_backend::is_client())
    {
        plaintext = {5, 3, 5, 7, 5, 1, 5, 9, 2, 5, 0, 5, 4, 6, 5, 8};
        for (int64_t v : plaintext)
        {
            if (v == kTarget)
            {
                ++expected_count;
            }
        }
    }

    // Share the column (simulating owner -> servers).
    auto shares = mpc_backend::bool_share(plaintext, kWidth);

    SecColumn col;
    col.name = "test_col";
    col.domain = ShareDomain::kBool;
    col.bit_width = kWidth;
    col.row_count = kBatch;
    if (mpc_backend::is_server())
    {
        col.shares = shares;
    }

    SecColumn mask = sec_filter_eq(col, kTarget);
    int64_t count = sec_count(mask);

    if (mpc_backend::is_client())
    {
        REQUIRE(count == expected_count, "sec_filter_eq_count: value");
    }
}

// -----------------------------------------------------------------------
// sec_filter_less + sec_count on a synthetic column
// -----------------------------------------------------------------------
void test_sec_filter_less_count()
{
    constexpr int kBatch = 8;
    constexpr int kWidth = 32;
    constexpr int64_t kThreshold = 5;

    std::vector<int64_t> plaintext;
    int64_t expected_count = 0;
    if (mpc_backend::is_client())
    {
        plaintext = {1, 8, 3, 5, 2, 9, 4, 7};
        for (int64_t v : plaintext)
        {
            if (v < kThreshold)
            {
                ++expected_count;
            }
        }
    }

    auto shares = mpc_backend::bool_share(plaintext, kWidth);

    SecColumn col;
    col.name = "test_col";
    col.domain = ShareDomain::kBool;
    col.bit_width = kWidth;
    col.row_count = kBatch;
    if (mpc_backend::is_server())
    {
        col.shares = shares;
    }

    SecColumn mask = sec_filter_less(col, kThreshold);
    int64_t count = sec_count(mask);

    if (mpc_backend::is_client())
    {
        REQUIRE(count == expected_count, "sec_filter_less_count: value");
    }
}

// -----------------------------------------------------------------------
// sec_mask_and combining two filters
// -----------------------------------------------------------------------
void test_sec_mask_and()
{
    constexpr int kBatch = 8;
    constexpr int kWidth = 32;
    constexpr int64_t kTarget = 3;
    constexpr int64_t kThreshold = 5;

    std::vector<int64_t> plain_a;
    std::vector<int64_t> plain_b;
    int64_t expected_count = 0;
    if (mpc_backend::is_client())
    {
        plain_a = {3, 3, 1, 3, 7, 3, 3, 2};
        plain_b = {1, 8, 3, 2, 3, 9, 4, 3};
        for (int i = 0; i < kBatch; ++i)
        {
            if (plain_a[i] == kTarget && plain_b[i] < kThreshold)
            {
                ++expected_count;
            }
        }
    }

    auto shares_a = mpc_backend::bool_share(plain_a, kWidth);
    auto shares_b = mpc_backend::bool_share(plain_b, kWidth);

    SecColumn col_a;
    col_a.name = "a";
    col_a.domain = ShareDomain::kBool;
    col_a.bit_width = kWidth;
    col_a.row_count = kBatch;

    SecColumn col_b;
    col_b.name = "b";
    col_b.domain = ShareDomain::kBool;
    col_b.bit_width = kWidth;
    col_b.row_count = kBatch;

    if (mpc_backend::is_server())
    {
        col_a.shares = shares_a;
        col_b.shares = shares_b;
    }

    SecColumn mask_eq = sec_filter_eq(col_a, kTarget);
    SecColumn mask_lt = sec_filter_less(col_b, kThreshold);
    SecColumn combined = sec_mask_and(mask_eq, mask_lt);
    int64_t count = sec_count(combined);

    if (mpc_backend::is_client())
    {
        REQUIRE(count == expected_count, "sec_mask_and: count");
    }
}

// -----------------------------------------------------------------------
// integration — sec_scan + sec_filter_eq + sec_count on fixture
//
// Loads the checked-in minimal fixture and verifies known answers that
// match the plaintext data in mkfixture_main.cpp.
// -----------------------------------------------------------------------
void test_integration_fixture()
{
    // Load snapshot shares on server ranks, metadata on gateway.
    const std::string snapshot_root = "data/fixtures/minimal";
    privdex::SnapshotManifest manifest;
    std::string error;

    if (mpc_backend::is_server())
    {
        bool ok = privdex::load_snapshot_shares(
            snapshot_root, mpc_backend::rank(), manifest, error);
        REQUIRE(ok, "integration: load shares");
    }
    else
    {
        bool ok = privdex::load_snapshot_metadata(snapshot_root, manifest,
                                                   error);
        REQUIRE(ok, "integration: load metadata");
    }

    // Fixture "customers" has 4 rows with c_nation_id = {10, 20, 10, 30}.
    // COUNT(*) WHERE c_nation_id = 10 should be 2.
    SecColumn col = sec_scan("customers", "c_nation_id");
    REQUIRE(col.row_count == 4, "integration: row_count");

    SecColumn mask = sec_filter_eq(col, 10);
    int64_t count = sec_count(mask);

    if (mpc_backend::is_client())
    {
        REQUIRE(count == 2, "integration: count_eq_10");
    }

    // COUNT(*) WHERE c_nation_id = 20 should be 1.
    SecColumn col2 = sec_scan("customers", "c_nation_id");
    SecColumn mask2 = sec_filter_eq(col2, 20);
    int64_t count2 = sec_count(mask2);

    if (mpc_backend::is_client())
    {
        REQUIRE(count2 == 1, "integration: count_eq_20");
    }

    // COUNT(*) WHERE c_nation_id = 99 should be 0.
    SecColumn col3 = sec_scan("customers", "c_nation_id");
    SecColumn mask3 = sec_filter_eq(col3, 99);
    int64_t count3 = sec_count(mask3);

    if (mpc_backend::is_client())
    {
        REQUIRE(count3 == 0, "integration: count_eq_99");
    }

    Catalog::instance().clear();
}

// -----------------------------------------------------------------------
// sec_arith_add — element-wise addition
// -----------------------------------------------------------------------
void test_sec_arith_add()
{
    constexpr int kBatch = 8;
    constexpr int kWidth = 32;

    std::vector<int64_t> plain_a;
    std::vector<int64_t> plain_b;
    std::vector<int64_t> expected;

    if (mpc_backend::is_client())
    {
        plain_a = {10, 20, 30, 40, 50, 60, 70, 80};
        plain_b = {1,  2,  3,  4,  5,  6,  7,  8};
        expected.resize(kBatch);
        for (int i = 0; i < kBatch; ++i)
        {
            expected[i] = plain_a[i] + plain_b[i];
        }
    }

    auto shares_a = mpc_backend::bool_share(plain_a, kWidth);
    auto shares_b = mpc_backend::bool_share(plain_b, kWidth);

    SecColumn col_a;
    col_a.name = "a";
    col_a.domain = ShareDomain::kBool;
    col_a.bit_width = kWidth;
    col_a.row_count = kBatch;

    SecColumn col_b;
    col_b.name = "b";
    col_b.domain = ShareDomain::kBool;
    col_b.bit_width = kWidth;
    col_b.row_count = kBatch;

    if (mpc_backend::is_server())
    {
        col_a.shares = shares_a;
        col_b.shares = shares_b;
    }

    SecColumn result = sec_arith_add(col_a, col_b);
    REQUIRE(result.domain == ShareDomain::kArith, "arith_add: domain");
    REQUIRE(result.row_count == kBatch, "arith_add: row_count");

    // Reconstruct and verify on gateway.
    auto reconstructed = mpc_backend::arith_reconstruct(
        result.shares, result.bit_width);
    if (mpc_backend::is_client())
    {
        REQUIRE(reconstructed.size() == expected.size(), "arith_add: size");
        for (size_t i = 0; i < expected.size(); ++i)
        {
            REQUIRE(reconstructed[i] == expected[i], "arith_add: value");
        }
    }
}

// -----------------------------------------------------------------------
// sec_arith_sub — element-wise subtraction
// -----------------------------------------------------------------------
void test_sec_arith_sub()
{
    constexpr int kBatch = 8;
    constexpr int kWidth = 32;

    std::vector<int64_t> plain_a;
    std::vector<int64_t> plain_b;
    std::vector<int64_t> expected;

    if (mpc_backend::is_client())
    {
        plain_a = {100, 200, 300, 400, 50, 60, 70, 80};
        plain_b = {10,  20,  30,  40,  5,  6,  7,  8};
        expected.resize(kBatch);
        for (int i = 0; i < kBatch; ++i)
        {
            expected[i] = plain_a[i] - plain_b[i];
        }
    }

    auto shares_a = mpc_backend::bool_share(plain_a, kWidth);
    auto shares_b = mpc_backend::bool_share(plain_b, kWidth);

    SecColumn col_a;
    col_a.name = "a";
    col_a.domain = ShareDomain::kBool;
    col_a.bit_width = kWidth;
    col_a.row_count = kBatch;

    SecColumn col_b;
    col_b.name = "b";
    col_b.domain = ShareDomain::kBool;
    col_b.bit_width = kWidth;
    col_b.row_count = kBatch;

    if (mpc_backend::is_server())
    {
        col_a.shares = shares_a;
        col_b.shares = shares_b;
    }

    SecColumn result = sec_arith_sub(col_a, col_b);
    REQUIRE(result.domain == ShareDomain::kArith, "arith_sub: domain");

    auto reconstructed = mpc_backend::arith_reconstruct(
        result.shares, result.bit_width);
    if (mpc_backend::is_client())
    {
        REQUIRE(reconstructed.size() == expected.size(), "arith_sub: size");
        for (size_t i = 0; i < expected.size(); ++i)
        {
            REQUIRE(reconstructed[i] == expected[i], "arith_sub: value");
        }
    }
}

// -----------------------------------------------------------------------
// sec_arith_mul — element-wise multiplication
// -----------------------------------------------------------------------
void test_sec_arith_mul()
{
    constexpr int kBatch = 8;
    constexpr int kWidth = 32;

    std::vector<int64_t> plain_a;
    std::vector<int64_t> plain_b;
    std::vector<int64_t> expected;

    if (mpc_backend::is_client())
    {
        plain_a = {10, 20, 30, 40, 5, 6, 7, 8};
        plain_b = {3,  4,  5,  6,  7, 8, 9, 10};
        expected.resize(kBatch);
        for (int i = 0; i < kBatch; ++i)
        {
            expected[i] = plain_a[i] * plain_b[i];
        }
    }

    auto shares_a = mpc_backend::bool_share(plain_a, kWidth);
    auto shares_b = mpc_backend::bool_share(plain_b, kWidth);

    SecColumn col_a;
    col_a.name = "a";
    col_a.domain = ShareDomain::kBool;
    col_a.bit_width = kWidth;
    col_a.row_count = kBatch;

    SecColumn col_b;
    col_b.name = "b";
    col_b.domain = ShareDomain::kBool;
    col_b.bit_width = kWidth;
    col_b.row_count = kBatch;

    if (mpc_backend::is_server())
    {
        col_a.shares = shares_a;
        col_b.shares = shares_b;
    }

    SecColumn result = sec_arith_mul(col_a, col_b);
    REQUIRE(result.domain == ShareDomain::kArith, "arith_mul: domain");

    auto reconstructed = mpc_backend::arith_reconstruct(
        result.shares, result.bit_width);
    if (mpc_backend::is_client())
    {
        REQUIRE(reconstructed.size() == expected.size(), "arith_mul: size");
        for (size_t i = 0; i < expected.size(); ++i)
        {
            REQUIRE(reconstructed[i] == expected[i], "arith_mul: value");
        }
    }
}

// -----------------------------------------------------------------------
// sec_arith_equal — element-wise equality to arith 0/1
// -----------------------------------------------------------------------
void test_sec_arith_equal()
{
    constexpr int kBatch = 6;
    constexpr int kWidth = 32;

    std::vector<int64_t> plain_a;
    std::vector<int64_t> plain_b;
    std::vector<int64_t> expected;
    if (mpc_backend::is_client())
    {
        plain_a = {1, 2, 3, 5, 5, 9};
        plain_b = {1, 0, 3, 4, 5, 8};
        expected = {1, 0, 1, 0, 1, 0};
    }

    auto shares_a = mpc_backend::bool_share(plain_a, kWidth);
    auto shares_b = mpc_backend::bool_share(plain_b, kWidth);

    SecColumn col_a;
    col_a.name = "a";
    col_a.domain = ShareDomain::kBool;
    col_a.bit_width = kWidth;
    col_a.row_count = kBatch;
    SecColumn col_b = col_a;
    col_b.name = "b";
    if (mpc_backend::is_server())
    {
        col_a.shares = shares_a;
        col_b.shares = shares_b;
    }

    SecColumn result = sec_arith_equal(col_a, col_b);
    REQUIRE(result.domain == ShareDomain::kArith, "arith_equal: domain");

    auto reconstructed = mpc_backend::arith_reconstruct(
        result.shares, result.bit_width);
    if (mpc_backend::is_client())
    {
        REQUIRE(reconstructed.size() == expected.size(), "arith_equal: size");
        for (size_t i = 0; i < expected.size(); ++i)
        {
            REQUIRE(reconstructed[i] == expected[i], "arith_equal: value");
        }
    }
}

void test_sec_arith_less()
{
    constexpr int kWidth = 64;

    // Cover positive, negative, and mixed-sign operands to verify the signed
    // comparison (the sign-bit-flip mapping onto the unsigned bool_less).
    std::vector<int64_t> plain_a;
    std::vector<int64_t> plain_b;
    std::vector<int64_t> expected;
    if (mpc_backend::is_client())
    {
        plain_a = {1, 5, 5, -1, -100, -1, 100, 0, -5, 1000000};
        plain_b = {2, 4, 5,  1,   -1, -2,  99, 0,  5,      -1};
        for (size_t i = 0; i < plain_a.size(); ++i)
        {
            expected.push_back(plain_a[i] < plain_b[i] ? 1 : 0);
        }
    }

    auto shares_a = mpc_backend::arith_share(plain_a, kWidth);
    auto shares_b = mpc_backend::arith_share(plain_b, kWidth);

    auto make_col = [&](const std::vector<int64_t>& plain,
                        std::vector<int64_t>& shares) -> SecColumn
    {
        SecColumn col;
        col.name = "op";
        col.domain = ShareDomain::kArith;
        col.bit_width = kWidth;
        col.row_count = mpc_backend::is_client()
                            ? static_cast<int64_t>(plain.size())
                            : static_cast<int64_t>(shares.size());
        if (mpc_backend::is_server())
        {
            col.shares = shares;
        }
        return col;
    };

    SecColumn result = sec_arith_less(make_col(plain_a, shares_a),
                                      make_col(plain_b, shares_b));
    REQUIRE(result.domain == ShareDomain::kArith, "arith_less: domain");

    auto reconstructed = mpc_backend::arith_reconstruct(
        result.shares, result.bit_width);
    if (mpc_backend::is_client())
    {
        REQUIRE(reconstructed.size() == expected.size(), "arith_less: size");
        for (size_t i = 0; i < expected.size(); ++i)
        {
            REQUIRE(reconstructed[i] == expected[i], "arith_less: value");
        }
    }
}

// -----------------------------------------------------------------------
// sec_arith_div_const — floor division by a public constant
// -----------------------------------------------------------------------

/// Divide `dividends` (client rank only) by `divisor` under MPC and compare every
/// quotient with the plaintext floor.
void check_div_const(std::vector<int64_t> dividends, int64_t divisor, const std::string& label)
{
    constexpr int kWidth = 64;
    SecColumn col;
    col.name = "num";
    col.domain = ShareDomain::kArith;
    col.bit_width = kWidth;
    auto shares = mpc_backend::arith_share(dividends, kWidth);
    col.row_count = static_cast<int64_t>(
        mpc_backend::is_client() ? dividends.size() : shares.size());
    if (mpc_backend::is_server())
    {
        col.shares = shares;
    }

    SecColumn result = sec_arith_div_const(col, divisor);
    REQUIRE(result.domain == ShareDomain::kArith, label + ": domain");
    const auto quotients = mpc_backend::arith_reconstruct(result.shares, result.bit_width);
    if (!mpc_backend::is_client())
    {
        return;
    }
    REQUIRE(quotients.size() == dividends.size(), label + ": size");
    for (size_t i = 0; i < quotients.size() && i < dividends.size(); ++i)
    {
        int64_t expected = dividends[i] / divisor;
        if (dividends[i] % divisor < 0)
        {
            --expected;  // C++ division truncates towards zero
        }
        REQUIRE(quotients[i] == expected,
                label + ": " + std::to_string(dividends[i]) + " / " + std::to_string(divisor)
                    + " gave " + std::to_string(quotients[i]));
    }
}

void test_sec_arith_div_const()
{
    // The largest |dividend| that the operator supports.
    constexpr int64_t kLimit = int64_t{1} << 60;
    std::mt19937_64 rng(0xD1F);
    const auto random_up_to_limit = [&rng]
    {
        // Every length from 1 to 60 bits is equally likely.
        const uint64_t bits = rng();
        return static_cast<int64_t>(bits >> (4 + rng() % 60));
    };

    // Dividends around zero, around the divisor and at the ends of the range;
    // divisors 1, powers of two, ordinary ones, and larger than every dividend.
    const std::vector<int64_t> divisors = {
        1, 2, 3, 7, 100, 1024, int64_t{1} << 40, kLimit - 1, kLimit, kLimit + 1,
        (int64_t{1} << 61) + 5, std::numeric_limits<int64_t>::max()};
    for (const int64_t c : divisors)
    {
        std::vector<int64_t> dividends;
        if (mpc_backend::is_client())
        {
            dividends = {0, 1, -1, kLimit - 1, 1 - kLimit, kLimit, -kLimit};
            if (c < kLimit)
            {
                dividends.insert(dividends.end(), {c - 1, 1 - c, c, -c, c + 1, -c - 1});
            }
        }
        check_div_const(dividends, c, "div_const edge");
    }

    // An index scan of an empty range gives a column without rows.
    SecColumn no_rows;
    no_rows.domain = ShareDomain::kArith;
    no_rows.bit_width = 64;
    const SecColumn quotient = sec_arith_div_const(no_rows, 7);
    REQUIRE(quotient.row_count == 0 && quotient.shares.empty(), "div_const no rows");

    for (int round = 0; round < 5; ++round)
    {
        const int64_t divisor = random_up_to_limit() + 1;
        std::vector<int64_t> dividends;
        for (int i = 0; i < 200; ++i)
        {
            const int64_t v = random_up_to_limit();
            dividends.push_back(rng() % 2 == 0 ? v : -v);
        }
        if (!mpc_backend::is_client())
        {
            dividends.clear();
        }
        check_div_const(dividends, divisor, "div_const random");
    }
}

void test_sec_arith_div()
{
    constexpr int kWidth = 64;

    // Dividends and divisors chosen to exercise exact/inexact quotients, a
    // divisor larger than the dividend (quotient 0), equal operands, and a
    // TPC-H-scale average (sum / count).
    std::vector<int64_t> num_plain;
    std::vector<int64_t> den_plain;
    std::vector<int64_t> expected;
    if (mpc_backend::is_client())
    {
        num_plain = {0, 1, 7, 100, 100, 99, 250, 1000000, 100000000000, 42};
        den_plain = {1, 1, 3, 3,   7,   100, 5,  7,       6000000,       99};
        for (size_t i = 0; i < num_plain.size(); ++i)
        {
            expected.push_back(num_plain[i] / den_plain[i]);
        }
    }

    auto num_shares = mpc_backend::arith_share(num_plain, kWidth);
    auto den_shares = mpc_backend::arith_share(den_plain, kWidth);

    auto make_col = [&](const std::vector<int64_t>& plain,
                        std::vector<int64_t>& shares) -> SecColumn
    {
        SecColumn col;
        col.name = "op";
        col.domain = ShareDomain::kArith;
        col.bit_width = kWidth;
        col.row_count = mpc_backend::is_client()
                            ? static_cast<int64_t>(plain.size())
                            : static_cast<int64_t>(shares.size());
        if (mpc_backend::is_server())
        {
            col.shares = shares;
        }
        return col;
    };

    SecColumn num_col = make_col(num_plain, num_shares);
    SecColumn den_col = make_col(den_plain, den_shares);

    SecColumn result = sec_arith_div(num_col, den_col);
    REQUIRE(result.domain == ShareDomain::kArith, "arith_div: domain");

    auto reconstructed = mpc_backend::arith_reconstruct(
        result.shares, result.bit_width);
    if (mpc_backend::is_client())
    {
        REQUIRE(reconstructed.size() == expected.size(), "arith_div: size");
        for (size_t i = 0; i < expected.size(); ++i)
        {
            REQUIRE(reconstructed[i] == expected[i], "arith_div: value");
        }
    }
}

// -----------------------------------------------------------------------
// sec_mask_or — boolean mask OR via De Morgan
// -----------------------------------------------------------------------
void test_sec_mask_or()
{
    constexpr int kBatch = 8;
    constexpr int kWidth = 32;
    constexpr int64_t kTargetA = 3;
    constexpr int64_t kTargetB = 7;

    // Build two masks: eq(col, 3) and eq(col, 7), then OR them.
    std::vector<int64_t> plaintext;
    int64_t expected_count = 0;
    if (mpc_backend::is_client())
    {
        plaintext = {3, 5, 7, 3, 1, 7, 9, 3};
        for (int64_t v : plaintext)
        {
            if (v == kTargetA || v == kTargetB)
            {
                ++expected_count;
            }
        }
    }

    auto shares = mpc_backend::bool_share(plaintext, kWidth);

    SecColumn col;
    col.name = "test_col";
    col.domain = ShareDomain::kBool;
    col.bit_width = kWidth;
    col.row_count = kBatch;
    if (mpc_backend::is_server())
    {
        col.shares = shares;
    }

    SecColumn mask_a = sec_filter_eq(col, kTargetA);
    SecColumn mask_b = sec_filter_eq(col, kTargetB);
    SecColumn combined = sec_mask_or(mask_a, mask_b);

    REQUIRE(combined.domain == ShareDomain::kBool, "mask_or: domain");
    REQUIRE(combined.row_count == kBatch, "mask_or: row_count");

    int64_t count = sec_count(combined);
    if (mpc_backend::is_client())
    {
        REQUIRE(count == expected_count, "mask_or: count");
    }
}

// -----------------------------------------------------------------------
// expression measure — sec_arith_mul + masked sum
// -----------------------------------------------------------------------
void test_expression_measure()
{
    constexpr int kBatch = 8;
    constexpr int kWidth = 32;

    // SUM(a * b) WHERE mask
    std::vector<int64_t> plain_a;
    std::vector<int64_t> plain_b;
    std::vector<int64_t> plain_mask_col;
    int64_t expected_sum = 0;

    if (mpc_backend::is_client())
    {
        plain_a        = {10, 20, 30, 40, 50, 60, 70, 80};
        plain_b        = {2,  3,  4,  5,  6,  7,  8,  9};
        plain_mask_col = {1,  0,  1,  0,  1,  0,  1,  0};
        // Masked products: 10*2=20, 30*4=120, 50*6=300, 70*8=560 → sum=1000
        for (int i = 0; i < kBatch; ++i)
        {
            if (plain_mask_col[i])
            {
                expected_sum += plain_a[i] * plain_b[i];
            }
        }
    }

    auto shares_a = mpc_backend::bool_share(plain_a, kWidth);
    auto shares_b = mpc_backend::bool_share(plain_b, kWidth);
    auto shares_mask = mpc_backend::bool_share(plain_mask_col, 1);

    SecColumn col_a, col_b, mask;
    col_a.name = "a";
    col_a.domain = ShareDomain::kBool;
    col_a.bit_width = kWidth;
    col_a.row_count = kBatch;

    col_b.name = "b";
    col_b.domain = ShareDomain::kBool;
    col_b.bit_width = kWidth;
    col_b.row_count = kBatch;

    mask.name = "mask";
    mask.domain = ShareDomain::kBool;
    mask.bit_width = 1;
    mask.row_count = kBatch;

    if (mpc_backend::is_server())
    {
        col_a.shares = shares_a;
        col_b.shares = shares_b;
        mask.shares = shares_mask;
    }

    // Compute a * b (arith domain), then masked sum.
    SecColumn product = sec_arith_mul(col_a, col_b);
    REQUIRE(product.domain == ShareDomain::kArith, "expr_meas: arith domain");

    // Masked sum: mask (bool) * product (arith) → sum.
    // Convert mask to arith, multiply, sum, reconstruct.
    auto mask_copy = mask.shares;
    auto mask_arith = mpc_backend::bool_to_arith(mask_copy, 64);
    auto weighted = mpc_backend::arith_multiply(
        mask_arith, product.shares, 64);

    std::vector<int64_t> partial;
    if (mpc_backend::is_server())
    {
        uint64_t acc = 0;
        for (int64_t v : weighted)
        {
            acc += static_cast<uint64_t>(v);
        }
        partial.push_back(static_cast<int64_t>(acc));
    }
    auto reconstructed = mpc_backend::arith_reconstruct(partial, 64);

    if (mpc_backend::is_client())
    {
        REQUIRE(!reconstructed.empty(), "expr_meas: non-empty");
        REQUIRE(reconstructed[0] == expected_sum, "expr_meas: sum");
    }
}

} // anonymous namespace

int main(int argc, char** argv)
{
    System::init(argc, argv);

    test_rank_queries();
    test_adapter_bool_equal_xor_reduce();
    test_adapter_bool_to_arith();
    test_sec_filter_eq_count();
    test_sec_filter_less_count();
    test_sec_mask_and();
    test_sec_arith_add();
    test_sec_arith_sub();
    test_sec_arith_mul();
    test_sec_arith_equal();
    test_sec_arith_less();
    test_sec_arith_div_const();
    test_sec_arith_div();
    test_sec_mask_or();
    test_expression_measure();
    test_integration_fixture();

    if (mpc_backend::is_client())
    {
        if (g_failures == 0)
        {
            std::cout << "[operator_test] PASS\n";
        }
        else
        {
            std::cout << "[operator_test] FAIL with " << g_failures
                      << " failure(s)\n";
        }
    }

    System::finalize();
    return g_failures == 0 ? 0 : 1;
}
