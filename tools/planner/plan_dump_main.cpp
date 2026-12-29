// privdex_plan_dump
//
// Prints the plans the service would run, without MPC. Loads a snapshot's
// metadata the way the gateway does (manifest, dictionaries and index trees; no
// shares), sends every statement of a query file through the service's own
// pipeline (run_sql_query: bind, route hint, build_ir, lower_ir) and records the
// lowered plan instead of executing it. The plan is therefore the one the MPC
// service would run on the same snapshot under the same environment.
//
// Options: privdex_plan_dump --help.
//
// Statements end with `;` (a missing one is an error), are named by position
// (query_1, query_2, ...), and unquoted `--` comments are stripped. Each gets
// the route hint `/*+ privdex:route=orq */`, the only route this tool supports.
//
// Environment. The cost ratios reach the planner only through
// PRIVDEX_SORT_COST_RATIO and PRIVDEX_COMPACT_COST_RATIO, so both are required
// (exit 2) unless --allow-compiled-cost-defaults. PRIVDEX_EXECUTION_ROUTE must
// be unset or "orq"; PRIVDEX_SCAN_PLANNER unset, "snap", "endpoint" or
// "merge_all" (exit 2 otherwise). The header line echoes every PRIVDEX_*
// variable. One snapshot and one environment per process: the Catalog is a
// process singleton and the variables are read once.
//
// Output: JSON Lines on stdout, a header line and then one line per statement
// with the plan's price, its index gathers (`gather_steps`) and the 64-bit hash
// of its steps (`steps_fnv64`). The service-format "[planner] auxiliary" lines,
// and the lowered-plan block under PRIVDEX_DUMP_PLAN, go to stderr.
//
// Exit: 0 every selected statement produced a line, every bucket-join choice
// re-prices to the planner's own number and every plan's per-step charges add
// up to its price; 1 usage, load or splitter error; 2 cost or route
// configuration error; 3 price mismatch.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "privdex/catalog/catalog.h"
#include "privdex/planner/execution_route.h"
#include "privdex/planner/index_probe_hilbert.h"
#include "privdex/planner/lowering.h"
#include "privdex/planner/plan_price.h"
#include "privdex/query/sql_pipeline.h"
#include "privdex/snapshot/manifest.h"
#include "privdex/snapshot/snapshot_io.h"

extern char** environ;

namespace fs = std::filesystem;
using nlohmann::json;
using namespace privdex;

