#include "privdex/catalog/catalog.h"

#include <algorithm>
#include <sstream>

namespace privdex
{

std::string index_kind_to_string(IndexKind k)
{
    switch (k)
    {
    case IndexKind::kDpRangeTree:  return "dp_range_tree";
    case IndexKind::kSpecialIndex: return "special_index";
    case IndexKind::kHilbert:      return "hilbert";
    case IndexKind::kLexComposite: return "lex_composite";
    }
    return "unknown";
}

bool index_kind_from_string(const std::string& s,
                            IndexKind& out,
                            std::string& error_out)
{
    if (s == "dp_range_tree") { out = IndexKind::kDpRangeTree;  return true; }
    if (s == "special_index")
    {
        out = IndexKind::kSpecialIndex;
        return true;
    }
    if (s == "hilbert")       { out = IndexKind::kHilbert;        return true; }
    if (s == "lex_composite") { out = IndexKind::kLexComposite;   return true; }
    error_out = "unknown index kind '" + s
                + "' (expected 'dp_range_tree', 'hilbert',"
                  " 'lex_composite' or 'special_index')";
    return false;
}

namespace
{
/// Per-thread routing target for Catalog::instance(); nullptr selects the
/// process-wide primary catalog. Installed by Catalog::ThreadLocalOverlay.
thread_local Catalog* tl_catalog_override = nullptr;
} // namespace

Catalog& Catalog::instance()
{
    static Catalog c;
    return tl_catalog_override != nullptr ? *tl_catalog_override : c;
}

Catalog::ThreadLocalOverlay::ThreadLocalOverlay()
    : overlay_(new Catalog()), previous_(tl_catalog_override)
{
    // Resolve the fallback through the routing in effect right now, so nested
    // overlays chain to each other and the outermost chains to the primary.
    overlay_->fallback_ = &Catalog::instance();
    tl_catalog_override = overlay_.get();
}

Catalog::ThreadLocalOverlay::~ThreadLocalOverlay()
{
    tl_catalog_override = previous_;
}

void Catalog::register_table(TableEntry entry)
{
    auto name = entry.name;
    tables_[name] = std::move(entry);
}

void Catalog::register_auxiliary(AuxEntry entry)
{
    auto name = entry.name;
    auxiliary_[name] = std::move(entry);
}

void Catalog::unregister_auxiliary(const std::string& name)
{
    auxiliary_.erase(name);
}

TableEntry* Catalog::find_table(const std::string& name)
{
    auto it = tables_.find(name);
    if (it != tables_.end()) return &it->second;
    return fallback_ != nullptr ? fallback_->find_table(name) : nullptr;
}

const TableEntry* Catalog::find_table(const std::string& name) const
{
    auto it = tables_.find(name);
    if (it != tables_.end()) return &it->second;
    return fallback_ != nullptr ? fallback_->find_table(name) : nullptr;
}

AuxEntry* Catalog::find_auxiliary(const std::string& name)
{
    auto it = auxiliary_.find(name);
    if (it != auxiliary_.end()) return &it->second;
    return fallback_ != nullptr ? fallback_->find_auxiliary(name) : nullptr;
}

const AuxEntry* Catalog::find_auxiliary(const std::string& name) const
{
    auto it = auxiliary_.find(name);
    if (it != auxiliary_.end()) return &it->second;
    return fallback_ != nullptr ? fallback_->find_auxiliary(name) : nullptr;
}

std::vector<const AuxEntry*> Catalog::find_auxiliaries_for_table(
    const std::string& base_table) const
{
    std::vector<const AuxEntry*> result;
    for (const auto& [name, entry] : auxiliary_)
    {
        if (entry.base_table == base_table)
        {
            result.push_back(&entry);
        }
    }
    if (fallback_ != nullptr)
    {
        for (const AuxEntry* entry :
             fallback_->find_auxiliaries_for_table(base_table))
        {
            // Overlay entries shadow fallback entries of the same name.
            if (auxiliary_.find(entry->name) == auxiliary_.end())
            {
                result.push_back(entry);
            }
        }
    }
    return result;
}

namespace
{

/// Predicate-match rule of find_auxiliaries_for_predicate; its header comment
/// has the per-kind semantics.
bool aux_matches_predicate(const AuxEntry& entry,
                           const std::string& base_table,
                           const std::vector<std::string>& columns_sorted)
{
    if (entry.base_table != base_table) return false;

    switch (entry.kind)
    {
    case IndexKind::kDpRangeTree:
    case IndexKind::kSpecialIndex:
        return std::find(columns_sorted.begin(), columns_sorted.end(),
                         entry.base_column) != columns_sorted.end();
    case IndexKind::kHilbert:
    {
        const auto* hd = std::get_if<HilbertDescriptor>(&entry.descriptor);
        if (!hd) return false;
        // The index is usable when at least one queried column is an
        // indexed ordered attribute; predicates on the remaining columns
        // (including categorical ones without a declared vocabulary) are
        // re-checked by the gather's secure post-filter — the same
        // contract as dp_range_tree.
        for (const auto& c : columns_sorted)
        {
            for (const auto& oc : hd->ordered_columns)
            {
                if (oc == c) return true;
            }
        }
        return false;
    }
    case IndexKind::kLexComposite:
    {
        const auto* hd = std::get_if<HilbertDescriptor>(&entry.descriptor);
        if (!hd || hd->ordered_columns.empty()) return false;
        // Lex order makes only leading-column ranges contiguous: a probe
        // that leaves ordered_columns[0] unconstrained shatters into
        // 2^hilbert_bits payload fragments, so unlike kHilbert the index
        // is usable only when the leading column is queried. Trailing
        // columns refine within each leading bin; every other predicate
        // stays a secure post-filter.
        for (const auto& c : columns_sorted)
        {
            if (c == hd->ordered_columns[0]) return true;
        }
        // Small-leading-domain exception: a trailing-only probe is a bounded
        // enumeration (the prober pins the leading dim to its full declared
        // domain), so a queried trailing column still makes the index usable.
        const int64_t bins0 = lex_leading_enum_bins(entry);
        if (bins0 >= 0 && bins0 <= kLexLeadEnumMaxBins)
        {
            for (const auto& c : columns_sorted)
            {
                for (size_t j = 1; j < hd->ordered_columns.size(); ++j)
                {
                    if (c == hd->ordered_columns[j]) return true;
                }
            }
        }
        return false;
    }
    }
    return false;
}

} // namespace

int64_t lex_leading_enum_bins(const AuxEntry& entry)
{
    if (entry.kind != IndexKind::kLexComposite) return -1;
    const auto* hd = std::get_if<HilbertDescriptor>(&entry.descriptor);
    if (hd == nullptr || hd->ordered_columns.empty()
        || hd->ordered_bin_widths.empty() || hd->ordered_bin_widths[0] <= 0)
    {
        return -1;
    }
    for (const auto& cm : entry.columns)
    {
        if (cm.name != hd->ordered_columns[0]) continue;
        if (cm.domain_min > cm.domain_max) return -1; // unknown domain
        const int64_t span = cm.domain_max - cm.domain_min + 1;
        return (span + hd->ordered_bin_widths[0] - 1)
               / hd->ordered_bin_widths[0];
    }
    return -1;
}

std::vector<const AuxEntry*> Catalog::find_auxiliaries_for_predicate(
    const std::string& base_table,
    const std::vector<std::string>& columns_sorted,
    PredicateShape shape) const
{
    // `shape` does not filter: every index kind supports both point and range
    // probes; lowering compares the probed windows across candidates.
    std::vector<const AuxEntry*> out;
    if (columns_sorted.empty()) return out;

    for (const auto& [name, entry] : auxiliary_)
    {
        if (aux_matches_predicate(entry, base_table, columns_sorted))
        {
            out.push_back(&entry);
        }
    }
    if (fallback_ != nullptr)
    {
        for (const AuxEntry* e : fallback_->find_auxiliaries_for_predicate(
                 base_table, columns_sorted, shape))
        {
            // Overlay entries shadow fallback entries of the same name.
            if (auxiliary_.find(e->name) == auxiliary_.end())
            {
                out.push_back(e);
            }
        }
    }
    std::sort(out.begin(), out.end(),
              [](const AuxEntry* a, const AuxEntry* b)
              { return a->name < b->name; });
    return out;
}

std::string Catalog::summary() const
{
    std::ostringstream out;
    out << "Catalog: " << tables_.size() << " table(s)";
    if (!auxiliary_.empty())
    {
        out << ", " << auxiliary_.size() << " auxiliary relation(s)";
    }
    out << "\n";
    for (const auto& [name, entry] : tables_)
    {
        out << "  " << name << " [" << entry.role << "] "
            << entry.row_count << " rows, "
            << entry.columns.size() << " columns\n";
        for (const auto& col : entry.columns)
        {
            out << "    " << col.name << " : " << col.logical_type
                << " (" << col.bit_width << "-bit "
                << (col.domain == ShareDomain::kBool ? "bool" : "arith")
                << ")";
            if (col.is_encoded_string())
            {
                out << " [enc:"
                    << (col.encoding_kind == ColumnEncodingKind::kDictSorted
                            ? "dict_sorted"
                            : "dict_first_seen")
                    << (col.dictionary.entries.empty()
                            ? ""
                            : (" entries=" + std::to_string(col.dictionary.entries.size())))
                    << "]";
            }
            out << "\n";
        }
    }
    for (const auto& [name, entry] : auxiliary_)
    {
        out << "  " << name << " [aux:" << index_kind_to_string(entry.kind)
            << " <- " << entry.base_table;
        if (!entry.base_column.empty())
        {
            out << "." << entry.base_column;
        }
        out << "] " << entry.row_count << " rows, "
            << entry.columns.size() << " columns\n";
    }
    return out.str();
}

void Catalog::clear()
{
    tables_.clear();
    auxiliary_.clear();
}

} // namespace privdex
