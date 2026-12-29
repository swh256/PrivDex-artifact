#pragma once

#include <cstdint>
#include <limits>
#include <random>

/// Randomness mode of the owner-side tools (privdex_mksnapshot, privdex_mkindex,
/// privdex_advisor): DP noise, index payload shares and base-table shares.
///
/// The default is secure: every draw comes from OpenSSL's CSPRNG (RAND_bytes).
/// `enable_insecure_seeded_rng` switches the whole process, one way, to the
/// seeded std::mt19937_64 streams that the experiments use, so a benchmark run
/// reproduces its noise and shares bit for bit. The seeded mode is for
/// experiments and tests.
///
/// This file serves the owner-side tools; the MPC service has its own random
/// sources.
namespace privdex::dp
{

/// Switch this process to seeded mode. Called by `seed_dp_sampler` and by the
/// tools when they are run with `--insecure_seeded_rng=<seed>` (alias `--seed`).
/// There is no way back, so a seeded run cannot silently mix in secure draws.
void enable_insecure_seeded_rng();

/// True once `enable_insecure_seeded_rng` has been called in this process.
[[nodiscard]] bool insecure_seeded_rng();

/// UniformRandomBitGenerator over OpenSSL RAND_bytes. Each thread refills its
/// own buffer, so no lock is taken; returned words are cleared from the buffer.
/// Throws std::runtime_error if RAND_bytes fails. Not for use across fork().
class CsprngBits
{
public:
    using result_type = uint64_t;
    [[nodiscard]] static constexpr result_type min() { return 0; }
    [[nodiscard]] static constexpr result_type max()
    {
        return std::numeric_limits<result_type>::max();
    }
    [[nodiscard]] result_type operator()();
};

/// Generator for secret shares written by the owner-side tools. In seeded mode
/// it is exactly `std::mt19937_64(seed)`, so seeded share files are reproducible;
/// otherwise it ignores `seed` and draws from CsprngBits. The mode is read once
/// at construction.
class ShareRng
{
public:
    using result_type = uint64_t;
    explicit ShareRng(uint64_t seed);
    [[nodiscard]] static constexpr result_type min() { return 0; }
    [[nodiscard]] static constexpr result_type max()
    {
        return std::numeric_limits<result_type>::max();
    }
    [[nodiscard]] result_type operator()() { return seeded_ ? engine_() : csprng_(); }

private:
    bool seeded_;
    std::mt19937_64 engine_;
    CsprngBits csprng_;
};

static_assert(std::mt19937_64::min() == ShareRng::min()
                  && std::mt19937_64::max() == ShareRng::max(),
              "ShareRng must expose mt19937_64's range so seeded draws match it");

} // namespace privdex::dp
