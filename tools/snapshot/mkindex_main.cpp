// privdex_mkindex
//
// Offline private-index builder. Reads a snapshot written by
// privdex_mksnapshot and a JSON index config (written by privdex_advisor or by
// hand) and builds the requested private indexes as auxiliary relations of the
// snapshot. The base tables stay as they are.
//
// Usage:
//   privdex_mkindex --snapshot=<root> --config=<advisor.json>
//                    [--insecure_seeded_rng=<u64> | --seed=<u64>]
//                    [--dry-run]
//
// Index kinds and their names in the paper: dp_range_tree = IDX1,
// hilbert = IDX2, lex_composite = IDX3, special_index = the index of the
// SPECIAL baseline.
//
// DP noise and payload share masks come from OpenSSL's CSPRNG by default.
// --insecure_seeded_rng (alias --seed) draws both from std::mt19937_64 streams
// derived from the seed instead, so that the experiments are byte-reproducible.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <system_error>
#include <vector>

#include "privdex/catalog/catalog.h"
#include "privdex/dp/laplace.h"
#include "privdex/dp/rng.h"
#include "privdex/snapshot/dp_range_tree_builder.h"
#include "privdex/snapshot/index_advisor_config.h"
#include "privdex/snapshot/manifest.h"
#include "privdex/snapshot/tree_sidecar.h"
#include "privdex/snapshot/hilbert_builder.h"
#include "privdex/snapshot/special_index_builder.h"

using privdex::IndexAdvisorConfig;
using privdex::IndexAdvisorEntry;
using privdex::IndexKind;
using privdex::index_kind_to_string;
using privdex::ShareDomain;
using privdex::SnapshotManifest;

