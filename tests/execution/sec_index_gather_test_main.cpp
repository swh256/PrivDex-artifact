// privdex_sec_index_gather_test
//
// Index gather test. Requires MPI (mpirun -np 3). Builds a
// synthetic base table and an auxiliary relation from plaintext on the
// gateway, calls `sec_index_gather` with a few window patterns, and
// verifies the gathered SecColumns reconstruct back to the expected
// plaintext (i.e. base[row_id[j]] in window order).
//
// On success the gateway rank prints a single PASS line and exits 0.

#include <cstdint>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "privdex/catalog/catalog.h"
#include "privdex/execution/operators.h"
#include "privdex/mpc/backend.h"
#include "privdex/mpc/sec_column.h"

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

// Register a small fact-style table by sharing each column's plaintext.
// The plaintext is supplied on every rank for test simplicity; in production
// only the data owner has plaintext and bool_share's gateway origins matter.
void register_test_table(
    const std::string& name,
    const std::vector<std::pair<std::string, std::vector<int64_t>>>& cols,
    int bit_width)
{
    TableEntry te;
    te.name = name;
    te.role = "fact";
    te.row_count = static_cast<int64_t>(cols.front().second.size());

    for (const auto& [colname, plaintext] : cols)
    {
        ColumnMeta cm;
        cm.name = colname;
        cm.logical_type = "int32";
        cm.domain = ShareDomain::kBool;
        cm.bit_width = bit_width;
        cm.domain_min = 0;
        cm.domain_max = 1000000;
        te.columns.push_back(cm);

        std::vector<int64_t> origins;
        if (mpc_backend::is_client())
        {
            origins = plaintext;
        }
        auto shares = mpc_backend::bool_share(origins, bit_width);
        if (mpc_backend::is_server())
        {
            te.shares.push_back(std::move(shares));
        }
        else
        {
            te.shares.push_back({});
        }
    }
    Catalog::instance().register_table(std::move(te));
}

void register_test_aux(const std::string& aux_name,
                       const std::string& base_table,
                       const std::vector<int64_t>& payload,
                       int row_id_bw)
{
    AuxEntry ae;
    ae.name = aux_name;
    ae.kind = IndexKind::kDpRangeTree;
    ae.base_table = base_table;
    ae.base_column = "v";
    ae.row_count = static_cast<int64_t>(payload.size());

    ColumnMeta cm;
    cm.name = "row_id";
    cm.logical_type = "int32";
    cm.domain = ShareDomain::kBool;
    cm.bit_width = row_id_bw;
    cm.domain_min = 0;
    cm.domain_max = 1000000;
    ae.columns.push_back(cm);

    std::vector<int64_t> origins;
    if (mpc_backend::is_client())
    {
        origins = payload;
    }
    auto shares = mpc_backend::bool_share(origins, row_id_bw);
    if (mpc_backend::is_server())
    {
        ae.shares.push_back(std::move(shares));
    }
    else
    {
        ae.shares.push_back({});
    }
    Catalog::instance().register_auxiliary(std::move(ae));
}

void register_covering_aux(
    const std::string& aux_name,
    const std::string& base_table,
    const std::vector<std::pair<std::string, std::vector<int64_t>>>& cols,
    int bit_width)
{
    AuxEntry ae;
    ae.name = aux_name;
    ae.kind = IndexKind::kDpRangeTree;
    ae.base_table = base_table;
    ae.base_column = "v";
    ae.row_count = static_cast<int64_t>(cols.front().second.size());

    for (const auto& [colname, plaintext] : cols)
    {
        ColumnMeta cm;
        cm.name = colname;
        cm.logical_type = "int32";
        cm.domain = ShareDomain::kBool;
        cm.bit_width = bit_width;
        cm.domain_min = 0;
        cm.domain_max = 1000000;
        ae.columns.push_back(cm);

        std::vector<int64_t> origins;
        if (mpc_backend::is_client())
        {
            origins = plaintext;
        }
        auto shares = mpc_backend::bool_share(origins, bit_width);
        if (mpc_backend::is_server())
        {
            ae.shares.push_back(std::move(shares));
        }
        else
        {
            ae.shares.push_back({});
        }
    }
    Catalog::instance().register_auxiliary(std::move(ae));
}

