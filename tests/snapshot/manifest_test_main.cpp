// privdex_manifest_test
//
// Snapshot manifest tests. Runs without MPI. Covers:
//   - manifest round-trip (write then read produces the same structure)
//   - missing-field errors
//   - invalid-share-domain errors
//   - duplicate-name errors
//   - missing-share-file errors in the disk loader
//   - wrong share-file size errors in the disk loader
//   - happy-path disk loader against a freshly generated temp snapshot
//
// Exits 0 on success. On any failed assertion prints the case label and
// returns 1.

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "privdex/catalog/catalog.h"
#include "privdex/snapshot/manifest.h"
#include "privdex/snapshot/schema_config.h"
#include "privdex/snapshot/snapshot_io.h"

using privdex::AuxiliaryRelation;
using privdex::Catalog;
using privdex::ColumnEncodingKind;
using privdex::ColumnManifest;
using privdex::ShareDomain;
using privdex::SnapshotManifest;
using privdex::StringEncoding;
using privdex::StringEncodingKind;
using privdex::TableManifest;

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
        auto candidate = root / ("privdex_manifest_test_"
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

SnapshotManifest sample_manifest()
{
    SnapshotManifest m;
    m.benchmark = "unit_test";
    m.generator = "privdex_manifest_test";

    TableManifest t;
    t.name = "widgets";
    t.role = "dimension";
    t.row_count = 3;
    t.columns = {
        {"w_id",  "int32", ShareDomain::kBool, 32},
        {"w_qty", "int64", ShareDomain::kBool, 64},
    };
    m.tables.push_back(std::move(t));
    return m;
}

void write_text(const std::filesystem::path& path, const std::string& text)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path);
    out << text;
}

void write_i64(const std::filesystem::path& path,
               const std::vector<int64_t>& vals)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(vals.data()),
              static_cast<std::streamsize>(vals.size() * sizeof(int64_t)));
}

void test_round_trip(const std::filesystem::path& root)
{
    const auto path = root / "roundtrip.json";
    const auto manifest = sample_manifest();

    std::string err;
    REQUIRE(privdex::write_manifest(manifest, path.string(), err), "round-trip write");
    REQUIRE(err.empty(), "round-trip write err empty");

    SnapshotManifest loaded;
    REQUIRE(privdex::load_manifest(path.string(), loaded, err), "round-trip read");
    REQUIRE(loaded.version == privdex::kManifestVersion, "version preserved");
    REQUIRE(loaded.benchmark == "unit_test", "benchmark preserved");
    REQUIRE(loaded.generator == "privdex_manifest_test", "generator preserved");
    REQUIRE(loaded.tables.size() == 1, "table count");
    REQUIRE(loaded.tables[0].name == "widgets", "table name");
    REQUIRE(loaded.tables[0].role == "dimension", "table role");
    REQUIRE(loaded.tables[0].row_count == 3, "row count");
    REQUIRE(loaded.tables[0].columns.size() == 2, "column count");
    REQUIRE(loaded.tables[0].columns[1].bit_width == 64, "bit width");
    REQUIRE(loaded.tables[0].columns[1].share_domain == ShareDomain::kBool,
            "share domain");
}

void test_missing_top_level_tables(const std::filesystem::path& root)
{
    const auto path = root / "no_tables.json";
    write_text(path, R"({"version": 1})");

    SnapshotManifest loaded;
    std::string err;
    REQUIRE(!privdex::load_manifest(path.string(), loaded, err),
            "missing tables rejected");
    REQUIRE(err.find("tables") != std::string::npos,
            "missing tables error mentions 'tables'");
}

void test_missing_role(const std::filesystem::path& root)
{
    const auto path = root / "missing_role.json";
    write_text(path, R"({
  "version": 1,
  "tables": [
    {"name": "x", "row_count": 1, "columns": [
      {"name": "c", "logical_type": "int32", "share_domain": "bool", "bit_width": 32}
    ]}
  ]
})");

    SnapshotManifest loaded;
    std::string err;
    REQUIRE(!privdex::load_manifest(path.string(), loaded, err),
            "missing role rejected");
    REQUIRE(err.find("role") != std::string::npos,
            "error mentions 'role'");
}