namespace
{

struct Options
{
    std::string snapshot_root;
    std::string config_path;
    /// Set by --insecure_seeded_rng / --seed: seeds the dp::sampler and the
    /// share streams so benchmark output is byte-reproducible. Without it
    /// every draw is secure (privdex/dp/rng.h).
    bool has_seed = false;
    uint64_t seed = 0;
    bool dry_run = false;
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

void print_usage(std::ostream& out)
{
    out << "usage: privdex_mkindex --snapshot=<root> --config=<advisor.json>"
           " [--insecure_seeded_rng=<u64> | --seed=<u64>] [--dry-run]\n";
}

bool parse_options(int argc, char** argv, Options& opts, std::string& err)
{
    for (int i = 1; i < argc; ++i)
    {
        std::string a = argv[i];
        std::string v;
        if (parse_flag(a, "snapshot", v)) { opts.snapshot_root = v; continue; }
        if (parse_flag(a, "config", v))   { opts.config_path = v;   continue; }
        if (parse_flag(a, "insecure_seeded_rng", v) || parse_flag(a, "seed", v))
        {
            try { opts.seed = std::stoull(v, nullptr, 0); }
            catch (...) { err = "invalid seed value in " + a; return false; }
            opts.has_seed = true;
            continue;
        }
        if (a == "--dry-run") { opts.dry_run = true; continue; }
        err = "unknown argument: " + a;
        return false;
    }
    if (opts.snapshot_root.empty() || opts.config_path.empty())
    {
        err = "missing required flag (--snapshot, --config)";
        return false;
    }
    return true;
}

int64_t mask_to_width(int64_t v, int bit_width)
{
    if (bit_width >= 64) return v;
    const uint64_t mask = (uint64_t{1} << bit_width) - 1ULL;
    return static_cast<int64_t>(static_cast<uint64_t>(v) & mask);
}

void make_bool_shares(int64_t v, int bit_width, privdex::dp::ShareRng& rng,
                      int64_t& s0, int64_t& s1)
{
    const uint64_t mask = (bit_width >= 64) ? ~uint64_t{0}
                                            : ((uint64_t{1} << bit_width) - 1ULL);
    const uint64_t r = rng() & mask;
    const uint64_t vm = static_cast<uint64_t>(v) & mask;
    s0 = static_cast<int64_t>(r);
    s1 = static_cast<int64_t>(r ^ vm);
}

void make_arith_shares(int64_t v, int bit_width, privdex::dp::ShareRng& rng,
                       int64_t& s0, int64_t& s1)
{
    const uint64_t mask = (bit_width >= 64) ? ~uint64_t{0}
                                            : ((uint64_t{1} << bit_width) - 1ULL);
    const uint64_t r = rng() & mask;
    const uint64_t vm = static_cast<uint64_t>(v) & mask;
    s0 = static_cast<int64_t>(r);
    s1 = static_cast<int64_t>((vm - r) & mask);
}

uint64_t stable_hash(const std::string& s)
{
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char ch : s)
    {
        h ^= static_cast<uint64_t>(ch);
        h *= 1099511628211ULL;
    }
    return h;
}

std::string sanitize_identifier(std::string s)
{
    for (char& ch : s)
    {
        const bool ok = (ch >= 'a' && ch <= 'z')
                     || (ch >= 'A' && ch <= 'Z')
                     || (ch >= '0' && ch <= '9')
                     || ch == '_';
        if (!ok) ch = '_';
    }
    return s;
}

const privdex::TableManifest* find_table(const SnapshotManifest& manifest,
                                         const std::string& name)
{
    for (const auto& t : manifest.tables)
    {
        if (t.name == name) return &t;
    }
    return nullptr;
}

/// A string column is indexable only through a declared vocabulary (surrogates
/// are lexical ranks over the public domain [0, |vocab|]). Without one, the
/// surrogate ids follow the order of the rows, which gives an index no public
/// bin geometry. The advisor never emits such an index; this guards
/// hand-written configs.
bool require_declared_vocabulary(const privdex::ColumnManifest& col,
                                 const std::string& kind,
                                 const std::string& table,
                                 std::string& err)
{
    if (col.logical_type != "string"
        || col.encoding.kind == privdex::StringEncodingKind::kDictSorted)
    {
        return true;
    }
    err = kind + ": column '" + table + "." + col.name
          + "' is a string column without a declared vocabulary, so its surrogate"
            " range is data-dependent; declare its \"vocabulary\" in the schema"
            " and rebuild the snapshot";
    return false;
}

bool find_column_index(const privdex::TableManifest& table,
                       const std::string& name,
                       size_t& out)
{
    for (size_t i = 0; i < table.columns.size(); ++i)
    {
        if (table.columns[i].name == name)
        {
            out = i;
            return true;
        }
    }
    return false;
}

bool aux_name_exists(const SnapshotManifest& manifest, const std::string& name)
{
    for (const auto& t : manifest.tables)
    {
        if (t.name == name) return true;
    }
    for (const auto& a : manifest.auxiliary)
    {
        if (a.name == name) return true;
    }
    return false;
}

bool read_share_file(const std::filesystem::path& path,
                     int64_t row_count,
                     std::vector<int64_t>& out,
                     std::string& err)
{
    std::error_code ec;
    const auto sz = std::filesystem::file_size(path, ec);
    if (ec)
    {
        err = "failed to stat share file '" + path.string()
              + "': " + ec.message();
        return false;
    }
    const uint64_t expected =
        static_cast<uint64_t>(row_count) * sizeof(int64_t);
    if (sz != expected)
    {
        err = "share file '" + path.string() + "' has size "
              + std::to_string(sz) + " bytes, expected "
              + std::to_string(expected);
        return false;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open())
    {
        err = "failed to open share file '" + path.string() + "'";
        return false;
    }
    out.assign(static_cast<size_t>(row_count), 0);
    if (row_count > 0)
    {
        in.read(reinterpret_cast<char*>(out.data()),
                static_cast<std::streamsize>(expected));
        if (!in.good()
            || in.gcount() != static_cast<std::streamsize>(expected))
        {
            err = "short read on share file '" + path.string() + "'";
            return false;
        }
    }
    return true;
}

bool write_share_file(const std::filesystem::path& path,
                      const std::vector<int64_t>& vals,
                      std::string& err)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec)
    {
        err = "mkdir failed for " + path.parent_path().string()
              + ": " + ec.message();
        return false;
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out.is_open())
    {
        err = "open failed: " + path.string();
        return false;
    }
    if (!vals.empty())
    {
        out.write(reinterpret_cast<const char*>(vals.data()),
                  static_cast<std::streamsize>(vals.size() * sizeof(int64_t)));
    }
    if (!out.good())
    {
        err = "write failed: " + path.string();
        return false;
    }
    return true;
}

