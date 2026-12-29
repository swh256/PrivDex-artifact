// privdex_probe_dump
//
// Counts the rows each scan planner reads through one hilbert or lex_composite
// index, without MPC. Loads a snapshot's metadata the way the gateway does
// (manifest and the released noisy bound trees; no shares), runs probe_hilbert on
// one query box under every ScanPlannerPolicy and reports, per policy, the
// logical key intervals, the physical windows, the rows read as the sum of window
// sizes (duplicates counted) and as the size of the windows' union.
//
// Policies and their names in the paper: snap = DP-Planning, merge_all = Merge
// All, split_all = Separate; endpoint = DP-Planning without the extra cuts at
// block boundaries inside a gap.
//
// split_all is evaluated here only, by counting: its windows can overlap. For the
// executable policies (snap, endpoint, merge_all) the windows here must equal
// privdex_plan_dump's gather windows under PRIVDEX_SCAN_PLANNER=<policy>
// (test_probe_dump.py checks that).
//
// Options: privdex_probe_dump --help.
//
// Each --range names one of the index's columns and its inclusive [lo, hi] in the
// stored integer encoding (dates as YYYYMMDD). Columns without a --range are
// unconstrained, except a lex_composite leading column, which must have one
// (lowering never probes such an index with a free leading column).
//
// Output: JSON Lines on stdout, a header line and then one line per policy.
// Exit: 0 success; 1 usage, load or descriptor error.

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>

#include "privdex/catalog/catalog.h"
#include "privdex/planner/index_probe_hilbert.h"
#include "privdex/query/sql_pipeline.h"
#include "privdex/snapshot/manifest.h"
#include "privdex/snapshot/snapshot_io.h"

namespace fs = std::filesystem;
using nlohmann::json;
using namespace privdex;

namespace
{

constexpr int kExitUsage = 1;

constexpr const char* kUsage =
    "usage: privdex_probe_dump --snapshot=DIR --aux=NAME --range=COLUMN:LO:HI [--range=...]\n"
    "Prints the windows and rows that every scan planner reads through one index, as JSON\n"
    "Lines, without MPC.\n"
    "  --snapshot=DIR           snapshot with the index; its shares are not read\n"
    "  --aux=NAME               name of a hilbert or lex_composite index in manifest.json\n"
    "  --range=COLUMN:LO:HI     inclusive range on an indexed column, in the stored integer\n"
    "                           encoding (dates as YYYYMMDD)\n"
    "  --help                   print this text\n";

struct RangeArg
{
    std::string column;
    int64_t lo = 0;
    int64_t hi = 0;
};

// "<column>:<lo>:<hi>" with both bounds full base-10 integers.
std::optional<RangeArg> parse_range(const std::string& text)
{
    const size_t c1 = text.find(':');
    const size_t c2 = c1 == std::string::npos ? c1 : text.find(':', c1 + 1);
    if (c1 == std::string::npos || c2 == std::string::npos || c1 == 0) return std::nullopt;
    auto to_int = [](const std::string& s) -> std::optional<int64_t>
    {
        if (s.empty()) return std::nullopt;
        char* end = nullptr;
        const long long v = std::strtoll(s.c_str(), &end, 10);
        if (end == s.c_str() || *end != '\0') return std::nullopt;
        return static_cast<int64_t>(v);
    };
    const auto lo = to_int(text.substr(c1 + 1, c2 - c1 - 1));
    const auto hi = to_int(text.substr(c2 + 1));
    if (!lo || !hi) return std::nullopt;
    return RangeArg{text.substr(0, c1), *lo, *hi};
}

// Size of the union of half-open [offset, offset + size) windows.
int64_t union_rows(std::vector<IndexWindow> windows)
{
    std::sort(windows.begin(), windows.end());
    int64_t total = 0;
    int64_t covered_to = std::numeric_limits<int64_t>::min();
    for (const auto& [off, size] : windows)
    {
        const int64_t end = off + size;
        if (end <= covered_to) continue;
        total += end - std::max(off, covered_to);
        covered_to = end;
    }
    return total;
}

} // namespace

