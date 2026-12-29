// privdex_sec_orq_quicksort_test
//
// Requires MPI (mpirun -np 3) and MUST be launched with
// --orq_sort=quicksort (the binary refuses to run otherwise). Run it twice to cover both
// correlation modes:
//   mpirun -np 3 privdex_sec_orq_quicksort_test --orq_sort=quicksort
//   mpirun -np 3 privdex_sec_orq_quicksort_test --orq_sort=quicksort
//       --shuffle_corr=dummy
//
// The shuffle-quicksort composite order appends the secret pre-shuffle row
// index as final tie-break key, which makes the sort STABLE w.r.t. the
// input order. Every case below therefore checks exact per-position
// equality against a std::stable_sort plaintext reference.

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <numeric>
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

/// Stable-sorted row order for the given plaintext keys and directions.
std::vector<size_t> stable_order(
    const std::vector<std::vector<int64_t>>& keys,
    const std::vector<OrqSortDirection>& directions)
{
    std::vector<size_t> order(keys.front().size());
    std::iota(order.begin(), order.end(), size_t{0});
    std::stable_sort(order.begin(), order.end(),
                     [&](size_t a, size_t b)
                     {
                         for (size_t k = 0; k < keys.size(); ++k)
                         {
                             if (keys[k][a] == keys[k][b]) continue;
                             const bool less = keys[k][a] < keys[k][b];
                             return directions[k] == OrqSortDirection::kAsc
                                 ? less
                                 : !less;
                         }
                         return false;
                     });
    return order;
}

std::vector<int64_t> gather(const std::vector<int64_t>& values,
                            const std::vector<size_t>& order)
{
    std::vector<int64_t> out;
    out.reserve(order.size());
    for (size_t idx : order)
    {
        out.push_back(values[idx]);
    }
    return out;
}

void dump_mismatch(const std::string& label,
                   const std::vector<int64_t>& revealed,
                   const std::vector<int64_t>& expected)
{
    if (revealed == expected)
    {
        return;
    }
    std::cerr << "  [" << label << "] got:";
    for (int64_t v : revealed) std::cerr << " " << v;
    std::cerr << "\n  [" << label << "] exp:";
    for (int64_t v : expected) std::cerr << " " << v;
    std::cerr << "\n";
}

/// Full-pipeline check: share, quicksort-sort, reveal, compare every column
/// position-for-position against the stable_sort reference.
void check_sort_case(const std::string& label,
                     const std::vector<std::vector<int64_t>>& key_values,
                     const std::vector<int>& key_widths,
                     const std::vector<OrqSortDirection>& directions,
                     const std::vector<int64_t>& bool_payload,
                     const std::vector<int64_t>& arith_payload)
{
    std::vector<SecColumn> keys;
    for (size_t k = 0; k < key_values.size(); ++k)
    {
        keys.push_back(make_bool_col(label + "_k" + std::to_string(k),
                                     key_values[k], key_widths[k]));
    }
    std::vector<SecColumn> payloads;
    if (!bool_payload.empty())
    {
        payloads.push_back(make_bool_col(label + "_pb", bool_payload, 32));
    }
    if (!arith_payload.empty())
    {
        payloads.push_back(make_arith_col(label + "_pa", arith_payload, 64));
    }

    const int64_t shuffles_before = mpc_backend::secret_shuffle_call_count();
    auto sorted = sec_orq_table_sort(keys, directions, payloads);
    const int64_t shuffles_after = mpc_backend::secret_shuffle_call_count();
    const int64_t n = static_cast<int64_t>(key_values.front().size());
    REQUIRE(shuffles_after - shuffles_before == (n > 1 ? 1 : 0),
            (label + ".exactly_one_shuffle").c_str());

    const auto order = stable_order(key_values, directions);
    for (size_t k = 0; k < keys.size(); ++k)
    {
        auto revealed = reveal_bool(sorted.keys[k]);
        if (mpc_backend::is_client())
        {
            REQUIRE(revealed == gather(key_values[k], order),
                    (label + ".key" + std::to_string(k)).c_str());
            dump_mismatch(label + ".key" + std::to_string(k), revealed,
                          gather(key_values[k], order));
        }
    }
    size_t p = 0;
    if (!bool_payload.empty())
    {
        auto revealed = reveal_bool(sorted.payloads[p++]);
        if (mpc_backend::is_client())
        {
            REQUIRE(revealed == gather(bool_payload, order),
                    (label + ".bool_payload_stable").c_str());
            dump_mismatch(label + ".bool_payload", revealed,
                          gather(bool_payload, order));
        }
    }
    if (!arith_payload.empty())
    {
        auto revealed = reveal_arith(sorted.payloads[p]);
        if (mpc_backend::is_client())
        {
            REQUIRE(revealed == gather(arith_payload, order),
                    (label + ".arith_payload_stable").c_str());
            dump_mismatch(label + ".arith_payload", revealed,
                          gather(arith_payload, order));
        }
    }
    ++g_test_count;
}

