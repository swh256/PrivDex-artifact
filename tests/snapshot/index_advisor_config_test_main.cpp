// privdex_index_advisor_config_test
//
// Verification of the index-advisor JSON parser. Exercises:
//   - empty `indexes: []` is accepted (no index to build);
//   - well-formed configs of every index kind round-trip into the expected
//     IndexAdvisorEntry shape;
//   - strict validators reject:
//       * unknown kinds
//       * missing required fields (table/column/bin_width/epsilon/delta)
//       * bin_width <= 0
//       * mismatched ordered_columns/ordered_bin_widths arity for hilbert
//       * lex_composite with a single column
//       * delta outside (0, 1)
//
// Exits 0 on success.

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <string>

#include "privdex/snapshot/index_advisor_config.h"

using privdex::IndexAdvisorConfig;
using privdex::IndexAdvisorEntry;
using privdex::IndexKind;
using privdex::parse_index_advisor_config;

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
        auto candidate = root / ("privdex_index_advisor_config_test_"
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

void test_empty_indexes(const std::filesystem::path& root)
{
    const auto path = root / "empty.json";
    write_text(path, R"({ "indexes": [] })");

    IndexAdvisorConfig cfg;
    std::string err;
    REQUIRE(parse_index_advisor_config(path.string(), cfg, err),
            "empty.parse_ok");
    REQUIRE(err.empty(), "empty.no_err");
    REQUIRE(cfg.entries.empty(), "empty.no_entries");
}

void test_dp_range_tree_round_trip(const std::filesystem::path& root)
{
    const auto path = root / "rt.json";
    write_text(path, R"({
  "indexes": [
    {
      "kind": "dp_range_tree",
      "table": "customer",
      "column": "c_custkey",
      "bin_width": 1,
      "epsilon": 1.0,
      "delta": 1.0e-5
    }
  ]
})");

    IndexAdvisorConfig cfg;
    std::string err;
    REQUIRE(parse_index_advisor_config(path.string(), cfg, err), "rt.parse");
    REQUIRE(cfg.entries.size() == 1, "rt.size");
    if (cfg.entries.size() == 1)
    {
        const auto& e = cfg.entries[0];
        REQUIRE(e.kind == IndexKind::kDpRangeTree, "rt.kind");
        REQUIRE(e.table == "customer", "rt.table");
        REQUIRE(e.column == "c_custkey", "rt.column");
        REQUIRE(e.bin_width == 1, "rt.bin_width");
        REQUIRE(std::abs(e.epsilon - 1.0) < 1e-12, "rt.epsilon");
        REQUIRE(std::abs(e.delta - 1e-5) < 1e-12, "rt.delta");
        REQUIRE(e.ordered_columns.empty(), "rt.no_ordered_columns");
    }
}

void test_special_index_round_trip(const std::filesystem::path& root)
{
    const auto path = root / "ss.json";
    write_text(path, R"({
  "indexes": [
    {
      "kind": "special_index",
      "table": "orders",
      "column": "o_custkey",
      "bin_width": 100,
      "epsilon": 0.5,
      "delta": 1.0e-5
    }
  ]
})");

    IndexAdvisorConfig cfg;
    std::string err;
    REQUIRE(parse_index_advisor_config(path.string(), cfg, err), "ss.parse");
    REQUIRE(cfg.entries.size() == 1, "ss.size");
    if (cfg.entries.size() == 1)
    {
        const auto& e = cfg.entries[0];
        REQUIRE(e.kind == IndexKind::kSpecialIndex, "ss.kind");
        REQUIRE(e.table == "orders", "ss.table");
        REQUIRE(e.column == "o_custkey", "ss.column");
        REQUIRE(e.bin_width == 100, "ss.bin_width");
    }
}