namespace
{

constexpr int kExitUsage = 1;
constexpr int kExitConfig = 2;
constexpr int kExitPriceMismatch = 3;

constexpr const char* kUsage =
    "usage: privdex_plan_dump --snapshot=DIR --queries=FILE [options]\n"
    "Prints the plan of every statement of FILE as JSON Lines, without MPC.\n"
    "  --snapshot=DIR   snapshot to plan for; its shares are not read\n"
    "  --queries=FILE   SQL statements, each ending with ';', named query_1, query_2, ...\n"
    "  --only=NAMES     plan only these statements, for example query_3,query_7\n"
    "  --dump-dir=DIR   also write the readable plan of every statement to DIR\n"
    "  --allow-compiled-cost-defaults\n"
    "                   do not require PRIVDEX_SORT_COST_RATIO and PRIVDEX_COMPACT_COST_RATIO;\n"
    "                   plans can then differ from those of the experiments\n"
    "  --help           print this text\n";

constexpr const char* kPlanOnly = "PLAN_ONLY";
constexpr const char* kRewritesSection = "  auxiliary rewrites:\n";

// LoweredPlanRunner is a plain function pointer, so the captured plan lives
// here. Single-threaded tool: one capture per run_sql_query call.
std::optional<LoweredPlan> g_captured;

QueryResult capture_plan(const LoweredPlan& plan)
{
    g_captured = plan;
    QueryResult r;
    r.ok = false;
    r.error_code = kPlanOnly;
    r.error = "plan captured; execution skipped";
    return r;
}

std::string fnv64_hex(const std::string& bytes)
{
    uint64_t h = 14695981039346656037ULL;
    for (const unsigned char c : bytes)
    {
        h ^= c;
        h *= 1099511628211ULL;
    }
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

// ---- Statement splitter: names are positional, query_1 for the first statement.

struct QuoteState
{
    bool in_single = false;
    bool in_double = false;
};

// Advances over position i of `line`; returns the number of bytes consumed
// inside a quoted run (0 when the byte is outside quotes and still to be
// examined by the caller).
size_t step_quoted(const std::string& line, size_t i, QuoteState& q)
{
    const char ch = line[i];
    const char nxt = i + 1 < line.size() ? line[i + 1] : '\0';
    if (q.in_single || q.in_double)
    {
        const char quote = q.in_single ? '\'' : '"';
        if (ch == quote)
        {
            if (nxt == quote) return 2;
            q.in_single = q.in_double = false;
        }
        return 1;
    }
    return 0;
}

std::string strip_sql_line_comment(const std::string& line)
{
    QuoteState q;
    size_t i = 0;
    while (i < line.size())
    {
        if (const size_t n = step_quoted(line, i, q); n > 0)
        {
            i += n;
            continue;
        }
        const char ch = line[i];
        const char nxt = i + 1 < line.size() ? line[i + 1] : '\0';
        if (ch == '\'') q.in_single = true;
        else if (ch == '"') q.in_double = true;
        else if (ch == '-' && nxt == '-') return line.substr(0, i);
        ++i;
    }
    return line;
}

std::vector<std::pair<std::string, bool>> split_sql_fragments(const std::string& line)
{
    std::vector<std::pair<std::string, bool>> parts;
    QuoteState q;
    size_t start = 0;
    size_t i = 0;
    while (i < line.size())
    {
        if (const size_t n = step_quoted(line, i, q); n > 0)
        {
            i += n;
            continue;
        }
        const char ch = line[i];
        if (ch == '\'') q.in_single = true;
        else if (ch == '"') q.in_double = true;
        else if (ch == ';')
        {
            parts.emplace_back(line.substr(start, i - start), true);
            start = i + 1;
        }
        ++i;
    }
    parts.emplace_back(line.substr(start), false);
    return parts;
}

std::string py_strip(const std::string& s)
{
    const char* ws = " \t\n\r\v\f";
    const size_t b = s.find_first_not_of(ws);
    if (b == std::string::npos) return "";
    return s.substr(b, s.find_last_not_of(ws) - b + 1);
}

std::vector<std::pair<std::string, std::string>> parse_query_file(const fs::path& path)
{
    std::ifstream in(path);
    if (!in) throw std::runtime_error("cannot open query file " + path.string());
    std::vector<std::pair<std::string, std::string>> queries;
    std::vector<std::string> chunks;
    std::string line;
    int line_no = 0;
    while (std::getline(in, line))
    {
        ++line_no;
        const std::string stripped = py_strip(strip_sql_line_comment(line));
        if (stripped.empty()) continue;
        for (const auto& [raw, terminated] : split_sql_fragments(stripped))
        {
            const std::string fragment = py_strip(raw);
            if (!fragment.empty()) chunks.push_back(fragment);
            if (!terminated) continue;
            std::string sql;
            for (size_t k = 0; k < chunks.size(); ++k) sql += (k ? " " : "") + chunks[k];
            chunks.clear();
            sql = py_strip(sql);
            if (!sql.empty())
            {
                queries.emplace_back("query_" + std::to_string(queries.size() + 1), sql);
            }
        }
    }
    if (!chunks.empty())
    {
        throw std::runtime_error(path.string() + ":" + std::to_string(line_no)
                                 + ": SQL statement missing trailing semicolon");
    }
    return queries;
}

// ---- cost ratios: the library's own acceptance rule (strtod, full
// consumption, finite, > 0), then the setters, so the planner's gates and this
// tool's price hold the same values by construction.
std::optional<double> parse_ratio(const char* name, bool allow_default, double compiled,
                                  std::string& source)
{
    const char* v = std::getenv(name);
    if (v == nullptr)
    {
        if (!allow_default)
        {
            std::cerr << "privdex_plan_dump: " << name << " is unset; set it to the calibrated"
                      << " value (the paper's experiments: sort 2.889, compaction 4.85) or pass"
                      << " --allow-compiled-cost-defaults\n";
            return std::nullopt;
        }
        source = "compiled";
        return compiled;
    }
    char* end = nullptr;
    const double r = std::strtod(v, &end);
    if (end == v || *end != '\0' || !std::isfinite(r) || r <= 0.0)
    {
        std::cerr << "privdex_plan_dump: " << name << "=\"" << v
                  << "\" is not a finite positive number\n";
        return std::nullopt;
    }
    return r;
}

const char* class_name(CostClass c)
{
    switch (c)
    {
    case CostClass::kRow: return "row";
    case CostClass::kSort: return "sort";
    case CostClass::kCompact: return "compact";
    case CostClass::kPair: return "pair";
    case CostClass::kNone: return "none";
    }
    return "?";
}

// The chosen member's price as the planner printed it: "...}: <label> price
// <X> vs plain ..." in every bucket_join reason of a priced family.
std::optional<long long> summary_price(const LoweredPlan& plan)
{
    for (const auto& rw : plan.auxiliary_rewrites)
    {
        if (rw.kind != "bucket_join") continue;
        const size_t head = rw.reason.find("price-min over {");
        if (head == std::string::npos) continue;
        const size_t colon = rw.reason.find("}: ", head);
        const size_t price = rw.reason.find(" price ", colon);
        if (colon == std::string::npos || price == std::string::npos) continue;
        return std::strtoll(rw.reason.c_str() + price + 7, nullptr, 10);
    }
    return std::nullopt;
}

json describe_plan(const LoweredPlan& plan, double price, int sites)
{
    json q;
    q["sites"] = sites;
    q["steps"] = plan.steps.size();
    q["price"] = price;
    json bucket_joins = json::array();
    json rewrites = json::array();
    for (const auto& rw : plan.auxiliary_rewrites)
    {
        json e = {{"target", rw.dim_table + "." + rw.dim_column},
                  {"aux", rw.auxiliary_name},
                  {"applied", rw.applied},
                  {"reason", rw.reason}};
        if (rw.kind == "bucket_join")
        {
            bucket_joins.push_back(e);
        }
        else
        {
            e["kind"] = rw.kind;
            rewrites.push_back(e);
        }
    }
    q["bucket_joins"] = bucket_joins;
    q["aux_rewrites"] = rewrites;

    json gather_steps = json::array();
    for (const auto& s : plan.steps)
    {
        if (s.op != PhysicalOp::kIndexGather) continue;
        int64_t rows = 0;
        json windows = json::array();
        for (const auto& [offset, size] : s.windows)
        {
            rows += size;
            windows.push_back({offset, size});
        }
        // In a bucket join, `bucket` pairs the two sides' gathers.
        gather_steps.push_back({{"aux", s.auxiliary_name},
                                {"base", s.table},
                                {"bucket", s.bucket},
                                {"windows", windows},
                                {"rows", rows}});
    }
    q["gather_steps"] = gather_steps;
    return q;
}

} // namespace

int main(int argc, char** argv)
{
    std::string snapshot;
    std::string queries_file;
    std::string dump_dir;
    std::set<std::string> only;
    bool allow_defaults = false;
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
        else if (auto v2 = value("--queries")) queries_file = *v2;
        else if (auto v3 = value("--dump-dir")) dump_dir = *v3;
        else if (auto v4 = value("--only"))
        {
            std::stringstream ss(*v4);
            for (std::string name; std::getline(ss, name, ',');)
            {
                if (!name.empty()) only.insert(name);
            }
        }
        else if (a == "--allow-compiled-cost-defaults") allow_defaults = true;
        else if (a == "--help")
        {
            std::cout << kUsage;
            return 0;
        }
        else
        {
            std::cerr << "privdex_plan_dump: unknown argument " << a << "\n" << kUsage;
            return kExitUsage;
        }
    }
    if (snapshot.empty() || queries_file.empty())
    {
        std::cerr << kUsage;
        return kExitUsage;
    }

