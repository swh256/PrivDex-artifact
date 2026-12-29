// privdex_cost_model_calibrate
//
// Measures two unit costs of the cost model with the secure operators the
// executor runs:
//   - c_row  from one sec_filter_less over N rows
//   - c_pair from one sec_materialized_join_eq over L x R keys
// and reports each operator's wall time per unit and their ratio. Only ratios
// matter to the advisor, which compares prices. privdex_sort_bench measures the
// other two unit costs; calibrate_cost_model.py runs both programs.
//
// Requires MPI (mpirun -np 3). Pass --disable_multi_thread=true to match how the
// experiments run the service.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <string>
#include <vector>

#include <mpi.h>

#include "privdex/execution/operators.h"
#include "privdex/mpc/backend.h"
#include "privdex/mpc/sec_column.h"

#include "conf/Conf.h"
#include "utils/System.h"

namespace
{

using privdex::SecColumn;
using privdex::ShareDomain;

// The client (gateway) rank collects the reduced timings.
constexpr int kClientRank = 2;
// Key and column width in bits.
constexpr int kWidth = 32;

struct Args
{
    int64_t filter_rows = 1 << 18; // 262,144 row-wise ops
    int64_t join_left = 512;       // build side
    int64_t join_right = 512;      // probe side; L*R pairs = filter_rows here
    int warmup = 1;
    int repeat = 5;
};

int64_t parse_i64(const std::string& v, const char* what)
{
    try
    {
        return std::stoll(v);
    }
    catch (const std::exception&)
    {
        throw std::invalid_argument(std::string(what) + ": not an integer: " + v);
    }
}

Args parse_args(int argc, char** argv)
{
    Args args;
    for (int i = 1; i < argc; ++i)
    {
        const std::string a(argv[i]);
        auto val = [&](const std::string& key) -> std::string {
            return a.rfind(key, 0) == 0 ? a.substr(key.size()) : std::string();
        };

        if (auto v = val("--filter-rows="); !v.empty())
            args.filter_rows = parse_i64(v, "--filter-rows");
        else if (auto v = val("--join-left="); !v.empty())
            args.join_left = parse_i64(v, "--join-left");
        else if (auto v = val("--join-right="); !v.empty())
            args.join_right = parse_i64(v, "--join-right");
        else if (auto v = val("--warmup="); !v.empty())
            args.warmup = static_cast<int>(parse_i64(v, "--warmup"));
        else if (auto v = val("--repeat="); !v.empty())
            args.repeat = static_cast<int>(parse_i64(v, "--repeat"));
        else if (a == "--help" || a == "-h")
        {
            if (privdex::mpc_backend::is_client())
            {
                std::cout
                    << "Usage: privdex_cost_model_calibrate "
                    << "[--filter-rows=N] [--join-left=L] [--join-right=R] "
                    << "[--warmup=K] [--repeat=K]\n";
            }
            System::finalize();
            std::exit(0);
        }
        // Unknown arguments (e.g. parsec's own --disable_multi_thread=true) are
        // consumed by System::init and ignored here.
    }

    if (args.filter_rows <= 0 || args.join_left <= 0 || args.join_right <= 0
        || args.warmup < 0 || args.repeat <= 0)
    {
        throw std::invalid_argument(
            "filter-rows/join-left/join-right/repeat must be positive, "
            "warmup >= 0");
    }
    // Pair count must not overflow int64.
    if (args.join_right > std::numeric_limits<int64_t>::max() / args.join_left)
    {
        throw std::invalid_argument("join-left * join-right overflows int64");
    }
    return args;
}

// Deterministic plaintext of `rows` entries, generated identically on every
// rank so a SecColumn's public row_count agrees across ranks (only the client
// actually feeds it into bool_share). The values do not affect the cost of a
// secure operator, which is data-independent.
std::vector<int64_t> make_plaintext(int64_t rows, uint64_t salt)
{
    constexpr uint64_t mask = (uint64_t{1} << kWidth) - 1u;
    std::vector<int64_t> out;
    out.reserve(static_cast<size_t>(rows));
    for (int64_t i = 0; i < rows; ++i)
    {
        uint64_t x = static_cast<uint64_t>(i) + salt * 0x9e3779b97f4a7c15ULL;
        x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
        x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
        x ^= x >> 31;
        out.push_back(static_cast<int64_t>(x & mask));
    }
    return out;
}

SecColumn make_bool_col(const std::string& name, int64_t rows, uint64_t salt)
{
    SecColumn col;
    col.name = name;
    col.domain = ShareDomain::kBool;
    col.bit_width = kWidth;
    col.row_count = rows;

    std::vector<int64_t> origins;
    if (privdex::mpc_backend::is_client())
    {
        origins = make_plaintext(rows, salt);
    }
    auto shares = privdex::mpc_backend::bool_share(origins, kWidth);
    if (privdex::mpc_backend::is_server())
    {
        col.shares = std::move(shares);
    }
    return col;
}

double median(std::vector<double> xs)
{
    if (xs.empty()) return 0.0;
    std::sort(xs.begin(), xs.end());
    const size_t mid = xs.size() / 2;
    return (xs.size() % 2 == 1) ? xs[mid] : (xs[mid - 1] + xs[mid]) / 2.0;
}

double mean(const std::vector<double>& xs)
{
    if (xs.empty()) return 0.0;
    return std::accumulate(xs.begin(), xs.end(), 0.0)
           / static_cast<double>(xs.size());
}

int64_t now_us()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

struct OpTiming
{
    std::vector<double> max_ms; // per-repeat slowest-rank wall time
    int64_t units = 0;          // rows (filter) or pairs (join)
};

// Run `op` warmup+repeat times. Each timed run is bracketed by a barrier and
// its wall time is reduced with MPI_MAX to the client: the slowest rank sets
// the effective wall-clock of the collective, which is what the cost model's
// per-unit constant abstracts (compute + communication).
template <typename Fn>
OpTiming time_op(Fn&& op, int warmup, int repeat)
{
    OpTiming t;
    for (int i = 0; i < warmup; ++i)
    {
        MPI_Barrier(MPI_COMM_WORLD);
        op();
    }
    for (int i = 0; i < repeat; ++i)
    {
        MPI_Barrier(MPI_COMM_WORLD);
        const int64_t start = now_us();
        op();
        const int64_t local_us = now_us() - start;
        int64_t max_us = 0;
        MPI_Reduce(&local_us, &max_us, 1, MPI_LONG_LONG, MPI_MAX, kClientRank,
                   MPI_COMM_WORLD);
        if (privdex::mpc_backend::is_client())
        {
            t.max_ms.push_back(static_cast<double>(max_us) / 1000.0);
        }
    }
    return t;
}

double per_unit_us(const OpTiming& t)
{
    const double med = median(t.max_ms);
    return t.units > 0 ? (med * 1000.0) / static_cast<double>(t.units) : 0.0;
}

void print_row(const std::string& label, const OpTiming& t)
{
    std::cout << std::left << std::setw(24) << label << std::right
              << std::setw(14) << t.units << std::setw(14) << std::fixed
              << std::setprecision(3) << median(t.max_ms) << std::setw(14)
              << mean(t.max_ms) << std::setw(16) << std::setprecision(6)
              << per_unit_us(t) << "\n";
}

} // namespace