bool reconstruct_column(const std::filesystem::path& snapshot_root,
                        const privdex::TableManifest& table,
                        const privdex::ColumnManifest& column,
                        std::vector<int64_t>& plaintext,
                        std::string& err)
{
    std::vector<int64_t> s0;
    std::vector<int64_t> s1;
    const std::string p0 = privdex::share_file_path(
        snapshot_root.string(), 0, table.name, column.name);
    const std::string p1 = privdex::share_file_path(
        snapshot_root.string(), 1, table.name, column.name);
    if (!read_share_file(p0, table.row_count, s0, err)) return false;
    if (!read_share_file(p1, table.row_count, s1, err)) return false;

    // Columns whose declared domain includes negative values store two's
    // complement values masked to bit_width, so sign-extend when the domain says
    // values can be negative.
    const bool is_signed = column.domain_min < 0;
    auto sign_extend = [&](int64_t v) -> int64_t {
        if (!is_signed || column.bit_width >= 64) return v;
        const uint64_t sign_bit = uint64_t{1} << (column.bit_width - 1);
        const uint64_t uv = static_cast<uint64_t>(v);
        return (uv & sign_bit)
            ? static_cast<int64_t>(uv | ~((sign_bit << 1) - 1))
            : v;
    };

    plaintext.assign(static_cast<size_t>(table.row_count), 0);
    for (int64_t i = 0; i < table.row_count; ++i)
    {
        const size_t idx = static_cast<size_t>(i);
        if (column.share_domain == ShareDomain::kBool)
        {
            plaintext[idx] = sign_extend(mask_to_width(s0[idx] ^ s1[idx],
                                                       column.bit_width));
        }
        else
        {
            const uint64_t sum = static_cast<uint64_t>(s0[idx])
                               + static_cast<uint64_t>(s1[idx]);
            plaintext[idx] = sign_extend(mask_to_width(static_cast<int64_t>(sum),
                                                       column.bit_width));
        }
    }
    return true;
}

bool reconstruct_table(const std::filesystem::path& snapshot_root,
                       const privdex::TableManifest& table,
                       std::vector<std::vector<int64_t>>& plaintext,
                       std::string& err)
{
    plaintext.clear();
    plaintext.reserve(table.columns.size());
    for (const auto& column : table.columns)
    {
        std::vector<int64_t> col;
        if (!reconstruct_column(snapshot_root, table, column, col, err))
        {
            return false;
        }
        plaintext.push_back(std::move(col));
    }
    return true;
}

bool write_relation_columns(const std::filesystem::path& snapshot_root,
                            const std::string& relation,
                            const std::vector<privdex::ColumnManifest>& columns,
                            const std::vector<std::vector<int64_t>>& plaintext,
                            uint64_t seed,
                            std::string& err)
{
    if (columns.size() != plaintext.size())
    {
        err = "write_relation_columns: metadata column count "
              + std::to_string(columns.size()) + " != plaintext column count "
              + std::to_string(plaintext.size()) + " for relation '"
              + relation + "'";
        return false;
    }
    const size_t row_count = plaintext.empty() ? 0 : plaintext.front().size();
    for (size_t c = 0; c < plaintext.size(); ++c)
    {
        if (plaintext[c].size() != row_count)
        {
            err = "write_relation_columns: column '" + relation + "."
                  + columns[c].name + "' has row count "
                  + std::to_string(plaintext[c].size()) + ", expected "
                  + std::to_string(row_count);
            return false;
        }
    }

    privdex::dp::ShareRng rng(seed);
    for (size_t c = 0; c < columns.size(); ++c)
    {
        const auto& meta = columns[c];
        std::vector<int64_t> s0(row_count, 0);
        std::vector<int64_t> s1(row_count, 0);
        for (size_t r = 0; r < row_count; ++r)
        {
            const int64_t v = mask_to_width(plaintext[c][r],
                                            meta.bit_width);
            if (meta.share_domain == ShareDomain::kBool)
            {
                make_bool_shares(v, meta.bit_width, rng, s0[r], s1[r]);
            }
            else
            {
                make_arith_shares(v, meta.bit_width, rng, s0[r], s1[r]);
            }
        }

        const std::string p0 = privdex::share_file_path(
            snapshot_root.string(), 0, relation, meta.name);
        const std::string p1 = privdex::share_file_path(
            snapshot_root.string(), 1, relation, meta.name);
        if (!write_share_file(p0, s0, err)) return false;
        if (!write_share_file(p1, s1, err)) return false;
    }
    return true;
}

