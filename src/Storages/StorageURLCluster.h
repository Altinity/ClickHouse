#pragma once

#include <Interpreters/Cluster.h>
#include <Storages/IStorageCluster.h>
#include <Storages/StorageURL.h>

namespace DB
{

class Context;

class StorageURLCluster : public IStorageCluster
{
public:
    StorageURLCluster(
        const ContextPtr & context,
        const String & cluster_name_,
        const String & uri_,
        const String & format_,
        const String & compression_method,
        const StorageID & table_id_,
        const ColumnsDescription & columns_,
        const ConstraintsDescription & constraints_,
        const StorageURL::Configuration & configuration_);

    std::string getName() const override { return "URLCluster"; }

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

    String uri;
    String format_name;
};


}