/// Direct probe of mpc_backend::bool_less semantics at narrow widths: all
/// pairs (i, j) in [0, n)^2 at the minimal width for n — exactly the
/// domain the quicksort tie-break tag lives in.
void probe_bool_less(int64_t n, int width)
{
    std::vector<int64_t> xs;
    std::vector<int64_t> ys;
    std::vector<int64_t> expected;
    for (int64_t i = 0; i < n; ++i)
    {
        for (int64_t j = 0; j < n; ++j)
        {
            xs.push_back(i);
            ys.push_back(j);
            expected.push_back(i < j ? 1 : 0);
        }
    }
    auto sx = make_bool_col("probe_x", xs, width);
    auto sy = make_bool_col("probe_y", ys, width);
    auto shares_x = sx.shares;
    auto shares_y = sy.shares;
    auto less = mpc_backend::bool_less(shares_x, shares_y, width);
    SecColumn out;
    out.domain = ShareDomain::kBool;
    out.bit_width = 1;
    out.row_count = static_cast<int64_t>(xs.size());
    out.shares = std::move(less);
    auto revealed = reveal_bool(out);
    if (mpc_backend::is_client())
    {
        int mismatches = 0;
        for (size_t k = 0; k < expected.size(); ++k)
        {
            if (revealed[k] != expected[k])
            {
                if (mismatches < 12)
                {
                    std::cerr << "  bool_less(w=" << width << "): "
                              << xs[k] << " < " << ys[k] << " -> "
                              << revealed[k] << " (expected "
                              << expected[k] << ")\n";
                }
                ++mismatches;
            }
        }
        std::cout << "[probe] bool_less width=" << width << " n=" << n
                  << " mismatches=" << mismatches << "/"
                  << expected.size() << "\n";
        REQUIRE(mismatches == 0, "probe.bool_less_grid");
    }
    ++g_test_count;
}

/// Corner probe for wide widths where the full n^2 grid is infeasible:
/// all pairs over values packed near 0, near 2^(w-1), and near 2^w - 1.
void probe_bool_less_corners(int width)
{
    std::vector<int64_t> values;
    const int64_t top = (int64_t{1} << width) - 1;
    const int64_t mid = int64_t{1} << (width - 1);
    for (int64_t d = 0; d < 6; ++d)
    {
        values.push_back(d);
        values.push_back(top - d);
        values.push_back(mid - 3 + d);
    }
    std::vector<int64_t> xs;
    std::vector<int64_t> ys;
    std::vector<int64_t> expected;
    for (int64_t x : values)
    {
        for (int64_t y : values)
        {
            xs.push_back(x);
            ys.push_back(y);
            expected.push_back(x < y ? 1 : 0);
        }
    }
    auto sx = make_bool_col("probe_cx", xs, width);
    auto sy = make_bool_col("probe_cy", ys, width);
    auto shares_x = sx.shares;
    auto shares_y = sy.shares;
    auto less = mpc_backend::bool_less(shares_x, shares_y, width);
    SecColumn out;
    out.domain = ShareDomain::kBool;
    out.bit_width = 1;
    out.row_count = static_cast<int64_t>(xs.size());
    out.shares = std::move(less);
    auto revealed = reveal_bool(out);
    if (mpc_backend::is_client())
    {
        int mismatches = 0;
        for (size_t k = 0; k < expected.size(); ++k)
        {
            if (revealed[k] != expected[k])
            {
                if (mismatches < 8)
                {
                    std::cerr << "  bool_less(w=" << width << "): "
                              << xs[k] << " < " << ys[k] << " -> "
                              << revealed[k] << " (expected "
                              << expected[k] << ")\n";
                }
                ++mismatches;
            }
        }
        std::cout << "[probe] bool_less corners width=" << width
                  << " mismatches=" << mismatches << "/"
                  << expected.size() << "\n";
        REQUIRE(mismatches == 0, "probe.bool_less_corners");
    }
    ++g_test_count;
}

