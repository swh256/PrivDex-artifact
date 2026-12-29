// privdex_manifest_index_test
//
// Verification of the typed IndexDescriptor variant. Exercises:
//   - round-trip through write_manifest/load_manifest for each index kind
//   - strict validators on malformed descriptors:
//       * bin_width <= 0
//       * bucket windows outside the payload
//       * tree_lower > tree_upper
//       * tree arrays that do not match tree_len
//       * base_column missing, contradictory or out of place
//       * descriptor missing
//
// Exits 0 on success.

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <string>
#include <vector>

#include "privdex/snapshot/manifest.h"
#include "privdex/snapshot/tree_sidecar.h"

using privdex::AuxiliaryRelation;
using privdex::ColumnManifest;
using privdex::DpRangeTreeDescriptor;
using privdex::HilbertDescriptor;
using privdex::IndexKind;
using privdex::ShareDomain;
using privdex::SpecialIndexDescriptor;
using privdex::SnapshotManifest;
using privdex::TableManifest;
using privdex::TreeSidecarWriter;

namespace
{

int g_failures = 0;

#define REQUIRE(cond, label) \
    do { \
        if (!(cond)) { \
            std::cerr << "FAIL [" << (label) << "] at " << __FILE__ \
                      << ":" << __LINE__ << ": " #cond "\n"; \
            ++g_failures; \
        } \
    } while (0)

std::filesystem::path make_tmp_dir()
{
    auto root = std::filesystem::temp_directory_path();
    std::random_device rd;
    std::mt19937_64 rng(rd());
    for (int attempt = 0; attempt < 16; ++attempt)
    {
        auto candidate = root / ("privdex_manifest_index_test_"
                                 + std::to_string(rng()));
        std::error_code ec;
        if (std::filesystem::create_directory(candidate, ec) && !ec)
        {
            return candidate;
        }
    }
    std::cerr << "could not create temp directory under " << root << "\n";
    std::exit(2);
}

void write_text(const std::filesystem::path& path, const std::string& text)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path);
    out << text;
}

/// Build a manifest with a single base table 't' so auxiliary entries
/// referencing it pass the base_table-must-be-declared check.
SnapshotManifest base_manifest_with_table_t(int64_t row_count)
{
    SnapshotManifest m;
    m.benchmark = "idx_test";
    m.generator = "manifest_index_test";
    TableManifest t;
    t.name = "t";
    t.role = "fact";
    t.row_count = row_count;
    t.columns = {{"v", "int32", ShareDomain::kBool, 32}};
    m.tables.push_back(std::move(t));
    return m;
}

ColumnManifest aux_payload_column()
{
    return {"row_id", "int32", ShareDomain::kBool, 32};
}

void test_special_index_bin_width_zero(const std::filesystem::path& root)
{
    const auto path = root / "ss_bin_zero.json";
    write_text(path, R"({
  "version": 1,
  "tables": [
    {"name": "t", "role": "fact", "row_count": 1, "columns": [
      {"name": "v", "logical_type": "int32", "share_domain": "bool", "bit_width": 32}
    ]}
  ],
  "auxiliary": [
    {"name": "idx_t_v_special_index", "kind": "special_index", "base_table": "t",
     "base_column": "v", "row_count": 1,
     "columns": [
       {"name": "row_id", "logical_type": "int32",
        "share_domain": "bool", "bit_width": 32}
     ],
     "descriptor": {
       "base_column": "v",
       "bin_width": 0,
       "domain_min": 0,
       "num_bins": 1,
       "bucket_offset": [0],
       "bucket_size":   [1],
       "epsilon": 0.5,
       "delta": 1.0e-5
     }}
  ]
})");

    SnapshotManifest loaded;
    std::string err;
    REQUIRE(!privdex::load_manifest(path.string(), loaded, err),
            "ss_bin_zero.rejected");
    REQUIRE(err.find("bin_width") != std::string::npos,
            "ss_bin_zero.error_mentions_bin_width");
}

