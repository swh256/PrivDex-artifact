#include "privdex/snapshot/manifest.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <set>
#include <string>
#include <system_error>

#include <nlohmann/json.hpp>

#include "privdex/snapshot/tree_sidecar.h"

using json = nlohmann::json;

namespace privdex
{

namespace
{

/// Map ShareDomain to the canonical manifest string.
std::string share_domain_to_string(ShareDomain d)
{
    switch (d)
    {
    case ShareDomain::kBool:  return "bool";
    case ShareDomain::kArith: return "arith";
    }
    return "bool";
}

std::string encoding_kind_to_string(StringEncodingKind k)
{
    switch (k)
    {
    case StringEncodingKind::kNone:           return "none";
    case StringEncodingKind::kDictFirstSeen:  return "dict_first_seen";
    case StringEncodingKind::kDictSorted:     return "dict_sorted";
    }
    return "none";
}

/// Strictly parse a string-encoding `kind` tag. Returns false on unknown
/// values so the manifest loader can fail fast instead of silently treating
/// an owner-written tag as "none".
bool encoding_kind_from_string(const std::string& s,
                               StringEncodingKind& out,
                               std::string& error_out)
{
    if (s == "none")
    {
        out = StringEncodingKind::kNone;
        return true;
    }
    if (s == "dict_first_seen")
    {
        out = StringEncodingKind::kDictFirstSeen;
        return true;
    }
    if (s == "dict_sorted")
    {
        out = StringEncodingKind::kDictSorted;
        return true;
    }
    error_out = "unknown encoding kind '" + s
                + "' (expected 'none', 'dict_first_seen', or 'dict_sorted')";
    return false;
}

/// Parse a manifest share_domain field strictly.
bool share_domain_from_string(const std::string& s,
                              ShareDomain& out,
                              std::string& error_out)
{
    if (s == "bool")
    {
        out = ShareDomain::kBool;
        return true;
    }
    if (s == "arith")
    {
        out = ShareDomain::kArith;
        return true;
    }
    error_out = "unknown share_domain '" + s + "' (expected 'bool' or 'arith')";
    return false;
}

bool require_string(const json& j,
                    const char* field,
                    const std::string& context,
                    std::string& out,
                    std::string& error_out)
{
    if (!j.contains(field) || !j[field].is_string())
    {
        error_out = context + ": missing or non-string field '" + field + "'";
        return false;
    }
    out = j[field].get<std::string>();
    if (out.empty())
    {
        error_out = context + ": empty value for field '" + field + "'";
        return false;
    }
    return true;
}

bool require_integer(const json& j,
                     const char* field,
                     const std::string& context,
                     int64_t& out,
                     std::string& error_out)
{
    if (!j.contains(field) || !j[field].is_number_integer())
    {
        error_out = context + ": missing or non-integer field '" + field + "'";
        return false;
    }
    out = j[field].get<int64_t>();
    return true;
}

/// Serialize a single ColumnManifest. Kept separate so tables and aux
/// relations share exactly one column-encoding path.
json encode_column(const ColumnManifest& c)
{
    json cj;
    cj["name"] = c.name;
    cj["logical_type"] = c.logical_type;
    cj["share_domain"] = share_domain_to_string(c.share_domain);
    cj["bit_width"] = c.bit_width;
    if (c.domain_min <= c.domain_max)
    {
        cj["domain_min"] = c.domain_min;
        cj["domain_max"] = c.domain_max;
    }
    if (c.is_primary_key)
    {
        cj["is_primary_key"] = true;
    }
    // Encoding block is written only when the column actually carries an
    // encoding (i.e. string columns); the loader reads a missing block as
    // kNone.
    if (c.encoding.kind != StringEncodingKind::kNone)
    {
        json ej;
        ej["kind"] = encoding_kind_to_string(c.encoding.kind);
        ej["preserves_lexical_order"] = c.encoding.preserves_lexical_order;
        if (!c.encoding.dictionary_path.empty())
        {
            ej["dictionary_path"] = c.encoding.dictionary_path;
        }
        cj["encoding"] = std::move(ej);
    }
    return cj;
}

/// Parse one column entry and validate all required fields. Does not check
/// for duplicate names; callers maintain the per-relation seen-set.
bool decode_column(const json& cj,
                   const std::string& context,
                   ColumnManifest& out,
                   std::string& error_out)
{
    if (!require_string(cj, "name", context, out.name, error_out)) return false;
    if (!require_string(cj, "logical_type", context, out.logical_type, error_out))
    {
        return false;
    }

    std::string domain_str;
    if (!require_string(cj, "share_domain", context, domain_str, error_out))
    {
        return false;
    }
    if (!share_domain_from_string(domain_str, out.share_domain, error_out))
    {
        error_out = context + ": " + error_out;
        return false;
    }

    int64_t bit_width = 0;
    if (!require_integer(cj, "bit_width", context, bit_width, error_out))
    {
        return false;
    }
    if (bit_width <= 0 || bit_width > 64)
    {
        error_out = context + ": bit_width must be in (0, 64] (got "
                    + std::to_string(bit_width) + ")";
        return false;
    }
    out.bit_width = static_cast<int>(bit_width);

    // Optional value range.
    if (cj.contains("domain_min") && cj.contains("domain_max"))
    {
        out.domain_min = cj["domain_min"].get<int64_t>();
        out.domain_max = cj["domain_max"].get<int64_t>();
    }
    if (cj.contains("is_primary_key"))
    {
        if (!cj["is_primary_key"].is_boolean())
        {
            error_out = context + ": 'is_primary_key' must be a boolean";
            return false;
        }
        out.is_primary_key = cj["is_primary_key"].get<bool>();
    }

    // Optional encoding block. Non-string columns do not write this, so
    // missing == kNone. When present, we strictly validate the kind and the
    // lexical-order bit must be a boolean.
    if (cj.contains("encoding"))
    {
        const auto& ej = cj["encoding"];
        if (!ej.is_object())
        {
            error_out = context + ": 'encoding' must be an object";
            return false;
        }
        std::string kind_str;
        if (!require_string(ej, "kind", context + ".encoding",
                            kind_str, error_out))
        {
            return false;
        }
        if (!encoding_kind_from_string(kind_str, out.encoding.kind, error_out))
        {
            error_out = context + ".encoding: " + error_out;
            return false;
        }
        if (!ej.contains("preserves_lexical_order")
            || !ej["preserves_lexical_order"].is_boolean())
        {
            error_out = context + ".encoding: missing or non-boolean"
                        " 'preserves_lexical_order'";
            return false;
        }
        out.encoding.preserves_lexical_order =
            ej["preserves_lexical_order"].get<bool>();
        out.encoding.dictionary_path = ej.value("dictionary_path", "");

        // Semantic invariants: encoded columns must carry a dictionary path,
        // and the lexical-order bit must agree with the declared kind. These
        // are the contract the gateway relies on at decode time.
        if (out.encoding.kind == StringEncodingKind::kDictFirstSeen
            && out.encoding.preserves_lexical_order)
        {
            error_out = context + ".encoding: kind 'dict_first_seen' cannot"
                        " claim preserves_lexical_order=true";
            return false;
        }
        if (out.encoding.kind == StringEncodingKind::kDictSorted
            && !out.encoding.preserves_lexical_order)
        {
            error_out = context + ".encoding: kind 'dict_sorted' must"
                        " have preserves_lexical_order=true";
            return false;
        }
        if ((out.encoding.kind == StringEncodingKind::kDictFirstSeen
             || out.encoding.kind == StringEncodingKind::kDictSorted)
            && out.encoding.dictionary_path.empty())
        {
            error_out = context + ".encoding: dictionary kind requires a"
                        " non-empty 'dictionary_path'";
            return false;
        }
    }
    return true;
}

/// Parse a JSON array of integers into a std::vector<int64_t>. Used by the
/// descriptor decoders below. Returns false if any element is not an integer.
bool require_int_array(const json& j,
                       const char* field,
                       const std::string& context,
                       std::vector<int64_t>& out,
                       std::string& error_out)
{
    if (!j.contains(field) || !j[field].is_array())
    {
        error_out = context + ": missing or non-array field '" + field + "'";
        return false;
    }
    out.clear();
    out.reserve(j[field].size());
    for (size_t i = 0; i < j[field].size(); ++i)
    {
        const auto& el = j[field][i];
        if (!el.is_number_integer())
        {
            error_out = context + "." + field + "[" + std::to_string(i)
                        + "]: must be an integer";
            return false;
        }
        out.push_back(el.get<int64_t>());
    }
    return true;
}

bool require_double(const json& j,
                    const char* field,
                    const std::string& context,
                    double& out,
                    std::string& error_out)
{
    if (!j.contains(field) || !j[field].is_number())
    {
        error_out = context + ": missing or non-number field '" + field + "'";
        return false;
    }
    out = j[field].get<double>();
    return true;
}

/// Validate the DP privacy parameters carried on every descriptor.
bool check_privacy_params(double epsilon,
                          double delta,
                          const std::string& context,
                          std::string& error_out)
{
    if (!(epsilon > 0.0))
    {
        error_out = context + ": epsilon must be > 0";
        return false;
    }
    if (!(delta > 0.0 && delta < 1.0))
    {
        error_out = context + ": delta must be in (0, 1)";
        return false;
    }
    return true;
}

bool check_payload_windows(const std::vector<int64_t>& bucket_offset,
                           const std::vector<int64_t>& bucket_size,
                           int64_t row_count,
                           const std::string& context,
                           std::string& error_out)
{
    if (bucket_offset.size() != bucket_size.size())
    {
        error_out = context + ": bucket_offset and bucket_size must have the"
                    " same length (got " + std::to_string(bucket_offset.size())
                    + " vs " + std::to_string(bucket_size.size()) + ")";
        return false;
    }
    for (size_t i = 0; i < bucket_offset.size(); ++i)
    {
        if (bucket_offset[i] < 0)
        {
            error_out = context + ": bucket_offset[" + std::to_string(i)
                        + "] is negative";
            return false;
        }
        if (bucket_size[i] < 0)
        {
            error_out = context + ": bucket_size[" + std::to_string(i)
                        + "] is negative";
            return false;
        }
        if (bucket_offset[i] + bucket_size[i] > row_count)
        {
            error_out = context + ": bucket window "
                        + std::to_string(i) + " ends at offset "
                        + std::to_string(bucket_offset[i] + bucket_size[i])
                        + " > row_count " + std::to_string(row_count);
            return false;
        }
    }
    return true;
}

bool decode_special_index_descriptor(const json& dj,
                                        const std::string& context,
                                        int64_t row_count,
                                        SpecialIndexDescriptor& out,
                                        std::string& error_out)
{
    if (!require_string(dj, "base_column", context, out.base_column, error_out))
    {
        return false;
    }
    if (!require_integer(dj, "bin_width",  context, out.bin_width,  error_out)
        || !require_integer(dj, "domain_min", context, out.domain_min, error_out)
        || !require_integer(dj, "num_bins",   context, out.num_bins,   error_out))
    {
        return false;
    }
    if (out.bin_width <= 0)
    {
        error_out = context + ": bin_width must be > 0";
        return false;
    }
    if (out.num_bins <= 0)
    {
        error_out = context + ": num_bins must be > 0";
        return false;
    }
    if (!require_int_array(dj, "bucket_offset", context, out.bucket_offset, error_out)
        || !require_int_array(dj, "bucket_size", context, out.bucket_size, error_out))
    {
        return false;
    }
    if (static_cast<int64_t>(out.bucket_offset.size()) != out.num_bins)
    {
        error_out = context + ": bucket_offset length "
                    + std::to_string(out.bucket_offset.size())
                    + " does not match num_bins "
                    + std::to_string(out.num_bins);
        return false;
    }
    if (!check_payload_windows(out.bucket_offset, out.bucket_size,
                               row_count, context, error_out))
    {
        return false;
    }
    if (!require_double(dj, "epsilon", context, out.epsilon, error_out)
        || !require_double(dj, "delta", context, out.delta, error_out))
    {
        return false;
    }
    return check_privacy_params(out.epsilon, out.delta, context, error_out);
}

bool decode_dp_range_tree_descriptor(const json& dj,
                                     const std::string& context,
                                     DpRangeTreeDescriptor& out,
                                     std::string& error_out)
{
    if (!require_string(dj, "base_column", context, out.base_column, error_out))
    {
        return false;
    }
    if (!require_integer(dj, "bin_width",  context, out.bin_width,  error_out)
        || !require_integer(dj, "domain_min", context, out.domain_min, error_out)
        || !require_integer(dj, "num_bins",   context, out.num_bins,   error_out))
    {
        return false;
    }
    if (out.bin_width <= 0)
    {
        error_out = context + ": bin_width must be > 0";
        return false;
    }
    if (out.num_bins <= 0)
    {
        error_out = context + ": num_bins must be > 0";
        return false;
    }
    if (!require_int_array(dj, "tree_lower", context, out.tree_lower, error_out)
        || !require_int_array(dj, "tree_upper", context, out.tree_upper, error_out))
    {
        return false;
    }
    if (out.tree_lower.size() != out.tree_upper.size())
    {
        error_out = context + ": tree_lower and tree_upper must have the same"
                    " length (got " + std::to_string(out.tree_lower.size())
                    + " vs " + std::to_string(out.tree_upper.size()) + ")";
        return false;
    }
    // Heap layout: index 0 unused, length is 2 * next_pow2(num_bins). Enforce
    // it (the Hilbert decoder cross-checks its tree_len the same way) so a
    // manifest with mismatched num_bins vs tree length fails loudly instead
    // of silently mis-indexing at probe time.
    int64_t n_pow2 = 1;
    while (n_pow2 < out.num_bins)
    {
        n_pow2 <<= 1;
    }
    if (static_cast<int64_t>(out.tree_lower.size()) != 2 * n_pow2)
    {
        error_out = context + ": tree length "
                    + std::to_string(out.tree_lower.size())
                    + " does not match 2 * next_pow2(num_bins) = "
                    + std::to_string(2 * n_pow2);
        return false;
    }
    // The tree_lower[v] <= tree_upper[v] invariant holds for every used node.
    for (size_t v = 1; v < out.tree_lower.size(); ++v)
    {
        if (out.tree_lower[v] > out.tree_upper[v])
        {
            error_out = context + ": tree_lower[" + std::to_string(v) + "]="
                        + std::to_string(out.tree_lower[v])
                        + " > tree_upper[" + std::to_string(v) + "]="
                        + std::to_string(out.tree_upper[v]);
            return false;
        }
    }
    if (!require_double(dj, "epsilon", context, out.epsilon, error_out)
        || !require_double(dj, "delta", context, out.delta, error_out))
    {
        return false;
    }
    return check_privacy_params(out.epsilon, out.delta, context, error_out);
}

/// Decode a required array of non-empty strings. Mirrors `require_int_array`
/// for the string element type.
bool require_string_array_local(const json& j,
                                const char* field,
                                const std::string& context,
                                bool allow_empty,
                                std::vector<std::string>& out,
                                std::string& error_out)
{
    if (!j.contains(field) || !j[field].is_array())
    {
        error_out = context + ": missing or non-array field '" + field + "'";
        return false;
    }
    if (!allow_empty && j[field].empty())
    {
        error_out = context + ": field '" + field + "' must be non-empty";
        return false;
    }
    out.clear();
    out.reserve(j[field].size());
    for (size_t i = 0; i < j[field].size(); ++i)
    {
        const auto& el = j[field][i];
        if (!el.is_string() || el.get<std::string>().empty())
        {
            error_out = context + "." + field + "[" + std::to_string(i)
                        + "]: must be a non-empty string";
            return false;
        }
        out.push_back(el.get<std::string>());
    }
    return true;
}

bool decode_hilbert_descriptor(const json& dj,
                               const std::string& context,
                               const std::string& snapshot_root,
                               int64_t row_count,
                               HilbertDescriptor& out,
                               std::string& error_out)
{
    // Ordered (Hilbert) attributes — at least one.
    if (!require_string_array_local(dj, "ordered_columns", context, false,
                                    out.ordered_columns, error_out))
    {
        return false;
    }
    const size_t d = out.ordered_columns.size();
    if (!require_int_array(dj, "ordered_bin_widths", context,
                           out.ordered_bin_widths, error_out)
        || !require_int_array(dj, "ordered_domain_min", context,
                              out.ordered_domain_min, error_out))
    {
        return false;
    }
    if (out.ordered_bin_widths.size() != d || out.ordered_domain_min.size() != d)
    {
        error_out = context + ": ordered_bin_widths and ordered_domain_min must"
                    " match ordered_columns length " + std::to_string(d);
        return false;
    }
    for (size_t i = 0; i < d; ++i)
    {
        if (out.ordered_bin_widths[i] <= 0)
        {
            error_out = context + ": ordered_bin_widths[" + std::to_string(i)
                        + "] must be > 0";
            return false;
        }
    }

    if (!require_integer(dj, "hilbert_bits", context, out.hilbert_bits, error_out)
        || !require_integer(dj, "tree_len", context, out.tree_len, error_out))
    {
        return false;
    }
    if (out.hilbert_bits < 0)
    {
        error_out = context + ": hilbert_bits must be >= 0";
        return false;
    }
    // cells = 2^(hilbert_bits * d). Guard the exponent so the shift is defined
    // and the dense per-leaf heap stays addressable.
    const int64_t total_bits = out.hilbert_bits * static_cast<int64_t>(d);
    if (total_bits > 62)
    {
        error_out = context + ": hilbert_bits * d = " + std::to_string(total_bits)
                    + " exceeds 62 (Hilbert key space too large)";
        return false;
    }
    const int64_t cells = int64_t{1} << total_bits;
    if (out.tree_len != 2 * cells)
    {
        error_out = context + ": tree_len " + std::to_string(out.tree_len)
                    + " must equal 2 * 2^(hilbert_bits*d) = "
                    + std::to_string(2 * cells);
        return false;
    }

    // Payload length; public metadata used to clamp probe windows.
    out.row_count = row_count;

    // Trees arrive either inline (small fixtures) or in the binary
    // sidecar referenced by `tree_file`. Both paths fill the same in-memory
    // arrays, which the invariant checks below and every consumer read.
    if (dj.contains("tree_file"))
    {
        if (!dj["tree_file"].is_string()
            || dj["tree_file"].get<std::string>().empty())
        {
            error_out = context + ": tree_file must be a non-empty string";
            return false;
        }
        out.tree_file = dj["tree_file"].get<std::string>();
        const std::string full = snapshot_root.empty()
            ? out.tree_file : snapshot_root + "/" + out.tree_file;
        if (!load_tree_sidecar(full, /*num_leaves=*/1, out.tree_len,
                               out.tree_lower, out.tree_upper, error_out))
        {
            error_out = context + ": " + error_out;
            return false;
        }
    }
    else if (!require_int_array(dj, "tree_lower", context, out.tree_lower,
                                error_out)
             || !require_int_array(dj, "tree_upper", context, out.tree_upper,
                                   error_out))
    {
        return false;
    }
    if (out.tree_lower.size() != out.tree_upper.size())
    {
        error_out = context + ": tree_lower and tree_upper must have the same"
                    " length (got " + std::to_string(out.tree_lower.size())
                    + " vs " + std::to_string(out.tree_upper.size()) + ")";
        return false;
    }
    if (static_cast<int64_t>(out.tree_lower.size()) != out.tree_len)
    {
        error_out = context + ": tree_lower length "
                    + std::to_string(out.tree_lower.size())
                    + " must equal tree_len = " + std::to_string(out.tree_len);
        return false;
    }
    for (size_t k = 0; k < out.tree_lower.size(); ++k)
    {
        if (out.tree_lower[k] > out.tree_upper[k])
        {
            error_out = context + ": tree_lower[" + std::to_string(k) + "]="
                        + std::to_string(out.tree_lower[k])
                        + " > tree_upper[" + std::to_string(k) + "]="
                        + std::to_string(out.tree_upper[k]);
            return false;
        }
    }

    if (!require_double(dj, "epsilon", context, out.epsilon, error_out)
        || !require_double(dj, "delta", context, out.delta, error_out))
    {
        return false;
    }
    return check_privacy_params(out.epsilon, out.delta, context, error_out);
}

} // anonymous namespace

bool write_manifest(const SnapshotManifest& manifest,
                    const std::string& path,
                    std::string& error_out)
{
    json j;
    j["version"] = manifest.version;
    if (!manifest.benchmark.empty())
    {
        j["benchmark"] = manifest.benchmark;
    }
    if (!manifest.generator.empty())
    {
        j["generator"] = manifest.generator;
    }

    j["tables"] = json::array();
    for (const auto& t : manifest.tables)
    {
        json tj;
        tj["name"] = t.name;
        tj["role"] = t.role;
        tj["row_count"] = t.row_count;
        tj["columns"] = json::array();
        for (const auto& c : t.columns)
        {
            tj["columns"].push_back(encode_column(c));
        }
        j["tables"].push_back(tj);
    }

    // Auxiliary relations are written only when present; the loader treats a
    // missing key as "no indexes".
    if (!manifest.auxiliary.empty())
    {
        j["auxiliary"] = json::array();
        for (const auto& a : manifest.auxiliary)
        {
            json aj;
            aj["name"] = a.name;
            aj["kind"] = index_kind_to_string(a.kind);
            aj["base_table"] = a.base_table;
            if (!a.base_column.empty())
            {
                aj["base_column"] = a.base_column;
            }
            aj["row_count"] = a.row_count;
            aj["columns"] = json::array();
            for (const auto& c : a.columns)
            {
                aj["columns"].push_back(encode_column(c));
            }
            // Typed descriptor block. The active variant alternative must
            // agree with `kind`; the loader enforces that every aux entry
            // carries a real (non-monostate) descriptor.
            std::visit([&aj](const auto& d) {
                using T = std::decay_t<decltype(d)>;
                if constexpr (std::is_same_v<T, DpRangeTreeDescriptor>)
                {
                    json dj;
                    dj["base_column"] = d.base_column;
                    dj["bin_width"]   = d.bin_width;
                    dj["domain_min"]  = d.domain_min;
                    dj["num_bins"]    = d.num_bins;
                    dj["tree_lower"]  = d.tree_lower;
                    dj["tree_upper"]  = d.tree_upper;
                    dj["epsilon"]     = d.epsilon;
                    dj["delta"]       = d.delta;
                    aj["descriptor"] = std::move(dj);
                }
                else if constexpr (std::is_same_v<T, SpecialIndexDescriptor>)
                {
                    json dj;
                    dj["base_column"] = d.base_column;
                    dj["bin_width"] = d.bin_width;
                    dj["domain_min"] = d.domain_min;
                    dj["num_bins"] = d.num_bins;
                    dj["bucket_offset"] = d.bucket_offset;
                    dj["bucket_size"] = d.bucket_size;
                    dj["epsilon"] = d.epsilon;
                    dj["delta"] = d.delta;
                    aj["descriptor"] = std::move(dj);
                }
                else if constexpr (std::is_same_v<T, HilbertDescriptor>)
                {
                    json dj;
                    dj["ordered_columns"]         = d.ordered_columns;
                    dj["ordered_bin_widths"]      = d.ordered_bin_widths;
                    dj["ordered_domain_min"]      = d.ordered_domain_min;
                    dj["hilbert_bits"]            = d.hilbert_bits;
                    if (!d.tree_file.empty())
                    {
                        // Trees live in the binary sidecar; inlined as JSON
                        // numbers they can take hundreds of MB.
                        dj["tree_file"] = d.tree_file;
                    }
                    else
                    {
                        dj["tree_lower"] = d.tree_lower;
                        dj["tree_upper"] = d.tree_upper;
                    }
                    dj["tree_len"]                = d.tree_len;
                    dj["epsilon"]                 = d.epsilon;
                    dj["delta"]                   = d.delta;
                    aj["descriptor"] = std::move(dj);
                }
                // monostate is unreachable here — the loader rejects aux
                // entries that arrive in an uninitialized state.
            }, a.descriptor);
            j["auxiliary"].push_back(aj);
        }
    }

    // Ensure the parent directory exists; without this, write silently fails
    // on a fresh snapshot root that has no pre-existing tree.
    std::filesystem::path fs_path(path);
    if (fs_path.has_parent_path())
    {
        std::error_code ec;
        std::filesystem::create_directories(fs_path.parent_path(), ec);
        if (ec)
        {
            error_out = "failed to create parent directory for '" + path
                        + "': " + ec.message();
            return false;
        }
    }

    std::ofstream out(path);
    if (!out.is_open())
    {
        error_out = "failed to open manifest for writing: " + path;
        return false;
    }
    out << j.dump(2) << "\n";
    if (!out.good())
    {
        error_out = "failed to write manifest: " + path;
        return false;
    }
    return true;
}

bool load_manifest(const std::string& path,
                   SnapshotManifest& manifest,
                   std::string& error_out)
{
    // Sidecar tree files are referenced relative to the manifest's directory.
    const std::string snapshot_root =
        std::filesystem::path(path).parent_path().string();

    std::ifstream in(path);
    if (!in.is_open())
    {
        error_out = "failed to open manifest: " + path;
        return false;
    }

    json j;
    try
    {
        j = json::parse(in);
    }
    catch (const json::parse_error& e)
    {
        error_out = "manifest JSON parse error in " + path + ": " + e.what();
        return false;
    }

    int64_t version = 0;
    if (!require_integer(j, "version", path, version, error_out))
    {
        return false;
    }
    if (version != kManifestVersion)
    {
        error_out = path + ": manifest version " + std::to_string(version)
                    + " is not supported (expected "
                    + std::to_string(kManifestVersion) + ")";
        return false;
    }
    manifest.version = static_cast<int>(version);

    manifest.benchmark = j.value("benchmark", "");
    manifest.generator = j.value("generator", "");

    if (!j.contains("tables") || !j["tables"].is_array())
    {
        error_out = path + ": missing or non-array field 'tables'";
        return false;
    }

    manifest.tables.clear();
    std::set<std::string> seen_tables;

    for (const auto& tj : j["tables"])
    {
        TableManifest t;
        std::string ctx = path + ": table[" + std::to_string(manifest.tables.size()) + "]";

        if (!require_string(tj, "name", ctx, t.name, error_out)) return false;
        if (!seen_tables.insert(t.name).second)
        {
            error_out = ctx + ": duplicate table name '" + t.name + "'";
            return false;
        }
        if (!require_string(tj, "role", ctx, t.role, error_out)) return false;
        // The role is carried through verbatim; only "fact" carries planner
        // meaning (star fact-role detection in the frontend), every other
        // value (dimension, bridge, ...) is treated alike, so no whitelist.
        if (t.role.empty())
        {
            error_out = ctx + ": role must be a non-empty string";
            return false;
        }

        int64_t row_count = 0;
        if (!require_integer(tj, "row_count", ctx, row_count, error_out))
        {
            return false;
        }
        if (row_count < 0)
        {
            error_out = ctx + ": row_count must be >= 0 (got "
                        + std::to_string(row_count) + ")";
            return false;
        }
        t.row_count = row_count;

        if (!tj.contains("columns") || !tj["columns"].is_array()
            || tj["columns"].empty())
        {
            error_out = ctx + ": missing or empty 'columns' array";
            return false;
        }

        std::set<std::string> seen_cols;
        for (const auto& cj : tj["columns"])
        {
            ColumnManifest c;
            std::string cctx = ctx + ".column[" + std::to_string(t.columns.size()) + "]";
            if (!decode_column(cj, cctx, c, error_out)) return false;
            if (!seen_cols.insert(c.name).second)
            {
                error_out = cctx + ": duplicate column name '" + c.name
                            + "' in table '" + t.name + "'";
                return false;
            }
            t.columns.push_back(std::move(c));
        }

        manifest.tables.push_back(std::move(t));
    }

    // Auxiliary relations are optional (a snapshot without indexes has none);
    // when present, they go through the same strict validation path as base
    // tables.
    manifest.auxiliary.clear();
    if (j.contains("auxiliary"))
    {
        if (!j["auxiliary"].is_array())
        {
            error_out = path + ": 'auxiliary' must be an array if present";
            return false;
        }

        // Auxiliary names must be globally unique across both tables and
        // auxiliary relations — they share the server<rank>/<name>/ directory.
        std::set<std::string> seen_aux = seen_tables;
        for (const auto& aj : j["auxiliary"])
        {
            AuxiliaryRelation a;
            std::string ctx = path + ": auxiliary[" + std::to_string(manifest.auxiliary.size()) + "]";

            if (!require_string(aj, "name", ctx, a.name, error_out)) return false;
            if (!seen_aux.insert(a.name).second)
            {
                error_out = ctx + ": name '" + a.name
                            + "' collides with an existing table or auxiliary relation";
                return false;
            }
            std::string kind_str;
            if (!require_string(aj, "kind", ctx, kind_str, error_out)) return false;
            if (!index_kind_from_string(kind_str, a.kind, error_out))
            {
                error_out = ctx + ": " + error_out;
                return false;
            }
            if (!require_string(aj, "base_table", ctx, a.base_table, error_out))
            {
                return false;
            }
            if (!seen_tables.count(a.base_table))
            {
                error_out = ctx + ": base_table '" + a.base_table
                            + "' is not declared in 'tables'";
                return false;
            }
            a.base_column = aj.value("base_column", "");

            int64_t row_count = 0;
            if (!require_integer(aj, "row_count", ctx, row_count, error_out))
            {
                return false;
            }
            if (row_count < 0)
            {
                error_out = ctx + ": row_count must be >= 0 (got "
                            + std::to_string(row_count) + ")";
                return false;
            }
            a.row_count = row_count;

            if (!aj.contains("columns") || !aj["columns"].is_array()
                || aj["columns"].empty())
            {
                error_out = ctx + ": missing or empty 'columns' array";
                return false;
            }

            std::set<std::string> seen_cols;
            for (const auto& cj : aj["columns"])
            {
                ColumnManifest c;
                std::string cctx = ctx + ".column[" + std::to_string(a.columns.size()) + "]";
                if (!decode_column(cj, cctx, c, error_out)) return false;
                if (!seen_cols.insert(c.name).second)
                {
                    error_out = cctx + ": duplicate column name '" + c.name
                                + "' in auxiliary '" + a.name + "'";
                    return false;
                }
                a.columns.push_back(std::move(c));
            }

            // Cross-check between AuxiliaryRelation.base_column and the
            // active descriptor variant. 1-D kinds (dp_range_tree,
            // special_index) use AuxiliaryRelation.base_column as the
            // convenience pointer to the indexed column; hilbert and
            // lex_composite store their columns inside
            // HilbertDescriptor.ordered_columns and must leave
            // AuxiliaryRelation.base_column empty so two sources of truth
            // cannot drift.
            if (a.kind == IndexKind::kHilbert
                || a.kind == IndexKind::kLexComposite)
            {
                if (!a.base_column.empty())
                {
                    error_out = ctx + ": kind '"
                                + index_kind_to_string(a.kind)
                                + "' must not carry a 'base_column' field"
                                  " (per-dimension columns live in the"
                                  " descriptor)";
                    return false;
                }
            }
            else if (a.base_column.empty())
            {
                error_out = ctx + ": kind '" + index_kind_to_string(a.kind)
                            + "' requires a non-empty 'base_column'";
                return false;
            }

            // Every kind requires a typed descriptor object.
            if (!aj.contains("descriptor") || !aj["descriptor"].is_object())
            {
                error_out = ctx + ": kind '" + index_kind_to_string(a.kind)
                            + "' requires a 'descriptor' object";
                return false;
            }
            {
                const auto& dj = aj["descriptor"];
                const std::string dctx = ctx + ".descriptor";
                switch (a.kind)
                {
                case IndexKind::kDpRangeTree:
                {
                    DpRangeTreeDescriptor rt;
                    if (!decode_dp_range_tree_descriptor(dj, dctx, rt, error_out))
                    {
                        return false;
                    }
                    if (rt.base_column != a.base_column)
                    {
                        error_out = dctx + ": base_column '" + rt.base_column
                                    + "' must match auxiliary base_column '"
                                    + a.base_column + "'";
                        return false;
                    }
                    a.descriptor = std::move(rt);
                    break;
                }
                case IndexKind::kSpecialIndex:
                {
                    SpecialIndexDescriptor ss;
                    if (!decode_special_index_descriptor(dj, dctx,
                                                            a.row_count,
                                                            ss, error_out))
                    {
                        return false;
                    }
                    if (ss.base_column != a.base_column)
                    {
                        error_out = dctx + ": base_column '" + ss.base_column
                                    + "' must match auxiliary base_column '"
                                    + a.base_column + "'";
                        return false;
                    }
                    a.descriptor = std::move(ss);
                    break;
                }
                case IndexKind::kHilbert:
                {
                    HilbertDescriptor hd;
                    if (!decode_hilbert_descriptor(dj, dctx, snapshot_root,
                                                   a.row_count, hd, error_out))
                    {
                        return false;
                    }
                    a.descriptor = std::move(hd);
                    break;
                }
                case IndexKind::kLexComposite:
                {
                    // lex_composite shares the hilbert descriptor layout; the
                    // linearization is derived from the authoritative kind
                    // tag, never serialized on its own.
                    HilbertDescriptor hd;
                    if (!decode_hilbert_descriptor(dj, dctx, snapshot_root,
                                                   a.row_count, hd, error_out))
                    {
                        return false;
                    }
                    hd.linearization = HilbertLinearization::kLex;
                    a.descriptor = std::move(hd);
                    break;
                }
                }
            }

            manifest.auxiliary.push_back(std::move(a));
        }
    }

    return true;
}

std::string share_file_path(const std::string& snapshot_root,
                            int server_rank,
                            const std::string& relation,
                            const std::string& column)
{
    return snapshot_root + "/server" + std::to_string(server_rank) + "/"
           + relation + "/" + column + ".bin";
}

} // namespace privdex
