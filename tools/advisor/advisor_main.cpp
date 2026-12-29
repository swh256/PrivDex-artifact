// privdex_advisor
//
// Owner-side private index advisor. Runs on the plaintext database, spends a DP
// budget to choose one index per table, and writes the index config that
// privdex_mkindex builds.
//
// Options: privdex_advisor --help. Examples: README.md.
//
// --input/--schema are the same inputs as privdex_mksnapshot. Without a seed the
// selection noise comes from OpenSSL's CSPRNG (privdex/dp/rng.h); --seed makes a
// selection repeatable, for experiments.
//
// Terms used below. C(S): what-if cost of the workload under design S. Delta_hat
// (WhatIf::delta_bound, the paper's public baseline bound): bound on how much one
// replaced tuple can change a gain, over designs with one or two indexes.
// Delta_dep = sensitivity_margin * Delta_hat, called the floor in whatif.h and
// private_select.h. Delta_r(S): the bound over the designs that round r scores,
// given the design S selected before it; it covers the larger designs of later
// rounds. Each round adds Laplace noise of scale
// 2 * max(Delta_dep, Delta_r(S)) / eps_r.

#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "privdex/advisor/advisor_params.h"
#include "privdex/advisor/candidate_gen.h"
#include "privdex/advisor/emit_config.h"
#include "privdex/advisor/parallel_for.h"
#include "privdex/advisor/private_select.h"
#include "privdex/advisor/round_audit.h"
#include "privdex/advisor/schema_view.h"
#include "privdex/advisor/whatif.h"
#include "privdex/dp/laplace.h"
#include "privdex/frontend/sql_frontend.h"
#include "privdex/snapshot/index_advisor_config.h"
#include "privdex/snapshot/schema_config.h"

namespace fs = std::filesystem;

using namespace privdex;
using namespace privdex::advisor;