void test_duplicate_heavy_asc()
{
    check_sort_case("dup_asc",
                    {{3, 1, 2, 1, 3, 0, 2, 1, 0, 3, 1, 2, 2}}, {8},
                    {OrqSortDirection::kAsc},
                    {100, 101, 102, 103, 104, 105, 106, 107, 108, 109, 110,
                     111, 112},
                    {});
}

void test_duplicate_heavy_desc()
{
    check_sort_case("dup_desc",
                    {{3, 1, 2, 1, 3, 0, 2, 1, 0, 3, 1, 2, 2}}, {8},
                    {OrqSortDirection::kDesc},
                    {100, 101, 102, 103, 104, 105, 106, 107, 108, 109, 110,
                     111, 112},
                    {});
}

void test_multi_key_mixed_directions()
{
    check_sort_case("multi_key",
                    {{2, 1, 2, 1, 2, 1, 1, 2},
                     {5, 7, 5, 7, 6, 6, 7, 5}},
                    {8, 8},
                    {OrqSortDirection::kAsc, OrqSortDirection::kDesc},
                    {0, 1, 2, 3, 4, 5, 6, 7},
                    {10, 20, 30, 40, 50, 60, 70, 80});
}

void test_all_equal_keys_is_stable_identity()
{
    check_sort_case("all_equal",
                    {{4, 4, 4, 4, 4, 4, 4, 4}}, {8},
                    {OrqSortDirection::kAsc},
                    {7, 6, 5, 4, 3, 2, 1, 0},
                    {});
}

void test_tiny_inputs()
{
    check_sort_case("n1", {{9}}, {8}, {OrqSortDirection::kAsc}, {42}, {});
    check_sort_case("n2_swap", {{9, 3}}, {8}, {OrqSortDirection::kAsc},
                    {1, 2}, {});
    check_sort_case("n2_sorted", {{3, 9}}, {8}, {OrqSortDirection::kAsc},
                    {1, 2}, {});
}

void test_random_wide()
{
    // Deterministic pseudo-random case: 257 rows (odd, non-power-of-two),
    // 20-bit keys drawn from a small range so duplicates are common.
    const int64_t n = 257;
    std::vector<int64_t> key(static_cast<size_t>(n));
    std::vector<int64_t> pb(static_cast<size_t>(n));
    std::vector<int64_t> pa(static_cast<size_t>(n));
    uint64_t state = 0x9e3779b97f4a7c15ULL;
    for (int64_t i = 0; i < n; ++i)
    {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        key[static_cast<size_t>(i)] =
            static_cast<int64_t>((state >> 33) % 61);
        pb[static_cast<size_t>(i)] = i;
        pa[static_cast<size_t>(i)] = 1000 + i;
    }
    check_sort_case("random_wide", {key}, {20},
                    {OrqSortDirection::kAsc}, pb, pa);
}