void test_dp_range_tree_round_trip(const std::filesystem::path& root)
{
    const auto path = root / "rt_roundtrip.json";

    auto m = base_manifest_with_table_t(/*row_count=*/8);

    AuxiliaryRelation a;
    a.name = "idx_t_v_rt";
    a.kind = IndexKind::kDpRangeTree;
    a.base_table = "t";
    a.base_column = "v";
    a.row_count = 8;
    a.columns = {aux_payload_column()};
    DpRangeTreeDescriptor rt;
    rt.base_column = "v";
    rt.bin_width = 1;
    rt.domain_min = 0;
    rt.num_bins = 4;
    // Heap layout for N=4 leaves: total length = 2 * next_pow2(4) = 8. Index 0
    // is unused. Construct a small tree where leaves 4..7 hold counts and
    // internal nodes 1..3 are sums; tree_lower <= tree_upper everywhere.
    rt.tree_lower = {0,  6,  3,  3,  1, 2, 2, 1};
    rt.tree_upper = {0,  10, 5,  5,  3, 3, 3, 2};
    rt.epsilon = 0.5;
    rt.delta = 1e-5;
    a.descriptor = rt;
    m.auxiliary.push_back(std::move(a));

    std::string err;
    REQUIRE(privdex::write_manifest(m, path.string(), err), "rt.write");

    SnapshotManifest loaded;
    REQUIRE(privdex::load_manifest(path.string(), loaded, err), "rt.read");
    REQUIRE(loaded.auxiliary.size() == 1, "rt.aux_count");
    if (!loaded.auxiliary.empty())
    {
        const auto* d = std::get_if<DpRangeTreeDescriptor>(
            &loaded.auxiliary[0].descriptor);
        REQUIRE(d != nullptr, "rt.descriptor_variant");
        if (d)
        {
            REQUIRE(d->num_bins == 4, "rt.descriptor.num_bins");
            REQUIRE(d->tree_lower.size() == d->tree_upper.size(),
                    "rt.descriptor.tree_size");
            for (size_t v = 1; v < d->tree_lower.size(); ++v)
            {
                REQUIRE(d->tree_lower[v] <= d->tree_upper[v],
                        "rt.descriptor.invariant");
            }
        }
    }
}

void test_dp_range_tree_lower_above_upper(const std::filesystem::path& root)
{
    const auto path = root / "rt_bad_invariant.json";
    // tree_lower[2]=7 > tree_upper[2]=5 — invariant violation.
    write_text(path, R"({
  "version": 1,
  "tables": [
    {"name": "t", "role": "fact", "row_count": 4, "columns": [
      {"name": "v", "logical_type": "int32", "share_domain": "bool", "bit_width": 32}
    ]}
  ],
  "auxiliary": [
    {"name": "idx_t_v_rt", "kind": "dp_range_tree", "base_table": "t",
     "base_column": "v", "row_count": 4,
     "columns": [
       {"name": "row_id", "logical_type": "int32",
        "share_domain": "bool", "bit_width": 32}
     ],
     "descriptor": {
       "base_column": "v",
       "bin_width": 1,
       "domain_min": 0,
       "num_bins": 2,
       "tree_lower": [0, 4, 7, 1],
       "tree_upper": [0, 6, 5, 3],
       "epsilon": 0.5,
       "delta": 1.0e-5
     }}
  ]
})");

    SnapshotManifest loaded;
    std::string err;
    REQUIRE(!privdex::load_manifest(path.string(), loaded, err),
            "rt_bad_invariant.rejected");
    REQUIRE(err.find("tree_lower") != std::string::npos,
            "rt_bad_invariant.error_mentions_tree");
}

