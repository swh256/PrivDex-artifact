// privdex_mksnapshot
//
// Owner-side snapshot generator. Reads a schema config (schema.json) and raw
// delimited text files, secret-shares every column between the two servers and
// writes:
//
//   <output>/
//     manifest.json
//     server0/<relation>/<column>.bin
//     server1/<relation>/<column>.bin
//
// Contract:
//   - String columns are encoded as 32-bit integer surrogates (0 = null): by
//     lexical rank when the schema declares a vocabulary, otherwise in
//     first-seen order.
//   - Numeric columns are parsed strictly; an unparseable value aborts the
//     run with a line-and-field diagnostic instead of silently becoming 0.
//   - XOR bool shares are produced locally with the same math as parsec's
//     Secrets::boolShare, so the owner needs one ordinary process and no MPI.
//     The masks come from OpenSSL's CSPRNG by default. --insecure_seeded_rng
//     (alias --seed) draws them from std::mt19937_64(seed) instead, which
//     makes the output byte-reproducible for benchmarks.
//
// Private indexes are added afterwards by privdex_mkindex; this tool writes
// base tables only.
//
// Usage:
//   privdex_mksnapshot --schema=<schema.json>
//                       --input=<data_root>
//                       --output=<snapshot_dir>
//                       [--insecure_seeded_rng=<u64> | --seed=<u64>]

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "privdex/catalog/catalog.h"
#include "privdex/dp/rng.h"
#include "privdex/snapshot/manifest.h"
#include "privdex/snapshot/schema_config.h"

using privdex::ColumnManifest;
using privdex::kManifestVersion;
using privdex::SchemaConfig;
using privdex::ShareDomain;
using privdex::SnapshotManifest;
using privdex::StringEncoding;
using privdex::StringEncodingKind;
using privdex::TableManifest;

namespace
{

/// Parsed CLI options. Unlike `privdex_mkfixture` (a test-fixture tool with a
/// fixed seed), share masks are secure unless a seed is passed explicitly.
struct Options
{
    std::string schema_path;
    std::string input_root;
    std::string output_root;
    /// Set only by --insecure_seeded_rng / --seed.
    std::optional<uint64_t> seed;
};

bool parse_flag(const std::string& arg,
                const std::string& name,
                std::string& value)
{
    const std::string prefix = "--" + name + "=";
    if (arg.rfind(prefix, 0) == 0)
    {
        value = arg.substr(prefix.size());
        return true;
    }
    return false;
}

bool parse_options(int argc, char** argv, Options& opts, std::string& err)
{
    for (int i = 1; i < argc; ++i)
    {
        std::string a = argv[i];
        std::string v;
        if (parse_flag(a, "schema", v)) { opts.schema_path = v; continue; }
        if (parse_flag(a, "input", v))  { opts.input_root = v; continue; }
        if (parse_flag(a, "output", v)) { opts.output_root = v; continue; }
        if (parse_flag(a, "insecure_seeded_rng", v) || parse_flag(a, "seed", v))
        {
            try { opts.seed = std::stoull(v, nullptr, 0); }
            catch (...) { err = "invalid seed value in " + a; return false; }
            continue;
        }
        err = "unknown argument: " + a;
        return false;
    }

    if (opts.schema_path.empty() || opts.input_root.empty()
        || opts.output_root.empty())
    {
        err = "missing required flag (--schema, --input, --output)";
        return false;
    }
    return true;
}

void print_usage(std::ostream& out)
{
    out << "usage: privdex_mksnapshot --schema=<schema.json>"
           " --input=<data_root> --output=<snapshot_dir>"
           " [--insecure_seeded_rng=<u64> | --seed=<u64>]\n";
}

/// Split "a|b|c|" into ["a","b","c"]. Any trailing delimiter is discarded so
/// column counts line up with delimited benchmark files that end each row with
/// the separator.
std::vector<std::string> split_delimited(const std::string& line, char delim)
{
    std::vector<std::string> fields;
    std::string cur;
    for (char ch : line)
    {
        if (ch == delim) { fields.push_back(std::move(cur)); cur.clear(); }
        else             { cur.push_back(ch); }
    }
    if (!cur.empty()) fields.push_back(std::move(cur));
    return fields;
}

/// Dictionary encoder. 0 is reserved for the null/empty sentinel so
/// downstream equality filters can spot missing values without a second
/// share domain. Two modes:
///   - no declared vocabulary: ids in order of first appearance.
///   - declared vocabulary: ids preloaded as lexical rank + 1 over the
///     schema-declared public vocabulary (data-independent, dict_sorted);
///     a data value outside the vocabulary is a hard error, mirroring the
///     declared-domain convention for ordered columns.
struct StringDict
{
    std::unordered_map<std::string, int64_t> encode;
    int64_t next_id = 1;
    bool declared = false;

