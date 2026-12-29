// Backend smoke test: the Parsec library performs the share -> bool batch
// operator -> reconstruct loop correctly in this build. If it fails, look at
// the MPI and Parsec set-up before any other test.
//
// Run with:
//   mpirun -np 3 ./build/privdex_smoketest
//
// On success the gateway rank prints a single PASS line and exits 0.
// On any mismatch the gateway rank prints a diagnostic and exits 1.

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <random>
#include <string>
#include <vector>

#include "comm/Comm.h"
#include "compute/batch/bool/BoolAndBatchOperator.h"
#include "compute/batch/bool/BoolEqualBatchOperator.h"
#include "secret/Secrets.h"
#include "utils/System.h"

namespace
{

constexpr int kClientRank = 2;

// Run one round of a bool batch operator and verify the reconstructed
// result matches the plaintext expectation on the gateway rank.
//
// Parsec contract: every rank must call boolShare/boolReconstruct in lockstep
// with the same (clientRank, width, taskTag). Only server ranks execute the
// operator; the gateway holds plaintext for verification.
//
// Returns true on success (or on non-gateway ranks, since they cannot verify).
template <typename OperatorT, typename ExpectFn>
bool run_round(const std::string& op_name,
               int round,
               int width,
               int num,
               std::mt19937_64& rng,
               int64_t hi,
               ExpectFn expect_fn)
{
    std::vector<int64_t> origins_a;
    std::vector<int64_t> origins_b;
    std::vector<int64_t> expected;

    if (Comm::rank() == kClientRank)
    {
        origins_a.resize(num);
        origins_b.resize(num);
        expected.resize(num);
        std::uniform_int_distribution<int64_t> dist(0, hi);
        for (int i = 0; i < num; ++i)
        {
            origins_a[i] = dist(rng);
            origins_b[i] = dist(rng);
            expected[i] = expect_fn(origins_a[i], origins_b[i]);
        }
    }

    // The smoke test uses one Parsec task tag for the whole round and runs
    // rounds sequentially. The production adapter manages finer-grained
    // `(taskTag, msgTagOffset)` reservation internally.
    int task_tag = System::nextTask();

    auto shares_a = Secrets::boolShare(origins_a, kClientRank, width, task_tag);
    auto shares_b = Secrets::boolShare(origins_b, kClientRank, width, task_tag);

    std::vector<int64_t> zs;
    if (Comm::isServer())
    {
        zs = OperatorT(&shares_a, &shares_b, width, task_tag, 0,
                       SecureOperator::NO_CLIENT_COMPUTE)
                 .execute()
                 ->_zis;
    }

    auto results = Secrets::boolReconstruct(zs, kClientRank, width, task_tag);

    if (Comm::rank() != kClientRank)
    {
        return true;
    }

    if (results.size() != expected.size())
    {
        std::cout << "[smoketest] FAIL " << op_name << " round=" << round
                  << " size mismatch: got=" << results.size()
                  << " expected=" << expected.size() << "\n";
        return false;
    }
    for (size_t i = 0; i < results.size(); ++i)
    {
        if (results[i] != expected[i])
        {
            std::cout << "[smoketest] FAIL " << op_name << " round=" << round
                      << " idx=" << i << " a=" << origins_a[i]
                      << " b=" << origins_b[i]
                      << " expected=" << expected[i]
                      << " got=" << results[i] << "\n";
            return false;
        }
    }
    return true;
}

} // namespace

int main(int argc, char** argv)
{
    System::init(argc, argv);

    // Different seed per rank so we are not accidentally relying on
    // synchronized RNG state across ranks. Only rank 2 actually uses it.
    std::mt19937_64 rng(0xC0FFEEULL ^ static_cast<uint64_t>(Comm::rank()));

    constexpr int kRounds = 32;
    constexpr int kBatchSize = 128;
    constexpr int kEqWidth = 32;
    constexpr int kAndWidth = 1;

    int failures = 0;

    // 1. BoolEqualBatchOperator: zi[i] = (a[i] == b[i]) ? 1 : 0
    //    Inputs span a small range so collisions actually happen.
    for (int r = 0; r < kRounds; ++r)
    {
        bool ok = run_round<BoolEqualBatchOperator>(
            "BoolEqual", r, kEqWidth, kBatchSize, rng, /*hi=*/16,
            [](int64_t a, int64_t b) -> int64_t { return a == b ? 1 : 0; });
        if (!ok)
        {
            ++failures;
            break;
        }
    }

    // 2. BoolAndBatchOperator: zi[i] = a[i] & b[i] over single-bit inputs.
    for (int r = 0; r < kRounds; ++r)
    {
        bool ok = run_round<BoolAndBatchOperator>(
            "BoolAnd", r, kAndWidth, kBatchSize, rng, /*hi=*/1,
            [](int64_t a, int64_t b) -> int64_t { return a & b & 1; });
        if (!ok)
        {
            ++failures;
            break;
        }
    }

    if (Comm::rank() == kClientRank)
    {
        if (failures == 0)
        {
            std::cout << "[smoketest] PASS BoolEqual+BoolAnd over " << kRounds
                      << " rounds, batch=" << kBatchSize << "\n";
        }
        else
        {
            std::cout << "[smoketest] FAIL with " << failures
                      << " failed test(s)\n";
        }
    }

    System::finalize();
    return failures == 0 ? 0 : 1;
}