void test_bad_share_domain(const std::filesystem::path& root)
{
    const auto path = root / "bad_domain.json";
    write_text(path, R"({
  "version": 1,
  "tables": [
    {"name": "x", "role": "fact", "row_count": 1, "columns": [
      {"name": "c", "logical_type": "int32",
       "share_domain": "garbage", "bit_width": 32}
    ]}
  ]
})");

    SnapshotManifest loaded;
    std::string err;
    REQUIRE(!privdex::load_manifest(path.string(), loaded, err),
            "bad share_domain rejected");
    REQUIRE(err.find("share_domain") != std::string::npos,
            "error mentions 'share_domain'");
}

void test_duplicate_table(const std::filesystem::path& root)
{
    const auto path = root / "dup_table.json";
    write_text(path, R"({
  "version": 1,
  "tables": [
    {"name": "x", "role": "fact", "row_count": 1, "columns": [
      {"name": "c", "logical_type": "int32", "share_domain": "bool", "bit_width": 32}
    ]},
    {"name": "x", "role": "fact", "row_count": 1, "columns": [
      {"name": "c", "logical_type": "int32", "share_domain": "bool", "bit_width": 32}
    ]}
  ]
})");

    SnapshotManifest loaded;
    std::string err;
    REQUIRE(!privdex::load_manifest(path.string(), loaded, err),
            "duplicate table rejected");
    REQUIRE(err.find("duplicate") != std::string::npos,
            "error mentions 'duplicate'");
}

void test_version_mismatch(const std::filesystem::path& root)
{
    const auto path = root / "future_version.json";
    write_text(path, R"({"version": 999, "tables": []})");

    SnapshotManifest loaded;
    std::string err;
    REQUIRE(!privdex::load_manifest(path.string(), loaded, err),
            "future version rejected");
    REQUIRE(err.find("version") != std::string::npos,
            "error mentions 'version'");
}

void test_missing_file(const std::filesystem::path& root)
{
    SnapshotManifest loaded;
    std::string err;
    REQUIRE(!privdex::load_manifest((root / "nope.json").string(), loaded, err),
            "missing file rejected");
    REQUIRE(err.find("open") != std::string::npos
            || err.find("failed") != std::string::npos,
            "error mentions failure to open");
}

void test_snapshot_loader_happy(const std::filesystem::path& root)
{
    // Build a tiny on-disk snapshot by hand.
    const auto bundle = root / "tiny_bundle";
    std::filesystem::create_directories(bundle);

    SnapshotManifest m;
    m.benchmark = "tiny";
    m.generator = "manifest_test";
    TableManifest t;
    t.name = "t";
    t.role = "fact";
    t.row_count = 3;
    t.columns = {{"v", "int32", ShareDomain::kBool, 32}};
    m.tables.push_back(t);

    std::string err;
    REQUIRE(privdex::write_manifest(m, (bundle / "manifest.json").string(), err),
            "tiny: write manifest");

    // Ship s0 = {1,2,3}, s1 = {4,5,6}; reconstructing is out of scope here.
    write_i64(std::filesystem::path(
                  privdex::share_file_path(bundle.string(), 0, "t", "v")),
              {1, 2, 3});
    write_i64(std::filesystem::path(
                  privdex::share_file_path(bundle.string(), 1, "t", "v")),
              {4, 5, 6});

    // Load into a scratch catalog, then clear it so unrelated tests don't see
    // these rows.
    Catalog::instance().clear();
    SnapshotManifest loaded;
    REQUIRE(privdex::load_snapshot_shares(bundle.string(), 0, loaded, err),
            "tiny: load_snapshot_shares");
    const auto* entry = Catalog::instance().find_table("t");
    REQUIRE(entry != nullptr, "tiny: table registered");
    if (entry)
    {
        REQUIRE(entry->row_count == 3, "tiny: row count");
        REQUIRE(entry->shares.size() == 1, "tiny: one column of shares");
        REQUIRE(entry->shares[0] == std::vector<int64_t>({1, 2, 3}),
                "tiny: server0 shares");
    }
    Catalog::instance().clear();
}

