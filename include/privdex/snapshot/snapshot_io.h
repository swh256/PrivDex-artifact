#pragma once

#include <string>

namespace privdex
{

struct SnapshotManifest;

/// Read <snapshot_root>/manifest.json and register every table in the
/// Catalog with schema metadata only (no share data loaded). Intended for
/// the gateway rank, which needs the schema for SQL binding but must not
/// hold secret shares.
[[nodiscard]] bool load_snapshot_metadata(const std::string& snapshot_root,
                                          SnapshotManifest& manifest,
                                          std::string& error_out);

/// Read <snapshot_root>/manifest.json and load the per-server share files
/// under <snapshot_root>/server<server_rank>/<table>/<column>.bin into the
/// Catalog. Intended for compute server ranks (0 and 1) at startup.
///
/// Never opens a dictionary sidecar: every ColumnMeta::dictionary stays empty
/// on a compute server, because servers hold shares, not plaintext string
/// dictionaries. The encoding kind and lexical-order bit are still set from
/// the manifest.
///
/// Fails hard on:
///   - missing or unreadable manifest or share files
///   - share-file size != row_count * sizeof(int64_t)
[[nodiscard]] bool load_snapshot_shares(const std::string& snapshot_root,
                                        int server_rank,
                                        SnapshotManifest& manifest,
                                        std::string& error_out);

} // namespace privdex