    if (const char* r = std::getenv("PRIVDEX_EXECUTION_ROUTE"); r && std::strcmp(r, "orq") != 0)
    {
        std::cerr << "privdex_plan_dump: PRIVDEX_EXECUTION_ROUTE=\"" << r
                  << "\"; the plan check covers the orq route only, unset it\n";
        return kExitConfig;
    }
    // Lowering reads PRIVDEX_SCAN_PLANNER at the first hilbert / lex_composite
    // probe and aborts there; check it up front so that a bad value is a
    // configuration error even when no selected statement reaches such a probe.
    // split_all is evaluated by privdex_probe_dump, not lowered.
    if (const char* p = std::getenv("PRIVDEX_SCAN_PLANNER"); p && p[0] != '\0')
    {
        const auto policy = parse_scan_planner_policy(p);
        if (!policy || *policy == ScanPlannerPolicy::kSplitAll)
        {
            std::cerr << "privdex_plan_dump: PRIVDEX_SCAN_PLANNER=\"" << p
                      << "\"; expected snap, endpoint or merge_all, or unset it (split_all:"
                         " privdex_probe_dump)\n";
            return kExitConfig;
        }
    }
    // The compiled defaults are PlanCostModel's (4.3 / 41, as in lowering.cpp);
    // passing them through the setters keeps one source either way.
    const PlanCostModel compiled;
    std::string sort_source = "env";
    std::string compact_source = "env";
    const auto sort_ratio =
        parse_ratio("PRIVDEX_SORT_COST_RATIO", allow_defaults, compiled.c_q, sort_source);
    const auto compact_ratio = parse_ratio("PRIVDEX_COMPACT_COST_RATIO", allow_defaults,
                                           compiled.c_compact, compact_source);
    if (!sort_ratio || !compact_ratio) return kExitConfig;
    set_bucket_join_sort_cost_ratio(*sort_ratio);
    set_degree_compact_cost_ratio(*compact_ratio);
    PlanCostModel model;
    model.c_pair = std::nan("");
    model.c_row = 1.0;
    model.c_q = *sort_ratio;
    model.c_compact = *compact_ratio;