// Reconstruct a SecColumn (bool or arith domain) and return the plaintext.
// Returned vector is non-empty only on the gateway.
std::vector<int64_t> reconstruct(const SecColumn& col)
{
    auto shares = col.shares;
    if (col.domain == ShareDomain::kArith)
    {
        return mpc_backend::arith_reconstruct(shares, col.bit_width);
    }
    return mpc_backend::bool_reconstruct(shares, col.bit_width);
}

// ---------------------------------------------------------------------
// Test 1: identity payload + single full-coverage window.
//
// Verifies the gather faithfully reproduces the base table on both
// columns when row_id[j] == j and the single window covers the entire
// payload.
// ---------------------------------------------------------------------
void test_full_window_gather()
{
    Catalog::instance().clear();

    std::vector<int64_t> values = {100, 200, 300, 400, 500, 600};
    std::vector<int64_t> labels = {7, 8, 9, 10, 11, 12};
    register_test_table("base_full",
                        {{"v", values}, {"label", labels}}, 32);

    std::vector<int64_t> payload = {0, 1, 2, 3, 4, 5};
    register_test_aux("idx_full", "base_full", payload, 32);

    std::vector<std::pair<int64_t, int64_t>> windows = {{0, 6}};
    auto cols = sec_index_gather("idx_full", windows, "base_full",
                                 {"v", "label"});
    REQUIRE(cols.size() == 2, "full.size");
    REQUIRE(cols[0].row_count == 6, "full.col0.row_count");
    REQUIRE(cols[1].row_count == 6, "full.col1.row_count");

    auto v_recon = reconstruct(cols[0]);
    auto l_recon = reconstruct(cols[1]);
    if (mpc_backend::is_client())
    {
        REQUIRE(v_recon.size() == values.size(), "full.v.size");
        for (size_t i = 0; i < values.size(); ++i)
        {
            REQUIRE(v_recon[i] == values[i], "full.v.value");
            REQUIRE(l_recon[i] == labels[i], "full.label.value");
        }
    }
}

// ---------------------------------------------------------------------
// Test 2: permuting payload reorders rows in window order.
//
// Confirms the oblivious permutation is index-driven, not position-
// driven: gathering a reverse payload reverses the base column.
// ---------------------------------------------------------------------
void test_permuted_gather()
{
    Catalog::instance().clear();

    std::vector<int64_t> values = {10, 20, 30, 40, 50};
    register_test_table("base_perm", {{"v", values}}, 32);

    std::vector<int64_t> payload = {4, 3, 2, 1, 0};
    register_test_aux("idx_perm", "base_perm", payload, 32);

    std::vector<std::pair<int64_t, int64_t>> windows = {{0, 5}};
    auto cols = sec_index_gather("idx_perm", windows, "base_perm", {"v"});
    REQUIRE(cols.size() == 1, "perm.size");
    REQUIRE(cols[0].row_count == 5, "perm.row_count");

    auto recon = reconstruct(cols[0]);
    if (mpc_backend::is_client())
    {
        const std::vector<int64_t> expected = {50, 40, 30, 20, 10};
        REQUIRE(recon.size() == expected.size(), "perm.size");
        for (size_t i = 0; i < expected.size(); ++i)
        {
            REQUIRE(recon[i] == expected[i], "perm.value");
        }
    }
}