void test_snapshot_loader_wrong_size(const std::filesystem::path& root)
{
    const auto bundle = root / "wrong_size_bundle";
    std::filesystem::create_directories(bundle);

    SnapshotManifest m;
    TableManifest t;
    t.name = "t";
    t.role = "fact";
    t.row_count = 3;
    t.columns = {{"v", "int32", ShareDomain::kBool, 32}};
    m.tables.push_back(t);

    std::string err;
    REQUIRE(privdex::write_manifest(m, (bundle / "manifest.json").string(), err),
            "wrong-size: write manifest");

    // Write only 2 int64 values where the manifest says 3.
    write_i64(std::filesystem::path(
                  privdex::share_file_path(bundle.string(), 0, "t", "v")),
              {1, 2});

    Catalog::instance().clear();
    SnapshotManifest loaded;
    REQUIRE(!privdex::load_snapshot_shares(bundle.string(), 0, loaded, err),
            "wrong-size: rejected");
    REQUIRE(err.find("size") != std::string::npos,
            "wrong-size: error mentions 'size'");
    Catalog::instance().clear();
}

void test_snapshot_loader_missing_column_file(const std::filesystem::path& root)
{
    const auto bundle = root / "missing_col_bundle";
    std::filesystem::create_directories(bundle);

    SnapshotManifest m;
    TableManifest t;
    t.name = "t";
    t.role = "fact";
    t.row_count = 1;
    t.columns = {
        {"a", "int32", ShareDomain::kBool, 32},
        {"b", "int32", ShareDomain::kBool, 32},  // intentionally not written
    };
    m.tables.push_back(t);

    std::string err;
    REQUIRE(privdex::write_manifest(m, (bundle / "manifest.json").string(), err),
            "missing-col: write manifest");
    write_i64(std::filesystem::path(
                  privdex::share_file_path(bundle.string(), 0, "t", "a")),
              {42});

    Catalog::instance().clear();
    SnapshotManifest loaded;
    REQUIRE(!privdex::load_snapshot_shares(bundle.string(), 0, loaded, err),
            "missing-col: rejected");
    Catalog::instance().clear();
}

/// Auxiliary relation round-trip: the manifest writer must serialize
/// auxiliary and the reader must restore the same kind/base_table/base_column
/// tags plus the embedded column list.
void test_auxiliary_round_trip(const std::filesystem::path& root)
{
    const auto path = root / "aux_roundtrip.json";

    SnapshotManifest m;
    m.benchmark = "aux";
    m.generator = "manifest_test";
    TableManifest t;
    t.name = "widgets";
    t.role = "dimension";
    t.row_count = 3;
    t.columns = {{"w_id", "int32", ShareDomain::kBool, 32}};
    m.tables.push_back(t);

    AuxiliaryRelation a;
    a.name = "idx_widgets_w_id_special_index";
    a.kind = privdex::IndexKind::kSpecialIndex;
    a.base_table = "widgets";
    a.base_column = "w_id";
    a.row_count = 3;
    a.columns = {{"row_id", "int32", ShareDomain::kBool, 32}};
    privdex::SpecialIndexDescriptor si;
    si.base_column = "w_id";
    si.bin_width = 1;
    si.domain_min = 0;
    si.num_bins = 3;
    si.bucket_offset = {0, 1, 2};
    si.bucket_size   = {1, 1, 1};
    si.epsilon = 1.0;
    si.delta = 1e-5;
    a.descriptor = std::move(si);
    m.auxiliary.push_back(a);

    std::string err;
    REQUIRE(privdex::write_manifest(m, path.string(), err), "aux: write");

    SnapshotManifest loaded;
    REQUIRE(privdex::load_manifest(path.string(), loaded, err), "aux: read");
    REQUIRE(loaded.auxiliary.size() == 1, "aux: count");
    if (!loaded.auxiliary.empty())
    {
        const auto& la = loaded.auxiliary[0];
        REQUIRE(la.name == "idx_widgets_w_id_special_index", "aux: name");
        REQUIRE(la.kind == privdex::IndexKind::kSpecialIndex, "aux: kind");
        REQUIRE(la.base_table == "widgets", "aux: base_table");
        REQUIRE(la.base_column == "w_id", "aux: base_column");
        REQUIRE(la.row_count == 3, "aux: row_count");
        REQUIRE(la.columns.size() == 1, "aux: column count");
        REQUIRE(la.columns[0].name == "row_id", "aux: column name");
    }
}

