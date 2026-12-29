// privdex_dp_rng_mode_test
//
// The owner-side tools' default randomness is OpenSSL's CSPRNG. This
// process never seeds (seeded mode is one-way, so it cannot share a process
// with privdex_dp_laplace_test) and checks that
//   - the process starts in secure mode;
//   - DP noise and share masks draw from RAND_bytes: two threads' streams
//     differ from each other and from std::mt19937_64 streams seeded with the
//     recorded experiment seeds or with ShareRng's own seed argument;
//   - samplers work on any thread (no seeding requirement in secure mode).
// The first CSPRNG word is printed so two runs can be compared by hand: they
// must differ.
//
// Exits 0 on success.

#include <cmath>
#include <cstdint>
#include <iostream>
#include <random>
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

std::vector<uint64_t> words(privdex::dp::CsprngBits& gen, int n)
{
    std::vector<uint64_t> out;
    out.reserve(n);
    for (int i = 0; i < n; ++i)
    {
        out.push_back(gen());
    }
    return out;
}

std::vector<uint64_t> mt_words(uint64_t seed, int n)
{
    std::mt19937_64 gen(seed);
    std::vector<uint64_t> out;
    out.reserve(n);
    for (int i = 0; i < n; ++i)
    {
        out.push_back(gen());
    }
    return out;
}

} // anonymous namespace

int main()
{
    constexpr int kWords = 16;
    REQUIRE(!privdex::dp::insecure_seeded_rng(), "mode.starts_secure");

    privdex::dp::CsprngBits main_gen;
    const std::vector<uint64_t> main_words = words(main_gen, kWords);
    std::vector<uint64_t> worker_words;
    double worker_noise = 0.0;
    std::thread worker([&worker_words, &worker_noise] {
        privdex::dp::CsprngBits gen;
        worker_words = words(gen, kWords);
        worker_noise = privdex::dp::sample_laplace(1.0);
    });
    worker.join();
    REQUIRE(main_words != worker_words, "csprng.threads_differ");
    REQUIRE(std::isfinite(worker_noise), "csprng.sampler_on_unseeded_thread");
    for (const uint64_t seed : {uint64_t{0}, uint64_t{987393}, uint64_t{0xF17E6A3B1DEE}})
    {
        REQUIRE(main_words != mt_words(seed, kWords), "csprng.not_a_recorded_mt_stream");
    }

    privdex::dp::ShareRng share(0xF17E6A3B1DEEULL);
    std::mt19937_64 reference(0xF17E6A3B1DEEULL);
    bool all_equal = true;
    for (int i = 0; i < kWords; ++i)
    {
        all_equal = all_equal && share() == reference();
    }
    REQUIRE(!all_equal, "share_rng.ignores_seed_in_secure_mode");

    const int64_t pos = privdex::dp::sample_lap_pos(0.5, 1e-5);
    const int64_t neg = privdex::dp::sample_lap_neg(0.5, 1e-5);
    REQUIRE(pos >= 0 && neg <= 0, "csprng.one_sided_signs");
    REQUIRE(!privdex::dp::insecure_seeded_rng(), "mode.still_secure");

    std::cout << "[dp_rng_mode_test] first CSPRNG word " << main_words.front() << "\n";
    if (g_failures == 0)
    {
        std::cout << "[dp_rng_mode_test] PASS\n";
        return 0;
    }
    std::cout << "[dp_rng_mode_test] FAIL (" << g_failures << " assertions)\n";
    return 1;
}