// ---------------------------------------------------------------------
// Test 3: multiple non-contiguous windows + a permuted payload.
//
// A probe can return several windows; the gather concatenates them in
// window order. The payload is a permutation of the base rows, modeled here
// as the reversed order.
// ---------------------------------------------------------------------
void test_partial_windows()
{
    Catalog::instance().clear();

    std::vector<int64_t> values = {1, 2, 3, 4, 5, 6, 7, 8};
    register_test_table("base_part", {{"v", values}}, 32);

    std::vector<int64_t> payload = {7, 6, 5, 4, 3, 2, 1, 0};
    register_test_aux("idx_part", "base_part", payload, 32);

    // Window 1: payload[1..3) = {6,5} -> values {7, 6}
    // Window 2: payload[5..7) = {2,1} -> values {3, 2}
    std::vector<std::pair<int64_t, int64_t>> windows = {{1, 2}, {5, 2}};
    auto cols = sec_index_gather("idx_part", windows, "base_part", {"v"});
    REQUIRE(cols.size() == 1, "part.size");
    REQUIRE(cols[0].row_count == 4, "part.row_count");

    auto recon = reconstruct(cols[0]);
    if (mpc_backend::is_client())
    {
        const std::vector<int64_t> expected = {7, 6, 3, 2};
        REQUIRE(recon.size() == expected.size(), "part.size");
        for (size_t i = 0; i < expected.size(); ++i)
        {
            REQUIRE(recon[i] == expected[i], "part.value");
        }
    }
}

// ---------------------------------------------------------------------
// Test 4: gathered SecColumn is a valid sec_filter_eq input.
//
// Ensures the gather operator preserves the bool-domain contract that
// downstream filter ops depend on: gather a column, run an equality
// predicate against it, count the survivors.
// ---------------------------------------------------------------------
void test_gather_then_filter()
{
    Catalog::instance().clear();

    std::vector<int64_t> values = {3, 1, 4, 1, 5, 9, 2, 6};
    register_test_table("base_filt", {{"v", values}}, 32);

    std::vector<int64_t> payload = {0, 1, 2, 3, 4, 5, 6, 7};
    register_test_aux("idx_filt", "base_filt", payload, 32);

    std::vector<std::pair<int64_t, int64_t>> windows = {{0, 8}};
    auto cols = sec_index_gather("idx_filt", windows, "base_filt", {"v"});
    REQUIRE(cols.size() == 1, "filt.size");
    REQUIRE(cols[0].domain == ShareDomain::kBool, "filt.domain_bool");

    SecColumn mask = sec_filter_eq(cols[0], 1);
    int64_t count = sec_count(mask);
    if (mpc_backend::is_client())
    {
        // Two `1` values in the source column.
        REQUIRE(count == 2, "filt.count");
    }
}

// ---------------------------------------------------------------------
// Test 5: direct-window gather from a covering payload.
//
// Snapshots store covering payload columns in auxiliary order. The gather
// should read the requested public aux windows directly and avoid the row_id
// permutation path.
// ---------------------------------------------------------------------
void test_covering_payload_window_gather()
{
    Catalog::instance().clear();

    std::vector<int64_t> values = {10, 10, 10, 10, 10, 10};
    register_test_table("base_direct", {{"v", values}}, 32);

    std::vector<int64_t> covering = {900, 20, 30, 40, 901, 60};
    register_covering_aux("idx_direct", "base_direct",
                          {{"v", covering}}, 32);

    std::vector<std::pair<int64_t, int64_t>> windows = {{1, 3}, {5, 1}};
    auto cols = sec_index_gather("idx_direct", windows, "base_direct", {"v"});
    REQUIRE(cols.size() == 1, "direct.size");
    REQUIRE(cols[0].row_count == 4, "direct.row_count");

    auto recon = reconstruct(cols[0]);
    if (mpc_backend::is_client())
    {
        const std::vector<int64_t> expected = {20, 30, 40, 60};
        REQUIRE(recon.size() == expected.size(), "direct.recon_size");
        for (size_t i = 0; i < expected.size(); ++i)
        {
            REQUIRE(recon[i] == expected[i], "direct.value");
        }
    }
}

} // anonymous namespace

int main(int argc, char** argv)
{
    System::init(argc, argv);

    test_full_window_gather();
    test_permuted_gather();
    test_partial_windows();
    test_gather_then_filter();
    test_covering_payload_window_gather();

    if (mpc_backend::is_client())
    {
        if (g_failures == 0)
        {
            std::cout << "[sec_index_gather_test] PASS\n";
        }
        else
        {
            std::cout << "[sec_index_gather_test] FAIL with " << g_failures
                      << " failure(s)\n";
        }
    }

    System::finalize();
    return g_failures == 0 ? 0 : 1;
}