void test_special_index_round_trip(const std::filesystem::path& root)
{
    const auto path = root / "ss_roundtrip.json";

    auto m = base_manifest_with_table_t(/*row_count=*/12);

    AuxiliaryRelation a;
    a.name = "idx_t_v_special_index";
    a.kind = IndexKind::kSpecialIndex;
    a.base_table = "t";
    a.base_column = "v";
    a.row_count = 12;
    a.columns = {aux_payload_column()};
    SpecialIndexDescriptor ss;
    ss.base_column = "v";
    ss.bin_width = 10;
    ss.domain_min = 0;
    ss.num_bins = 3;
    // Overlap is legal for SPECIAL noisy-CDF windows.
    ss.bucket_offset = {0, 3, 7};
    ss.bucket_size   = {5, 6, 5};
    ss.epsilon = 0.5;
    ss.delta = 1e-5;
    a.descriptor = ss;
    m.auxiliary.push_back(std::move(a));

    std::string err;
    REQUIRE(privdex::write_manifest(m, path.string(), err), "ss.write");

    SnapshotManifest loaded;
    REQUIRE(privdex::load_manifest(path.string(), loaded, err), "ss.read");
    REQUIRE(loaded.auxiliary.size() == 1, "ss.aux_count");
    if (!loaded.auxiliary.empty())
    {
        REQUIRE(loaded.auxiliary[0].kind == IndexKind::kSpecialIndex,
                "ss.kind_enum");
        const auto* d = std::get_if<SpecialIndexDescriptor>(
            &loaded.auxiliary[0].descriptor);
        REQUIRE(d != nullptr, "ss.descriptor_variant");
        if (d)
        {
            REQUIRE(d->base_column == "v", "ss.descriptor.base_column");
            REQUIRE(d->bin_width == 10, "ss.descriptor.bin_width");
            REQUIRE(d->num_bins == 3, "ss.descriptor.num_bins");
            REQUIRE(std::abs(d->epsilon - 0.5) < 1e-12, "ss.descriptor.epsilon");
            REQUIRE(std::abs(d->delta - 1e-5) < 1e-12, "ss.descriptor.delta");
            REQUIRE(d->bucket_offset == std::vector<int64_t>({0, 3, 7}),
                    "ss.descriptor.offset");
            REQUIRE(d->bucket_size == std::vector<int64_t>({5, 6, 5}),
                    "ss.descriptor.size");
        }
    }
}

void test_special_index_allows_overlapping_windows(
    const std::filesystem::path& root)
{
    const auto path = root / "ss_overlap.json";
    write_text(path, R"({
  "version": 1,
  "tables": [
    {"name": "t", "role": "fact", "row_count": 12, "columns": [
      {"name": "v", "logical_type": "int32", "share_domain": "bool", "bit_width": 32}
    ]}
  ],
  "auxiliary": [
    {"name": "idx_t_v_ss", "kind": "special_index", "base_table": "t",
     "base_column": "v", "row_count": 12,
     "columns": [
       {"name": "row_id", "logical_type": "int32",
        "share_domain": "bool", "bit_width": 32}
     ],
     "descriptor": {
       "base_column": "v",
       "bin_width": 10,
       "domain_min": 0,
       "num_bins": 3,
       "bucket_offset": [0, 3, 7],
       "bucket_size":   [5, 6, 5],
       "epsilon": 0.5,
       "delta": 1.0e-5
     }}
  ]
})");

    SnapshotManifest loaded;
    std::string err;
    REQUIRE(privdex::load_manifest(path.string(), loaded, err),
            "ss_overlap.accepted");
}

void test_special_index_rejects_oob_window(
    const std::filesystem::path& root)
{
    const auto path = root / "ss_oob.json";
    write_text(path, R"({
  "version": 1,
  "tables": [
    {"name": "t", "role": "fact", "row_count": 12, "columns": [
      {"name": "v", "logical_type": "int32", "share_domain": "bool", "bit_width": 32}
    ]}
  ],
  "auxiliary": [
    {"name": "idx_t_v_ss", "kind": "special_index", "base_table": "t",
     "base_column": "v", "row_count": 12,
     "columns": [
       {"name": "row_id", "logical_type": "int32",
        "share_domain": "bool", "bit_width": 32}
     ],
     "descriptor": {
       "base_column": "v",
       "bin_width": 10,
       "domain_min": 0,
       "num_bins": 3,
       "bucket_offset": [0, 3, 11],
       "bucket_size":   [5, 6, 2],
       "epsilon": 0.5,
       "delta": 1.0e-5
     }}
  ]
})");

    SnapshotManifest loaded;
    std::string err;
    REQUIRE(!privdex::load_manifest(path.string(), loaded, err),
            "ss_oob.rejected");
    REQUIRE(err.find("row_count") != std::string::npos,
            "ss_oob.error_mentions_row_count");
}