std::string one_dim_aux_name(const IndexAdvisorEntry& entry,
                             const std::string& suffix)
{
    return "idx_" + sanitize_identifier(entry.table) + "_"
        + sanitize_identifier(entry.column) + "_" + suffix;
}

bool materialize_columns_by_row_id(
    const std::vector<std::vector<int64_t>>& source_columns,
    const std::vector<int64_t>& row_ids,
    const std::string& context,
    std::vector<std::vector<int64_t>>& payload_columns,
    std::string& err)
{
    payload_columns.assign(source_columns.size(), {});
    for (auto& col : payload_columns)
    {
        col.reserve(row_ids.size());
    }

    for (int64_t rid : row_ids)
    {
        if (rid < 0)
        {
            err = context + ": negative row id " + std::to_string(rid);
            return false;
        }
        for (size_t c = 0; c < source_columns.size(); ++c)
        {
            if (static_cast<size_t>(rid) >= source_columns[c].size())
            {
                err = context + ": row id " + std::to_string(rid)
                      + " outside column " + std::to_string(c);
                return false;
            }
            payload_columns[c].push_back(
                source_columns[c][static_cast<size_t>(rid)]);
        }
    }
    return true;
}

bool build_dp_range_tree_index(const std::filesystem::path& snapshot_root,
                               SnapshotManifest& manifest,
                               const IndexAdvisorEntry& entry,
                               uint64_t seed,
                               std::string& err)
{
    const auto* table = find_table(manifest, entry.table);
    if (!table)
    {
        err = "dp_range_tree: unknown table '" + entry.table + "'";
        return false;
    }
    size_t key_idx = 0;
    if (!find_column_index(*table, entry.column, key_idx))
    {
        err = "dp_range_tree: table '" + entry.table
              + "' has no column '" + entry.column + "'";
        return false;
    }
    const auto& column = table->columns[key_idx];
    if (column.domain_min > column.domain_max)
    {
        err = "dp_range_tree: column '" + entry.table + "."
              + entry.column + "' has no manifest domain bounds";
        return false;
    }
    if (!require_declared_vocabulary(column, "dp_range_tree", entry.table, err))
    {
        return false;
    }

    std::vector<std::vector<int64_t>> base_cols;
    if (!reconstruct_table(snapshot_root, *table, base_cols, err))
    {
        return false;
    }

    privdex::DpRangeTreeBuilderInput in;
    in.base_columns = &base_cols;
    in.indexed_column = key_idx;
    in.domain_min = column.domain_min;
    in.domain_max = column.domain_max;
    in.bin_width = entry.bin_width;
    in.epsilon = entry.epsilon;
    in.delta = entry.delta;

    privdex::DpRangeTreeBuilderOutput out;
    if (!privdex::build_dp_range_tree(in, entry.column, out, err))
    {
        return false;
    }

    const std::string aux_name = one_dim_aux_name(entry, "rt");
    if (aux_name_exists(manifest, aux_name))
    {
        err = "dp_range_tree: auxiliary name already exists: " + aux_name;
        return false;
    }

    std::vector<std::vector<int64_t>> payload_cols;
    if (!materialize_columns_by_row_id(base_cols, out.payload,
                                       "dp_range_tree", payload_cols, err))
    {
        return false;
    }
    if (!write_relation_columns(snapshot_root, aux_name, table->columns,
                                payload_cols,
                                seed ^ stable_hash(aux_name)
                                     ^ stable_hash("payload"),
                                err))
    {
        return false;
    }

    privdex::AuxiliaryRelation aux;
    aux.name = aux_name;
    aux.kind = IndexKind::kDpRangeTree;
    aux.base_table = entry.table;
    aux.base_column = entry.column;
    aux.row_count = static_cast<int64_t>(out.payload.size());
    aux.columns = table->columns;
    aux.descriptor = std::move(out.descriptor);
    manifest.auxiliary.push_back(std::move(aux));
    return true;
}