void test_multiple_entries_preserve_order(const std::filesystem::path& root)
{
    const auto path = root / "multi.json";
    write_text(path, R"({
  "indexes": [
    { "kind": "dp_range_tree", "table": "t1", "column": "a",
      "bin_width": 1, "epsilon": 0.5, "delta": 1.0e-5 },
    { "kind": "special_index", "table": "t2", "column": "b",
      "bin_width": 10, "epsilon": 0.5, "delta": 1.0e-5 }
  ]
})");
    IndexAdvisorConfig cfg;
    std::string err;
    REQUIRE(parse_index_advisor_config(path.string(), cfg, err), "multi.parse");
    REQUIRE(cfg.entries.size() == 2, "multi.size");
    if (cfg.entries.size() == 2)
    {
        REQUIRE(cfg.entries[0].kind == IndexKind::kDpRangeTree, "multi.0.kind");
        REQUIRE(cfg.entries[1].kind == IndexKind::kSpecialIndex, "multi.1.kind");
    }
}

void test_unknown_kind(const std::filesystem::path& root)
{
    const auto path = root / "unknown_kind.json";
    write_text(path, R"({
  "indexes": [
    { "kind": "bogus_kind", "table": "t", "column": "v",
      "bin_width": 1, "epsilon": 0.5, "delta": 1.0e-5 }
  ]
})");
    IndexAdvisorConfig cfg;
    std::string err;
    REQUIRE(!parse_index_advisor_config(path.string(), cfg, err),
            "unknown_kind.rejected");
    REQUIRE(err.find("bogus_kind") != std::string::npos,
            "unknown_kind.error_mentions_value");
}

void test_missing_table(const std::filesystem::path& root)
{
    const auto path = root / "missing_table.json";
    write_text(path, R"({
  "indexes": [
    { "kind": "dp_range_tree", "column": "v",
      "bin_width": 1, "epsilon": 0.5, "delta": 1.0e-5 }
  ]
})");
    IndexAdvisorConfig cfg;
    std::string err;
    REQUIRE(!parse_index_advisor_config(path.string(), cfg, err),
            "missing_table.rejected");
    REQUIRE(err.find("table") != std::string::npos,
            "missing_table.error_mentions_table");
}

void test_bin_width_zero(const std::filesystem::path& root)
{
    const auto path = root / "bin_zero.json";
    write_text(path, R"({
  "indexes": [
    { "kind": "dp_range_tree", "table": "t", "column": "v",
      "bin_width": 0, "epsilon": 0.5, "delta": 1.0e-5 }
  ]
})");
    IndexAdvisorConfig cfg;
    std::string err;
    REQUIRE(!parse_index_advisor_config(path.string(), cfg, err),
            "bin_zero.rejected");
    REQUIRE(err.find("bin_width") != std::string::npos,
            "bin_zero.error_mentions_bin_width");
}

void test_hilbert_round_trip(const std::filesystem::path& root)
{
    const auto path = root / "hilbert.json";
    write_text(path, R"({
  "indexes": [
    {
      "kind": "hilbert",
      "table": "lineitem",
      "ordered_columns": ["l_shipdate", "l_partkey"],
      "ordered_bin_widths": [30, 100],
      "epsilon": 1.0,
      "delta": 1.0e-5
    }
  ]
})");

    IndexAdvisorConfig cfg;
    std::string err;
    REQUIRE(parse_index_advisor_config(path.string(), cfg, err), "hb.parse");
    REQUIRE(cfg.entries.size() == 1, "hb.size");
    if (cfg.entries.size() == 1)
    {
        const auto& e = cfg.entries[0];
        REQUIRE(e.kind == IndexKind::kHilbert, "hb.kind");
        REQUIRE(e.ordered_columns
                == std::vector<std::string>({"l_shipdate", "l_partkey"}),
                "hb.ordered");
        REQUIRE(e.ordered_bin_widths == std::vector<int64_t>({30, 100}),
                "hb.bin_widths");
        REQUIRE(e.column.empty(), "hb.no_1d_column");
    }
}