void test_descriptor_required(const std::filesystem::path& root)
{
    const auto path = root / "no_descriptor.json";
    write_text(path, R"({
  "version": 1,
  "tables": [
    {"name": "t", "role": "fact", "row_count": 1, "columns": [
      {"name": "v", "logical_type": "int32", "share_domain": "bool", "bit_width": 32}
    ]}
  ],
  "auxiliary": [
    {"name": "idx_t_v_special_index", "kind": "special_index", "base_table": "t",
     "base_column": "v", "row_count": 1,
     "columns": [
       {"name": "row_id", "logical_type": "int32",
        "share_domain": "bool", "bit_width": 32}
     ]}
  ]
})");

    SnapshotManifest loaded;
    std::string err;
    REQUIRE(!privdex::load_manifest(path.string(), loaded, err),
            "no_descriptor.rejected");
    REQUIRE(err.find("descriptor") != std::string::npos,
            "no_descriptor.error_mentions_descriptor");
}

/// The 1-D kinds carry the indexed column on both the AuxiliaryRelation and
/// inside the descriptor variant. The loader rejects a manifest where the two
/// differ.
void test_special_index_base_column_mismatch(const std::filesystem::path& root)
{
    const auto path = root / "ss_base_col_mismatch.json";
    write_text(path, R"({
  "version": 1,
  "tables": [
    {"name": "t", "role": "fact", "row_count": 12, "columns": [
      {"name": "v", "logical_type": "int32", "share_domain": "bool", "bit_width": 32}
    ]}
  ],
  "auxiliary": [
    {"name": "idx_t_v_special_index", "kind": "special_index", "base_table": "t",
     "base_column": "v", "row_count": 12,
     "columns": [
       {"name": "row_id", "logical_type": "int32",
        "share_domain": "bool", "bit_width": 32}
     ],
     "descriptor": {
       "base_column": "OTHER",
       "bin_width": 10,
       "domain_min": 0,
       "num_bins": 3,
       "bucket_offset": [0, 4, 7],
       "bucket_size":   [4, 3, 5],
       "epsilon": 0.5,
       "delta": 1.0e-5
     }}
  ]
})");

    SnapshotManifest loaded;
    std::string err;
    REQUIRE(!privdex::load_manifest(path.string(), loaded, err),
            "ss_base_col_mismatch.rejected");
    REQUIRE(err.find("base_column") != std::string::npos,
            "ss_base_col_mismatch.error_mentions_base_column");
}

void test_dp_range_tree_base_column_mismatch(const std::filesystem::path& root)
{
    const auto path = root / "rt_base_col_mismatch.json";
    write_text(path, R"({
  "version": 1,
  "tables": [
    {"name": "t", "role": "fact", "row_count": 4, "columns": [
      {"name": "v", "logical_type": "int32", "share_domain": "bool", "bit_width": 32}
    ]}
  ],
  "auxiliary": [
    {"name": "idx_t_v_rt", "kind": "dp_range_tree", "base_table": "t",
     "base_column": "v", "row_count": 4,
     "columns": [
       {"name": "row_id", "logical_type": "int32",
        "share_domain": "bool", "bit_width": 32}
     ],
     "descriptor": {
       "base_column": "OTHER",
       "bin_width": 1,
       "domain_min": 0,
       "num_bins": 2,
       "tree_lower": [0, 4, 2, 2],
       "tree_upper": [0, 6, 3, 3],
       "epsilon": 0.5,
       "delta": 1.0e-5
     }}
  ]
})");

    SnapshotManifest loaded;
    std::string err;
    REQUIRE(!privdex::load_manifest(path.string(), loaded, err),
            "rt_base_col_mismatch.rejected");
    REQUIRE(err.find("base_column") != std::string::npos,
            "rt_base_col_mismatch.error_mentions_base_column");
}

