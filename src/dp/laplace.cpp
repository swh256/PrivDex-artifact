#include "privdex/dp/laplace.h"

#include <cmath>
#include <cstdint>
#include <random>
#include <stdexcept>
#include <string>

#include "privdex/dp/rng.h"

namespace privdex::dp
{

namespace
{

/// Per-thread seeded engine, used only after `seed_dp_sampler` on this thread.
thread_local bool g_seeded = false;
thread_local std::mt19937_64 g_rng;

/// Run `draw` on the generator this thread may use. A seeded thread draws from
/// its own seeded engine, so the same seed gives the same output. In a seeded
/// process an unseeded thread would break the reproducible stream, so that is
/// an error. Otherwise the draw comes from the CSPRNG (rng.h).
template <typename Draw>
auto with_generator(Draw&& draw)
{
    if (g_seeded)
    {
        return draw(g_rng);
    }
    if (insecure_seeded_rng())
    {
        throw std::logic_error(
            "privdex::dp: DP noise drawn on a thread that never called "
            "seed_dp_sampler in a seeded (--insecure_seeded_rng) process; seeded "
            "runs must draw on the seeding thread to stay reproducible");
    }
    thread_local CsprngBits csprng;
    return draw(csprng);
}

void check_params(double epsilon, double delta, const char* fn)
{
    if (!(epsilon > 0.0))
    {
        throw std::invalid_argument(std::string(fn) + ": epsilon must be > 0");
    }
    if (!(delta > 0.0 && delta < 1.0))
    {
        throw std::invalid_argument(std::string(fn) + ": delta must be in (0, 1)");
    }
}

/// Continuous mu*_+ = 1 - (1/eps) * ln( delta * (e^eps + 1) ). The discrete
/// integerization rounds toward larger absolute value (ceil for +, floor for -)
/// so the one-sided clipping at 0 preserves the (eps, delta)-DP guarantee.
double mu_star_plus(double epsilon, double delta)
{
    return 1.0 - (1.0 / epsilon) * std::log(delta * (std::exp(epsilon) + 1.0));
}

double mu_star_minus(double epsilon, double delta)
{
    return (1.0 / epsilon) * std::log(delta * (std::exp(epsilon) + 1.0)) - 1.0;
}

/// Sample Z from the discrete Laplace centered at mu with parameter epsilon.
/// Z = mu + G1 - G2 where G1, G2 ~ Geometric(1 - q) - 1, q = e^{-eps}. The
/// std::geometric_distribution<int64_t>(p) returns the number of failures
/// before the first success with PMF p * (1-p)^k for k = 0, 1, 2, ..., which
/// is the (Geom(p) - 1) form above.
int64_t sample_discrete_laplace(double epsilon, int64_t mu)
{
    const double q = std::exp(-epsilon);
    const double p = 1.0 - q;
    std::geometric_distribution<int64_t> geom(p);
    return with_generator([&](auto& gen) {
        const int64_t g1 = geom(gen);
        const int64_t g2 = geom(gen);
        return mu + g1 - g2;
    });
}

} // anonymous namespace

void seed_dp_sampler(uint64_t seed)
{
    enable_insecure_seeded_rng();
    g_rng.seed(seed);
    g_seeded = true;
}

int64_t lap_pos_mu(double epsilon, double delta)
{
    check_params(epsilon, delta, "lap_pos_mu");
    return static_cast<int64_t>(std::ceil(mu_star_plus(epsilon, delta)));
}

int64_t lap_neg_mu(double epsilon, double delta)
{
    check_params(epsilon, delta, "lap_neg_mu");
    return static_cast<int64_t>(std::floor(mu_star_minus(epsilon, delta)));
}

int64_t sample_lap_pos(double epsilon, double delta)
{
    check_params(epsilon, delta, "sample_lap_pos");
    const int64_t mu = static_cast<int64_t>(
        std::ceil(mu_star_plus(epsilon, delta)));
    const int64_t z = sample_discrete_laplace(epsilon, mu);
    return z > 0 ? z : 0;
}

int64_t sample_lap_neg(double epsilon, double delta)
{
    check_params(epsilon, delta, "sample_lap_neg");
    const int64_t mu = static_cast<int64_t>(
        std::floor(mu_star_minus(epsilon, delta)));
    const int64_t z = sample_discrete_laplace(epsilon, mu);
    return z < 0 ? z : 0;
}

double sample_laplace(double scale)
{
    if (!(scale > 0.0))
    {
        throw std::invalid_argument("sample_laplace: scale must be > 0");
    }
    // Inverse-CDF: for U ~ Uniform(0,1), X = -b * sgn(U-0.5) * ln(1 - 2|U-0.5|).
    // The distribution is the half-open [-0.5, 0.5); the includable endpoint
    // u == -0.5 makes 1 - 2|u| == 0 and log(0) == -inf, so reject that single
    // (measure-zero) draw rather than emit infinite noise.
    std::uniform_real_distribution<double> unif(-0.5, 0.5);
    const double u = with_generator([&](auto& gen) {
        double v = unif(gen);
        while (v == -0.5)
        {
            v = unif(gen);
        }
        return v;
    });
    const double sign = (u < 0.0) ? -1.0 : 1.0;
    return -scale * sign * std::log(1.0 - 2.0 * std::abs(u));
}

} // namespace privdex::dp
