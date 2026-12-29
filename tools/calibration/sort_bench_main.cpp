// privdex_sort_bench
//
// Times the secure table sort and the secure compaction, the two operators
// behind the cost model's constants for sorting and for compaction. One protocol
// per run:
//   mpirun -np 3 privdex_sort_bench --bench-rows=50000 --orq_sort=quicksort
//   ... add --shuffle_corr=dummy to exclude the transfer of shuffle correlations.
//
// The sort gets already sorted keys, which is what index windows deliver, and
// which would take quadratic time if the shuffle before the quicksort were
// skipped.
//
// --bench-op=compact times orq_compact_valid_rows instead, on alternating
// validity bits (exactly ceil(n/2) valid rows). Unless --bench-check=0, the
// output order is checked against the expected one. --bench-payloads=N sets the
// number of payload columns (default 2), --bench-warmup=N and --bench-repeat=N
// the untimed and timed runs (default 0 and 1).

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <numeric>
#include <stdexcept>
#include <string>
#include <vector>

#include <mpi.h>

#include "comm/Comm.h"
#include "conf/Conf.h"
#include "utils/System.h"

#include "privdex/execution/operators.h"
#include "privdex/mpc/backend.h"
#include "privdex/mpc/sec_column.h"

namespace
{

constexpr int kClientRank = 2;
constexpr int kKeyWidth = 20;

int64_t now_us()
{
    return static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

int get_int_param(const std::string& key, int default_value)
{
    auto it = Conf::_userParams.find(key);
    if (it == Conf::_userParams.end())
    {
        return default_value;
    }
    return std::stoi(it->second);
}

std::string get_str_param(const std::string& key,
                          const std::string& default_value)
{
    auto it = Conf::_userParams.find(key);
    return it == Conf::_userParams.end() ? default_value : it->second;
}

privdex::SecColumn share_bool_col(const std::string& name,
                                  const std::vector<int64_t>& plaintext,
                                  int64_t row_count,
                                  int bit_width)
{
    privdex::SecColumn col;
    col.name = name;
    col.domain = privdex::ShareDomain::kBool;
    col.bit_width = bit_width;
    col.row_count = row_count;

    std::vector<int64_t> origins;
    if (privdex::mpc_backend::is_client())
    {
        origins = plaintext;
    }
    auto shares = privdex::mpc_backend::bool_share(origins, bit_width);
    if (privdex::mpc_backend::is_server())
    {
        col.shares = std::move(shares);
    }
    return col;
}

} // namespace

int main(int argc, char** argv)
{
    System::init(argc, argv);
    using privdex::mpc_backend::is_client;

    const int rows = get_int_param("bench-rows", 10000);
    const int payloads = get_int_param("bench-payloads", 2);
    const int warmup = get_int_param("bench-warmup", 0);
    const int repeat = get_int_param("bench-repeat", 1);
    const int check = get_int_param("bench-check", 1);
    const std::string protocol = get_str_param("orq_sort", "bitonic");
    const std::string corr = get_str_param("shuffle_corr", "dealer");
    const std::string op = get_str_param("bench-op", "sort");

    if (rows <= 0 || repeat <= 0 || warmup < 0 || payloads < 0)
    {
        throw std::logic_error("bench-rows/bench-repeat must be positive");
    }
    if (op != "sort" && op != "compact")
    {
        throw std::logic_error("bench-op must be 'sort' or 'compact'");
    }
    if (op == "compact" && payloads < 1)
    {
        throw std::logic_error("compact bench needs --bench-payloads >= 1");
    }

    const auto n = static_cast<int64_t>(rows);
    std::vector<int64_t> key_plain(static_cast<size_t>(rows));
    if (is_client())
    {
        for (int i = 0; i < rows; ++i)
        {
            key_plain[static_cast<size_t>(i)] = i / 4; // sorted, dups
        }
        std::cout << "[sort_bench] op=" << op
                  << " rows=" << rows
                  << " key_width=" << kKeyWidth
                  << " payloads=" << payloads
                  << " orq_sort=" << protocol
                  << " shuffle_corr=" << corr
                  << " warmup=" << warmup << " repeat=" << repeat << "\n";
    }

    auto key = share_bool_col("bench_key", key_plain, n, kKeyWidth);
    std::vector<privdex::SecColumn> payload_cols;
    for (int p = 0; p < payloads; ++p)
    {
        std::vector<int64_t> payload_plain;
        if (is_client())
        {
            payload_plain.resize(static_cast<size_t>(rows));
            std::iota(payload_plain.begin(), payload_plain.end(),
                      int64_t{p} * 1000000);
        }
        payload_cols.push_back(share_bool_col(
            "bench_payload" + std::to_string(p), payload_plain, n, 32));
    }

    // Compact inputs: alternating validity keeps exactly ceil(n/2) valid
    // rows, and target_size matches that count so the check below can
    // assert the exact stable valid-first order (payload0 value 2*j at
    // output row j). Cost is data-independent, so the pattern is free.
    const int64_t compact_target = (n + 1) / 2;
    privdex::SecColumn validity;
    if (op == "compact")
    {
        std::vector<int64_t> valid_plain;
        if (is_client())
        {
            valid_plain.resize(static_cast<size_t>(rows));
            for (int i = 0; i < rows; ++i)
            {
                valid_plain[static_cast<size_t>(i)] = (i % 2 == 0) ? 1 : 0;
            }
        }
        validity = share_bool_col("bench_valid", valid_plain, n, 1);
    }

    for (int iter = 0; iter < warmup + repeat; ++iter)
    {
        const bool counted = iter >= warmup;
        MPI_Barrier(MPI_COMM_WORLD);
        int64_t local_us = 0;
        if (op == "compact")
        {
            const int64_t start = now_us();
            auto compacted = privdex::orq_compact_valid_rows(
                validity, payload_cols, compact_target);
            local_us = now_us() - start;

            if (check != 0)
            {
                auto revealed = privdex::mpc_backend::bool_reconstruct(
                    compacted.payloads[0].shares,
                    compacted.payloads[0].bit_width);
                if (is_client())
                {
                    // Stable valid-first order: output row j came from
                    // input row 2*j, whose payload0 value is 2*j.
                    std::vector<int64_t> expected(
                        static_cast<size_t>(compact_target));
                    for (int64_t j = 0; j < compact_target; ++j)
                    {
                        expected[static_cast<size_t>(j)] = 2 * j;
                    }
                    if (revealed != expected)
                    {
                        std::cerr
                            << "[sort_bench] compacted output mismatch\n";
                        System::finalize();
                        return 1;
                    }
                }
            }
        }
        else
        {
            const int64_t start = now_us();
            auto sorted = privdex::sec_orq_table_sort(
                {key}, {privdex::OrqSortDirection::kAsc}, payload_cols);
            local_us = now_us() - start;

            if (check != 0)
            {
                auto shares = sorted.keys[0].shares;
                auto revealed = privdex::mpc_backend::bool_reconstruct(
                    shares, sorted.keys[0].bit_width);
                if (is_client())
                {
                    auto expected = key_plain;
                    std::sort(expected.begin(), expected.end());
                    if (revealed != expected)
                    {
                        std::cerr << "[sort_bench] sorted output mismatch\n";
                        System::finalize();
                        return 1;
                    }
                }
            }
        }

        int64_t max_us = 0;
        MPI_Reduce(&local_us, &max_us, 1, MPI_LONG_LONG, MPI_MAX,
                   kClientRank, MPI_COMM_WORLD);

        if (is_client() && counted)
        {
            std::cout << "[sort_bench] wall_ms="
                      << static_cast<double>(max_us) / 1000.0 << "\n";
        }
    }

    System::finalize();
    return 0;
}