bool build_special_index_index(const std::filesystem::path& snapshot_root,
                                  SnapshotManifest& manifest,
                                  const IndexAdvisorEntry& entry,
                                  uint64_t seed,
                                  std::string& err)
{
    const auto* table = find_table(manifest, entry.table);
    if (!table)
    {
        err = "special_index: unknown table '" + entry.table + "'";
        return false;
    }
    size_t key_idx = 0;
    if (!find_column_index(*table, entry.column, key_idx))
    {
        err = "special_index: table '" + entry.table
              + "' has no column '" + entry.column + "'";
        return false;
    }
    const auto& column = table->columns[key_idx];
    if (column.domain_min > column.domain_max)
    {
        err = "special_index: column '" + entry.table + "."
              + entry.column + "' has no manifest domain bounds";
        return false;
    }
    if (!require_declared_vocabulary(column, "special_index", entry.table, err))
    {
        return false;
    }

    std::vector<std::vector<int64_t>> base_cols;
    if (!reconstruct_table(snapshot_root, *table, base_cols, err))
    {
        return false;
    }

    // Grid selection. With rows_per_bin set, use the grid rule of dp_range_tree
    // (idx1_block_count and derive_bin_width in the advisor's cost_model.cpp):
    // N = ceil(row_count / rows_per_bin) blocks, clamped to [1, row_count], and
    // bin_width = ceil(domain_span / N). Both indexes then share one grid, and a
    // comparison isolates their structure from the binning. Otherwise use the
    // explicit bin_width.
    int64_t bin_width = entry.bin_width;
    if (entry.rows_per_bin > 0)
    {
        const int64_t n_rows = table->row_count;
        const int64_t rpb = entry.rows_per_bin;
        int64_t n_blocks = n_rows <= 0 ? 1 : (n_rows + rpb - 1) / rpb;
        n_blocks = std::max<int64_t>(1, std::min<int64_t>(n_blocks,
                                                          std::max<int64_t>(1, n_rows)));
        const int64_t span = column.domain_max - column.domain_min + 1;
        bin_width = std::max<int64_t>(1, (span + n_blocks - 1) / n_blocks);
    }

    privdex::SpecialIndexBuilderInput in;
    in.base_columns = &base_cols;
    in.indexed_column = key_idx;
    in.domain_min = column.domain_min;
    in.domain_max = column.domain_max;
    in.bin_width = bin_width;
    in.epsilon = entry.epsilon;
    in.delta = entry.delta;

    privdex::SpecialIndexBuilderOutput out;
    if (!privdex::build_special_index(in, entry.column, out, err))
    {
        return false;
    }

    const std::string aux_name = "idx_"
        + sanitize_identifier(entry.table) + "_"
        + sanitize_identifier(entry.column) + "_special_index";
    if (aux_name_exists(manifest, aux_name))
    {
        err = "special_index: auxiliary name already exists: " + aux_name;
        return false;
    }

    std::vector<std::vector<int64_t>> payload_cols;
    if (!materialize_columns_by_row_id(base_cols, out.payload,
                                       "special_index", payload_cols, err))
    {
        return false;
    }
    if (!write_relation_columns(snapshot_root, aux_name, table->columns,
                                payload_cols,
                                seed ^ stable_hash(aux_name)
                                     ^ stable_hash("payload"),
                                err))
    {
        return false;
    }

    privdex::AuxiliaryRelation aux;
    aux.name = aux_name;
    aux.kind = IndexKind::kSpecialIndex;
    aux.base_table = entry.table;
    aux.base_column = entry.column;
    aux.row_count = static_cast<int64_t>(out.payload.size());
    aux.columns = table->columns;
    aux.descriptor = std::move(out.descriptor);
    manifest.auxiliary.push_back(std::move(aux));

    return true;
}

std::string hilbert_aux_name(const IndexAdvisorEntry& entry)
{
    std::string name = "idx_" + sanitize_identifier(entry.table) + "_";
    bool first = true;
    for (const auto& col : entry.ordered_columns)
    {
        if (!first) name += "__";
        name += sanitize_identifier(col);
        first = false;
    }
    name += "_" + privdex::index_kind_to_string(entry.kind);
    return name;
}

