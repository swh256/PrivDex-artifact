#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace privdex::advisor
{

/// Public per-column metadata the advisor needs. Built by the CLI from
/// schema.json only (types, declared domains and vocabularies); intentionally
/// decoupled from Catalog/DuckDB so the advisor library has no heavy deps.
struct ColumnInfo
{
    std::string name;

    /// True for numeric columns, false for string columns. A string column
    /// becomes a candidate only with a declared vocabulary (see indexable()).
    bool is_ordered = true;

    /// True for dictionary-encoded string columns. The hypothetical catalog
    /// mirrors mksnapshot's metadata for them (32-bit surrogate shares,
    /// first-seen encoding that does not preserve lexical order).
    bool is_string = false;

    /// True for string columns with a publicly declared vocabulary
    /// (schema_config): surrogates are lexical ranks over the declared set
    /// (data-independent), so the column is indexable as an ordered surrogate
    /// dimension whose equality predicates become point windows. Without it a
    /// string column stays non-indexable (secure post-filter only).
    bool has_vocabulary = false;

    /// Indexable as an index dimension: truly ordered, or a categorical
    /// column whose declared vocabulary makes its surrogates a public ordered
    /// domain. Range PREDICATES are still only meaningful when is_ordered.
    [[nodiscard]] bool indexable() const
    {
        return is_ordered || has_vocabulary;
    }

    /// Declared primary key. Lowering's PK-aware paths (join bounds, wide
    /// group-key demotion) need this to match the production snapshot.
    bool is_primary_key = false;

    /// Secret-share width, mirroring mksnapshot (int64 -> 64, else 32).
    int bit_width = 32;

    /// Inclusive value range. domain_min > domain_max means "unknown".
    int64_t domain_min = 0;
    int64_t domain_max = -1;

    /// Dictionary of a string column with a declared vocabulary: entries[i] is
    /// the plaintext of surrogate id i+1 (id 0 = empty sentinel), the same
    /// convention as ColumnDictionary. Used to encode string literals. Empty for the
    /// other string columns, which no filter or join key can use.
    std::vector<std::string> dictionary_entries;

    [[nodiscard]] bool domain_known() const { return domain_min <= domain_max; }
};

/// Public schema + row count for one table.
struct TableSchema
{
    std::string name;
    std::string role;    // optional workload role, e.g. "fact"; may be empty
    int64_t row_count = 0;
    std::vector<ColumnInfo> columns; // public schema order

    [[nodiscard]] const ColumnInfo* find(const std::string& col) const
    {
        for (const auto& c : columns)
        {
            if (c.name == col) return &c;
        }
        return nullptr;
    }
};

/// Public schema for the whole database.
struct SchemaView
{
    std::vector<TableSchema> tables;

    [[nodiscard]] const TableSchema* find(const std::string& table) const
    {
        for (const auto& t : tables)
        {
            if (t.name == table) return &t;
        }
        return nullptr;
    }
};

} // namespace privdex::advisor