/// An aux relation whose base_table is not declared among 'tables' must be
/// rejected; the name lookup in the planner assumes this invariant.
void test_auxiliary_bad_base_table(const std::filesystem::path& root)
{
    const auto path = root / "aux_bad_base.json";
    write_text(path, R"({
  "version": 1,
  "tables": [
    {"name": "t", "role": "fact", "row_count": 1, "columns": [
      {"name": "c", "logical_type": "int32", "share_domain": "bool", "bit_width": 32}
    ]}
  ],
  "auxiliary": [
    {"name": "idx_missing_c", "kind": "special_index", "base_table": "nope",
     "base_column": "c",
     "row_count": 1, "columns": [
       {"name": "row_id", "logical_type": "int32",
        "share_domain": "bool", "bit_width": 32}
     ],
     "descriptor": {
       "base_column": "c", "bin_width": 1,
       "domain_min": 0, "num_bins": 1,
       "bucket_offset": [0], "bucket_size": [1],
       "epsilon": 1.0, "delta": 1e-5
     }}
  ]
})");

    SnapshotManifest loaded;
    std::string err;
    REQUIRE(!privdex::load_manifest(path.string(), loaded, err),
            "aux bad_base rejected");
    REQUIRE(err.find("base_table") != std::string::npos,
            "aux bad_base error mentions 'base_table'");
}

/// The aux-name namespace is shared with tables on disk; colliding names
/// would fight over the same server<rank>/<name>/ directory.
void test_auxiliary_name_collision(const std::filesystem::path& root)
{
    const auto path = root / "aux_collision.json";
    write_text(path, R"({
  "version": 1,
  "tables": [
    {"name": "shared", "role": "fact", "row_count": 1, "columns": [
      {"name": "c", "logical_type": "int32", "share_domain": "bool", "bit_width": 32}
    ]}
  ],
  "auxiliary": [
    {"name": "shared", "kind": "special_index", "base_table": "shared",
     "base_column": "c",
     "row_count": 1, "columns": [
       {"name": "row_id", "logical_type": "int32",
        "share_domain": "bool", "bit_width": 32}
     ],
     "descriptor": {
       "base_column": "c", "bin_width": 1,
       "domain_min": 0, "num_bins": 1,
       "bucket_offset": [0], "bucket_size": [1],
       "epsilon": 1.0, "delta": 1e-5
     }}
  ]
})");

    SnapshotManifest loaded;
    std::string err;
    REQUIRE(!privdex::load_manifest(path.string(), loaded, err),
            "aux name collision rejected");
    REQUIRE(err.find("collide") != std::string::npos
            || err.find("collides") != std::string::npos,
            "aux collision error mentions 'collide'");
}

/// End-to-end: loader must read aux share files into the aux catalog branch
/// with the same strictness as base tables.
void test_auxiliary_loader_happy(const std::filesystem::path& root)
{
    const auto bundle = root / "aux_bundle";
    std::filesystem::create_directories(bundle);

    SnapshotManifest m;
    m.benchmark = "aux";
    m.generator = "manifest_test";
    TableManifest t;
    t.name = "t";
    t.role = "fact";
    t.row_count = 2;
    t.columns = {{"c", "int32", ShareDomain::kBool, 32}};
    m.tables.push_back(t);

    AuxiliaryRelation a;
    a.name = "idx_t_c_special_index";
    a.kind = privdex::IndexKind::kSpecialIndex;
    a.base_table = "t";
    a.base_column = "c";
    a.row_count = 2;
    a.columns = {{"row_id", "int32", ShareDomain::kBool, 32}};
    privdex::SpecialIndexDescriptor si;
    si.base_column = "c";
    si.bin_width = 1;
    si.domain_min = 0;
    si.num_bins = 2;
    si.bucket_offset = {0, 1};
    si.bucket_size   = {1, 1};
    si.epsilon = 1.0;
    si.delta = 1e-5;
    a.descriptor = std::move(si);
    m.auxiliary.push_back(a);

    std::string err;
    REQUIRE(privdex::write_manifest(m, (bundle / "manifest.json").string(), err),
            "aux loader: write manifest");

    // Base-table share files.
    write_i64(std::filesystem::path(
                  privdex::share_file_path(bundle.string(), 0, "t", "c")),
              {10, 20});
    // Aux share files under the same server<rank>/<name>/ layout.
    write_i64(std::filesystem::path(
                  privdex::share_file_path(bundle.string(), 0,
                                            "idx_t_c_special_index", "row_id")),
              {0, 1});

    Catalog::instance().clear();
    SnapshotManifest loaded;
    REQUIRE(privdex::load_snapshot_shares(bundle.string(), 0, loaded, err),
            "aux loader: load succeeds");
    REQUIRE(Catalog::instance().num_tables() == 1, "aux loader: table count");
    REQUIRE(Catalog::instance().num_auxiliaries() == 1,
            "aux loader: aux count");
    const auto* aux = Catalog::instance().find_auxiliary("idx_t_c_special_index");
    REQUIRE(aux != nullptr, "aux loader: aux registered");
    if (aux)
    {
        REQUIRE(aux->kind == privdex::IndexKind::kSpecialIndex,
                "aux loader: kind");
        REQUIRE(aux->base_table == "t", "aux loader: base_table");
        REQUIRE(aux->shares.size() == 1, "aux loader: shares columns");
        REQUIRE(aux->shares[0] == std::vector<int64_t>({0, 1}),
                "aux loader: row_id shares");
    }
    Catalog::instance().clear();
}

