#pragma once

#include <Client/Connection.h>
#include <Interpreters/Cluster.h>
#include <Storages/IStorageCluster.h>
#include <Storages/StorageFile.h>
#include <Storages/StorageURL.h>

#include <memory>
#include <optional>

namespace DB
{

class Context;

class StorageFileCluster : public IStorageCluster
{
public:
    StorageFileCluster(
        const ContextPtr & context_,
        const String & cluster_name_,
        const String & filename_,
        const String & format_name_,
        const String & compression_method_,
        const StorageID & table_id_,
        const ColumnsDescription & columns_,
        const ConstraintsDescription & constraints_);

    std::string getName() const override { return "FileCluster"; }

    RemoteQueryExecutor::Extension getTaskIteratorExtension(
        const ActionsDAG::Node * predicate,
        const ActionsDAG * /* filter */,
        const ContextPtr & context,
        ClusterPtr,
        StorageMetadataPtr) const override;

private:
    void updateQueryToSendIfNeeded(
        ASTPtr & query,
        const StorageSnapshotPtr & storage_snapshot,
        const ContextPtr & context,
<<<<<<< HEAD
        const String & target_cluster_name,
        bool add_structure_and_format) override;
=======
        bool /*make_cluster_function*/) override;
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)
    void updateBeforeRead(const ContextPtr & context) override;

    Strings paths;
    std::optional<StorageFile::ArchiveInfo> archive_info;
    String filename;
    String format_name;
};

}