bool build_hilbert_index(const std::filesystem::path& snapshot_root,
                         SnapshotManifest& manifest,
                         const IndexAdvisorEntry& entry,
                         uint64_t seed,
                         std::string& err)
{
    const auto* table = find_table(manifest, entry.table);
    if (!table)
    {
        err = "hilbert: unknown table '" + entry.table + "'";
        return false;
    }

    // Resolve and validate the ordered columns against the manifest. They
    // require known domain bounds (the Hilbert grid is derived from them).
    auto resolve = [&](const std::vector<std::string>& names,
                       std::vector<size_t>& idxs,
                       std::vector<int64_t>& dmin,
                       std::vector<int64_t>& dmax) -> bool {
        for (const auto& name : names)
        {
            size_t idx = 0;
            if (!find_column_index(*table, name, idx))
            {
                err = "hilbert: table '" + entry.table + "' has no column '"
                      + name + "'";
                return false;
            }
            const auto& col = table->columns[idx];
            if (col.domain_min > col.domain_max)
            {
                err = "hilbert: column '" + entry.table + "." + name
                      + "' has no manifest domain bounds";
                return false;
            }
            if (!require_declared_vocabulary(col, "hilbert", entry.table, err))
            {
                return false;
            }
            idxs.push_back(idx);
            dmin.push_back(col.domain_min);
            dmax.push_back(col.domain_max);
        }
        return true;
    };
    std::vector<size_t> ord_idx;
    std::vector<int64_t> ord_min, ord_max;
    if (!resolve(entry.ordered_columns, ord_idx, ord_min, ord_max))
    {
        return false;
    }

    std::vector<std::vector<int64_t>> base_cols;
    if (!reconstruct_table(snapshot_root, *table, base_cols, err))
    {
        return false;
    }

    privdex::HilbertBuilderInput in;
    in.ordered_values.reserve(ord_idx.size());
    for (size_t k : ord_idx)
    {
        in.ordered_values.push_back(base_cols[k]);
    }
    in.ordered_domain_min = ord_min;
    in.ordered_domain_max = ord_max;
    in.ordered_bin_widths = entry.ordered_bin_widths;
    in.linearization = (entry.kind == IndexKind::kLexComposite)
        ? privdex::HilbertLinearization::kLex
        : privdex::HilbertLinearization::kHilbert;
    in.epsilon = entry.epsilon;
    in.delta = entry.delta;

    const std::string aux_name = hilbert_aux_name(entry);
    if (aux_name_exists(manifest, aux_name))
    {
        err = "hilbert: auxiliary name already exists: " + aux_name;
        return false;
    }

    // Stream the noisy trees straight into the binary sidecar: peak build
    // memory holds one leaf instead of the num_leaves * tree_len grid, and
    // the manifest stays small.
    const std::string tree_rel = "trees/" + aux_name + ".trees";
    const std::filesystem::path tree_path = snapshot_root / tree_rel;
    privdex::TreeSidecarWriter tree_writer;
    if (!tree_writer.open(tree_path.string(), err))
    {
        return false;
    }
    in.leaf_tree_sink = [&tree_writer](int64_t /*leaf*/, const int64_t* lower,
                                       const int64_t* upper, int64_t tree_len,
                                       std::string& sink_err)
    {
        return tree_writer.append_leaf(lower, upper, tree_len, sink_err);
    };

    privdex::HilbertBuilderOutput out;
    if (!privdex::build_hilbert(in, entry.ordered_columns, out, err))
    {
        std::error_code ec;
        std::filesystem::remove(tree_path, ec); // drop the partial sidecar
        return false;
    }
    if (!tree_writer.close(err))
    {
        return false;
    }
    out.descriptor.tree_file = tree_rel;

    std::vector<std::vector<int64_t>> payload_cols;
    if (!materialize_columns_by_row_id(base_cols, out.payload,
                                       "hilbert", payload_cols, err))
    {
        return false;
    }
    if (!write_relation_columns(snapshot_root, aux_name, table->columns,
                                payload_cols,
                                seed ^ stable_hash(aux_name)
                                     ^ stable_hash("payload"),
                                err))
    {
        return false;
    }

    privdex::AuxiliaryRelation aux;
    aux.name = aux_name;
    aux.kind = entry.kind;
    aux.base_table = entry.table;
    // base_column intentionally empty: indexed columns live in the descriptor.
    aux.row_count = static_cast<int64_t>(out.payload.size());
    aux.columns = table->columns;
    aux.descriptor = std::move(out.descriptor);
    manifest.auxiliary.push_back(std::move(aux));
    return true;
}