/// Round-trip a column that carries a string-encoding block. The reader must
/// restore the kind, the lexical-order bit, and the dictionary_path verbatim
/// so the gateway and planner can both trust the declared contract.
void test_string_encoding_round_trip(const std::filesystem::path& root)
{
    const auto path = root / "enc_roundtrip.json";

    SnapshotManifest m;
    m.benchmark = "enc";
    m.generator = "manifest_test";
    TableManifest t;
    t.name = "items";
    t.role = "dimension";
    t.row_count = 2;
    ColumnManifest c;
    c.name = "i_name";
    c.logical_type = "string";
    c.share_domain = ShareDomain::kBool;
    c.bit_width = 32;
    c.encoding.kind = StringEncodingKind::kDictFirstSeen;
    c.encoding.preserves_lexical_order = false;
    c.encoding.dictionary_path = "dict/items/i_name.txt";
    t.columns.push_back(c);
    m.tables.push_back(std::move(t));

    std::string err;
    REQUIRE(privdex::write_manifest(m, path.string(), err), "enc: write");

    SnapshotManifest loaded;
    REQUIRE(privdex::load_manifest(path.string(), loaded, err), "enc: read");
    REQUIRE(loaded.tables.size() == 1, "enc: table count");
    REQUIRE(loaded.tables[0].columns.size() == 1, "enc: column count");
    const auto& lc = loaded.tables[0].columns[0];
    REQUIRE(lc.encoding.kind == StringEncodingKind::kDictFirstSeen,
            "enc: kind");
    REQUIRE(lc.encoding.preserves_lexical_order == false, "enc: order bit");
    REQUIRE(lc.encoding.dictionary_path == "dict/items/i_name.txt",
            "enc: dict path");
}

/// dict_first_seen must not claim lexical order: the parser should reject the
/// inconsistent combination rather than silently trust one side of the tag.
void test_string_encoding_bad_order_claim(const std::filesystem::path& root)
{
    const auto path = root / "enc_bad_order.json";
    write_text(path, R"({
  "version": 1,
  "tables": [
    {"name": "t", "role": "fact", "row_count": 1, "columns": [
      {"name": "s", "logical_type": "string",
       "share_domain": "bool", "bit_width": 32,
       "encoding": {
         "kind": "dict_first_seen",
         "preserves_lexical_order": true,
         "dictionary_path": "dict/t/s.txt"
       }}
    ]}
  ]
})");

    SnapshotManifest loaded;
    std::string err;
    REQUIRE(!privdex::load_manifest(path.string(), loaded, err),
            "enc bad order rejected");
    REQUIRE(err.find("dict_first_seen") != std::string::npos,
            "enc bad order error mentions kind");
}

/// dict_sorted must claim lexical order; omitting the bit means the writer
/// and the reader disagree on whether range predicates are safe.
void test_string_encoding_sorted_needs_order(const std::filesystem::path& root)
{
    const auto path = root / "enc_sorted_needs_order.json";
    write_text(path, R"({
  "version": 1,
  "tables": [
    {"name": "t", "role": "fact", "row_count": 1, "columns": [
      {"name": "s", "logical_type": "string",
       "share_domain": "bool", "bit_width": 32,
       "encoding": {
         "kind": "dict_sorted",
         "preserves_lexical_order": false,
         "dictionary_path": "dict/t/s.txt"
       }}
    ]}
  ]
})");

    SnapshotManifest loaded;
    std::string err;
    REQUIRE(!privdex::load_manifest(path.string(), loaded, err),
            "enc sorted without order rejected");
}