/// The 1-D kinds must carry a non-empty base_column.
/// Loading a manifest that omits it (or leaves it blank) would let the
/// catalog hold an aux entry the planner can never look up by column.
void test_special_index_requires_aux_base_column(
    const std::filesystem::path& root)
{
    const auto path = root / "ss_no_aux_base.json";
    write_text(path, R"({
  "version": 1,
  "tables": [
    {"name": "t", "role": "fact", "row_count": 12, "columns": [
      {"name": "v", "logical_type": "int32", "share_domain": "bool", "bit_width": 32}
    ]}
  ],
  "auxiliary": [
    {"name": "idx_t_v_special_index", "kind": "special_index", "base_table": "t",
     "row_count": 12,
     "columns": [
       {"name": "row_id", "logical_type": "int32",
        "share_domain": "bool", "bit_width": 32}
     ],
     "descriptor": {
       "base_column": "v",
       "bin_width": 10,
       "domain_min": 0,
       "num_bins": 3,
       "bucket_offset": [0, 4, 7],
       "bucket_size":   [4, 3, 5],
       "epsilon": 0.5,
       "delta": 1.0e-5
     }}
  ]
})");

    SnapshotManifest loaded;
    std::string err;
    REQUIRE(!privdex::load_manifest(path.string(), loaded, err),
            "ss_no_aux_base.rejected");
    REQUIRE(err.find("base_column") != std::string::npos,
            "ss_no_aux_base.error_mentions_base_column");
}

void test_hilbert_round_trip(const std::filesystem::path& root)
{
    const auto path = root / "hilbert_roundtrip.json";

    auto m = base_manifest_with_table_t(/*row_count=*/8);

    AuxiliaryRelation a;
    a.name = "idx_t_v_hilbert";
    a.kind = IndexKind::kHilbert;
    a.base_table = "t";
    // base_column intentionally empty: columns live in the descriptor.
    a.row_count = 8;
    a.columns = {aux_payload_column()};
    HilbertDescriptor h;
    h.ordered_columns = {"v"};
    h.ordered_bin_widths = {1};
    h.ordered_domain_min = {0};
    h.hilbert_bits = 1;                    // cells = 2, tree_len = 4
    h.row_count = 8;
    h.tree_len = 4;
    // Index 0 is the unused heap slot.
    h.tree_lower = {0, 3, 1, 2};
    h.tree_upper = {0, 5, 2, 3};
    h.epsilon = 1.0;
    h.delta = 1e-5;
    a.descriptor = h;
    m.auxiliary.push_back(std::move(a));

    std::string err;
    REQUIRE(privdex::write_manifest(m, path.string(), err), "hilbert.write");

    SnapshotManifest loaded;
    REQUIRE(privdex::load_manifest(path.string(), loaded, err), "hilbert.read");
    REQUIRE(loaded.auxiliary.size() == 1, "hilbert.aux_count");
    if (!loaded.auxiliary.empty())
    {
        const auto* d = std::get_if<HilbertDescriptor>(
            &loaded.auxiliary[0].descriptor);
        REQUIRE(d != nullptr, "hilbert.descriptor_variant");
        if (d)
        {
            REQUIRE(d->hilbert_bits == 1, "hilbert.bits");
            REQUIRE(d->tree_len == 4, "hilbert.tree_len");
            REQUIRE(d->row_count == 8, "hilbert.row_count");
            REQUIRE(d->ordered_columns.size() == 1
                    && d->ordered_columns[0] == "v", "hilbert.ordered_cols");
            // The descriptor payload (tree bounds and every metadata array)
            // must survive the round trip by value, not just the shape.
            REQUIRE(d->tree_lower
                    == std::vector<int64_t>({0, 3, 1, 2}),
                    "hilbert.tree_lower_vals");
            REQUIRE(d->tree_upper
                    == std::vector<int64_t>({0, 5, 2, 3}),
                    "hilbert.tree_upper_vals");
            REQUIRE(d->ordered_bin_widths == std::vector<int64_t>({1}),
                    "hilbert.ordered_bin_widths");
            REQUIRE(d->ordered_domain_min == std::vector<int64_t>({0}),
                    "hilbert.ordered_domain_min");
            REQUIRE(d->epsilon == 1.0, "hilbert.epsilon");
            REQUIRE(d->delta == 1e-5, "hilbert.delta");
            REQUIRE(d->tree_file.empty(), "hilbert.inline_no_tree_file");
        }
    }
}