/// Rank-route compaction against a plaintext stable partition: valid rows
/// first in input order, then invalid rows in input order, truncated to the
/// bound. Exercises the mixed bool/arith payload path and the exact
/// per-position (stability) contract downstream joins rely on.
void check_compact_case(const std::string& label,
                        const std::vector<int64_t>& valid,
                        int64_t target_size)
{
    const size_t n = valid.size();
    std::vector<int64_t> pb(n);
    std::vector<int64_t> pa(n);
    for (size_t i = 0; i < n; ++i)
    {
        pb[i] = 100 + static_cast<int64_t>(i);
        pa[i] = 10000 + static_cast<int64_t>(i);
    }

    auto v_col = make_bool_col(label + "_valid", valid, 1);
    auto pb_col = make_bool_col(label + "_pb", pb, 16);
    auto pa_col = make_arith_col(label + "_pa", pa, 64);
    auto compacted = orq_compact_valid_rows(v_col, {pb_col, pa_col},
                                            target_size);

    std::vector<int64_t> ev;
    std::vector<int64_t> eb;
    std::vector<int64_t> ea;
    for (size_t i = 0; i < n; ++i) // valid rows, input order
    {
        if (valid[i] == 0) continue;
        ev.push_back(1);
        eb.push_back(pb[i]);
        ea.push_back(pa[i]);
    }
    for (size_t i = 0; i < n; ++i) // invalid rows, input order
    {
        if (valid[i] != 0) continue;
        ev.push_back(0);
        eb.push_back(pb[i]);
        ea.push_back(pa[i]);
    }
    ev.resize(static_cast<size_t>(target_size));
    eb.resize(static_cast<size_t>(target_size));
    ea.resize(static_cast<size_t>(target_size));

    auto rv = reveal_bool(compacted.validity);
    auto rb = reveal_bool(compacted.payloads[0]);
    auto ra = reveal_arith(compacted.payloads[1]);
    if (mpc_backend::is_client())
    {
        if (rv != ev) dump_mismatch(label + ".validity", rv, ev);
        if (rb != eb) dump_mismatch(label + ".bool_payload", rb, eb);
        if (ra != ea) dump_mismatch(label + ".arith_payload", ra, ea);
        REQUIRE(rv == ev, label + ".validity");
        REQUIRE(rb == eb, label + ".bool_payload");
        REQUIRE(ra == ea, label + ".arith_payload");
    }
    ++g_test_count;
}

void test_compact_valid_rows()
{
    check_compact_case("compact_mixed", {1, 0, 1, 1, 0, 0, 1, 0}, 8);
    check_compact_case("compact_trunc", {0, 1, 0, 1, 1, 0, 0, 1, 1, 0}, 6);
    check_compact_case("compact_all_valid", {1, 1, 1, 1, 1}, 5);
    check_compact_case("compact_all_invalid", {0, 0, 0, 0}, 4);
    check_compact_case("compact_n1_valid", {1}, 1);
    check_compact_case("compact_n1_invalid", {0}, 1);
    check_compact_case("compact_trunc_zero", {1, 0, 1}, 0);

    // Deterministic pseudo-random case: odd non-power-of-two length.
    const int64_t n = 257;
    std::vector<int64_t> valid(static_cast<size_t>(n));
    uint64_t state = 0x2545f4914f6cdd1dULL;
    for (int64_t i = 0; i < n; ++i)
    {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        valid[static_cast<size_t>(i)] = static_cast<int64_t>((state >> 40) & 1);
    }
    check_compact_case("compact_random", valid, 200);
}

} // namespace

int main(int argc, char** argv)
{
    System::init(argc, argv);

    const std::string* protocol =
        mpc_backend::find_user_param("orq_sort");
    if (protocol == nullptr || *protocol != "quicksort")
    {
        if (mpc_backend::is_client())
        {
            std::cerr << "[sec_orq_quicksort_test] must be launched with "
                         "--orq_sort=quicksort\n";
        }
        System::finalize();
        return 1;
    }
    const std::string* corr = mpc_backend::find_user_param("shuffle_corr");
    if (mpc_backend::is_client())
    {
        std::cout << "[sec_orq_quicksort_test] shuffle_corr="
                  << (corr ? *corr : std::string("dealer")) << "\n";
    }

    probe_bool_less(8, 3);
    probe_bool_less(13, 4);
    probe_bool_less(16, 4);
    probe_bool_less(32, 5);
    probe_bool_less(64, 6);
    probe_bool_less(128, 7);
    probe_bool_less(256, 8);
    probe_bool_less_corners(9);
    probe_bool_less_corners(16);
    probe_bool_less_corners(21);
    probe_bool_less_corners(32);

    test_duplicate_heavy_asc();
    test_duplicate_heavy_desc();
    test_multi_key_mixed_directions();
    test_all_equal_keys_is_stable_identity();
    test_tiny_inputs();
    test_random_wide();
    test_compact_valid_rows();

    if (mpc_backend::is_client())
    {
        if (g_failures == 0)
        {
            std::cout << "[sec_orq_quicksort_test] PASS (" << g_test_count
                      << " ran)\n";
        }
        else
        {
            std::cout << "[sec_orq_quicksort_test] FAIL with " << g_failures
                      << " failure(s) across " << g_test_count
                      << " test cases\n";
        }
    }

    System::finalize();
    return g_failures == 0 ? 0 : 1;
}