/// Unknown encoding kinds are a contract violation; the loader must not
/// silently coerce them to "none".
void test_string_encoding_unknown_kind(const std::filesystem::path& root)
{
    const auto path = root / "enc_unknown.json";
    write_text(path, R"({
  "version": 1,
  "tables": [
    {"name": "t", "role": "fact", "row_count": 1, "columns": [
      {"name": "s", "logical_type": "string",
       "share_domain": "bool", "bit_width": 32,
       "encoding": {
         "kind": "bogus",
         "preserves_lexical_order": false,
         "dictionary_path": "dict/t/s.txt"
       }}
    ]}
  ]
})");

    SnapshotManifest loaded;
    std::string err;
    REQUIRE(!privdex::load_manifest(path.string(), loaded, err),
            "enc unknown kind rejected");
    REQUIRE(err.find("bogus") != std::string::npos,
            "enc unknown kind error mentions bad value");
}

/// A dictionary kind without a payload path has no usable payload; reject it.
void test_string_encoding_missing_dict_path(const std::filesystem::path& root)
{
    const auto path = root / "enc_no_path.json";
    write_text(path, R"({
  "version": 1,
  "tables": [
    {"name": "t", "role": "fact", "row_count": 1, "columns": [
      {"name": "s", "logical_type": "string",
       "share_domain": "bool", "bit_width": 32,
       "encoding": {
         "kind": "dict_first_seen",
         "preserves_lexical_order": false
       }}
    ]}
  ]
})");

    SnapshotManifest loaded;
    std::string err;
    REQUIRE(!privdex::load_manifest(path.string(), loaded, err),
            "enc missing path rejected");
    REQUIRE(err.find("dictionary_path") != std::string::npos,
            "enc missing path error mentions dictionary_path");
}

/// Build a one-table bundle with a first-seen string column and an auxiliary
/// relation that copies the table's columns (as mkindex does), both pointing
/// at the dictionary sidecar dict/items/i_name.txt. `write_dict` controls
/// whether the sidecar exists on disk.
void write_encoded_bundle(const std::filesystem::path& bundle, bool write_dict)
{
    std::filesystem::create_directories(bundle);

    SnapshotManifest m;
    m.benchmark = "enc";
    m.generator = "manifest_test";
    TableManifest t;
    t.name = "items";
    t.role = "dimension";
    t.row_count = 3;
    ColumnManifest id_col;
    id_col.name = "i_id";
    id_col.logical_type = "int32";
    id_col.share_domain = ShareDomain::kBool;
    id_col.bit_width = 32;
    ColumnManifest name_col;
    name_col.name = "i_name";
    name_col.logical_type = "string";
    name_col.share_domain = ShareDomain::kBool;
    name_col.bit_width = 32;
    name_col.encoding.kind = StringEncodingKind::kDictFirstSeen;
    name_col.encoding.preserves_lexical_order = false;
    name_col.encoding.dictionary_path = "dict/items/i_name.txt";
    t.columns = {id_col, name_col};
    m.tables.push_back(std::move(t));

    AuxiliaryRelation a;
    a.name = "idx_items_i_id";
    a.kind = privdex::IndexKind::kSpecialIndex;
    a.base_table = "items";
    a.base_column = "i_id";
    a.row_count = 2;
    a.columns = {id_col, name_col};
    privdex::SpecialIndexDescriptor si;
    si.base_column = "i_id";
    si.bin_width = 1;
    si.domain_min = 0;
    si.num_bins = 2;
    si.bucket_offset = {0, 1};
    si.bucket_size = {1, 1};
    si.epsilon = 1.0;
    si.delta = 1e-5;
    a.descriptor = std::move(si);
    m.auxiliary.push_back(a);

    std::string err;
    REQUIRE(privdex::write_manifest(m, (bundle / "manifest.json").string(), err),
            "enc bundle: write manifest");

    write_i64(std::filesystem::path(
                  privdex::share_file_path(bundle.string(), 0, "items", "i_id")),
              {1, 2, 3});
    write_i64(std::filesystem::path(
                  privdex::share_file_path(bundle.string(), 0, "items", "i_name")),
              {1, 2, 1});
    write_i64(std::filesystem::path(
                  privdex::share_file_path(bundle.string(), 0, "idx_items_i_id", "i_id")),
              {1, 2});
    write_i64(std::filesystem::path(
                  privdex::share_file_path(bundle.string(), 0, "idx_items_i_id", "i_name")),
              {1, 2});

    if (write_dict)
    {
        // entries[i] corresponds to surrogate id (i+1).
        const auto dict_path = bundle / "dict" / "items" / "i_name.txt";
        std::filesystem::create_directories(dict_path.parent_path());
        std::ofstream dict_out(dict_path);
        dict_out << "alpha\nbeta\n";
    }
}