bool dispatch_builder(const std::filesystem::path& snapshot_root,
                      SnapshotManifest& manifest,
                      const IndexAdvisorEntry& entry,
                      uint64_t seed,
                      std::string& err)
{
    switch (entry.kind)
    {
    case IndexKind::kDpRangeTree:
        return build_dp_range_tree_index(snapshot_root, manifest, entry,
                                         seed, err);
    case IndexKind::kSpecialIndex:
        return build_special_index_index(snapshot_root, manifest, entry,
                                            seed, err);
    case IndexKind::kHilbert:
        return build_hilbert_index(snapshot_root, manifest, entry, seed, err);
    case IndexKind::kLexComposite:
        // Same build path as hilbert; the entry's kind selects the
        // linearization and the auxiliary's kind tag.
        return build_hilbert_index(snapshot_root, manifest, entry, seed, err);
    }

    err = "[" + entry.table + "] unknown index kind '"
          + index_kind_to_string(entry.kind) + "'";
    return false;
}

} // anonymous namespace

int main(int argc, char** argv)
{
    const auto t_start = std::chrono::steady_clock::now();

    Options opts;
    std::string err;
    if (!parse_options(argc, argv, opts, err))
    {
        std::cerr << "mkindex: " << err << "\n";
        print_usage(std::cerr);
        return 2;
    }

    const std::filesystem::path snapshot_root = opts.snapshot_root;
    const std::filesystem::path manifest_path = snapshot_root / "manifest.json";
    if (!std::filesystem::exists(manifest_path))
    {
        std::cerr << "mkindex: manifest not found at " << manifest_path
                  << "\n";
        return 1;
    }

    SnapshotManifest manifest;
    if (!privdex::load_manifest(manifest_path.string(), manifest, err))
    {
        std::cerr << "mkindex: " << err << "\n";
        return 1;
    }

    IndexAdvisorConfig config;
    if (!privdex::parse_index_advisor_config(opts.config_path, config, err))
    {
        std::cerr << "mkindex: " << err << "\n";
        return 1;
    }

    // Validate every advisor entry against the loaded manifest before any
    // builder runs. Catches typos in the advisor config up-front so the user
    // gets one clean error instead of a half-applied snapshot.
    std::set<std::string> known_tables;
    for (const auto& t : manifest.tables) known_tables.insert(t.name);

    std::map<std::string, std::vector<const IndexAdvisorEntry*>> by_table;
    for (const auto& e : config.entries)
    {
        if (!known_tables.count(e.table))
        {
            std::cerr << "mkindex: advisor entry references unknown table '"
                      << e.table << "' (not declared in "
                      << manifest_path << ")\n";
            return 1;
        }
        by_table[e.table].push_back(&e);
    }

    // Seed (seeded mode only) once, before any builder runs, so the noise does
    // not depend on which builders are called.
    if (opts.has_seed)
    {
        privdex::dp::seed_dp_sampler(opts.seed);
    }

    if (config.entries.empty())
    {
        // Leave manifest.json untouched, so a snapshot passes through an empty
        // config byte for byte.
        std::cout << "mkindex: advisor config is empty; snapshot left"
                     " unchanged.\n";
    }
    else if (opts.dry_run)
    {
        std::cout << "mkindex: dry-run; would build " << config.entries.size()
                  << " index/indexes across " << by_table.size()
                  << " table(s).\n";
        for (const auto& [tbl, entries] : by_table)
        {
            for (const auto* e : entries)
            {
                std::cout << "  " << tbl << " <- "
                          << index_kind_to_string(e->kind);
                if (e->kind == IndexKind::kHilbert
                    || e->kind == IndexKind::kLexComposite)
                {
                    std::cout << "(";
                    for (size_t i = 0; i < e->ordered_columns.size(); ++i)
                    {
                        if (i) std::cout << ",";
                        std::cout << e->ordered_columns[i];
                    }
                    std::cout << ")";
                }
                else
                {
                    std::cout << "(" << e->column << ")";
                }
                std::cout << "\n";
            }
        }
    }
    else
    {
        for (const auto& [tbl, entries] : by_table)
        {
            for (const auto* e : entries)
            {
                if (!dispatch_builder(snapshot_root, manifest, *e,
                                      opts.seed, err))
                {
                    std::cerr << "mkindex: " << err << "\n";
                    return 1;
                }
            }
        }
        if (!privdex::write_manifest(manifest, manifest_path.string(), err))
        {
            std::cerr << "mkindex: " << err << "\n";
            return 1;
        }
    }

    const auto t_end = std::chrono::steady_clock::now();
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(t_end - t_start)
            .count();
    std::cout << "mkindex: done (" << elapsed_ms << " ms)\n";
    return 0;
}