/// The Hilbert sidecar path: when tree_file is set the trees live in a binary
/// PDXT file (not inline JSON) and must materialize back to the identical
/// tree_lower/tree_upper arrays on load. Exercises the sidecar write branch in
/// write_manifest and load_tree_sidecar in the loader.
void test_hilbert_sidecar_round_trip(const std::filesystem::path& root)
{
    const auto dir = root / "hilbert_sidecar";
    std::filesystem::create_directories(dir);
    const auto path = dir / "manifest.json";

    auto m = base_manifest_with_table_t(/*row_count=*/8);

    AuxiliaryRelation a;
    a.name = "idx_t_v_hilbert";
    a.kind = IndexKind::kHilbert;
    a.base_table = "t";
    a.row_count = 8;
    a.columns = {aux_payload_column()};
    HilbertDescriptor h;
    h.ordered_columns = {"v"};
    h.ordered_bin_widths = {1};
    h.ordered_domain_min = {0};
    h.hilbert_bits = 1;
    h.row_count = 8;
    h.tree_len = 4;
    const std::vector<int64_t> lower = {0, 3, 1, 2};
    const std::vector<int64_t> upper = {0, 5, 2, 3};

    // Stream the tree into a PDXT sidecar and point the descriptor at it,
    // leaving the inline arrays empty (mirrors what mkindex does).
    const std::string tree_rel = "trees/idx.trees";
    TreeSidecarWriter writer;
    std::string werr;
    REQUIRE(writer.open((dir / tree_rel).string(), werr), "sidecar.open");
    REQUIRE(writer.append_leaf(lower.data(), upper.data(), h.tree_len, werr),
            "sidecar.append");
    REQUIRE(writer.close(werr), "sidecar.close");
    h.tree_file = tree_rel;
    h.epsilon = 1.0;
    h.delta = 1e-5;
    a.descriptor = h;
    m.auxiliary.push_back(std::move(a));

    std::string err;
    REQUIRE(privdex::write_manifest(m, path.string(), err), "sidecar.write");

    SnapshotManifest loaded;
    REQUIRE(privdex::load_manifest(path.string(), loaded, err), "sidecar.read");
    REQUIRE(loaded.auxiliary.size() == 1, "sidecar.aux_count");
    if (!loaded.auxiliary.empty())
    {
        const auto* d = std::get_if<HilbertDescriptor>(
            &loaded.auxiliary[0].descriptor);
        REQUIRE(d != nullptr, "sidecar.descriptor_variant");
        if (d)
        {
            // The loader materializes the sidecar back into the in-memory
            // arrays; downstream consumers never see the on-disk split.
            REQUIRE(d->tree_lower == lower, "sidecar.tree_lower_vals");
            REQUIRE(d->tree_upper == upper, "sidecar.tree_upper_vals");
            REQUIRE(d->row_count == 8, "sidecar.row_count");
        }
    }
}

