#pragma once

#include <cstdint>

/// One-sided discrete Laplace noise (the paper's definition of that name).
///
/// The base random variable Z is integer-valued with PMF
///
///     Pr[Z = k] = (e^eps - 1) / (e^eps + 1) * e^{-eps |k - mu|},  k in Z,
///
/// where mu is an integerized version of the ideal offset
///
///     mu*_+ = 1   - (1/eps) * ln( delta * (e^eps + 1) )    [Lap+]
///     mu*_- = (1/eps) * ln( delta * (e^eps + 1) ) - 1      [Lap-]
///
/// with mu = ceil(mu*_+) for Lap+ and mu = floor(mu*_-) for Lap-.
///
/// `sample_lap_pos` returns max(0, Z); `sample_lap_neg` returns min(0, Z).
///
/// Sampling uses the exact discrete construction Z = mu + G1 - G2 where
/// G1, G2 are i.i.d. Geometric(1 - q) - 1 variables with q = e^{-eps}, so the
/// returned distribution matches the discrete PMF without going through a
/// continuous Laplace intermediate.
///
/// All builders that need DP noise must call this module — they MUST NOT roll
/// their own noise, so the privacy-critical code is one reviewable place.
namespace privdex::dp
{

/// Seed the thread-local std::mt19937_64 used by every sampler below and
/// switch the process to seeded mode (`enable_insecure_seeded_rng`, rng.h).
/// For reproducible experiments. Without it every draw comes from OpenSSL's
/// CSPRNG. In a seeded
/// process, sampling on a thread that never called this throws
/// std::logic_error instead of silently drawing from another stream.
void seed_dp_sampler(uint64_t seed);

/// One-sided positive discrete Laplace noise. Returns a non-negative integer.
/// Preconditions: epsilon > 0 and 0 < delta < 1.
[[nodiscard]] int64_t sample_lap_pos(double epsilon, double delta);

/// One-sided negative discrete Laplace noise. Returns a non-positive integer.
/// Preconditions: epsilon > 0 and 0 < delta < 1.
[[nodiscard]] int64_t sample_lap_neg(double epsilon, double delta);

/// Return the integerized location parameter mu used by Lap+. Exposed for
/// tests and for validation that the discrete construction matches the
/// paper's definition (Lap+ with sensitivity 1).
[[nodiscard]] int64_t lap_pos_mu(double epsilon, double delta);

/// Return the integerized location parameter mu used by Lap-.
[[nodiscard]] int64_t lap_neg_mu(double epsilon, double delta);

/// Symmetric (two-sided) continuous Laplace noise with scale `b`: density
/// (1/2b) exp(-|x|/b). Used by Report-Noisy-Max selection, which adds
/// Lap(2*sensitivity/epsilon) to each clipped score. Draws from the same
/// generator as the discrete samplers (CSPRNG, or the seeded engine after
/// `seed_dp_sampler`). Precondition: scale > 0.
[[nodiscard]] double sample_laplace(double scale);

} // namespace privdex::dp
