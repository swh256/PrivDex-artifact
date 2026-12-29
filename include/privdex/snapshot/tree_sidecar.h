#pragma once

#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

namespace privdex
{

/// Binary sidecar storage for the public noisy bound trees of large indexes
/// (hilbert and lex_composite): fixed-width little-endian integers.
///
/// File layout:
///   [0..3]   magic  "PDXT"
///   [4..7]   u32 version (1)
///   [8..11]  u32 dtype: byte width of one stored count (4 = int32)
///   [12.. ]  per leaf, in leaf order: tree_len lower counts, then tree_len
///            upper counts (heap slot 0 included, stored as written)
///
/// The leaf count and tree_len are NOT in the header — the manifest's
/// descriptor is the source of truth and the loader validates the file size
/// against it. The trees are public (released noisy counts), so the sidecar
/// needs no secret-share handling and is shared by both servers.

/// Streaming writer used by privdex_mkindex alongside the hilbert builder's
/// leaf_tree_sink. Writes the header on open; append_leaf converts to the
/// declared dtype with an explicit range check (a count outside int32 means
/// a table beyond 2^31 rows — fail loudly rather than truncate).
class TreeSidecarWriter
{
public:
    [[nodiscard]] bool open(const std::string& path, std::string& error_out);
    [[nodiscard]] bool append_leaf(const int64_t* lower,
                                   const int64_t* upper,
                                   int64_t tree_len,
                                   std::string& error_out);
    [[nodiscard]] bool close(std::string& error_out);

private:
    std::ofstream out_;
    std::string path_;
};

/// Load a sidecar written by TreeSidecarWriter into the flattened leaf-major
/// arrays the HilbertDescriptor carries in memory (lower[L * tree_len + v]).
/// Validates the header and that the file holds exactly
/// num_leaves * tree_len counts per side.
[[nodiscard]] bool load_tree_sidecar(const std::string& path,
                                     int64_t num_leaves,
                                     int64_t tree_len,
                                     std::vector<int64_t>& lower_out,
                                     std::vector<int64_t>& upper_out,
                                     std::string& error_out);

} // namespace privdex