namespace
{

/// Default advisor params, used when --params is omitted. Resolved at runtime
/// relative to the working directory (the repo root, matching how the other
/// tools' configs are passed). It is a local runtime file read by the advisor,
/// deliberately NOT embedded in the binary.
constexpr const char* kDefaultParamsPath = "tools/advisor/advisor_params.json";

constexpr const char* kUsage =
    "usage: privdex_advisor --schema=FILE --input=DIR --workload=FILE --output=FILE [options]\n"
    "Reads the plaintext tables, chooses one index per table under a privacy budget,\n"
    "and writes the design that privdex_mkindex builds.\n"
    "  --schema=FILE, --input=DIR  the inputs of privdex_mksnapshot\n"
    "  --workload=FILE             SQL queries to choose the indexes for\n"
    "  --output=FILE               design to write\n"
    "  --params=FILE               budget and cost constants\n"
    "                              (default tools/advisor/advisor_params.json)\n"
    "  --threads=N                 worker threads (default: all, at most 32); the design does\n"
    "                              not depend on them\n"
    "  --seed=N                    for repeatable experiments: noise from this decimal seed\n"
    "                              (also --insecure_seeded_rng=N)\n"
    "  --report-cost               print the predicted cost without indexes and with the design\n"
    "  --price-design=FILE         price this design instead of choosing one\n"
    "  --help                      print this text\n"
    "Diagnostics for the owner. Their output depends on the private data; do not release it:\n"
    "  --debug-gains               print the gain of every candidate\n"
    "  --report-round-gaps         print the two best scores of every round, without noise\n"
    "  --trace-candidate=TABLE.COLUMN\n"
    "                              print how the indexes led by this column are priced, then stop\n"
    "  --route-check, --lowering-fuzz=N, --round-delta-audit=FILE with --round-delta-dep=X\n"
    "                              checks of the sensitivity bounds (tools/advisor/README.md)\n";

struct Options
{
    std::string schema_path;
    std::string input_root;
    std::string workload_path;
    std::string params_path;
    std::string output_path;
    bool has_seed = false;
    uint64_t seed = 0;
    /// Print every candidate's raw gain under the empty design. Owner-side
    /// diagnostic: the scores of Report Noisy Max before clipping and noise.
    bool debug_gains = false;
    /// "<table>.<leading_attr>": price the matching candidates' empty-design
    /// gains with PRIVDEX_WHATIF_TRACE set (per-query and per-step pricing
    /// lines), then exit. Owner-side diagnostic: how a candidate is priced.
    std::string trace_candidate;
    /// Print C(empty), C(selected) and the relative cost reduction of the final
    /// design. These are what-if model costs, not measured times.
    bool report_cost = false;
    /// Index config holding a design chosen outside the advisor: price it on the
    /// advisor's own cost metric instead of selecting one, so that designs from
    /// different sources are compared by one pricer.
    std::string price_design_path;
    /// Print each round's noise-free top two clipped scores and their gap
    /// (SelectionConfig::report_round_gaps). Owner-side evaluation output.
    bool report_round_gaps = false;
    /// Number of one-tuple neighbours to test (WhatIf::lowering_flips); 0 = off.
    /// Runs no selection and writes no design.
    int64_t lowering_fuzz = 0;
    /// Lower every query under every scored shape on the configured route and
    /// report pairing joins or non-finite prices at c_pair = NaN.
    bool route_check = false;
    /// Per-round sensitivity audit: designs written by selection runs of exactly
    /// this input (schema, data, workload, params). Delta_r of their round
    /// prefixes (WhatIf::round_delta_bound) is compared with a given Delta_dep;
    /// runs no selection. With --lowering-fuzz the prefixes join the neighbour
    /// test.
    std::vector<std::string> round_delta_audit;
    /// Delta_dep of the configuration, as printed under PRIVDEX_DELTA_ONLY. It is
    /// taken as given, because PRIVDEX_DELTA_EVAL can make delta_bound return a
    /// different evaluation of the bound in this run.
    bool has_round_delta_dep = false;
    double round_delta_dep = 0.0;
};

/// Label "<kind>:<table>(<columns>)", as private_select's round_gap prints it.
std::string audit_label(const Candidate& c)
{
    std::string label = c.is_idx1()   ? "IDX1:"
                        : c.is_idx6() ? "IDX3:"
                        : c.is_flat() ? "FLAT:"
                                      : "IDX2:";
    label += c.table + "(";
    for (size_t a = 0; a < c.attrs.size(); ++a) label += (a ? "," : "") + c.attrs[a];
    return label + ")";
}

std::string audit_prefix_label(const Design& prefix)
{
    std::string label;
    for (const auto& [table, cand] : prefix)
    {
        (void)table;
        label += (label.empty() ? "" : ";") + audit_label(*cand);
    }
    return label.empty() ? "empty" : label;
}

bool parse_flag(const std::string& arg, const char* key, std::string& out)
{
    const std::string prefix = std::string(key) + "=";
    if (arg.rfind(prefix, 0) == 0)
    {
        out = arg.substr(prefix.size());
        return true;
    }
    return false;
}

std::vector<std::string> split_delimited(const std::string& line, char delim)
{
    std::vector<std::string> fields;
    std::string cur;
    for (char ch : line)
    {
        if (ch == delim)
        {
            fields.push_back(std::move(cur));
            cur.clear();
        }
        else
        {
            cur.push_back(ch);
        }
    }
    if (!cur.empty()) fields.push_back(std::move(cur));
    return fields;
}

/// Load one table's plaintext columns into int64 vectors. A string column with a
/// declared vocabulary becomes the ranks of its values, with id 0 reserved for
/// the empty sentinel (matching mksnapshot / ColumnDictionary);
/// `dict_entries_out[ci][k]` is the plaintext of surrogate id k+1, so the
/// hypothetical catalog can encode string literals exactly as production lowering
/// does. A string column without one reads as all zeros and has no dictionary:
/// it can be neither a filter column nor a join key nor an index attribute, so its
/// values are never looked up, and the code 0 of a literal that a CASE expression
/// compares with it does not change the price.
bool load_table(const fs::path& root,
                const SchemaConfig& schema,
                const SchemaConfig::TableDef& tdef,
                DataStats::Table& out,
                std::vector<std::vector<std::string>>& dict_entries_out,
                std::string& error_out)
{
    const char delim = schema.delimiter.empty() ? '|' : schema.delimiter[0];
    const size_t ncols = tdef.columns.size();
    std::vector<std::vector<int64_t>> cols(ncols);
    std::vector<std::unordered_map<std::string, int64_t>> dict(ncols);
    dict_entries_out.assign(ncols, {});

    // Declared-vocabulary columns preload lexical-rank surrogates
    // (data-independent, matching mksnapshot's dict_sorted encoding); an
    // unseen data value is then a hard error.
    std::vector<bool> vocab_declared(ncols, false);
    for (size_t ci = 0; ci < ncols; ++ci)
    {
        if (!tdef.columns[ci].has_declared_vocabulary()) continue;
        vocab_declared[ci] = true;
        int64_t next_id = 1;
        for (const auto& v : tdef.columns[ci].vocabulary)
        {
            dict[ci].emplace(v, next_id++);
            dict_entries_out[ci].push_back(v);
        }
    }

    const fs::path file = root / tdef.path;
    std::ifstream in(file);
    if (!in)
    {
        error_out = "cannot open data file '" + file.string() + "'";
        return false;
    }
    std::string line;
    bool first = true;
    while (std::getline(in, line))
    {
        if (first && schema.has_header)
        {
            first = false;
            continue;
        }
        first = false;
        if (line.empty()) continue;
        auto fields = split_delimited(line, delim);
        if (fields.size() < ncols) continue; // tolerate trailing-delim rows
        for (size_t ci = 0; ci < ncols; ++ci)
        {
            const std::string& type = tdef.columns[ci].type;
            int64_t val = 0;
            if (type == "string")
            {
                if (fields[ci].empty() || !vocab_declared[ci])
                {
                    val = 0; // ColumnDictionary's empty sentinel
                }
                else if (auto it = dict[ci].find(fields[ci]);
                         it != dict[ci].end())
                {
                    val = it->second;
                }
                else
                {
                    error_out = "table '" + tdef.name + "' column '"
                                + tdef.columns[ci].name + "': value '"
                                + fields[ci]
                                + "' is not in the declared vocabulary";
                    return false;
                }
            }
            else
            {
                try
                {
                    size_t pos = 0;
                    val = std::stoll(fields[ci], &pos);
                }
                catch (const std::exception&)
                {
                    error_out = "table '" + tdef.name + "' column '"
                                + tdef.columns[ci].name + "': cannot parse '"
                                + fields[ci] + "' as " + type;
                    return false;
                }
            }
            cols[ci].push_back(val);
        }
    }

    out.row_count = cols.empty() ? 0 : static_cast<int64_t>(cols[0].size());
    for (size_t ci = 0; ci < ncols; ++ci)
    {
        out.columns.emplace(tdef.columns[ci].name, std::move(cols[ci]));
    }
    return true;
}

/// Split a .sql workload file into individual statements on ';', dropping
/// line comments (--...) and blank statements.
std::vector<std::string> read_workload(const std::string& path)
{
    std::ifstream in(path);
    if (!in)
    {
        std::cerr << "privdex_advisor: cannot open workload file " << path << "\n";
        std::exit(EXIT_FAILURE);
    }
    std::string all;
    std::string line;
    while (std::getline(in, line))
    {
        const auto pos = line.find("--");
        if (pos != std::string::npos) line = line.substr(0, pos);
        all += line;
        all += '\n';
    }

    std::vector<std::string> stmts;
    std::string cur;
    for (char ch : all)
    {
        if (ch == ';')
        {
            stmts.push_back(cur);
            cur.clear();
        }
        else
        {
            cur.push_back(ch);
        }
    }
    if (!cur.empty()) stmts.push_back(cur);

    std::vector<std::string> out;
    for (auto& s : stmts)
    {
        bool blank = true;
        for (char ch : s)
        {
            if (!std::isspace(static_cast<unsigned char>(ch)))
            {
                blank = false;
                break;
            }
        }
        if (!blank) out.push_back(s);
    }
    return out;
}

} // namespace

