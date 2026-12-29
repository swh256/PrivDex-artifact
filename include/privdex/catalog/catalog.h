#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace privdex
{

/// Share domain for a column in the secure runtime.
enum class ShareDomain
{
    kBool,
    kArith,
};

/// String-encoding kinds mirrored from the manifest layer. Repeated here so
/// the catalog (which has no snapshot dependency) can reason about encoded
/// string columns without including snapshot headers.
enum class ColumnEncodingKind
{
    kNone,
    kDictFirstSeen,
    kDictSorted,
};

/// Dictionary payload loaded alongside a string column.
///
/// id 0 is reserved for the null/empty sentinel. `entries[i]` holds the
/// plaintext for surrogate id `(i + 1)`; the empty sentinel is NOT stored.
/// Decoding id 0 yields an empty string.
struct ColumnDictionary
{
    std::vector<std::string> entries;

    /// Decode an integer surrogate id back to plaintext. Out-of-range ids
    /// return std::nullopt so callers can distinguish "unknown surrogate"
    /// from "legitimate empty string" (which returns an empty std::string).
    [[nodiscard]] std::optional<std::string> decode(int64_t id) const
    {
        if (id == 0) return std::string();
        if (id < 0) return std::nullopt;
        const size_t idx = static_cast<size_t>(id - 1);
        if (idx >= entries.size()) return std::nullopt;
        return entries[idx];
    }

    /// Encode a plaintext string to its surrogate id, or std::nullopt if the
    /// string is not present in the dictionary. Empty strings always map to
    /// 0 (the null/empty sentinel reserved by the encoder).
    [[nodiscard]] std::optional<int64_t> encode(const std::string& s) const
    {
        if (s.empty()) return int64_t{0};
        for (size_t i = 0; i < entries.size(); ++i)
        {
            if (entries[i] == s)
            {
                return static_cast<int64_t>(i + 1);
            }
        }
        return std::nullopt;
    }
};

/// Metadata for a single column inside a loaded table.
struct ColumnMeta
{
    std::string name;
    std::string logical_type;   // "int32", "int64", "string", etc.
    ShareDomain domain = ShareDomain::kBool;
    int bit_width = 32;

    /// Value range of the stored integers: the declared domain, or the
    /// surrogate ids of a string column. Lowering derives public bounds from it,
    /// for example on the number of distinct join keys. domain_min > domain_max
    /// means "unknown".
    int64_t domain_min = 0;
    int64_t domain_max = -1;

    /// String-encoding contract for this column.
    ColumnEncodingKind encoding_kind = ColumnEncodingKind::kNone;

    /// True iff range comparison on the encoded integer surrogates matches
    /// range comparison on the underlying plaintext. Queries that use `<`,
    /// `<=`, `>`, or `>=` on an encoded string column must check this bit.
    bool encoding_preserves_lexical_order = false;

    /// Loaded dictionary payload. Empty for numeric columns and for encoded
    /// string columns when the catalog has not loaded a dictionary yet.
    ColumnDictionary dictionary;

    /// True iff this column is treated as its table's primary key. Set from
    /// the schema's `is_primary_key` declaration, or by privdex_mksnapshot
    /// for column 0 of a "dimension" table whose observed values are unique.
    /// A declared key must have unique values: lowering relies on the flag to
    /// pick the unique build side of ORQ joins (an inner join needs one PK
    /// side, a LEFT JOIN a PK optional side), to classify FK-FK joins, to
    /// place the bucketed join's PK-side key mask, and to demote group keys
    /// that a PK determines. Defaults to `false`; the snapshot
    /// loader and test fixtures opt in explicitly.
    bool is_primary_key = false;

    /// Convenience: this column is an encoded string column iff the encoding
    /// kind is not kNone.
    [[nodiscard]] bool is_encoded_string() const
    {
        return encoding_kind != ColumnEncodingKind::kNone;
    }

    /// Convenience: range comparisons on the encoded surrogate domain are
    /// semantically correct iff the column is not encoded OR the encoding
    /// preserves lexical order. Used by the planner to reject invalid
    /// `<`/`>` predicates against order-destroying dictionaries.
    [[nodiscard]] bool supports_range_comparison() const
    {
        return encoding_kind == ColumnEncodingKind::kNone
               || encoding_preserves_lexical_order;
    }
};

/// A loaded table: schema metadata plus secret-shared column data.
struct TableEntry
{
    std::string name;
    std::string role;           // "fact" or "dimension"
    std::vector<ColumnMeta> columns;
    int64_t row_count = 0;

    /// Column-major storage of secret shares.
    /// shares[col_index] has row_count elements.
    std::vector<std::vector<int64_t>> shares;
};

/// Tag for an auxiliary relation's index kind. Mirrored on disk via the
/// manifest's `kind` field.
///
/// Paper names:
///   IDX1 = kDpRangeTree   (single-attribute one-sided bound tree)
///   IDX2 = kHilbert       (multi-attribute Hilbert bound tree)
///   IDX3 = kLexComposite  (multi-attribute lexicographic bound tree. Shares
///                          HilbertDescriptor with linearization = kLex;
///                          advisor candidates lead with a join key or a
///                          small-domain filter column)
///   SPECIAL index = kSpecialIndex (baseline: flat, non-tree counterpart of
///                          IDX1; the advisor's kFlat family)
enum class IndexKind
{
    kDpRangeTree,     // IDX1
    kSpecialIndex,    // SPECIAL index
    kHilbert,         // IDX2
    kLexComposite,    // IDX3
};

/// Shape of a filter predicate over one or more columns. Used by the planner
/// to decide which auxiliary kinds can serve a given scan filter.
enum class PredicateShape
{
    kPoint,           // every conjunct is equality (col == v)
    kRange,           // at least one conjunct is a range comparison
};

/// Typed descriptors of the index kinds: the public metadata a probe needs.
struct DpRangeTreeDescriptor
{
    std::string base_column;
    int64_t bin_width = 0;
    int64_t domain_min = 0;
    int64_t num_bins = 0;            // N (leaves of the count tree)
    /// Heap layout of a complete binary tree over the bin counts. Index 1 is
    /// the root, children of node v are at 2v and 2v + 1; index 0 is unused.
    /// Length is 2 * next_pow2(N). Invariant: tree_lower[v] <= tree_upper[v]
    /// for all v in [1, length).
    std::vector<int64_t> tree_lower;
    std::vector<int64_t> tree_upper;
    double epsilon = 0.0;
    double delta = 0.0;
    /// True only on hypothetical (what-if) descriptors, whose tree nodes are
    /// exact counts plus the deterministic noise expectation. Probes then
    /// skip the payload clamps, so a window's priced size is exactly (bin-set
    /// count + public pad) and one row moves only the windows of its own bin.
    /// Never set on real (serialized) indexes — their windows are gathered, so
    /// offsets must stay within the payload.
    bool expectation_mode = false;
    /// Sensitivity hook (WhatIf::delta_bound only): when >= 0, every probe
    /// returns the single window [0, forced_window_rows) regardless of the
    /// predicate, so plans can be lowered and priced with all of this table's
    /// windows pinned at their public upper bound. Never set outside the
    /// sensitivity computation.
    int64_t forced_window_rows = -1;
    /// Sensitivity hook: how many of forced_window_rows are the neighbour
    /// step being priced (0 at the base point, 1 at the probe point). One
    /// row's bin lies in a bounded number of a bucket grid's windows, so the
    /// bucket-join lowering keeps the step only on that many forced bucket
    /// windows and prices the others at forced_window_rows - this.
    int64_t forced_probe_delta = 0;
};

struct SpecialIndexDescriptor
{
    std::string base_column;
    int64_t bin_width = 0;
    int64_t domain_min = 0;
    int64_t num_bins = 0;
    /// CFC intervals (SPECIAL, Definition 5.1) over a payload sorted by
    /// base_column: prefix sums of the one-sided noisy bounding histogram
    /// pair {h+, h-}. These windows are allowed to overlap: bucket i covers
    /// [bucket_offset[i], bucket_offset[i] + bucket_size[i]) in the sorted
    /// row_id payload.
    std::vector<int64_t> bucket_offset;
    std::vector<int64_t> bucket_size;
    double epsilon = 0.0;
    double delta = 0.0;
    /// True only on hypothetical (what-if) descriptors: per-bin counts plus
    /// the noise locations, with no per-bin truncation and no payload clamp,
    /// so a window's priced size is its bin-set count plus a public pad --
    /// the same convention as DpRangeTreeDescriptor::expectation_mode, for
    /// the same reason (one row then moves only the windows of its own bin).
    /// Offsets may be negative. Never set on real (serialized) indexes.
    bool expectation_mode = false;
    /// Sensitivity hooks, as DpRangeTreeDescriptor::forced_window_rows and
    /// forced_probe_delta: when forced_window_rows >= 0 every probe returns
    /// [0, forced_window_rows), and a bucket join keeps the probe step on the
    /// bucket windows one join-key bin can reach.
    int64_t forced_window_rows = -1;
    int64_t forced_probe_delta = 0;
};

/// Cell linearization of the multi-dimensional grid underlying a hilbert
/// (IDX2) auxiliary. `kHilbert` interleaves the per-dimension bits along the
/// Hilbert curve: symmetric locality, best clustering for multi-dimensional
/// boxes. `kLex` concatenates the bits with `ordered_columns[0]` leading
/// (lexicographic order): any leading-column range is one contiguous payload
/// run, so a leading join key supports bucketed joins exactly like a
/// dp_range_tree while the trailing columns refine within each leading bin.
enum class HilbertLinearization
{
    kHilbert,
    kLex,
};

/// Multi-dimensional extension of `dp_range_tree`: the ordered attributes are
/// linearized onto a space-filling order (Hilbert curve or lexicographic; see
/// HilbertLinearization) and indexed by the same two one-sided DP count trees
/// as `dp_range_tree`. The base table stays unchanged.
/// Shared by kHilbert (IDX2) and kLexComposite (IDX3) auxiliaries; the two
/// kinds differ only in linearization and released tree levels.
struct HilbertDescriptor
{
    /// Indexed attributes, at least one: ordered columns, or string columns with a
    /// declared vocabulary (ordered by their codes).
    std::vector<std::string> ordered_columns;         // size d
    std::vector<int64_t> ordered_bin_widths;          // size d
    std::vector<int64_t> ordered_domain_min;          // size d
    /// Bits per ordered dimension. The Hilbert grid is `2^hilbert_bits` per
    /// side; the Hilbert key space (the tree leaf count) is
    /// `2^(hilbert_bits * d)`.
    int64_t hilbert_bits = 0;

    /// How grid cells map to the one-dimensional key line. Determines the
    /// payload sort order, the released tree levels (see the builder) and the
    /// probe's cell enumeration; everything else is linearization-agnostic.
    /// Derived, not independent state: AuxiliaryRelation.kind is authoritative
    /// (kHilbert -> kHilbert, kLexComposite -> kLex) and the manifest loader
    /// fills this field from the kind — it is never serialized separately.
    HilbertLinearization linearization = HilbertLinearization::kHilbert;

    /// Payload length (equals the auxiliary row_count); public metadata used
    /// to clamp probe windows.
    int64_t row_count = 0;

    /// One-sided bound trees over Hilbert rank, heap layout.
    /// `tree_len = 2 * 2^(hilbert_bits * d)`. Index 0 is the unused heap
    /// slot. Invariant: tree_lower[k] <= tree_upper[k].
    std::vector<int64_t> tree_lower;
    std::vector<int64_t> tree_upper;
    int64_t tree_len = 0;

    /// When non-empty, the trees live in a binary sidecar file at this path
    /// (relative to the snapshot root; see snapshot/tree_sidecar.h) instead of
    /// inline manifest JSON. The manifest loader materializes the
    /// sidecar into tree_lower/tree_upper, so everything past loading is
    /// unchanged; this field only steers (de)serialization.
    std::string tree_file;

    double epsilon = 0.0;
    double delta = 0.0;
    /// See DpRangeTreeDescriptor::expectation_mode — what-if pricing only.
    bool expectation_mode = false;
    /// See DpRangeTreeDescriptor::forced_window_rows — sensitivity hook only.
    int64_t forced_window_rows = -1;
    /// See DpRangeTreeDescriptor::forced_probe_delta — sensitivity hook only.
    int64_t forced_probe_delta = 0;
};

/// Typed descriptor variant. `std::monostate` is the default-constructed
/// "uninitialized" state; the manifest loader rejects any auxiliary entry
/// that reaches the catalog with monostate set.
using IndexDescriptor = std::variant<std::monostate,
                                     DpRangeTreeDescriptor,
                                     SpecialIndexDescriptor,
                                     HilbertDescriptor>;

/// Map an IndexKind to the canonical manifest string. Inverse:
/// `index_kind_from_string`.
[[nodiscard]] std::string index_kind_to_string(IndexKind k);

/// Strict parser for an IndexKind string tag. Returns false on unknown values
/// so the manifest loader can fail fast rather than silently downgrade.
[[nodiscard]] bool index_kind_from_string(const std::string& s,
                                          IndexKind& out,
                                          std::string& error_out);

/// A loaded auxiliary secret relation. Mirrors TableEntry but carries the
/// owner-supplied metadata (kind/base_table/base_column/descriptor) needed by
/// the planner's index rewrites.
struct AuxEntry
{
    std::string name;
    IndexKind kind = IndexKind::kDpRangeTree;
    std::string base_table;
    /// Convenience pointer to the indexed column for 1-D kinds. Empty for
    /// `kHilbert` and `kLexComposite`, whose columns live in
    /// `HilbertDescriptor::ordered_columns` on the descriptor variant.
    std::string base_column;
    std::vector<ColumnMeta> columns;
    int64_t row_count = 0;
    std::vector<std::vector<int64_t>> shares;
    /// Build-time parameters and lookup tables. Active alternative agrees with
    /// `kind` (validated by the manifest loader).
    IndexDescriptor descriptor;
};

/// A lex_composite probe whose LEADING dimension is unconstrained normally
/// shatters across the whole leading axis and is refused. The exception is a
/// small declared leading domain: the prober pins the leading dim to its full
/// declared domain and enumerates at most this many bins (before window
/// merging). The catalog's predicate-match prefilter, the lowering probe, and
/// the advisor's candidate generation all share this one bound so the what-if
/// prices exactly what the runtime executes.
inline constexpr int64_t kLexLeadEnumMaxBins = 64;

/// Leading-dimension bin count a lex_composite would enumerate for a
/// trailing-only probe: ceil(declared leading domain span / leading bin
/// width). Returns -1 when it cannot be derived (not a lex_composite, no
/// descriptor, unknown leading-column domain, or nonpositive bin width) —
/// callers treat that as "too large to enumerate".
[[nodiscard]] int64_t lex_leading_enum_bins(const AuxEntry& entry);

/// In-memory catalog for the online service.
/// On the gateway rank it holds schema metadata only (no shares).
/// On server ranks it holds both metadata and secret-shared data.
class Catalog
{
public:
    static Catalog& instance();

    /// Route this thread's Catalog::instance() to a private overlay for the
    /// scope's lifetime. The overlay starts with no tables and no
    /// auxiliaries; lookups that miss fall back (read-only) to whatever
    /// catalog instance() resolved to when the scope was installed. Mutations
    /// stay in the overlay, so concurrent what-if workers can register and
    /// unregister hypothetical auxiliaries without racing on the shared
    /// catalog or copying its tables. Scopes nest; the destructor restores
    /// the previous routing. Other threads are unaffected.
    class ThreadLocalOverlay
    {
    public:
        ThreadLocalOverlay();
        ~ThreadLocalOverlay();
        ThreadLocalOverlay(const ThreadLocalOverlay&) = delete;
        ThreadLocalOverlay& operator=(const ThreadLocalOverlay&) = delete;

    private:
        std::unique_ptr<Catalog> overlay_;
        Catalog* previous_;
    };

    void register_table(TableEntry entry);
    void register_auxiliary(AuxEntry entry);

    /// Remove one auxiliary by name (no-op when absent). Used by the offline
    /// advisor to swap hypothetical index designs in and out between what-if
    /// evaluations; the online service never unregisters.
    void unregister_auxiliary(const std::string& name);

    [[nodiscard]] TableEntry* find_table(const std::string& name);
    [[nodiscard]] const TableEntry* find_table(const std::string& name) const;

    [[nodiscard]] AuxEntry* find_auxiliary(const std::string& name);
    [[nodiscard]] const AuxEntry* find_auxiliary(const std::string& name) const;

    /// All auxiliary indexes that can serve a filter predicate over
    /// `(base_table, columns_sorted)` with the given predicate shape.
    /// `columns_sorted` is the set of columns appearing in the predicate
    /// (sorted for canonicality so callers do not depend on iteration order).
    ///
    /// Matching rules per kind:
    ///   - dp_range_tree, special_index (1-D): match iff `columns_sorted`
    ///     contains `aux.base_column`.
    ///   - hilbert: match iff `columns_sorted` contains an ordered column.
    ///   - lex_composite: match iff `columns_sorted` contains the leading
    ///     column, or a trailing one when the leading column has at most
    ///     kLexLeadEnumMaxBins bins.
    /// Lowering gathers the other predicate columns and applies them as secure
    /// post-filters, so an index can prune one conjunct of a wider WHERE clause.
    ///
    /// The lowering layer applies the cost gate. The result is sorted by
    /// registration name, so callers that compare candidates (lowering probes
    /// every one and keeps the smallest window) are deterministic. Overlay
    /// entries shadow fallback entries of the same name.
    [[nodiscard]] std::vector<const AuxEntry*> find_auxiliaries_for_predicate(
        const std::string& base_table,
        const std::vector<std::string>& columns_sorted,
        PredicateShape shape) const;

    /// Find all auxiliary relations derived from a given base table.
    [[nodiscard]] std::vector<const AuxEntry*> find_auxiliaries_for_table(
        const std::string& base_table) const;

    [[nodiscard]] size_t num_tables() const { return tables_.size(); }
    [[nodiscard]] size_t num_auxiliaries() const { return auxiliary_.size(); }

    [[nodiscard]] std::string summary() const;

    void clear();

    Catalog(const Catalog&) = delete;
    Catalog& operator=(const Catalog&) = delete;

private:
    Catalog() = default;

    std::unordered_map<std::string, TableEntry> tables_;
    std::unordered_map<std::string, AuxEntry> auxiliary_;
    /// Read-only lookup fallback for ThreadLocalOverlay instances; nullptr on
    /// the primary catalog. Never followed for mutations.
    Catalog* fallback_ = nullptr;
};

} // namespace privdex