/// End-to-end. The gateway's metadata load must open the dictionary sidecar
/// and populate ColumnDictionary (it encodes string literals and decodes
/// result rows). The compute servers' share load must NOT: servers hold
/// shares, never plaintext dictionaries, so every dictionary stays
/// empty there while the encoding contract (kind, order bit) is still set.
void test_string_encoding_loader_happy(const std::filesystem::path& root)
{
    const auto bundle = root / "enc_bundle";
    write_encoded_bundle(bundle, /*write_dict=*/true);
    std::string err;

    Catalog::instance().clear();
    SnapshotManifest loaded;
    REQUIRE(privdex::load_snapshot_metadata(bundle.string(), loaded, err),
            "enc loader: gateway load_snapshot_metadata");
    const auto* entry = Catalog::instance().find_table("items");
    REQUIRE(entry != nullptr, "enc loader: gateway table registered");
    if (entry)
    {
        REQUIRE(entry->columns.size() == 2, "enc loader: column count");
        const auto& id_meta = entry->columns[0];
        REQUIRE(!id_meta.is_encoded_string(),
                "enc loader: numeric column has no encoding");
        REQUIRE(id_meta.supports_range_comparison(),
                "enc loader: numeric supports range");

        const auto& name_meta = entry->columns[1];
        REQUIRE(name_meta.is_encoded_string(),
                "enc loader: string column flagged as encoded");
        REQUIRE(name_meta.encoding_kind == ColumnEncodingKind::kDictFirstSeen,
                "enc loader: encoding kind");
        REQUIRE(!name_meta.supports_range_comparison(),
                "enc loader: first-seen dict rejects range compare");
        REQUIRE(name_meta.dictionary.entries
                    == std::vector<std::string>({"alpha", "beta"}),
                "enc loader: gateway dictionary entries");

        // Decoder helpers: id 0 is the null/empty sentinel.
        auto d0 = name_meta.dictionary.decode(0);
        REQUIRE(d0.has_value() && d0->empty(), "enc loader: decode(0)");
        auto d1 = name_meta.dictionary.decode(1);
        REQUIRE(d1.has_value() && *d1 == "alpha", "enc loader: decode(1)");
        auto d99 = name_meta.dictionary.decode(99);
        REQUIRE(!d99.has_value(), "enc loader: decode out of range");

        auto eA = name_meta.dictionary.encode("alpha");
        REQUIRE(eA.has_value() && *eA == 1, "enc loader: encode hit");
        auto eMiss = name_meta.dictionary.encode("gamma");
        REQUIRE(!eMiss.has_value(), "enc loader: encode miss");
    }
    const auto* gw_aux = Catalog::instance().find_auxiliary("idx_items_i_id");
    REQUIRE(gw_aux != nullptr && gw_aux->columns.size() == 2
                && gw_aux->columns[1].dictionary.entries.size() == 2,
            "enc loader: gateway aux dictionary loaded");

    Catalog::instance().clear();
    REQUIRE(privdex::load_snapshot_shares(bundle.string(), 0, loaded, err),
            "enc loader: server load_snapshot_shares");
    const auto* srv = Catalog::instance().find_table("items");
    REQUIRE(srv != nullptr, "enc loader: server table registered");
    if (srv)
    {
        REQUIRE(srv->columns.size() == 2, "enc loader: server column count");
        const auto& name_meta = srv->columns[1];
        REQUIRE(name_meta.is_encoded_string()
                    && name_meta.encoding_kind == ColumnEncodingKind::kDictFirstSeen,
                "enc loader: server keeps the encoding contract");
        for (const auto& col : srv->columns)
        {
            REQUIRE(col.dictionary.entries.empty(),
                    "enc loader: server table holds no dictionary");
        }
        REQUIRE(srv->shares.size() == 2
                    && srv->shares[1] == std::vector<int64_t>({1, 2, 1}),
                "enc loader: server string shares loaded");
    }
    const auto* srv_aux = Catalog::instance().find_auxiliary("idx_items_i_id");
    REQUIRE(srv_aux != nullptr, "enc loader: server aux registered");
    if (srv_aux)
    {
        for (const auto& col : srv_aux->columns)
        {
            REQUIRE(col.dictionary.entries.empty(),
                    "enc loader: server aux holds no dictionary");
        }
        REQUIRE(srv_aux->shares.size() == 2
                    && srv_aux->shares[1] == std::vector<int64_t>({1, 2}),
                "enc loader: server aux shares loaded");
    }
    Catalog::instance().clear();
}