    // stdout carries only the JSON lines: the library's own std::cout logging
    // (frontend registration, planner notes) is moved to stderr for the run.
    std::ostream out(std::cout.rdbuf());
    std::cout.rdbuf(std::cerr.rdbuf());

    SnapshotManifest manifest;
    std::string err;
    if (!load_snapshot_metadata(snapshot, manifest, err))
    {
        std::cerr << "privdex_plan_dump: cannot load snapshot " << snapshot << ": " << err << "\n";
        return kExitUsage;
    }
    register_snapshot_tables_with_frontend(manifest);

    std::vector<std::pair<std::string, std::string>> queries;
    try
    {
        queries = parse_query_file(queries_file);
    }
    catch (const std::exception& e)
    {
        std::cerr << "privdex_plan_dump: " << e.what() << "\n";
        return kExitUsage;
    }
    std::set<std::string> known;
    for (const auto& q : queries) known.insert(q.first);
    for (const auto& name : only)
    {
        if (known.count(name) == 0)
        {
            std::cerr << "privdex_plan_dump: --only names " << name << ", which "
                      << queries_file << " does not define\n";
            return kExitUsage;
        }
    }
    std::vector<std::pair<std::string, std::string>> selected;
    for (const auto& q : queries)
    {
        if (only.empty() || only.count(q.first)) selected.push_back(q);
    }
    if (selected.empty())
    {
        std::cerr << "privdex_plan_dump: no statements selected from " << queries_file << "\n";
        return kExitUsage;
    }
    if (!dump_dir.empty()) fs::create_directories(dump_dir);