    /// Preload the (already lexically sorted -- schema_config sorts and
    /// dedups) declared vocabulary: surrogate = rank + 1.
    void preload(const std::vector<std::string>& vocabulary)
    {
        declared = true;
        for (const auto& v : vocabulary)
        {
            encode[v] = next_id++;
        }
    }

    /// Returns -1 when the value is absent under declared mode.
    int64_t get_or_add(const std::string& val)
    {
        if (val.empty()) return 0;
        auto it = encode.find(val);
        if (it != encode.end()) return it->second;
        if (declared) return -1;
        int64_t id = next_id++;
        encode[val] = id;
        return id;
    }
};

int bit_width_for_type(const std::string& type)
{
    if (type == "int64") return 64;
    if (type == "int32") return 32;
    if (type == "string") return 32;  // surrogate-key width
    return 32;
}

bool all_values_unique(const std::vector<int64_t>& values)
{
    std::unordered_set<int64_t> seen;
    seen.reserve(values.size());
    for (int64_t v : values)
    {
        if (!seen.insert(v).second)
        {
            return false;
        }
    }
    return !values.empty();
}

int64_t mask_to_width(int64_t v, int bit_width)
{
    if (bit_width >= 64) return v;
    const uint64_t mask = (1ULL << bit_width) - 1ULL;
    return static_cast<int64_t>(static_cast<uint64_t>(v) & mask);
}

/// Produce XOR bool shares (s0, s1) of `v` at `bit_width`, as parsec's
/// Secrets::boolShare does.
void make_bool_shares(int64_t v, int bit_width, privdex::dp::ShareRng& rng,
                      int64_t& s0, int64_t& s1)
{
    const uint64_t mask = (bit_width >= 64) ? ~uint64_t{0}
                                            : ((1ULL << bit_width) - 1ULL);
    const uint64_t r = rng() & mask;
    const uint64_t vm = static_cast<uint64_t>(v) & mask;
    s0 = static_cast<int64_t>(r);
    s1 = static_cast<int64_t>(r ^ vm);
}

/// Write one UTF-8 line per dictionary entry. Line N (0-based) carries the
/// plaintext for surrogate id (N+1); id 0 is the implicit null/empty and is
/// NOT written. Caller must avoid feeding plaintexts containing '\n' so the
/// single-line format stays safe and human-diffable.
bool write_dictionary_file(const std::filesystem::path& path,
                           const std::vector<std::string>& entries,
                           std::string& error_out)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec)
    {
        error_out = "mkdir failed for " + path.parent_path().string()
                    + ": " + ec.message();
        return false;
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out.is_open())
    {
        error_out = "open failed: " + path.string();
        return false;
    }
    for (const auto& entry : entries)
    {
        if (entry.find('\n') != std::string::npos)
        {
            error_out = "dictionary entry contains newline (not supported): "
                        + path.string();
            return false;
        }
        out << entry << "\n";
    }
    if (!out.good())
    {
        error_out = "write failed: " + path.string();
        return false;
    }
    return true;
}

bool write_share_file(const std::filesystem::path& path,
                      const std::vector<int64_t>& vals,
                      std::string& error_out)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec)
    {
        error_out = "mkdir failed for " + path.parent_path().string()
                    + ": " + ec.message();
        return false;
    }

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out.is_open())
    {
        error_out = "open failed: " + path.string();
        return false;
    }
    if (!vals.empty())
    {
        out.write(reinterpret_cast<const char*>(vals.data()),
                  static_cast<std::streamsize>(vals.size() * sizeof(int64_t)));
    }
    if (!out.good())
    {
        error_out = "write failed: " + path.string();
        return false;
    }
    return true;
}