/// lex_composite parses with the hilbert field set; ordered_columns[0] is the
/// leading column by contract.
void test_lex_composite_round_trip(const std::filesystem::path& root)
{
    const auto path = root / "lex_composite.json";
    write_text(path, R"({
  "indexes": [
    {
      "kind": "lex_composite",
      "table": "lineitem",
      "ordered_columns": ["l_orderkey", "l_shipdate"],
      "ordered_bin_widths": [64, 30],
      "epsilon": 1.0,
      "delta": 1.0e-5
    }
  ]
})");

    IndexAdvisorConfig cfg;
    std::string err;
    REQUIRE(parse_index_advisor_config(path.string(), cfg, err), "lex.parse");
    REQUIRE(cfg.entries.size() == 1, "lex.size");
    if (cfg.entries.size() == 1)
    {
        const auto& e = cfg.entries[0];
        REQUIRE(e.kind == IndexKind::kLexComposite, "lex.kind");
        REQUIRE(e.ordered_columns
                == std::vector<std::string>({"l_orderkey", "l_shipdate"}),
                "lex.ordered");
        REQUIRE(e.ordered_bin_widths == std::vector<int64_t>({64, 30}),
                "lex.bin_widths");
        REQUIRE(e.column.empty(), "lex.no_1d_column");
    }
}

/// lex_composite needs at least two columns; on one column use dp_range_tree.
void test_lex_composite_requires_two_columns(const std::filesystem::path& root)
{
    const auto path = root / "lex_composite_one_col.json";
    write_text(path, R"({
  "indexes": [
    { "kind": "lex_composite", "table": "t",
      "ordered_columns": ["k"],
      "ordered_bin_widths": [1],
      "epsilon": 1.0, "delta": 1.0e-5 }
  ]
})");
    IndexAdvisorConfig cfg;
    std::string err;
    REQUIRE(!parse_index_advisor_config(path.string(), cfg, err),
            "lex_one_col.rejected");
    REQUIRE(err.find("at least 2 ordered_columns") != std::string::npos,
            "lex_one_col.error_mentions_arity");
}

void test_hilbert_bin_widths_arity(const std::filesystem::path& root)
{
    const auto path = root / "hilbert_arity.json";
    write_text(path, R"({
  "indexes": [
    { "kind": "hilbert", "table": "t",
      "ordered_columns": ["x", "y"],
      "ordered_bin_widths": [1],
      "epsilon": 1.0, "delta": 1.0e-5 }
  ]
})");
    IndexAdvisorConfig cfg;
    std::string err;
    REQUIRE(!parse_index_advisor_config(path.string(), cfg, err),
            "hb_arity.rejected");
    REQUIRE(err.find("ordered_bin_widths") != std::string::npos,
            "hb_arity.error_mentions_bin_widths");
}

void test_delta_out_of_range(const std::filesystem::path& root)
{
    const auto path = root / "delta_bad.json";
    write_text(path, R"({
  "indexes": [
    { "kind": "dp_range_tree", "table": "t", "column": "v",
      "bin_width": 10, "epsilon": 0.5, "delta": 1.0 }
  ]
})");
    IndexAdvisorConfig cfg;
    std::string err;
    REQUIRE(!parse_index_advisor_config(path.string(), cfg, err),
            "delta_bad.rejected");
    REQUIRE(err.find("delta") != std::string::npos,
            "delta_bad.error_mentions_delta");
}

void test_missing_indexes_array(const std::filesystem::path& root)
{
    const auto path = root / "no_indexes.json";
    write_text(path, R"({ "version": 1 })");
    IndexAdvisorConfig cfg;
    std::string err;
    REQUIRE(!parse_index_advisor_config(path.string(), cfg, err),
            "no_indexes.rejected");
    REQUIRE(err.find("indexes") != std::string::npos,
            "no_indexes.error_mentions_field");
}

} // anonymous namespace

int main()
{
    const auto root = make_tmp_dir();

    test_empty_indexes(root);
    test_dp_range_tree_round_trip(root);
    test_special_index_round_trip(root);
    test_hilbert_round_trip(root);
    test_lex_composite_round_trip(root);
    test_lex_composite_requires_two_columns(root);
    test_multiple_entries_preserve_order(root);

    test_unknown_kind(root);
    test_hilbert_bin_widths_arity(root);
    test_missing_table(root);
    test_bin_width_zero(root);
    test_delta_out_of_range(root);
    test_missing_indexes_array(root);

    std::error_code ec;
    std::filesystem::remove_all(root, ec);

    if (g_failures == 0)
    {
        std::cout << "[index_advisor_config_test] PASS\n";
        return 0;
    }
    std::cout << "[index_advisor_config_test] FAIL (" << g_failures
              << " assertions)\n";
    return 1;
}
