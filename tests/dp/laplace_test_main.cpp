// privdex_dp_laplace_test
//
// Verification of the one-sided discrete Laplace sampler:
//   - mu integerization matches ceil(mu*+) / floor(mu*-) for known params
//   - Lap+ samples are non-negative; Lap- samples are non-positive
//   - The empirical mean of large sample batches is close to the analytical
//     mean (which equals mu by symmetry of the discrete Laplace, with a tiny
//     correction from one-sided clipping that is negligible for eps>=0.5)
//   - seed_dp_sampler produces deterministic, reproducible streams
//   - Invalid (epsilon, delta) raises std::invalid_argument
//   - the seeded stream equals recorded golden values, so a seed always gives
//     the same noise; a seeded
//     ShareRng is word-for-word std::mt19937_64; an unseeded thread in a
//     seeded process throws instead of drawing from another stream
//
// Secure (unseeded) mode is tested by privdex_dp_rng_mode_test, a separate
// process, because seeded mode is one-way.
//
// Exits 0 on success.

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <random>
#include <stdexcept>
#include <thread>
#include <vector>

#include "privdex/dp/laplace.h"
#include "privdex/dp/rng.h"

namespace
{

int g_failures = 0;

#define REQUIRE(cond, label) \
    do { \
        if (!(cond)) { \
            std::cerr << "FAIL [" << (label) << "] at " << __FILE__ \
                      << ":" << __LINE__ << ": " #cond "\n"; \
            ++g_failures; \
        } \
    } while (0)

void test_mu_matches_reference()
{
    // With eps=1, delta=1e-5: mu*+ ~= 11.1996 -> ceil = 12,
    // mu*- ~= -11.1996 -> floor = -12.
    REQUIRE(privdex::dp::lap_pos_mu(1.0, 1e-5) == 12, "mu_plus.eps1_delta1em5");
    REQUIRE(privdex::dp::lap_neg_mu(1.0, 1e-5) == -12,
            "mu_minus.eps1_delta1em5");

    // Symmetry: mu_neg = -mu_pos for the same (eps, delta).
    REQUIRE(privdex::dp::lap_pos_mu(0.5, 1e-5) ==
                -privdex::dp::lap_neg_mu(0.5, 1e-5),
            "mu_symmetry.eps_half");
}

void test_sign()
{
    privdex::dp::seed_dp_sampler(42);
    for (int i = 0; i < 1000; ++i)
    {
        const int64_t z = privdex::dp::sample_lap_pos(1.0, 1e-5);
        if (z < 0) { REQUIRE(false, "lap_pos.nonneg"); break; }
    }
    privdex::dp::seed_dp_sampler(43);
    for (int i = 0; i < 1000; ++i)
    {
        const int64_t z = privdex::dp::sample_lap_neg(1.0, 1e-5);
        if (z > 0) { REQUIRE(false, "lap_neg.nonpos"); break; }
    }
}

void test_empirical_mean_close_to_mu()
{
    // For eps=1, delta=1e-5 the discrete Laplace centered at mu=12 has
    // analytical E[Lap+] very close to mu (clipping mass at 0 is ~4.5e-6).
    // 50k samples gives us a standard error of about 2/sqrt(50k) ~ 0.009 for
    // the unclipped variable, so the empirical mean lies within 0.5 of mu
    // with overwhelming probability.
    constexpr int kN = 50'000;
    constexpr double kEps = 1.0;
    constexpr double kDelta = 1e-5;

    privdex::dp::seed_dp_sampler(0xC0FFEEULL);
    int64_t sum_pos = 0;
    for (int i = 0; i < kN; ++i)
    {
        sum_pos += privdex::dp::sample_lap_pos(kEps, kDelta);
    }
    const double mean_pos = static_cast<double>(sum_pos) / kN;
    const double mu_pos = static_cast<double>(
        privdex::dp::lap_pos_mu(kEps, kDelta));
    REQUIRE(std::abs(mean_pos - mu_pos) < 0.5,
            "lap_pos.empirical_mean_within_0.5_of_mu");

    privdex::dp::seed_dp_sampler(0xBADC0DEULL);
    int64_t sum_neg = 0;
    for (int i = 0; i < kN; ++i)
    {
        sum_neg += privdex::dp::sample_lap_neg(kEps, kDelta);
    }
    const double mean_neg = static_cast<double>(sum_neg) / kN;
    const double mu_neg = static_cast<double>(
        privdex::dp::lap_neg_mu(kEps, kDelta));
    REQUIRE(std::abs(mean_neg - mu_neg) < 0.5,
            "lap_neg.empirical_mean_within_0.5_of_mu");
}

void test_seed_determinism()
{
    // Same seed yields the identical sequence — required for byte-reproducible
    // snapshot generation.
    constexpr int kN = 32;
    std::vector<int64_t> a(kN), b(kN);

    privdex::dp::seed_dp_sampler(0x1234ULL);
    for (int i = 0; i < kN; ++i) a[i] = privdex::dp::sample_lap_pos(0.5, 1e-5);

    privdex::dp::seed_dp_sampler(0x1234ULL);
    for (int i = 0; i < kN; ++i) b[i] = privdex::dp::sample_lap_pos(0.5, 1e-5);

    REQUIRE(a == b, "seed.deterministic_replay");

    // A different seed produces a different stream (overwhelmingly likely).
    privdex::dp::seed_dp_sampler(0x5678ULL);
    std::vector<int64_t> c(kN);
    for (int i = 0; i < kN; ++i) c[i] = privdex::dp::sample_lap_pos(0.5, 1e-5);
    REQUIRE(a != c, "seed.different_streams_differ");
}

void test_invalid_params()
{
    bool threw = false;
    try { (void)privdex::dp::sample_lap_pos(0.0, 1e-5); }
    catch (const std::invalid_argument&) { threw = true; }
    REQUIRE(threw, "invalid.epsilon_zero");

    threw = false;
    try { (void)privdex::dp::sample_lap_pos(1.0, 0.0); }
    catch (const std::invalid_argument&) { threw = true; }
    REQUIRE(threw, "invalid.delta_zero");

    threw = false;
    try { (void)privdex::dp::sample_lap_pos(1.0, 1.5); }
    catch (const std::invalid_argument&) { threw = true; }
    REQUIRE(threw, "invalid.delta_geq_1");
}

struct GoldenRow
{
    int64_t lap_pos;
    int64_t lap_neg;
    double laplace;
};

// Per seed: 8 rounds of (sample_lap_pos(0.5, 1e-5), sample_lap_neg(0.5, 1e-5),
// sample_laplace(1.0)), recorded with %.17g.
void check_golden(uint64_t seed, const std::vector<GoldenRow>& rows, const char* label)
{
    privdex::dp::seed_dp_sampler(seed);
    for (const GoldenRow& row : rows)
    {
        const int64_t pos = privdex::dp::sample_lap_pos(0.5, 1e-5);
        const int64_t neg = privdex::dp::sample_lap_neg(0.5, 1e-5);
        const double lap = privdex::dp::sample_laplace(1.0);
        REQUIRE(pos == row.lap_pos && neg == row.lap_neg && lap == row.laplace, label);
    }
}

void test_seeded_stream_matches_golden_values()
{
    check_golden(987393ULL,  // 0xF1101, the experiments' seed 1 (0xF1100 + 1)
                 {{23, -19, 0.78145497176371359}, {26, -24, 1.0897295309456529},
                  {20, -29, -0.91360921885715463}, {23, -21, -0.96705728502152755},
                  {23, -24, -0.086284060015858186}, {24, -20, -0.71230777286642755},
                  {24, -25, -3.6388042817862134}, {20, -26, -0.75171354105679722}},
                 "golden.seed_0xF1101");
    check_golden(0xF17E6A3B1DEEULL,  // a second seed, unrelated to the first
                 {{23, -21, 3.0505929664879932}, {20, -18, 2.6586245118056167},
                  {25, -26, -0.36580473848240347}, {33, -23, -0.003648257725225599},
                  {22, -22, 0.9163130465171998}, {22, -20, -0.078912504376795659},
                  {21, -23, -0.35427296356439425}, {20, -24, -0.95267539577937543}},
                 "golden.seed_0xF17E6A3B1DEE");
}

void test_seeded_share_rng_is_mt19937_64()
{
    REQUIRE(privdex::dp::insecure_seeded_rng(), "share_rng.process_is_seeded");
    privdex::dp::ShareRng share(0xF17E6A3B1DEEULL);
    std::mt19937_64 reference(0xF17E6A3B1DEEULL);
    bool same = true;
    for (int i = 0; i < 10000; ++i)
    {
        same = same && share() == reference();
    }
    REQUIRE(same, "share_rng.words_equal_mt19937_64");
    std::uniform_int_distribution<int> dist(0, 999);
    privdex::dp::ShareRng share2(7);
    std::mt19937_64 reference2(7);
    same = true;
    for (int i = 0; i < 1000; ++i)
    {
        same = same && dist(share2) == dist(reference2);
    }
    REQUIRE(same, "share_rng.distribution_equal_mt19937_64");
}

void test_unseeded_thread_in_seeded_process_throws()
{
    bool threw = false;
    std::thread worker([&threw] {
        try
        {
            (void)privdex::dp::sample_laplace(1.0);
        }
        catch (const std::logic_error&)
        {
            threw = true;
        }
    });
    worker.join();
    REQUIRE(threw, "guard.unseeded_thread_throws");
}

} // anonymous namespace

int main()
{
    test_mu_matches_reference();
    test_sign();
    test_empirical_mean_close_to_mu();
    test_seed_determinism();
    test_invalid_params();
    test_seeded_stream_matches_golden_values();
    test_seeded_share_rng_is_mt19937_64();
    test_unseeded_thread_in_seeded_process_throws();

    if (g_failures == 0)
    {
        std::cout << "[dp_laplace_test] PASS\n";
        return 0;
    }
    std::cout << "[dp_laplace_test] FAIL (" << g_failures << " assertions)\n";
    return 1;
}