int main(int argc, char** argv)
{
    System::init(argc, argv);

    try
    {
        const Args args = parse_args(argc, argv);
        const bool client = privdex::mpc_backend::is_client();

        // --- Build inputs -------------------------------------------------
        // Filter: one column of N rows plus a public literal.
        SecColumn filter_col = make_bool_col("filter_col", args.filter_rows, 1);
        const int64_t literal = 42;

        // Join: L build keys and R probe keys, every row valid, no payloads.
        SecColumn left_key = make_bool_col("left_key", args.join_left, 2);
        SecColumn right_key = make_bool_col("right_key", args.join_right, 3);
        const SecColumn all_valid;
        const std::vector<SecColumn> no_payloads;

        if (client)
        {
            std::cout << "[cost_calibrate] filter_rows=" << args.filter_rows
                      << " join=" << args.join_left << "x" << args.join_right
                      << " (pairs=" << (args.join_left * args.join_right) << ")"
                      << " width=" << kWidth << " warmup=" << args.warmup
                      << " repeat=" << args.repeat << "\n";
            std::cout << "[cost_calibrate] threading: disable_multi_thread="
                      << (Conf::DISABLE_MULTI_THREAD ? "true" : "false")
                      << " enable_iknp_multithread="
                      << (Conf::ENABLE_IKNP_MULTITHREAD ? "true" : "false")
                      << "\n";
        }

        // --- Measure ------------------------------------------------------
        OpTiming filter_less = time_op(
            [&] { return privdex::sec_filter_less(filter_col, literal); },
            args.warmup, args.repeat);
        filter_less.units = args.filter_rows;

        OpTiming join = time_op(
            [&] {
                return privdex::sec_materialized_join_eq(
                    all_valid, left_key, all_valid, right_key, no_payloads,
                    no_payloads);
            },
            args.warmup, args.repeat);
        join.units = args.join_left * args.join_right;

        if (!client)
        {
            System::finalize();
            return 0;
        }

        // --- Report -------------------------------------------------------
        std::cout << "\n"
                  << std::left << std::setw(24) << "operator" << std::right
                  << std::setw(14) << "units" << std::setw(14) << "med_ms"
                  << std::setw(14) << "mean_ms" << std::setw(16)
                  << "us_per_unit" << "\n";
        std::cout << std::string(82, '-') << "\n";
        print_row("filter_less (c_row)", filter_less);
        print_row("join_eq (c_pair)", join);

        const double c_row_us = per_unit_us(filter_less);
        const double c_pair_us = per_unit_us(join);
        const double ratio = (c_row_us > 0.0) ? (c_pair_us / c_row_us) : 0.0;

        std::cout << "\n"
                  << "[cost_calibrate] c_row  = " << std::scientific
                  << std::setprecision(6) << c_row_us << " us/row\n"
                  << "[cost_calibrate] c_pair = " << c_pair_us << " us/pair\n"
                  << std::fixed << std::setprecision(4)
                  << "[cost_calibrate] ratio c_pair/c_row = " << ratio << "\n"
                  << "[cost_calibrate] normalized (c_row := 1.0): c_pair = "
                  << ratio << "\n";
    }
    catch (const std::exception& e)
    {
        if (privdex::mpc_backend::is_client())
        {
            std::cerr << "[cost_calibrate] error: " << e.what() << "\n";
        }
        System::finalize();
        return 1;
    }

    System::finalize();
    return 0;
}