/// Dense plaintext representation of a table after parsing and encoding.
///
/// `string_dicts[ci]` is populated only when column `ci` has logical_type
/// "string". The inner vector lists plaintext entries in ascending surrogate
/// order, i.e. entries[i] corresponds to surrogate id (i+1). id 0 always
/// stands for the null/empty sentinel and is never materialized here.
struct PlaintextTable
{
    std::vector<std::vector<int64_t>> columns;     // column-major
    std::vector<std::vector<std::string>> string_dicts;
    int64_t row_count = 0;
};

bool ingest_table(const SchemaConfig::TableDef& tdef,
                  const SchemaConfig& config,
                  const std::filesystem::path& data_root,
                  PlaintextTable& out,
                  std::string& err)
{
    const size_t num_cols = tdef.columns.size();
    out.columns.assign(num_cols, {});
    out.string_dicts.assign(num_cols, {});
    std::vector<StringDict> dicts(num_cols);
    for (size_t ci = 0; ci < num_cols; ++ci)
    {
        if (tdef.columns[ci].has_declared_vocabulary())
        {
            dicts[ci].preload(tdef.columns[ci].vocabulary);
        }
    }

    const char delim = config.delimiter.empty() ? '|' : config.delimiter[0];

    const std::filesystem::path path = data_root / tdef.path;
    std::ifstream in(path);
    if (!in.is_open())
    {
        err = "[" + tdef.name + "] failed to open " + path.string();
        return false;
    }

    std::string line;
    int64_t line_no = 0;
    while (std::getline(in, line))
    {
        ++line_no;
        if (line.empty()) continue;
        if (line_no == 1 && config.has_header) continue;

        auto fields = split_delimited(line, delim);
        if (fields.size() < num_cols)
        {
            std::ostringstream os;
            os << "[" << tdef.name << "] " << path.string()
               << ":" << line_no << " expected " << num_cols
               << " fields, got " << fields.size();
            err = os.str();
            return false;
        }

        for (size_t ci = 0; ci < num_cols; ++ci)
        {
            const auto& ctype = tdef.columns[ci].type;
            int64_t val = 0;
            if (ctype == "string")
            {
                val = dicts[ci].get_or_add(fields[ci]);
                if (val < 0)
                {
                    std::ostringstream os;
                    os << "[" << tdef.name << "] " << path.string()
                       << ":" << line_no << " column '"
                       << tdef.columns[ci].name << "': value '"
                       << fields[ci] << "' is not in the declared "
                       << "vocabulary";
                    err = os.str();
                    return false;
                }
            }
            else
            {
                try
                {
                    size_t pos = 0;
                    val = std::stoll(fields[ci], &pos);
                    if (pos != fields[ci].size())
                    {
                        throw std::invalid_argument("trailing chars");
                    }
                }
                catch (const std::exception& e)
                {
                    std::ostringstream os;
                    os << "[" << tdef.name << "] " << path.string()
                       << ":" << line_no << " column '"
                       << tdef.columns[ci].name << "' ('" << fields[ci]
                       << "') does not parse as " << ctype << ": "
                       << e.what();
                    err = os.str();
                    return false;
                }
            }
            out.columns[ci].push_back(val);
        }
    }

    out.row_count = out.columns.empty()
                        ? 0
                        : static_cast<int64_t>(out.columns[0].size());

    // Lift each per-column StringDict into a dense plaintext list keyed by
    // surrogate id. id 0 is the null/empty sentinel and is never stored; the
    // remaining ids densely cover [1, next_id) because the encoder assigns
    // them sequentially on first-seen.
    for (size_t ci = 0; ci < num_cols; ++ci)
    {
        if (tdef.columns[ci].type != "string") continue;
        const auto& d = dicts[ci];
        std::vector<std::string> entries(
            static_cast<size_t>(d.next_id - 1));
        for (const auto& [text, id] : d.encode)
        {
            entries[static_cast<size_t>(id - 1)] = text;
        }
        out.string_dicts[ci] = std::move(entries);
    }

    return true;
}

