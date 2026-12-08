#pragma once

#include "config.h"

#if USE_AVRO

#include <Formats/FormatSettings.h>
#include <Interpreters/Context_fwd.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergMetadataFilesCache.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergPath.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergWrites.h>

#include <Poco/JSON/Object.h>

#include <roaring/roaring64map.hh>

#include <map>
#include <optional>
#include <unordered_set>
#include <vector>

namespace DB
{
class IObjectStorage;
using ObjectStoragePtr = std::shared_ptr<IObjectStorage>;
struct ExternalStorageCache;
}

namespace DB::Iceberg
{

struct PersistentTableComponents;

/// The deletion vectors that a `DELETE` or `UPDATE` of a format version 3 table writes.
struct DeletionVectorsPlan
{
    /// The deleted positions of each data file the mutation deletes rows of. A data file has at most one deletion vector,
    /// so they include the positions its previous deletion vector deletes, or without one, its position delete files.
    std::map<String, roaring::Roaring64Map> positions_by_data_file;
    /// The manifests holding the replaced deletion vectors, with the data files that these vectors reference.
    std::vector<std::pair<ManifestFileCacheKey, std::unordered_set<String>>> manifests_with_replaced_vectors;
    /// The manifests of the current snapshot.
    std::unordered_set<String> manifest_paths;
    Int64 replaced_vectors = 0;
    Int64 replaced_positions = 0;
    Int64 replaced_bytes = 0;
};

/// Adds to `positions_by_data_file` the previous deletes of its data files in the current snapshot of `metadata`, matched
/// to the data files as `IcebergIterator` matches them for reads.
DeletionVectorsPlan planDeletionVectors(
    std::map<String, roaring::Roaring64Map> positions_by_data_file,
    Poco::JSON::Object::Ptr metadata,
    ObjectStoragePtr object_storage,
    ExternalStorageCache & external_storages,
    const PersistentTableComponents & persistent_table_components,
    const std::optional<FormatSettings> & format_settings,
    ContextPtr context);

struct WrittenDeletionVector
{
    DeletionVectorLocation location;
    UInt64 cardinality = 0;
};

struct WrittenDeletionVectorsFile
{
    IcebergPathFromMetadata path;
    Int64 size_in_bytes = 0;
    /// By the data file.
    std::map<String, WrittenDeletionVector> vectors;
};

/// Writes a Puffin file with a `deletion-vector-v1` blob for each data file.
WrittenDeletionVectorsFile writeDeletionVectorsFile(
    std::map<String, roaring::Roaring64Map> & positions_by_data_file,
    const IcebergPathFromMetadata & path,
    const IcebergPathResolver & path_resolver,
    ObjectStoragePtr object_storage,
    ContextPtr context);

}

#endif
