#include "privdex/snapshot/snapshot_io.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#include "privdex/catalog/catalog.h"
#include "privdex/snapshot/manifest.h"

namespace privdex
{

namespace
{

/// Translate a manifest encoding tag into the catalog's ColumnEncodingKind.
ColumnEncodingKind translate_encoding(StringEncodingKind k)
{
    switch (k)
    {
    case StringEncodingKind::kNone:          return ColumnEncodingKind::kNone;
    case StringEncodingKind::kDictFirstSeen: return ColumnEncodingKind::kDictFirstSeen;
    case StringEncodingKind::kDictSorted:    return ColumnEncodingKind::kDictSorted;
    }
    return ColumnEncodingKind::kNone;
}

/// Read a dictionary sidecar written by mksnapshot: one UTF-8 plaintext
/// entry per line, listed in ascending surrogate-id order (id 0 is the
/// implicit null/empty sentinel and is NOT in the file). A missing file is
/// an error when the manifest claims a dictionary path — the gateway needs
/// the payload to decode result rows.
bool read_dictionary_file(const std::string& path,
                          ColumnDictionary& out,
                          std::string& error_out)
{
    std::ifstream in(path);
    if (!in.is_open())
    {
        error_out = "failed to open dictionary file '" + path + "'";
        return false;
    }
    out.entries.clear();
    std::string line;
    while (std::getline(in, line))
    {
        out.entries.push_back(std::move(line));
    }
    if (in.bad())
    {
        error_out = "read error on dictionary file '" + path + "'";
        return false;
    }
    return true;
}

/// Project ColumnManifest down to the runtime ColumnMeta used by the catalog.
std::vector<ColumnMeta> project_columns(const std::vector<ColumnManifest>& cols)
{
    std::vector<ColumnMeta> out;
    out.reserve(cols.size());
    for (const auto& c : cols)
    {
        ColumnMeta m;
        m.name = c.name;
        m.logical_type = c.logical_type;
        m.domain = c.share_domain;
        m.bit_width = c.bit_width;
        m.domain_min = c.domain_min;
        m.domain_max = c.domain_max;
        m.is_primary_key = c.is_primary_key;
        m.encoding_kind = translate_encoding(c.encoding.kind);
        m.encoding_preserves_lexical_order = c.encoding.preserves_lexical_order;
        out.push_back(std::move(m));
    }
    return out;
}

/// Load dictionary payloads referenced by each encoded string column in a
/// set of catalog columns. Missing payloads are fatal: the manifest is the
/// declared contract, not a hint. `snapshot_root` resolves the relative
/// dictionary_path in the manifest against the on-disk bundle.
bool load_dictionaries_for_columns(const std::string& snapshot_root,
                                   const std::vector<ColumnManifest>& manifest_cols,
                                   std::vector<ColumnMeta>& meta_cols,
                                   std::string& error_out)
{
    for (size_t i = 0; i < manifest_cols.size(); ++i)
    {
        const auto& mc = manifest_cols[i];
        if (mc.encoding.kind == StringEncodingKind::kNone) continue;
        if (mc.encoding.dictionary_path.empty())
        {
            // Validated at manifest load, but guard here too so a rogue
            // caller that builds a SnapshotManifest in memory can't silently
            // register a dictionary-less encoded column.
            error_out = "column '" + mc.name
                        + "' declares an encoding but no dictionary_path";
            return false;
        }
        const std::string path = snapshot_root + "/" + mc.encoding.dictionary_path;
        if (!read_dictionary_file(path, meta_cols[i].dictionary, error_out))
        {
            return false;
        }
    }
    return true;
}

/// Translate a manifest table into catalog metadata. Shares left empty.
TableEntry make_metadata_entry(const TableManifest& t)
{
    TableEntry entry;
    entry.name = t.name;
    entry.role = t.role;
    entry.row_count = t.row_count;
    entry.columns = project_columns(t.columns);
    return entry;
}

/// Translate an auxiliary manifest entry into its catalog counterpart.
AuxEntry make_aux_entry(const AuxiliaryRelation& a)
{
    AuxEntry entry;
    entry.name = a.name;
    entry.kind = a.kind;
    entry.base_table = a.base_table;
    entry.base_column = a.base_column;
    entry.row_count = a.row_count;
    entry.columns = project_columns(a.columns);
    entry.descriptor = a.descriptor;
    return entry;
}

/// Read exactly row_count int64 values from path.  On any mismatch
/// (missing file, wrong size, short read) returns false with error_out.
bool read_column_shares(const std::string& path,
                        int64_t row_count,
                        std::vector<int64_t>& out,
                        std::string& error_out)
{
    std::error_code ec;
    auto sz = std::filesystem::file_size(path, ec);
    if (ec)
    {
        error_out = "failed to stat share file '" + path + "': " + ec.message();
        return false;
    }

    const uint64_t expected = static_cast<uint64_t>(row_count) * sizeof(int64_t);
    if (sz != expected)
    {
        error_out = "share file '" + path + "' has size "
                    + std::to_string(sz) + " bytes, expected "
                    + std::to_string(expected)
                    + " (= row_count " + std::to_string(row_count)
                    + " * " + std::to_string(sizeof(int64_t)) + ")";
        return false;
    }

    std::ifstream in(path, std::ios::binary);
    if (!in.is_open())
    {
        error_out = "failed to open share file '" + path + "'";
        return false;
    }

    out.assign(static_cast<size_t>(row_count), 0);
    if (row_count > 0)
    {
        in.read(reinterpret_cast<char*>(out.data()),
                static_cast<std::streamsize>(expected));
        if (!in.good() || in.gcount() != static_cast<std::streamsize>(expected))
        {
            error_out = "short read on share file '" + path + "'";
            return false;
        }
    }
    return true;
}

} // anonymous namespace

bool load_snapshot_metadata(const std::string& snapshot_root,
                            SnapshotManifest& manifest,
                            std::string& error_out)
{
    const std::string manifest_path = snapshot_root + "/manifest.json";
    if (!load_manifest(manifest_path, manifest, error_out))
    {
        return false;
    }

    auto& catalog = Catalog::instance();
    for (const auto& t : manifest.tables)
    {
        TableEntry entry = make_metadata_entry(t);
        // Gateway-side metadata load still needs dictionaries so the gateway
        // can decode string result rows for the CLI without re-reading the
        // snapshot root in downstream code.
        if (!load_dictionaries_for_columns(snapshot_root, t.columns,
                                           entry.columns, error_out))
        {
            return false;
        }
        catalog.register_table(std::move(entry));
    }
    for (const auto& a : manifest.auxiliary)
    {
        AuxEntry entry = make_aux_entry(a);
        if (!load_dictionaries_for_columns(snapshot_root, a.columns,
                                           entry.columns, error_out))
        {
            return false;
        }
        catalog.register_auxiliary(std::move(entry));
    }
    return true;
}

bool load_snapshot_shares(const std::string& snapshot_root,
                          int server_rank,
                          SnapshotManifest& manifest,
                          std::string& error_out)
{
    const std::string manifest_path = snapshot_root + "/manifest.json";
    if (!load_manifest(manifest_path, manifest, error_out))
    {
        return false;
    }

    // Threat model: a compute server holds shares and schema metadata, never
    // a plaintext string dictionary. The gateway encodes string literals and
    // decodes result rows, so the dict/ files are not opened here.
    auto& catalog = Catalog::instance();
    for (const auto& t : manifest.tables)
    {
        TableEntry entry = make_metadata_entry(t);
        entry.shares.resize(t.columns.size());
        for (size_t ci = 0; ci < t.columns.size(); ++ci)
        {
            const std::string path = share_file_path(
                snapshot_root, server_rank, t.name, t.columns[ci].name);
            if (!read_column_shares(path, t.row_count, entry.shares[ci],
                                    error_out))
            {
                return false;
            }
        }
        catalog.register_table(std::move(entry));
    }

    // Auxiliary relations live in the same `server<rank>/<name>/` layout as
    // tables; loading them is the same protocol with a different target map.
    for (const auto& a : manifest.auxiliary)
    {
        AuxEntry entry = make_aux_entry(a);
        entry.shares.resize(a.columns.size());
        for (size_t ci = 0; ci < a.columns.size(); ++ci)
        {
            const std::string path = share_file_path(
                snapshot_root, server_rank, a.name, a.columns[ci].name);
            if (!read_column_shares(path, a.row_count, entry.shares[ci],
                                    error_out))
            {
                return false;
            }
        }
        catalog.register_auxiliary(std::move(entry));
    }
    return true;
}

} // namespace privdex