int main(int argc, char** argv)
{
    std::string snapshot;
    std::string aux_name;
    std::vector<RangeArg> ranges;
    for (int i = 1; i < argc; ++i)
    {
        const std::string a = argv[i];
        auto value = [&](const char* key) -> std::optional<std::string>
        {
            const std::string k = std::string(key) + "=";
            if (a.rfind(k, 0) == 0) return a.substr(k.size());
            return std::nullopt;
        };
        if (auto v = value("--snapshot")) snapshot = *v;
        else if (auto v2 = value("--aux")) aux_name = *v2;
        else if (auto v3 = value("--range"))
        {
            const auto r = parse_range(*v3);
            if (!r)
            {
                std::cerr << "privdex_probe_dump: --range=" << *v3
                          << " is not <column>:<lo>:<hi> with integer bounds\n";
                return kExitUsage;
            }
            ranges.push_back(*r);
        }
        else if (a == "--help")
        {
            std::cout << kUsage;
            return 0;
        }
        else
        {
            std::cerr << "privdex_probe_dump: unknown argument " << a << "\n" << kUsage;
            return kExitUsage;
        }
    }
    if (snapshot.empty() || aux_name.empty() || ranges.empty())
    {
        std::cerr << kUsage;
        return kExitUsage;
    }

    // stdout carries only the JSON lines (the loader logs on std::cout).
    std::ostream out(std::cout.rdbuf());
    std::cout.rdbuf(std::cerr.rdbuf());

    SnapshotManifest manifest;
    std::string err;
    if (!load_snapshot_metadata(snapshot, manifest, err))
    {
        std::cerr << "privdex_probe_dump: cannot load snapshot " << snapshot << ": " << err
                  << "\n";
        return kExitUsage;
    }
    register_snapshot_tables_with_frontend(manifest);

    const AuxEntry* aux = Catalog::instance().find_auxiliary(aux_name);
    if (aux == nullptr)
    {
        std::cerr << "privdex_probe_dump: snapshot " << snapshot << " has no auxiliary "
                  << aux_name << "\n";
        return kExitUsage;
    }
    const auto* d = std::get_if<HilbertDescriptor>(&aux->descriptor);
    if (d == nullptr)
    {
        std::cerr << "privdex_probe_dump: auxiliary " << aux_name << " is "
                  << index_kind_to_string(aux->kind)
                  << ", not hilbert or lex_composite\n";
        return kExitUsage;
    }

    std::vector<HilbertColumnRange> ordered(d->ordered_columns.size());
    for (const auto& r : ranges)
    {
        const auto it =
            std::find(d->ordered_columns.begin(), d->ordered_columns.end(), r.column);
        if (it == d->ordered_columns.end())
        {
            std::cerr << "privdex_probe_dump: --range column " << r.column
                      << " is not an ordered column of " << aux_name << "\n";
            return kExitUsage;
        }
        auto& slot = ordered[static_cast<size_t>(it - d->ordered_columns.begin())];
        if (slot.constrained)
        {
            std::cerr << "privdex_probe_dump: --range names " << r.column << " twice\n";
            return kExitUsage;
        }
        slot = {true, r.lo, r.hi};
    }
    if (aux->kind == IndexKind::kLexComposite && !ordered[0].constrained)
    {
        // Lowering never probes lex with a free leading column: it pins it to the declared
        // domain (small domains) or drops the index. Refuse rather than count a probe the
        // service would not run.
        std::cerr << "privdex_probe_dump: lex_composite " << aux_name
                  << " needs a --range on its leading column " << d->ordered_columns[0] << "\n";
        return kExitUsage;
    }

    json header;
    header["type"] = "header";
    header["snapshot"] = fs::absolute(snapshot).string();
    header["aux"] = aux_name;
    header["kind"] = index_kind_to_string(aux->kind);
    header["base_table"] = aux->base_table;
    header["row_count"] = d->row_count;
    header["expectation_mode"] = d->expectation_mode;
    header["hilbert_bits"] = d->hilbert_bits;
    header["ordered_columns"] = d->ordered_columns;
    header["ordered_bin_widths"] = d->ordered_bin_widths;
    header["ordered_domain_min"] = d->ordered_domain_min;
    json box = json::array();
    for (size_t j = 0; j < ordered.size(); ++j)
    {
        box.push_back({{"column", d->ordered_columns[j]},
                       {"constrained", ordered[j].constrained},
                       {"lo", ordered[j].lo},
                       {"hi", ordered[j].hi}});
    }
    header["box"] = box;
    out << header.dump() << "\n";

    for (ScanPlannerPolicy policy :
         {ScanPlannerPolicy::kSnap, ScanPlannerPolicy::kEndpoint,
          ScanPlannerPolicy::kMergeAll, ScanPlannerPolicy::kSplitAll})
    {
        int64_t logical = 0;
        const auto windows = probe_hilbert(*d, ordered, policy, &logical);
        int64_t rows = 0;
        json list = json::array();
        for (const auto& [off, size] : windows)
        {
            rows += size;
            list.push_back({off, size});
        }
        json line;
        line["type"] = "policy";
        line["policy"] = scan_planner_policy_name(policy);
        line["executable_in_mpc"] = policy != ScanPlannerPolicy::kSplitAll;
        line["logical_intervals"] = logical;
        line["windows"] = windows.size();
        line["rows_read_sum"] = rows;
        line["rows_read_union"] = union_rows(windows);
        line["window_list"] = list;
        out << line.dump() << "\n";
    }
    return 0;
}