/// Emit XOR shares for `plaintext` at the given bit width to
/// server0/<relation>/<col_name>.bin and server1/.../.
bool emit_column_shares(const std::filesystem::path& output_root,
                        const std::string& relation,
                        const std::string& col_name,
                        int bit_width,
                        const std::vector<int64_t>& plaintext,
                        privdex::dp::ShareRng& rng,
                        std::string& err)
{
    std::vector<int64_t> s0(plaintext.size());
    std::vector<int64_t> s1(plaintext.size());
    for (size_t i = 0; i < plaintext.size(); ++i)
    {
        const int64_t v = mask_to_width(plaintext[i], bit_width);
        make_bool_shares(v, bit_width, rng, s0[i], s1[i]);
    }

    const std::string p0 = privdex::share_file_path(
        output_root.string(), 0, relation, col_name);
    const std::string p1 = privdex::share_file_path(
        output_root.string(), 1, relation, col_name);
    if (!write_share_file(p0, s0, err)) return false;
    if (!write_share_file(p1, s1, err)) return false;
    return true;
}

} // anonymous namespace

int main(int argc, char** argv)
{
    const auto t_start = std::chrono::steady_clock::now();

    Options opts;
    std::string err;
    if (!parse_options(argc, argv, opts, err))
    {
        std::cerr << "mksnapshot: " << err << "\n";
        print_usage(std::cerr);
        return 2;
    }

    SchemaConfig config;
    if (!parse_schema_config(opts.schema_path, config, err))
    {
        std::cerr << "mksnapshot: " << err << "\n";
        return 1;
    }

    const std::filesystem::path input_root = opts.input_root;
    const std::filesystem::path output_root = opts.output_root;

    std::error_code ec;
    std::filesystem::create_directories(output_root, ec);
    if (ec)
    {
        std::cerr << "mksnapshot: failed to create output dir '"
                  << output_root << "': " << ec.message() << "\n";
        return 1;
    }

    if (opts.seed)
    {
        privdex::dp::enable_insecure_seeded_rng();
    }
    privdex::dp::ShareRng rng(opts.seed.value_or(0));

    SnapshotManifest manifest;
    manifest.version = kManifestVersion;
    manifest.benchmark = config.benchmark;
    manifest.generator = "privdex_mksnapshot";

    for (const auto& tdef : config.tables)
    {
        PlaintextTable plaintext;
        if (!ingest_table(tdef, config, input_root, plaintext, err))
        {
            std::cerr << "mksnapshot: " << err << "\n";
            return 1;
        }

        TableManifest tm;
        tm.name = tdef.name;
        tm.role = tdef.role.empty() ? std::string("dimension") : tdef.role;
        tm.row_count = plaintext.row_count;
        for (size_t ci = 0; ci < tdef.columns.size(); ++ci)
        {
            ColumnManifest cm;
            cm.name = tdef.columns[ci].name;
            cm.logical_type = tdef.columns[ci].type;
            cm.share_domain = ShareDomain::kBool;
            cm.bit_width = bit_width_for_type(tdef.columns[ci].type);
            cm.is_primary_key = tdef.columns[ci].is_primary_key
                || (tm.role == "dimension" && ci == 0
                    && all_values_unique(plaintext.columns[ci]));

            // The snapshot manifest's domain_min/max is the bin origin mkindex
            // uses when building a private index over this column. Deriving it
            // from the observed data would bake the private extremes into the
            // published index geometry, so ordered columns must declare a
            // public domain in the schema. A string column with a declared
            // vocabulary gets the public surrogate domain [0, |vocab|] below.
            // An undeclared string column is never indexed (the advisor and
            // mkindex refuse it); its range is the public bound [0, row count].
            // The dictionary itself stays with the gateway.
            const SchemaConfig::ColumnDef& cdef = tdef.columns[ci];
            if (cdef.has_declared_domain())
            {
                cm.domain_min = cdef.domain_min;
                cm.domain_max = cdef.domain_max;
            }
            else if (cdef.type != "string")
            {
                std::cerr << "mksnapshot: " << tdef.name << "." << cdef.name
                          << " is an ordered column with no declared domain; "
                             "declare domain_min/domain_max in the schema\n";
                return 1;
            }
            else if (cdef.has_declared_vocabulary())
            {
                // Declared-vocabulary column: the surrogate domain
                // [0, |vocab|] (0 = empty sentinel) is a public prior, so it
                // CAN serve as an index bin origin -- this is what makes
                // categorical equality indexable.
                cm.domain_min = 0;
                cm.domain_max = static_cast<int64_t>(cdef.vocabulary.size());
            }
            else
            {
                cm.domain_min = 0;
                cm.domain_max = plaintext.row_count;
            }

            // String columns ship a dictionary sidecar. First-seen order
            // does NOT preserve lexical ordering; a declared vocabulary is
            // encoded by lexical rank (dict_sorted), which both preserves
            // order and keeps the surrogates data-independent.
            if (tdef.columns[ci].type == "string")
            {
                const std::string dict_rel =
                    "dict/" + tdef.name + "/" + cm.name + ".txt";
                const bool sorted_vocab = cdef.has_declared_vocabulary();
                cm.encoding.kind = sorted_vocab
                    ? StringEncodingKind::kDictSorted
                    : StringEncodingKind::kDictFirstSeen;
                cm.encoding.preserves_lexical_order = sorted_vocab;
                cm.encoding.dictionary_path = dict_rel;

                const std::filesystem::path dict_abs = output_root / dict_rel;
                if (!write_dictionary_file(dict_abs,
                                           plaintext.string_dicts[ci],
                                           err))
                {
                    std::cerr << "mksnapshot: " << err << "\n";
                    return 1;
                }
            }

            tm.columns.push_back(cm);

            if (!emit_column_shares(output_root, tdef.name, cm.name,
                                    cm.bit_width, plaintext.columns[ci],
                                    rng, err))
            {
                std::cerr << "mksnapshot: " << err << "\n";
                return 1;
            }
        }

        manifest.tables.push_back(std::move(tm));
        std::cout << "  wrote table '" << tdef.name << "' ("
                  << plaintext.row_count << " rows, "
                  << tdef.columns.size() << " columns)\n";
    }

    if (!privdex::write_manifest(
            manifest, (output_root / "manifest.json").string(), err))
    {
        std::cerr << "mksnapshot: " << err << "\n";
        return 1;
    }

    const auto t_end = std::chrono::steady_clock::now();
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        t_end - t_start).count();

    // Compute total snapshot size on disk (shares + dictionaries + manifest).
    uint64_t snapshot_bytes = 0;
    std::error_code size_ec;
    for (const auto& entry :
         std::filesystem::recursive_directory_iterator(output_root, size_ec))
    {
        if (entry.is_regular_file(size_ec))
        {
            snapshot_bytes += entry.file_size(size_ec);
        }
    }

    // Compute total raw input size for expansion ratio.
    uint64_t raw_bytes = 0;
    for (const auto& tdef : config.tables)
    {
        raw_bytes += std::filesystem::file_size(input_root / tdef.path, size_ec);
    }

    std::cout << "wrote snapshot bundle to " << output_root << "\n";
    std::cout << "  tables: " << manifest.tables.size()
              << ", auxiliary: " << manifest.auxiliary.size() << "\n";
    std::cout << "  preprocessing time: " << elapsed_ms << " ms\n";
    std::cout << "  raw input size: " << raw_bytes << " bytes\n";
    std::cout << "  snapshot size: " << snapshot_bytes << " bytes\n";
    if (raw_bytes > 0)
    {
        double ratio = static_cast<double>(snapshot_bytes)
                       / static_cast<double>(raw_bytes);
        std::cout << "  expansion ratio: " << std::fixed
                  << std::setprecision(2) << ratio << "x\n";
    }
    return 0;
}