int main(int argc, char** argv)
{
    Options opt;
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--help")
        {
            std::cout << kUsage;
            return 0;
        }
        std::string seed_str;
        if (parse_flag(arg, "--schema", opt.schema_path)) continue;
        if (parse_flag(arg, "--input", opt.input_root)) continue;
        if (parse_flag(arg, "--workload", opt.workload_path)) continue;
        if (parse_flag(arg, "--params", opt.params_path)) continue;
        if (parse_flag(arg, "--output", opt.output_path)) continue;
        if (parse_flag(arg, "--insecure_seeded_rng", seed_str)
            || parse_flag(arg, "--seed", seed_str))
        {
            opt.has_seed = true;
            opt.seed = std::strtoull(seed_str.c_str(), nullptr, 10);
            continue;
        }
        if (arg == "--debug-gains")
        {
            opt.debug_gains = true;
            continue;
        }
        if (arg == "--report-cost")
        {
            opt.report_cost = true;
            continue;
        }
        if (arg == "--report-round-gaps")
        {
            opt.report_round_gaps = true;
            continue;
        }
        if (arg == "--route-check")
        {
            opt.route_check = true;
            continue;
        }
        std::string fuzz_str;
        if (parse_flag(arg, "--lowering-fuzz", fuzz_str))
        {
            opt.lowering_fuzz = std::strtoll(fuzz_str.c_str(), nullptr, 10);
            if (opt.lowering_fuzz <= 0)
            {
                std::cerr << "privdex_advisor: --lowering-fuzz needs a positive trial count, got '"
                          << fuzz_str << "'\n";
                return 2;
            }
            continue;
        }
        std::string threads_str;
        if (parse_flag(arg, "--threads", threads_str))
        {
            // What-if scoring threads (delta_bound shapes + per-round gains).
            // Pure wall-clock knob: results are bit-identical at any count.
            set_advisor_threads(static_cast<int>(
                std::strtol(threads_str.c_str(), nullptr, 10)));
            continue;
        }
        if (parse_flag(arg, "--trace-candidate", opt.trace_candidate)) continue;
        if (parse_flag(arg, "--price-design", opt.price_design_path)) continue;
        std::string audit_path;
        if (parse_flag(arg, "--round-delta-audit", audit_path))
        {
            opt.round_delta_audit.push_back(audit_path);
            continue;
        }
        std::string dep_str;
        if (parse_flag(arg, "--round-delta-dep", dep_str))
        {
            // from_chars, not strtod: strtod also takes hex floats ("0x10" = 16),
            // and a silently misread Delta_dep would mis-grade every prefix.
            const char* end = dep_str.data() + dep_str.size();
            const auto [ptr, ec] = std::from_chars(dep_str.data(), end, opt.round_delta_dep);
            if (dep_str.empty() || ec != std::errc() || ptr != end
                || !std::isfinite(opt.round_delta_dep) || opt.round_delta_dep <= 0.0)
            {
                std::cerr << "privdex_advisor: --round-delta-dep needs a finite decimal > 0, got '"
                          << dep_str << "'\n";
                return 2;
            }
            opt.has_round_delta_dep = true;
            continue;
        }
        std::cerr << "privdex_advisor: unknown argument '" << arg << "'\n" << kUsage;
        return 2;
    }

    // The what-if prices every hilbert / lex_composite probe through the
    // lowering's scan planner, which reads PRIVDEX_SCAN_PLANNER. The advisor always
    // uses the default planner, snap, so another value is refused.
    if (const char* scan_env = std::getenv("PRIVDEX_SCAN_PLANNER");
        scan_env != nullptr && scan_env[0] != '\0' && std::string(scan_env) != "snap")
    {
        std::cerr << "privdex_advisor: PRIVDEX_SCAN_PLANNER='" << scan_env
                  << "'; the advisor prices with the default scan planner (snap) only,"
                     " unset it\n";
        return 2;
    }

    const bool round_audit = !opt.round_delta_audit.empty();
    if (!round_audit && opt.has_round_delta_dep)
    {
        std::cerr << "privdex_advisor: --round-delta-dep needs --round-delta-audit\n";
        return 2;
    }
    if (round_audit)
    {
        // The audit runs no selection and prices no external design; every
        // flag below belongs to one of those, so it is rejected, not ignored.
        if (!opt.price_design_path.empty() || opt.debug_gains || !opt.trace_candidate.empty()
            || opt.report_round_gaps || opt.report_cost || opt.route_check)
        {
            std::cerr << "privdex_advisor: --round-delta-audit cannot be combined with "
                         "--price-design, --debug-gains, --trace-candidate, "
                         "--report-round-gaps, --report-cost or --route-check\n";
            return 2;
        }
        if (opt.lowering_fuzz == 0 && !opt.has_round_delta_dep)
        {
            std::cerr << "privdex_advisor: --round-delta-audit needs --round-delta-dep (the "
                         "gain_sensitivity_exact that PRIVDEX_DELTA_ONLY=1 prints)\n";
            return 2;
        }
        // The neighbour test compares no prefix with Delta_dep (it returns before
        // the audit's pass/fail), so a threshold given there would be ignored.
        if (opt.lowering_fuzz > 0 && opt.has_round_delta_dep)
        {
            std::cerr << "privdex_advisor: --round-delta-dep is not used by --lowering-fuzz (it "
                         "checks publicness and lowering only); run the audit and the fuzz as "
                         "two invocations\n";
            return 2;
        }
        if (opt.has_seed && opt.lowering_fuzz == 0)
        {
            std::cerr << "privdex_advisor: note: --seed has no effect under "
                         "--round-delta-audit (no Report-Noisy-Max is run)\n";
        }
    }

    if (!opt.price_design_path.empty())
    {
        // Both diagnostics score SELECTION candidates; --price-design enumerates
        // none, so the combination has nothing to report and is rejected rather
        // than silently ignored.
        if (opt.debug_gains || !opt.trace_candidate.empty())
        {
            std::cerr << "privdex_advisor: --price-design cannot be combined "
                         "with --debug-gains or --trace-candidate (those score "
                         "selection candidates; --price-design runs no "
                         "selection)\n";
            return 2;
        }
        if (opt.has_seed)
        {
            std::cerr << "privdex_advisor: note: --seed has no effect under "
                         "--price-design (pricing is deterministic; no "
                         "Report-Noisy-Max is run)\n";
        }
    }

    // Without --params, use the default parameter file.
    if (opt.params_path.empty())
    {
        opt.params_path = kDefaultParamsPath;
        std::cerr << "privdex_advisor: --params not given; using default '"
                  << opt.params_path << "'\n";
    }

    AdvisorParams params;
    std::string err;
    if (!parse_advisor_params(opt.params_path, params, err))
    {
        std::cerr << "privdex_advisor: params error: " << err << "\n";
        return 1;
    }

    if (opt.schema_path.empty() || opt.input_root.empty() || opt.workload_path.empty()
        || opt.output_path.empty())
    {
        std::cerr << kUsage;
        return 2;
    }

    SchemaConfig schema_cfg;
    if (!parse_schema_config(opt.schema_path, schema_cfg, err))
    {
        std::cerr << "privdex_advisor: schema error: " << err << "\n";
        return 1;
    }

    // Load plaintext, build the public schema view + private statistics, and
    // register tables with the SQL frontend so the workload can be bound.
    DataStats stats;
    SchemaView view;
    SqlFrontend& frontend = SqlFrontend::instance();
    const fs::path root(opt.input_root);
    for (const auto& tdef : schema_cfg.tables)
    {
        DataStats::Table table;
        std::vector<std::vector<std::string>> dict_entries;
        if (!load_table(root, schema_cfg, tdef, table, dict_entries, err))
        {
            std::cerr << "privdex_advisor: load error: " << err << "\n";
            return 1;
        }

        TableSchema ts;
        ts.name = tdef.name;
        ts.role = tdef.role;
        ts.row_count = table.row_count;
        std::vector<std::pair<std::string, std::string>> reg_cols;
        for (size_t col_i = 0; col_i < tdef.columns.size(); ++col_i)
        {
            const auto& cdef = tdef.columns[col_i];
            ColumnInfo ci;
            ci.name = cdef.name;
            // String columns are categorical: only a declared vocabulary makes
            // one indexable. Numerics are ordered.
            ci.is_ordered = (cdef.type != "string");
            ci.is_string = (cdef.type == "string");
            ci.is_primary_key = cdef.is_primary_key;
            ci.bit_width = (cdef.type == "int64") ? 64 : 32;
            ci.dictionary_entries = std::move(dict_entries[col_i]);
            // Physical parameters derived from the domain end up in the public
            // advisor.json. Deriving them from the observed min/max would make
            // the output depend on the private extremes, outside the DP
            // accounting, so ordered columns must declare a public domain.
            if (cdef.has_declared_domain())
            {
                ci.domain_min = cdef.domain_min;
                ci.domain_max = cdef.domain_max;
            }
            else if (ci.is_ordered)
            {
                std::cerr << "privdex_advisor: " << tdef.name << "." << cdef.name
                          << " is an ordered column with no declared domain; "
                             "declare domain_min/domain_max in the schema "
                             "(deriving index parameters from the observed "
                             "min/max would leak the private extremes)\n";
                return 1;
            }
            else if (cdef.has_declared_vocabulary())
            {
                // Categorical column with a public vocabulary: surrogates are
                // lexical ranks over the declared set, so [0, |vocab|] is a
                // public prior fit to publish as index geometry. This is what
                // makes the column indexable (equality -> point window).
                ci.has_vocabulary = true;
                ci.domain_min = 0;
                ci.domain_max = static_cast<int64_t>(cdef.vocabulary.size());
            }
            else
            {
                // String column without a vocabulary: load_table reads it as
                // all zeros, so nothing here depends on its values.
                ci.domain_min = 0;
                ci.domain_max = 0;
            }
            ts.columns.push_back(std::move(ci));
            reg_cols.emplace_back(cdef.name, cdef.type);
        }
        view.tables.push_back(std::move(ts));
        frontend.register_table(tdef.name, reg_cols, tdef.role);
        stats.tables.emplace(tdef.name, std::move(table));
    }

    // Bind the workload (equal weights).
    const std::vector<std::string> sqls = read_workload(opt.workload_path);
    Workload workload;
    for (const auto& sql : sqls)
    {
        BoundQuery bound = frontend.bind(sql);
        if (!bound.valid)
        {
            std::cerr << "privdex_advisor: skipping unbindable query: " << bound.error
                      << "\n";
            continue;
        }
        workload.push_back(WorkloadQuery{std::move(bound), 0.0});
    }
    if (workload.empty())
    {
        std::cerr << "privdex_advisor: no bindable queries in workload\n";
        return 1;
    }
    const double w = 1.0 / static_cast<double>(workload.size());
    for (auto& wq : workload) wq.weight = w;

    // A string column without a declared vocabulary has no public encoding (its
    // surrogates in a snapshot follow the data), and load_table does not keep its
    // values, so it cannot be a predicate column or join key. This check reads
    // public inputs only and runs before any candidate, noise draw or what-if
    // exists. Projections and GROUP BY stay allowed.
    for (size_t qi = 0; qi < workload.size(); ++qi)
    {
        const std::string col = undeclared_vocabulary_column(workload[qi].bound, view);
        if (!col.empty())
        {
            std::cerr << "privdex_advisor: bound workload query " << qi + 1 << " uses " << col
                      << ", a string column without a declared vocabulary, as a predicate"
                         " column or join key; declare its \"vocabulary\" in "
                      << opt.schema_path << "\n";
            return 1;
        }
    }

    // Candidate generation (zero budget) + private selection (spends eps_sel).
    const std::vector<Candidate> candidates =
        generate_candidates(workload, view, params);
    if (!(params.families.idx1 && params.families.idx2 && params.families.idx6
          && !params.families.flat))
    {
        // Printed only when restricted; the default uses all three index kinds.
        std::cerr << "privdex_advisor: candidate.families restricts generation to"
                  << (params.families.idx1 ? " idx1" : "")
                  << (params.families.idx2 ? " idx2" : "")
                  << (params.families.idx6 ? " idx6" : "")
                  << (params.families.flat ? " flat" : "") << "\n";
    }
    if (candidates.empty())
    {
        std::cerr << "privdex_advisor: no candidates generated; writing empty config\n";
    }

    if (opt.has_seed) privdex::dp::seed_dp_sampler(opt.seed);

    WhatIf whatif(workload, view, stats, params);

    // --price-design: price a design chosen outside the advisor (dp_range_tree,
    // hilbert and lex_composite entries) on the advisor's own metric.
    // No candidates are enumerated and no noise is drawn. The printed costs are
    // computed from the plaintext without noise: owner-side output, not for
    // release. Join phantoms stay off: they are a greedy-bootstrap device for
    // gain(), and estimate_cost does not use them.
    if (!opt.price_design_path.empty())
    {
        IndexAdvisorConfig given;
        if (!parse_index_advisor_config(opt.price_design_path, given, err))
        {
            std::cerr << "privdex_advisor: --price-design: " << err << "\n";
            return 1;
        }
        std::vector<Candidate> design_cands;
        if (!candidates_from_config(given, view, design_cands, err))
        {
            std::cerr << "privdex_advisor: --price-design '"
                      << opt.price_design_path << "': " << err << "\n";
            return 1;
        }

        Design design;
        for (const Candidate& c : design_cands) design[c.table] = &c;
        const double cost_empty = whatif.baseline_workload_cost();
        const double cost_selected = whatif.estimate_cost(design);
        const double rcr = cost_empty > 0.0
            ? (cost_empty - cost_selected) / cost_empty * 100.0
            : 0.0;
        // Same shape as --report-cost, so one parser reads either mode.
        std::cerr << "privdex_advisor: cost_empty=" << cost_empty
                  << " cost_selected=" << cost_selected << " rcr=" << rcr
                  << "%\n";

        // Re-emit the priced design with the physical parameters it was priced
        // on, so this mode leaves the same kind of file as a selection run.
        IndexAdvisorConfig out_config;
        if (!emit_config(design_cands, view, params, out_config, err))
        {
            std::cerr << "privdex_advisor: emit error: " << err << "\n";
            return 1;
        }
        if (!write_config(out_config, opt.output_path, err))
        {
            std::cerr << "privdex_advisor: " << err << "\n";
            return 1;
        }
        std::cerr << "privdex_advisor: priced design queries=" << workload.size()
                  << " indexes=" << design_cands.size() << " -> "
                  << opt.output_path << "\n";
        return 0;
    }

    // A bucket join needs an index on both sides. Phantom pricing gives the first
    // side of a pair its value, so that a later round can add the second.
    whatif.enable_join_phantoms(candidates);

    // Inputs of the per-round sensitivity audit: map every given design back
    // to this run's candidates (file order = round order) and rebuild its round
    // prefixes. A file must re-emit byte for byte from those candidates under
    // these params, which proves the geometry it was written with. Equal
    // prefixes are priced once, since Delta_r depends on S only as a set.
    struct AuditFile
    {
        std::string path;
        std::vector<const Candidate*> order;
        std::vector<size_t> inputs; // distinct-prefix index of each round
        double cost_final = 0.0;
    };
    std::vector<AuditFile> audit_files;
    std::vector<RoundDeltaInput> audit_inputs;
    std::vector<std::string> audit_ids;
    std::map<std::string, size_t> audit_by_table;
    if (round_audit)
    {
        for (const Candidate& c : candidates) ++audit_by_table[c.table];
        const size_t r_rounds = audit_by_table.size();
        std::map<Design, size_t> prefix_index;
        std::map<int, size_t> per_round;
        for (const std::string& path : opt.round_delta_audit)
        {
            const std::string where = "privdex_advisor: --round-delta-audit '" + path + "': ";
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                std::cerr << where << "cannot open\n";
                return 1;
            }
            const std::string bytes((std::istreambuf_iterator<char>(in)),
                                    std::istreambuf_iterator<char>());
            IndexAdvisorConfig given;
            if (!parse_index_advisor_config(path, given, err))
            {
                std::cerr << where << err << "\n";
                return 1;
            }
            AuditFile file;
            file.path = path;
            if (!selection_order_from_config(given, candidates, file.order, err))
            {
                std::cerr << where << err << "\n";
                return 1;
            }
            if (file.order.size() != r_rounds)
            {
                std::cerr << where << "holds " << file.order.size()
                          << " indexes; a selection run over these candidates fills R = "
                          << r_rounds << " tables\n";
                return 1;
            }
            std::vector<Candidate> chosen;
            for (const Candidate* c : file.order) chosen.push_back(*c);
            IndexAdvisorConfig reemitted;
            if (!emit_config(chosen, view, params, reemitted, err))
            {
                std::cerr << where << "emit error: " << err << "\n";
                return 1;
            }
            if (serialize_config(reemitted) + "\n" != bytes)
            {
                size_t first = 0;
                while (first < given.entries.size() && first < reemitted.entries.size()
                       && serialize_config(IndexAdvisorConfig{{given.entries[first]}})
                              == serialize_config(IndexAdvisorConfig{{reemitted.entries[first]}}))
                {
                    ++first;
                }
                std::cerr << where << "does not re-emit byte for byte from this run's candidates "
                          << "and params (first difference: indexes[" << first
                          << "]); it was written with other params or geometry\n";
                return 1;
            }
            Design final_design;
            for (const Candidate* c : file.order) final_design[c->table] = c;
            file.cost_final = whatif.estimate_cost(final_design);
            for (RoundDeltaInput& round : realized_rounds(candidates, file.order))
            {
                const auto [it, inserted] = prefix_index.emplace(round.prefix, audit_inputs.size());
                if (inserted)
                {
                    audit_ids.push_back("r" + std::to_string(round.round) + "."
                                        + std::to_string(per_round[round.round]++));
                    audit_inputs.push_back(std::move(round));
                }
                file.inputs.push_back(it->second);
            }
            audit_files.push_back(std::move(file));
        }
        if (audit_inputs.empty())
        {
            std::cerr << "privdex_advisor: --round-delta-audit: the given designs hold no index\n";
            return 1;
        }
    }

    if (opt.route_check)
    {
        size_t checks = 0;
        const auto violations = whatif.route_violations(candidates, &checks);
        for (const auto& v : violations) std::cerr << "privdex_advisor: route_violation " << v << "\n";
        std::cerr << "privdex_advisor: route_check route="
                  << execution_route_name(params.execution_route) << " plans=" << checks
                  << " violations=" << violations.size() << "\n";
        return violations.empty() ? 0 : 3;
    }

    // Neighbour test: replace one value of one indexed column (inside its
    // declared domain), rebuild the what-if on that neighbour, and check that no
    // scored shape changes whether a query lowers. The base instance is fully
    // built first, so editing `stats` in place and restoring it afterwards never
    // changes what it prices.
    if (opt.lowering_fuzz > 0)
    {
        whatif.prewarm_auxiliaries(candidates);
        std::map<std::string, std::vector<std::string>> fuzz_columns;
        for (const Candidate& c : candidates)
        {
            const TableSchema* ts = view.find(c.table);
            for (const auto& a : c.attrs)
            {
                const ColumnInfo* ci = ts ? ts->find(a) : nullptr;
                auto& cols = fuzz_columns[c.table];
                if (ci != nullptr && ci->domain_known()
                    && std::find(cols.begin(), cols.end(), a) == cols.end())
                {
                    cols.push_back(a);
                }
            }
        }
        std::vector<std::string> fuzz_tables;
        for (const auto& [t, cols] : fuzz_columns)
        {
            if (!cols.empty() && stats.row_count(t) > 0) fuzz_tables.push_back(t);
        }
        if (fuzz_tables.empty())
        {
            std::cerr << "privdex_advisor: --lowering-fuzz: no candidate table with a declared domain\n";
            return 1;
        }
        std::mt19937_64 rng(opt.has_seed ? opt.seed : 0xF17u);
        int64_t total_flips = 0;
        size_t total_shapes = 0;
        // For the audited prefixes, Delta_r(S) must be a function of public
        // inputs: identical on every neighbour, and no neighbour may change
        // whether one of the designs behind it lowers. This side is priced once,
        // before the trials; every call runs sequentially (they share the pad
        // cache).
        std::vector<RoundDeltaResult> round_base;
        std::vector<RoundLoweringStats> base_lowering;
        size_t round_designs = 0;
        size_t round_checks = 0;
        size_t round_failures = 0;
        size_t round_mismatch = 0;
        size_t round_aux_missing_prefix = 0;
        int64_t round_delta_diffs = 0;
        int64_t round_flips = 0;
        if (round_audit)
        {
            // The audit API throws on malformed inputs or a broken invariant;
            // report it as a run error instead of std::terminate.
            try
            {
                round_base = whatif.round_delta_bound(audit_inputs);
                base_lowering = whatif.round_lowering_check(audit_inputs, nullptr);
            }
            catch (const std::exception& e)
            {
                std::cerr << "privdex_advisor: --round-delta-audit: " << e.what() << "\n";
                return 1;
            }
            for (const RoundDeltaResult& r : round_base)
            {
                round_aux_missing_prefix += r.aux_missing_prefix;
            }
            for (size_t k = 0; k < base_lowering.size(); ++k)
            {
                const RoundLoweringStats& s = base_lowering[k];
                round_designs += s.designs;
                round_checks += s.checks;
                round_failures += s.failures;
                round_mismatch += s.forced_mismatch + s.member_mismatch;
                for (const auto& m : s.mismatches)
                {
                    std::cerr << "privdex_advisor: round_lowering_mismatch prefix_id="
                              << audit_ids[k] << " " << m << "\n";
                }
            }
        }
        for (int64_t trial = 0; trial < opt.lowering_fuzz; ++trial)
        {
            const std::string& table = fuzz_tables[rng() % fuzz_tables.size()];
            const auto& cols = fuzz_columns[table];
            const std::string& column = cols[rng() % cols.size()];
            const ColumnInfo* ci = view.find(table)->find(column);
            auto& values = stats.tables.at(table).columns.at(column);
            const size_t row = static_cast<size_t>(rng() % values.size());
            const int64_t old_value = values[row];
            const auto span = static_cast<uint64_t>(ci->domain_max - ci->domain_min) + 1;
            int64_t new_value = ci->domain_min + static_cast<int64_t>(rng() % span);
            if (new_value == old_value && span > 1)
            {
                new_value = ci->domain_min + static_cast<int64_t>((rng() % (span - 1) + 1
                                                                   + (old_value - ci->domain_min))
                                                                  % span);
            }
            values[row] = new_value;
            size_t shapes = 0;
            std::vector<std::string> flips;
            std::vector<std::string> trial_round_flips;
            int64_t trial_round_diffs = 0;
            {
                WhatIf neighbor(workload, view, stats, params);
                neighbor.enable_join_phantoms(candidates);
                flips = whatif.lowering_flips(neighbor, candidates, table, &shapes);
                if (round_audit)
                {
                    std::vector<RoundDeltaResult> round_there;
                    std::vector<RoundLoweringStats> lowering_there;
                    try
                    {
                        round_there = neighbor.round_delta_bound(audit_inputs);
                        lowering_there = whatif.round_lowering_check(audit_inputs, &neighbor);
                    }
                    catch (const std::exception& e)
                    {
                        values[row] = old_value;
                        std::cerr << "privdex_advisor: --round-delta-audit (fuzz trial " << trial
                                  << "): " << e.what() << "\n";
                        return 1;
                    }
                    for (size_t k = 0; k < round_there.size(); ++k)
                    {
                        if (round_there[k] == round_base[k]) continue;
                        ++trial_round_diffs;
                        std::ostringstream d;
                        d << std::setprecision(17) << "round_delta prefix_id=" << audit_ids[k]
                          << " neighbour=" << round_there[k].delta << " base="
                          << round_base[k].delta << " jobs=" << round_there[k].jobs << "/"
                          << round_base[k].jobs;
                        trial_round_flips.push_back(d.str());
                    }
                    for (const auto& s : lowering_there)
                    {
                        trial_round_flips.insert(trial_round_flips.end(), s.flips.begin(),
                                                 s.flips.end());
                    }
                }
            }
            if (round_audit)
            {
                round_delta_diffs += trial_round_diffs;
                round_flips += static_cast<int64_t>(trial_round_flips.size()) - trial_round_diffs;
                std::cerr << "privdex_advisor: lowering_fuzz_round trial=" << trial
                          << " prefixes=" << audit_inputs.size()
                          << " delta_diffs=" << trial_round_diffs << " lowering_flips="
                          << static_cast<int64_t>(trial_round_flips.size()) - trial_round_diffs
                          << "\n";
                flips.insert(flips.end(), trial_round_flips.begin(), trial_round_flips.end());
            }
            values[row] = old_value;
            total_flips += static_cast<int64_t>(flips.size());
            total_shapes += shapes;
            std::cerr << "privdex_advisor: lowering_fuzz trial=" << trial << " table=" << table
                      << " column=" << column << " row=" << row << " old=" << old_value
                      << " new=" << new_value << " shapes=" << shapes
                      << " flips=" << flips.size() << "\n";
            for (const auto& f : flips) std::cerr << "privdex_advisor: lowering_flip " << f << "\n";
        }
        std::cerr << "privdex_advisor: lowering_fuzz trials=" << opt.lowering_fuzz
                  << " shapes=" << total_shapes << " flips=" << total_flips;
        if (round_audit)
        {
            std::cerr << " round_prefixes=" << audit_inputs.size()
                      << " round_delta_diffs=" << round_delta_diffs
                      << " round_designs=" << round_designs
                      << " round_lowering_checks=" << round_checks
                      << " round_lowering_failures=" << round_failures
                      << " round_lowering_mismatch=" << round_mismatch
                      << " round_lowering_flips=" << round_flips
                      << " round_aux_missing_prefix=" << round_aux_missing_prefix;
        }
        std::cerr << "\n";
        // A prefix member without an aux was never priced, so its Delta_r
        // comparison across neighbours is vacuous: that fails the fuzz too.
        return total_flips == 0 && round_mismatch == 0 && round_aux_missing_prefix == 0 ? 0 : 3;
    }

    // Per-round sensitivity audit: Delta_r(S) of every distinct realized prefix
    // against the given Delta_dep. If Delta_r(S) <= Delta_dep in every round, the
    // floor alone sets the noise of the run that selected the design, because the
    // selection below uses max(Delta_dep, Delta_r(S)). This mode reads
    // PRIVDEX_DELTA_EVAL, runs no selection and writes no design; --output
    // receives one tab-separated row per prefix.
    if (round_audit)
    {
        const auto t0 = std::chrono::steady_clock::now();
        const char* eval_env = std::getenv("PRIVDEX_DELTA_EVAL");
        // A malformed PRIVDEX_DELTA_EVAL, malformed inputs or a broken invariant
        // throw; report a run error and write no table.
        int64_t nonprobe_extra = 0;
        try
        {
            nonprobe_extra = WhatIf::round_nonprobe_extra(true);
        }
        catch (const std::exception& e)
        {
            std::cerr << "privdex_advisor: --round-delta-audit: " << e.what() << "\n";
            return 1;
        }
        std::string by_table;
        for (const auto& [t, n] : audit_by_table)
        {
            by_table += (by_table.empty() ? "" : ",") + t + ":" + std::to_string(n);
        }
        std::string privdex_env;
        for (char** e = environ; *e != nullptr; ++e)
        {
            if (std::string(*e).rfind("PRIVDEX_", 0) == 0)
            {
                privdex_env += (privdex_env.empty() ? "" : ",") + std::string(*e);
            }
        }
        std::error_code exe_ec;
        const fs::path exe = fs::read_symlink("/proc/self/exe", exe_ec);
        // Printed on stderr and as the table's leading '#' lines, so that a table
        // alone names its evaluation point and inputs.
        std::ostringstream prov;
        prov << std::setprecision(17) << "eval=" << (eval_env ? eval_env : "unset")
             << " top_others=" << nonprobe_extra << " files=" << audit_files.size()
             << " R=" << audit_by_table.size() << " candidates=" << candidates.size()
             << " by_table=" << by_table << " delta_dep=" << opt.round_delta_dep
             << " threads=" << advisor_threads() << " queries=" << workload.size()
             << " schema=" << opt.schema_path << " input=" << opt.input_root
             << " workload=" << opt.workload_path << " params=" << opt.params_path
             << " env=" << (privdex_env.empty() ? "-" : privdex_env)
             << " exe=" << (exe_ec ? std::string("?") : exe.string());
        std::ostringstream tsv;
        tsv << std::setprecision(17);
        std::cerr << "privdex_advisor: round_delta_audit_begin " << prov.str() << "\n";
        tsv << "# round_delta_audit " << prov.str() << "\n";
        for (const AuditFile& file : audit_files)
        {
            std::string order;
            for (const Candidate* c : file.order)
            {
                order += (order.empty() ? "" : ";") + audit_label(*c);
            }
            std::string ids;
            for (const size_t k : file.inputs)
            {
                ids += (ids.empty() ? "" : ",") + audit_ids[k];
            }
            std::ostringstream line;
            line << std::setprecision(17) << "round_delta_design file=" << file.path
                 << " order=" << order << " prefix_ids=" << ids
                 << " cost_final=" << file.cost_final;
            std::cerr << "privdex_advisor: " << line.str() << "\n";
            tsv << "# " << line.str() << "\n";
        }

        std::vector<RoundDeltaResult> results;
        std::vector<RoundLoweringStats> lowering;
        try
        {
            results = whatif.round_delta_bound(audit_inputs);
            lowering = whatif.round_lowering_check(audit_inputs, nullptr);
        }
        catch (const std::exception& e)
        {
            std::cerr << "privdex_advisor: --round-delta-audit: " << e.what() << "\n";
            return 1;
        }

        tsv << "prefix_id\tround\tprefix\tpool\tdesigns\tjobs\taux_missing_prefix\t"
               "aux_missing_pool\tdelta_r\targmax_table\tdelta_dep\tratio\tpass\t"
               "lowering_checks\tlowering_failures\tforced_mismatch\tmember_mismatch\t"
               "phantom_steps\texempt\teval\ttop_others\n";
        size_t fails = 0;
        size_t exempt_over = 0;
        size_t aux_missing_prefix = 0;
        size_t mismatch = 0;
        double max_ratio = 0.0;
        double max_ratio_r3 = -1.0;
        for (size_t k = 0; k < audit_inputs.size(); ++k)
        {
            const RoundDeltaInput& in = audit_inputs[k];
            const RoundDeltaResult& r = results[k];
            const RoundLoweringStats& low = lowering[k];
            const double ratio = r.delta / opt.round_delta_dep;
            const bool pass = r.delta <= opt.round_delta_dep;
            // A round with one remaining candidate selects it whatever the noise,
            // so it reveals nothing and cannot fail.
            const bool exempt = in.pool.size() == 1;
            fails += pass || exempt ? 0 : 1;
            exempt_over += !pass && exempt ? 1 : 0;
            aux_missing_prefix += r.aux_missing_prefix;
            mismatch += low.forced_mismatch + low.member_mismatch;
            max_ratio = std::max(max_ratio, ratio);
            if (in.round >= 3) max_ratio_r3 = std::max(max_ratio_r3, ratio);
            const std::string prefix = audit_prefix_label(in.prefix);
            std::cerr << "privdex_advisor: round_delta round=" << in.round
                      << " prefix_id=" << audit_ids[k] << " prefix=" << prefix
                      << " pool=" << in.pool.size() << " designs=" << r.designs
                      << " jobs=" << r.jobs << " aux_missing_prefix=" << r.aux_missing_prefix
                      << " aux_missing_pool=" << r.aux_missing_pool
                      << " phantom_steps=" << r.phantom_steps << " delta_r=" << r.delta
                      << " argmax_table=" << (r.argmax_table.empty() ? "-" : r.argmax_table)
                      << " delta_dep=" << opt.round_delta_dep << " ratio=" << ratio
                      << " pass=" << (pass ? 1 : 0) << " exempt=" << (exempt ? 1 : 0) << "\n";
            for (const auto& [table, d] : r.delta_by_table)
            {
                std::cerr << "privdex_advisor: round_delta_table prefix_id=" << audit_ids[k]
                          << " table=" << table << " delta_t=" << d << "\n";
            }
            std::cerr << "privdex_advisor: round_lowering prefix_id=" << audit_ids[k]
                      << " designs=" << low.designs << " checks=" << low.checks
                      << " failures=" << low.failures << " forced_checks=" << low.forced_checks
                      << " forced_mismatch=" << low.forced_mismatch
                      << " member_mismatch=" << low.member_mismatch << "\n";
            for (const auto& m : low.mismatches)
            {
                std::cerr << "privdex_advisor: round_lowering_mismatch prefix_id=" << audit_ids[k]
                          << " " << m << "\n";
            }
            tsv << audit_ids[k] << "\t" << in.round << "\t" << prefix << "\t" << in.pool.size()
                << "\t" << r.designs << "\t" << r.jobs << "\t" << r.aux_missing_prefix << "\t"
                << r.aux_missing_pool << "\t" << r.delta << "\t"
                << (r.argmax_table.empty() ? "-" : r.argmax_table) << "\t" << opt.round_delta_dep
                << "\t" << ratio << "\t" << (pass ? 1 : 0) << "\t" << low.checks << "\t"
                << low.failures << "\t" << low.forced_mismatch << "\t" << low.member_mismatch
                << "\t" << r.phantom_steps << "\t" << (exempt ? 1 : 0) << "\t"
                << (eval_env ? eval_env : "unset") << "\t" << nonprobe_extra << "\n";
        }
        const double wall =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::cerr << "privdex_advisor: round_delta_audit_end prefixes=" << audit_inputs.size()
                  << " fails=" << fails << " exempt_over_dep=" << exempt_over
                  << " max_ratio_r_ge_3=";
        if (max_ratio_r3 < 0.0) std::cerr << "none";
        else std::cerr << max_ratio_r3;
        std::cerr << " max_ratio=" << max_ratio << " aux_missing_prefix=" << aux_missing_prefix
                  << " lowering_mismatch=" << mismatch << " wall_s=" << wall << "\n";
        // close() before the check: a failed final flush (full disk, quota) must
        // not leave a truncated table behind a success code.
        std::ofstream out(opt.output_path);
        out << tsv.str();
        out.close();
        if (!out)
        {
            std::cerr << "privdex_advisor: cannot write the audit TSV to '" << opt.output_path
                      << "'\n";
            return 1;
        }
        return fails == 0 && aux_missing_prefix == 0 && mismatch == 0 ? 0 : 3;
    }

    if (!opt.trace_candidate.empty())
    {
        setenv("PRIVDEX_WHATIF_TRACE", "1", 1);
        const Design empty;
        for (const Candidate& c : candidates)
        {
            if (c.attrs.empty()
                || opt.trace_candidate != c.table + "." + c.attrs.front())
            {
                continue;
            }
            std::cerr << "[trace] candidate " << c.table << "("
                      << c.attrs.front() << ",...) attrs=" << c.attrs.size()
                      << "\n";
            std::cerr << "[trace] gain = " << whatif.gain(c, empty) << "\n";
        }
        return 0;
    }

    if (opt.debug_gains)
    {
        std::cerr << "what-if gains under the empty design (clip_bound="
                  << params.clip_bound << "):\n";
        const Design empty;
        for (const Candidate& c : candidates)
        {
            std::string attrs;
            for (const auto& a : c.attrs)
            {
                if (!attrs.empty()) attrs += ",";
                attrs += a;
            }
            const char* tag = c.is_idx1()   ? "IDX1"
                              : c.is_idx6() ? "IDX3"
                              : c.is_flat() ? "FLAT"
                                            : "IDX2";
            std::cerr << "  " << tag << " " << c.table << "(" << attrs
                      << ") gain=" << whatif.gain(c, empty) << "\n";
        }
    }

    // Clip bound: explicit override from the config, or twice the workload cost
    // without indexes, a public quantity. That cost bounds every realizable gain
    // (gain <= C(S) <= C(empty), since the planner switches plans only when
    // strictly cheaper), so no real score is clipped and the bound follows the
    // workload and its scale.
    const double derived_clip = 2.0 * whatif.baseline_workload_cost();
    const double clip_bound =
        params.clip_bound > 0.0 ? params.clip_bound : derived_clip;

    // Delta_dep, the floor of every round's sensitivity: the per-neighbour bound
    // times the safety margin. Each round then takes max(Delta_dep, Delta_r(S)).
    // A non-positive bound means no plan reads an index window; fall back to the
    // clip bound, which is a valid (range) sensitivity for any pair of databases.
    // A positive gain_sensitivity_override is an experiment-only fixed scale: it is
    // used as every round's sensitivity, and neither bound is computed.
    const bool sens_override = params.gain_sensitivity_override > 0.0;
    double delta_hat = 0.0;
    if (!sens_override)
    {
        try
        {
            delta_hat = whatif.delta_bound(candidates);
        }
        catch (const std::exception& e)
        {
            std::cerr << "privdex_advisor: delta_bound failed: " << e.what() << "\n";
            return 1;
        }
    }
    const double gain_sensitivity = sens_override
        ? params.gain_sensitivity_override
        : (delta_hat > 0.0 ? params.sensitivity_margin * delta_hat
                           : clip_bound);
    std::cerr << "privdex_advisor: delta_bound=" << delta_hat
              << " margin=" << params.sensitivity_margin
              << " gain_sensitivity=" << gain_sensitivity
              << (sens_override ? " (config override)" : "")
              << " clip_bound=" << clip_bound
              << (params.clip_bound > 0.0 ? " (config override)"
                                          : " (derived = 2x baseline cost)")
              << "\n";
    // Print the bound alone (typically with PRIVDEX_DELTA_EVAL set) and stop. Do
    // not feed the exact value back as gain_sensitivity_override: that switches to
    // the experiment-only fixed scale, which is not the released mechanism.
    if (std::getenv("PRIVDEX_DELTA_ONLY") != nullptr)
    {
        std::cerr << std::setprecision(17) << "privdex_advisor: delta_bound_exact=" << delta_hat
                  << " gain_sensitivity_exact=" << gain_sensitivity << "\n";
        return 0;
    }

    SelectionConfig sel_cfg;
    sel_cfg.eps_sel = params.eps_sel;
    sel_cfg.clip_bound = clip_bound;
    sel_cfg.gain_sensitivity = gain_sensitivity;
    sel_cfg.report_round_gaps = opt.report_round_gaps;
    sel_cfg.fixed_scale = sens_override;
    std::cerr << "privdex_advisor: mechanism="
              << (sens_override ? "fixed_scale (experiment-only)"
                                : "per-round scale 2 max(floor, Delta_r(S)) / eps_r")
              << "\n";
    // Delta_r(S), independent of PRIVDEX_DELTA_EVAL; called once per round on
    // this thread, after the round's gains and before its noise draws.
    RoundDeltaFn round_delta;
    if (!sens_override)
    {
        round_delta = [&whatif](const Design& prefix, const std::vector<const Candidate*>& pool)
        {
            return whatif.selection_round_delta(prefix, pool);
        };
    }
    const GainFn gain = [&whatif](const Candidate& c, const Design& d)
    {
        return whatif.gain(c, d);
    };
    const GainBatchFn gain_batch =
        [&whatif](const std::vector<const Candidate*>& xs, const Design& d)
    {
        return whatif.gains(xs, d);
    };
    std::vector<Candidate> selected;
    try
    {
        selected = run_private_selection(candidates, sel_cfg, gain, round_delta, gain_batch);
    }
    catch (const std::exception& e)
    {
        // No design is written: a run that cannot compute its own per-round
        // bound must not fall back to a fixed scale.
        std::cerr << "privdex_advisor: selection failed: " << e.what() << "\n";
        return 1;
    }

    if (opt.report_cost)
    {
        Design final_design;
        for (const Candidate& c : selected) final_design[c.table] = &c;
        const double cost_empty = whatif.baseline_workload_cost();
        const double cost_selected = whatif.estimate_cost(final_design);
        const double rcr = cost_empty > 0.0
            ? (cost_empty - cost_selected) / cost_empty * 100.0
            : 0.0;
        std::cerr << "privdex_advisor: cost_empty=" << cost_empty
                  << " cost_selected=" << cost_selected << " rcr=" << rcr
                  << "%\n";
    }

    IndexAdvisorConfig out_config;
    if (!emit_config(selected, view, params, out_config, err))
    {
        std::cerr << "privdex_advisor: emit error: " << err << "\n";
        return 1;
    }
    if (!write_config(out_config, opt.output_path, err))
    {
        std::cerr << "privdex_advisor: " << err << "\n";
        return 1;
    }

    std::cerr << "privdex_advisor: queries=" << workload.size()
              << " candidates=" << candidates.size()
              << " selected=" << selected.size() << " -> " << opt.output_path
              << "\n";
    return 0;
}