    json header;
    header["type"] = "header";
    header["snapshot"] = fs::absolute(snapshot).string();
    header["tables"] = json::object();
    for (const auto& t : manifest.tables) header["tables"][t.name] = t.row_count;
    header["aux"] = json::array();
    for (const auto& a : manifest.auxiliary)
    {
        header["aux"].push_back({{"name", a.name},
                                 {"kind", index_kind_to_string(a.kind)},
                                 {"base_table", a.base_table},
                                 {"base_column", a.base_column},
                                 {"row_count", a.row_count}});
    }
    header["cost_model"] = {{"c_row", model.c_row},
                            {"c_q", model.c_q},
                            {"c_compact", model.c_compact},
                            {"c_q_source", sort_source},
                            {"c_compact_source", compact_source}};
    header["env"] = json::object();
    for (char** e = environ; *e != nullptr; ++e)
    {
        const std::string kv = *e;
        if (kv.rfind("PRIVDEX_", 0) != 0) continue;
        const size_t eq = kv.find('=');
        header["env"][kv.substr(0, eq)] = eq == std::string::npos ? "" : kv.substr(eq + 1);
    }
    header["queries_file"] = fs::absolute(queries_file).string();
    header["n_queries"] = selected.size();
    out << header.dump() << "\n";

    PlannerConfig config;
    config.default_execution_route = ExecutionRoute::kOrq;
    bool mismatch = false;
    for (const auto& [name, sql] : selected)
    {
        // Same prefix a client sends to pin the route.
        const std::string full_sql = "/*+ privdex:route=orq */ " + sql;
        if (parse_execution_route_hint(full_sql) != ExecutionRoute::kOrq)
        {
            std::cerr << "privdex_plan_dump: " << name << " carries a route hint that does not"
                      << " resolve to orq\n";
            return kExitConfig;
        }
        json q;
        q["type"] = "query";
        q["query"] = name;
        q["route"] = "orq";
        g_captured.reset();
        QueryResult result;
        try
        {
            result = run_sql_query(full_sql, &Catalog::instance(), capture_plan, config);
        }
        catch (const std::exception& e)
        {
            result.ok = false;
            result.error_code = "EXCEPTION";
            result.error = e.what();
        }
        if (!g_captured || result.error_code != kPlanOnly)
        {
            q["status"] = "error";
            q["error_code"] = result.error_code;
            q["error"] = result.error;
            out << q.dump() << "\n";
            continue;
        }
        const LoweredPlan& plan = *g_captured;
        // Same thread, right after lower_ir: this is the captured plan's family.
        const int sites = last_bucket_family_lowering().sites;
        // Per-step class and units: a step's measured time over its units is the
        // class's realized constant. The charges must add up to the price in
        // step order.
        std::vector<StepPrice> step_prices;
        const double price =
            price_lowered_plan(plan, Catalog::instance(), model, false, &step_prices);
        json steps_json = json::array();
        double charge_sum = 0.0;
        for (size_t i = 0; i < step_prices.size(); ++i)
        {
            charge_sum += step_prices[i].charge;
            if (step_prices[i].cost_class == CostClass::kNone) continue;
            steps_json.push_back({{"i", i},
                                  {"output", plan.steps[i].output},
                                  {"class", class_name(step_prices[i].cost_class)},
                                  {"units", step_prices[i].units},
                                  {"charge", step_prices[i].charge}});
        }
        const std::string dump = lowered_plan_dump(plan);
        q.update(describe_plan(plan, price, sites));
        q["step_prices"] = steps_json;
        const bool steps_add_up = step_prices.size() == plan.steps.size() && charge_sum == price;
        q["step_price_check"] = steps_add_up ? "match" : "mismatch";
        if (!steps_add_up)
        {
            std::cerr << "privdex_plan_dump: " << name << ": step charges sum to " << charge_sum
                      << ", the plan price is " << price << "\n";
            mismatch = true;
        }
        q["status"] = "ok";
        // The dump's trailing "auxiliary rewrites" section repeats the reasons in
        // prose; the steps above it are the plan itself.
        q["steps_fnv64"] = fnv64_hex(dump.substr(0, dump.find(kRewritesSection)));
        const auto printed = summary_price(plan);
        if (sites == 0) q["price_check"] = "no_sites";
        else if (!printed) q["price_check"] = "no_summary";
        else if (*printed == std::llround(price)) q["price_check"] = "match";
        else
        {
            q["price_check"] = "mismatch";
            q["price_printed"] = *printed;
            mismatch = true;
        }
        if (!dump_dir.empty())
        {
            std::ofstream(fs::path(dump_dir) / (name + ".plan.txt")) << dump;
        }
        out << q.dump() << "\n";
    }
    return mismatch ? kExitPriceMismatch : 0;
}