/// tree_lower must be exactly tree_len long; a short array would leave heap
/// nodes unaddressable, so the loader rejects it.
void test_hilbert_bad_tree_len(const std::filesystem::path& root)
{
    const auto path = root / "hilbert_bad_tree_len.json";
    write_text(path, R"({
  "version": 1,
  "tables": [
    {"name": "t", "role": "fact", "row_count": 8, "columns": [
      {"name": "v", "logical_type": "int32", "share_domain": "bool", "bit_width": 32}
    ]}
  ],
  "auxiliary": [
    {"name": "idx_t_hilbert", "kind": "hilbert", "base_table": "t",
     "row_count": 8,
     "columns": [
       {"name": "row_id", "logical_type": "int32",
        "share_domain": "bool", "bit_width": 32}
     ],
     "descriptor": {
       "ordered_columns": ["v"],
       "ordered_bin_widths": [1],
       "ordered_domain_min": [0],
       "hilbert_bits": 1,
       "tree_len": 4,
       "tree_lower": [0, 3, 1],
       "tree_upper": [0, 5, 2],
       "epsilon": 1.0,
       "delta": 1.0e-5
     }}
  ]
})");

    SnapshotManifest loaded;
    std::string err;
    REQUIRE(!privdex::load_manifest(path.string(), loaded, err),
            "hilbert_bad_tree_len.rejected");
    REQUIRE(err.find("tree_len") != std::string::npos,
            "hilbert_bad_tree_len.error_mentions_tree_len");
}

void test_unknown_index_kind(const std::filesystem::path& root)
{
    const auto path = root / "unknown_kind.json";
    write_text(path, R"({
  "version": 1,
  "tables": [
    {"name": "t", "role": "fact", "row_count": 1, "columns": [
      {"name": "v", "logical_type": "int32", "share_domain": "bool", "bit_width": 32}
    ]}
  ],
  "auxiliary": [
    {"name": "idx_t_v", "kind": "bogus_kind", "base_table": "t",
     "base_column": "v", "row_count": 1,
     "columns": [
       {"name": "row_id", "logical_type": "int32",
        "share_domain": "bool", "bit_width": 32}
     ]}
  ]
})");

    SnapshotManifest loaded;
    std::string err;
    REQUIRE(!privdex::load_manifest(path.string(), loaded, err),
            "unknown_kind.rejected");
    REQUIRE(err.find("bogus_kind") != std::string::npos,
            "unknown_kind.error_mentions_bad_value");
}

/// lex_composite shares the hilbert descriptor layout: the manifest carries only the
/// 'lex_composite' kind tag and the loader derives linearization = kLex from
/// it (the linearization is never serialized on its own).
void test_lex_composite_round_trip(const std::filesystem::path& root)
{
    const auto path = root / "lex_composite_roundtrip.json";

    auto m = base_manifest_with_table_t(/*row_count=*/8);

    AuxiliaryRelation a;
    a.name = "idx_t_k__v_lex_composite";
    a.kind = IndexKind::kLexComposite;
    a.base_table = "t";
    // base_column intentionally empty: columns live in the descriptor.
    a.row_count = 8;
    a.columns = {aux_payload_column()};
    HilbertDescriptor h;
    h.ordered_columns = {"k", "v"};
    h.ordered_bin_widths = {1, 1};
    h.ordered_domain_min = {0, 0};
    h.hilbert_bits = 1;                    // d = 2 -> cells = 4, tree_len = 8
    h.linearization = privdex::HilbertLinearization::kLex;
    h.row_count = 8;
    h.tree_len = 8;
    // Index 0 is the unused heap slot; sums are exact so any structural
    // validation holds.
    h.tree_lower = {0, 6, 3, 3, 1, 2, 1, 2};
    h.tree_upper = {0, 9, 5, 4, 2, 3, 2, 2};
    h.epsilon = 1.0;
    h.delta = 1e-5;
    a.descriptor = h;
    m.auxiliary.push_back(std::move(a));

    std::string err;
    REQUIRE(privdex::write_manifest(m, path.string(), err), "lex.write");

    SnapshotManifest loaded;
    REQUIRE(privdex::load_manifest(path.string(), loaded, err), "lex.read");
    REQUIRE(loaded.auxiliary.size() == 1, "lex.aux_count");
    if (!loaded.auxiliary.empty())
    {
        REQUIRE(loaded.auxiliary[0].kind == IndexKind::kLexComposite,
                "lex.kind_survives");
        const auto* d = std::get_if<HilbertDescriptor>(
            &loaded.auxiliary[0].descriptor);
        REQUIRE(d != nullptr, "lex.descriptor_variant");
        if (d)
        {
            REQUIRE(d->linearization == privdex::HilbertLinearization::kLex,
                    "lex.linearization_derived_from_kind");
            REQUIRE(d->ordered_columns
                    == std::vector<std::string>({"k", "v"}),
                    "lex.ordered_cols");
            REQUIRE(d->tree_len == 8, "lex.tree_len");
            REQUIRE(d->tree_lower
                    == std::vector<int64_t>({0, 6, 3, 3, 1, 2, 1, 2}),
                    "lex.tree_lower_vals");
            REQUIRE(d->tree_upper
                    == std::vector<int64_t>({0, 9, 5, 4, 2, 3, 2, 2}),
                    "lex.tree_upper_vals");
        }
    }
}

