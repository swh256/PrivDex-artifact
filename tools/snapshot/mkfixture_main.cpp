// privdex_mkfixture
//
// Writes a tiny, hard-coded two-table dataset as a snapshot, for tests and for
// a first try of the service. Real data goes through privdex_mksnapshot.
//
// Usage:
//   privdex_mkfixture --output=<dir>
//
// Produces:
//   <dir>/manifest.json
//   <dir>/server0/<table>/<column>.bin
//   <dir>/server1/<table>/<column>.bin
//
// The XOR shares come from a fixed seed, so the files are byte-reproducible.

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <string>
#include <system_error>
#include <vector>

#include "privdex/catalog/catalog.h"
#include "privdex/snapshot/manifest.h"

using privdex::ColumnManifest;
using privdex::ShareDomain;
using privdex::SnapshotManifest;
using privdex::TableManifest;
using privdex::kManifestVersion;

namespace
{

struct ColumnSpec
{
    std::string name;
    std::string logical_type;
    int bit_width;
    std::vector<int64_t> values;
};

struct TableSpec
{
    std::string name;
    std::string role;
    std::vector<ColumnSpec> columns;
};

/// Two toy tables; the integration tests know their answers.
std::vector<TableSpec> toy_dataset()
{
    TableSpec customers;
    customers.name = "customers";
    customers.role = "dimension";
    customers.columns = {
        {"c_custkey", "int32", 32, {1, 2, 3, 4}},
        {"c_nation_id", "int32", 32, {10, 20, 10, 30}},
    };

    TableSpec orders;
    orders.name = "orders";
    orders.role = "fact";
    orders.columns = {
        {"o_orderkey",  "int32", 32, {100, 101, 102, 103, 104}},
        {"o_custkey",   "int32", 32, {  1,   2,   1,   3,   4}},
        {"o_quantity",  "int32", 32, {  5,   3,   7,   2,   9}},
    };

    return {customers, orders};
}

/// Mask v to bit_width bits.
int64_t mask_to_width(int64_t v, int bit_width)
{
    if (bit_width >= 64)
    {
        return v;
    }
    const uint64_t mask = (1ULL << bit_width) - 1ULL;
    return static_cast<int64_t>(static_cast<uint64_t>(v) & mask);
}

/// Produce XOR bool shares (s0, s1) for plaintext v with the given bit_width.
/// s0 is drawn from rng, s1 = v ^ s0. Both are masked to bit_width.
void make_bool_shares(int64_t v, int bit_width, std::mt19937_64& rng,
                      int64_t& s0, int64_t& s1)
{
    const uint64_t mask = (bit_width >= 64)
                              ? ~uint64_t{0}
                              : ((1ULL << bit_width) - 1ULL);
    const uint64_t r = rng() & mask;
    const uint64_t vm = static_cast<uint64_t>(v) & mask;
    s0 = static_cast<int64_t>(r);
    s1 = static_cast<int64_t>(r ^ vm);
}

bool write_share_file(const std::string& path,
                      const std::vector<int64_t>& vals,
                      std::string& error_out)
{
    std::filesystem::path fs_path(path);
    std::error_code ec;
    std::filesystem::create_directories(fs_path.parent_path(), ec);
    if (ec)
    {
        error_out = "mkdir failed for " + fs_path.parent_path().string()
                    + ": " + ec.message();
        return false;
    }

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out.is_open())
    {
        error_out = "open failed: " + path;
        return false;
    }
    if (!vals.empty())
    {
        out.write(reinterpret_cast<const char*>(vals.data()),
                  static_cast<std::streamsize>(vals.size() * sizeof(int64_t)));
    }
    if (!out.good())
    {
        error_out = "write failed: " + path;
        return false;
    }
    return true;
}

std::string parse_output_flag(int argc, char** argv)
{
    for (int i = 1; i < argc; ++i)
    {
        std::string a = argv[i];
        const std::string prefix = "--output=";
        if (a.rfind(prefix, 0) == 0)
        {
            return a.substr(prefix.size());
        }
        if (a == "--output" && i + 1 < argc)
        {
            return argv[i + 1];
        }
    }
    return {};
}

} // anonymous namespace

int main(int argc, char** argv)
{
    const std::string output = parse_output_flag(argc, argv);
    if (output.empty())
    {
        std::cerr << "usage: privdex_mkfixture --output=<dir>\n";
        return 2;
    }

    // Fixed seed makes the fixture byte-reproducible. Use different seeds per
    // (table, column) so shares don't accidentally line up across columns.
    std::mt19937_64 rng(0xF17E6A3B1DEEULL);

    const auto dataset = toy_dataset();

    // Build the manifest in parallel with writing shares.
    SnapshotManifest manifest;
    manifest.version = kManifestVersion;
    manifest.benchmark = "toy";
    manifest.generator = "privdex_mkfixture";

    for (const auto& t : dataset)
    {
        TableManifest tm;
        tm.name = t.name;
        tm.role = t.role;
        tm.row_count = t.columns.empty()
                           ? 0
                           : static_cast<int64_t>(t.columns.front().values.size());

        for (const auto& c : t.columns)
        {
            if (static_cast<int64_t>(c.values.size()) != tm.row_count)
            {
                std::cerr << "mkfixture: column '" << c.name
                          << "' row count " << c.values.size()
                          << " does not match table '" << t.name
                          << "' row count " << tm.row_count << "\n";
                return 1;
            }

            ColumnManifest cm;
            cm.name = c.name;
            cm.logical_type = c.logical_type;
            cm.share_domain = ShareDomain::kBool;
            cm.bit_width = c.bit_width;
            tm.columns.push_back(cm);

            std::vector<int64_t> s0(c.values.size());
            std::vector<int64_t> s1(c.values.size());
            for (size_t i = 0; i < c.values.size(); ++i)
            {
                int64_t v = mask_to_width(c.values[i], c.bit_width);
                make_bool_shares(v, c.bit_width, rng, s0[i], s1[i]);
            }

            std::string err;
            if (!write_share_file(privdex::share_file_path(output, 0, t.name, c.name),
                                   s0, err))
            {
                std::cerr << "mkfixture: " << err << "\n";
                return 1;
            }
            if (!write_share_file(privdex::share_file_path(output, 1, t.name, c.name),
                                   s1, err))
            {
                std::cerr << "mkfixture: " << err << "\n";
                return 1;
            }
        }

        manifest.tables.push_back(std::move(tm));
    }

    std::string err;
    if (!privdex::write_manifest(manifest, output + "/manifest.json", err))
    {
        std::cerr << "mkfixture: " << err << "\n";
        return 1;
    }

    std::cout << "wrote fixture snapshot to " << output << "\n";
    std::cout << "  tables: " << manifest.tables.size() << "\n";
    for (const auto& t : manifest.tables)
    {
        std::cout << "  " << t.name << " [" << t.role << "] "
                  << t.row_count << " rows, "
                  << t.columns.size() << " columns\n";
    }
    return 0;
}
