#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "privdex/catalog/catalog.h"

namespace privdex
{

/// On-disk snapshot manifest.
///
/// A snapshot directory has the layout:
///
///     <root>/
///       manifest.json                    <- serialized SnapshotManifest
///       server0/<relation>/<column>.bin  <- raw native-endian int64 shares
///       server1/<relation>/<column>.bin
///
/// where <relation> is either a table name or an auxiliary-relation name.
///
/// The manifest describes the public schema (table name, role, row count,
/// column name/logical type/share domain/bit width) plus any owner-generated
/// auxiliary secret relations that ride alongside the base tables (a private
/// index is an auxiliary secret relation + metadata).
///
/// The manifest format is the owner/server contract. Additive fields
/// are allowed; required fields must not be renamed or repurposed without
/// bumping kManifestVersion.
constexpr int kManifestVersion = 1;

/// Kind of string encoding applied to a column during owner-side preparation.
/// Recorded in the manifest so the gateway can decode result rows without
/// guessing, and so the planner can reject semantically incorrect range
/// predicates on order-destroying encodings.
enum class StringEncodingKind
{
    kNone,          // non-string column; no encoding
    kDictFirstSeen, // first-seen dictionary: 0 reserved for null/empty.
                    // Equality-safe only; does NOT preserve lexical order.
    kDictSorted,    // dictionary sorted ascending by plaintext; 0 reserved.
                    // Equality-safe AND preserves lexical order.
};

/// Encoding contract for a single column. Owner/server/gateway all agree on
/// these tags at snapshot-load time. Non-string columns carry
/// StringEncodingKind::kNone and leave `dictionary_path` empty.
struct StringEncoding
{
    StringEncodingKind kind = StringEncodingKind::kNone;
    /// true iff encoded surrogate integers sort in the same order as the
    /// underlying plaintext strings. The planner uses this to reject `<`/`>`
    /// predicates on columns where ordering is not preserved.
    bool preserves_lexical_order = false;
    /// Path to the dictionary payload, relative to the snapshot root. One
    /// UTF-8 plaintext entry per line, in ascending surrogate-id order.
    /// Entry at line N corresponds to surrogate id (N+1); the implicit entry
    /// for id 0 is the empty/null string and is NOT written to the file.
    /// Empty when `kind == kNone`.
    std::string dictionary_path;
};

struct ColumnManifest
{
    std::string name;
    std::string logical_type;   // "int32", "int64", "string"
    ShareDomain share_domain = ShareDomain::kBool;
    int bit_width = 32;

    /// Optional value range (see ColumnMeta::domain_min).
    /// Omitted in JSON when domain_min > domain_max ("unknown").
    int64_t domain_min = 0;
    int64_t domain_max = -1;

    /// True iff this column is a declared primary key for its table. Lowering
    /// relies on it (see ColumnMeta::is_primary_key).
    bool is_primary_key = false;

    /// String encoding contract. Carried even for non-string columns
    /// (where kind == kNone) so serialization is uniform.
    StringEncoding encoding;
};

struct TableManifest
{
    std::string name;
    std::string role;           // "fact" or "dimension"
    int64_t row_count = 0;
    std::vector<ColumnManifest> columns;
};

/// An owner-generated auxiliary secret relation.
///
/// Private indexes are uniformly modeled as auxiliary secret relations plus a
/// small metadata block (`kind`, `base_table`, `base_column`, `descriptor`).
/// The runtime treats each AuxiliaryRelation like an ordinary secret-shared
/// column-major table sitting alongside base tables on disk.
///
/// Private index kinds are supported as typed variants: `dp_range_tree`,
/// `special_index`, `hilbert` and `lex_composite`; each populates `descriptor`
/// with the corresponding typed variant. The loader enforces that every aux
/// entry carries a non-monostate descriptor matching its `kind`.
struct AuxiliaryRelation
{
    std::string name;           // globally unique, e.g. "idx_customer_c_custkey"
    IndexKind kind = IndexKind::kDpRangeTree;
    std::string base_table;     // the table this aux relation is derived from
    /// Convenience pointer to the indexed column for 1-D kinds. Empty for
    /// `kHilbert` and `kLexComposite`, whose columns live in
    /// `HilbertDescriptor::ordered_columns`.
    std::string base_column;
    int64_t row_count = 0;
    std::vector<ColumnManifest> columns;
    /// Kind-specific build-time parameters and lookup tables. The variant's
    /// active alternative must agree with `kind`:
    ///   kDpRangeTree  -> DpRangeTreeDescriptor
    ///   kSpecialIndex -> SpecialIndexDescriptor
    ///   kHilbert, kLexComposite -> HilbertDescriptor
    /// The loader enforces this consistency.
    IndexDescriptor descriptor;
};

struct SnapshotManifest
{
    int version = kManifestVersion;
    std::string benchmark;      // informational, e.g. "tpch"
    std::string generator;      // informational, e.g. "privdex_mkfixture"
    std::vector<TableManifest> tables;
    std::vector<AuxiliaryRelation> auxiliary;
};

/// Write manifest to <path> as pretty-printed JSON.
/// Returns false and sets error_out on filesystem failure.
[[nodiscard]] bool write_manifest(const SnapshotManifest& manifest,
                                  const std::string& path,
                                  std::string& error_out);

/// Read and validate manifest from <path>.
///
/// Strict: rejects missing required fields, unknown share_domain values,
/// bit_width <= 0, row_count < 0, and duplicate table/column names.
/// Unknown top-level or per-field extensions are ignored (forward-compat).
[[nodiscard]] bool load_manifest(const std::string& path,
                                 SnapshotManifest& manifest,
                                 std::string& error_out);

/// Path to <root>/server<rank>/<relation>/<column>.bin.
/// `relation` is either a table name or an auxiliary-relation name; callers
/// are responsible for keeping the two namespaces disjoint (the owner
/// generator prefixes aux relations with `idx_` for this reason).
[[nodiscard]] std::string share_file_path(const std::string& snapshot_root,
                                          int server_rank,
                                          const std::string& relation,
                                          const std::string& column);

} // namespace privdex