/// hilbert and lex_composite keep their columns in the descriptor; a stray
/// AuxiliaryRelation.base_column must be rejected.
void test_lex_composite_must_not_carry_aux_base_column(
    const std::filesystem::path& root)
{
    const auto path = root / "lex_aux_base_col.json";
    write_text(path, R"({
  "version": 1,
  "tables": [
    {"name": "t", "role": "fact", "row_count": 4, "columns": [
      {"name": "v", "logical_type": "int32", "share_domain": "bool", "bit_width": 32}
    ]}
  ],
  "auxiliary": [
    {"name": "idx_t_k__v_lex_composite", "kind": "lex_composite",
     "base_table": "t", "base_column": "stray", "row_count": 4,
     "columns": [
       {"name": "row_id", "logical_type": "int32",
        "share_domain": "bool", "bit_width": 32}
     ],
     "descriptor": {
       "ordered_columns": ["k", "v"],
       "ordered_bin_widths": [1, 1],
       "ordered_domain_min": [0, 0],
       "hilbert_bits": 1,
       "tree_lower": [0, 0, 0, 0, 0, 0, 0, 0],
       "tree_upper": [0, 4, 2, 2, 1, 1, 1, 1],
       "tree_len": 8,
       "epsilon": 1.0,
       "delta": 1.0e-5
     }}
  ]
})");

    SnapshotManifest loaded;
    std::string err;
    REQUIRE(!privdex::load_manifest(path.string(), loaded, err),
            "lex_aux_base_col.rejected");
    REQUIRE(err.find("base_column") != std::string::npos,
            "lex_aux_base_col.error_mentions_base_column");
}

} // anonymous namespace

int main()
{
    const auto root = make_tmp_dir();

    test_dp_range_tree_round_trip(root);
    test_dp_range_tree_lower_above_upper(root);

    test_special_index_round_trip(root);
    test_special_index_bin_width_zero(root);
    test_special_index_allows_overlapping_windows(root);
    test_special_index_rejects_oob_window(root);

    test_hilbert_round_trip(root);
    test_hilbert_sidecar_round_trip(root);
    test_hilbert_bad_tree_len(root);

    test_lex_composite_round_trip(root);
    test_lex_composite_must_not_carry_aux_base_column(root);

    test_special_index_base_column_mismatch(root);
    test_dp_range_tree_base_column_mismatch(root);
    test_special_index_requires_aux_base_column(root);

    test_descriptor_required(root);
    test_unknown_index_kind(root);

    std::error_code ec;
    std::filesystem::remove_all(root, ec);

    if (g_failures == 0)
    {
        std::cout << "[manifest_index_test] PASS\n";
        return 0;
    }
    std::cout << "[manifest_index_test] FAIL (" << g_failures << " assertions)\n";
    return 1;
}