/// A missing dictionary sidecar is fatal for the gateway, which cannot encode
/// literals or decode results without it, and irrelevant to the servers,
/// which never open it.
void test_string_encoding_loader_missing_dict(const std::filesystem::path& root)
{
    const auto bundle = root / "enc_missing_dict";
    write_encoded_bundle(bundle, /*write_dict=*/false);
    std::string err;

    Catalog::instance().clear();
    SnapshotManifest loaded;
    REQUIRE(!privdex::load_snapshot_metadata(bundle.string(), loaded, err),
            "enc missing dict: gateway rejects");
    REQUIRE(err.find("failed to open dictionary file") != std::string::npos,
            "enc missing dict: gateway error names the sidecar");

    Catalog::instance().clear();
    err.clear();
    REQUIRE(privdex::load_snapshot_shares(bundle.string(), 0, loaded, err),
            "enc missing dict: server load never opens the sidecar: " + err);
    Catalog::instance().clear();
}

/// A string column takes its domain from its vocabulary, so a
/// numeric domain on it is rejected by the one parser the advisor and
/// mksnapshot share; a vocabulary on it is accepted.
void test_schema_rejects_string_domain(const std::filesystem::path& root)
{
    const auto bad = root / "schema_string_domain.json";
    {
        std::ofstream out(bad);
        out << R"({"tables": [{"name": "t", "role": "fact", "path": "t.csv", "columns": [)"
               R"({"name": "s", "type": "string", "domain_min": 0, "domain_max": 3,)"
               R"( "vocabulary": ["a", "b"]}]}]})";
    }
    privdex::SchemaConfig cfg;
    std::string err;
    REQUIRE(!privdex::parse_schema_config(bad.string(), cfg, err),
            "schema: string column with domain_min/max rejected");
    REQUIRE(err.find("cannot declare domain_min/domain_max") != std::string::npos,
            "schema: error names the string-domain rule");

    const auto good = root / "schema_string_vocab.json";
    {
        std::ofstream out(good);
        out << R"({"tables": [{"name": "t", "role": "fact", "path": "t.csv", "columns": [)"
               R"({"name": "s", "type": "string", "vocabulary": ["b", "a"]}]}]})";
    }
    err.clear();
    REQUIRE(privdex::parse_schema_config(good.string(), cfg, err),
            "schema: string column with a vocabulary accepted: " + err);
}

} // anonymous namespace

int main()
{
    const auto root = make_tmp_dir();

    test_round_trip(root);
    test_missing_top_level_tables(root);
    test_missing_role(root);
    test_bad_share_domain(root);
    test_duplicate_table(root);
    test_version_mismatch(root);
    test_missing_file(root);
    test_snapshot_loader_happy(root);
    test_snapshot_loader_wrong_size(root);
    test_snapshot_loader_missing_column_file(root);
    test_auxiliary_round_trip(root);
    test_auxiliary_bad_base_table(root);
    test_auxiliary_name_collision(root);
    test_auxiliary_loader_happy(root);
    test_string_encoding_round_trip(root);
    test_string_encoding_bad_order_claim(root);
    test_string_encoding_sorted_needs_order(root);
    test_string_encoding_unknown_kind(root);
    test_string_encoding_missing_dict_path(root);
    test_string_encoding_loader_happy(root);
    test_string_encoding_loader_missing_dict(root);
    test_schema_rejects_string_domain(root);

    std::error_code ec;
    std::filesystem::remove_all(root, ec);

    if (g_failures == 0)
    {
        std::cout << "[manifest_test] PASS\n";
        return 0;
    }
    std::cout << "[manifest_test] FAIL (" << g_failures << " assertions)\n";
    return 1;
}
