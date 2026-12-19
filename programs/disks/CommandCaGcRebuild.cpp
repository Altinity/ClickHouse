#include <Disks/DiskObjectStorage/DiskObjectStorage.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedMetadataStorage.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Common/Exception.h>
#include <Common/thread_local_rng.h>
#include <ICommand.h>
#include <Utils.h>

#include <iostream>

namespace DB
{

namespace ErrorCodes
{
    extern const int BAD_ARGUMENTS;
}

/// The `gc/state` disaster-recovery command: recomputes the in-degree baseline from owner state when the GC guard
/// refuses every regular round.
///
/// Requires a disk opened read-only, as `cas-fsck` and `cas-gc-dryrun` do, so this tool never claims a server's
/// mount. Unlike them it writes the GC plane: the lease claim and its give-back on a refusal, the catalog erases of
/// completed removals, the rebuilt runs, the fold seal and `gc/state`.
class CommandCaGcRebuild final : public ICommand
{
public:
    CommandCaGcRebuild() : ICommand("CommandCaGcRebuild")
    {
        command_name = "cas-gc-rebuild";
        exits_nonzero_on_error = true;
        description = "Disaster recovery: rebuild a content-addressed pool's gc/state baseline from raw owner "
                      "state after the GC guard has refused every round (see CORRUPTED_DATA in the gc log). "
                      "Requires a read-only-opened disk; never run against a disk a live server has mounted.";
        options_description.add_options()("force", "bypass the \"healthy state\" refusal (rebuild even though gc/state and every referenced artifact look fine)");
    }

    void executeImpl(const CommandLineOptions & options, DisksClient & client) override
    {
        const bool force = options.contains("force");
        auto disk = client.getCurrentDiskWithPath().getDisk();
        auto * ca = &contentAddressedStorageOf(*disk, "cas-gc-rebuild");

        if (!ca->isReadOnly())
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "cas-gc-rebuild: open the CA disk read-only (<readonly>true</readonly>) — this tool must never "
                "claim the live server's mount");

        /// gc_id uniqueness across instances is the Gc caller obligation (a random u128 per invocation);
        /// this is a one-shot command, so a fresh mint per run is exactly right (no stable-instance
        /// requirement here — rebuildBaseline does its own lease acquire/steal check internally).
        const UInt128 gc_id = (static_cast<UInt128>(thread_local_rng()) << 64) | thread_local_rng();
        Cas::Gc gc(ca->store(), gc_id);
        const Cas::RebuildReport rep = gc.rebuildBaseline(force);

        if (!rep.performed)
        {
            std::cout << "refusal=" << rep.refusal << "\n";
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "cas-gc-rebuild: refused: {}", rep.refusal);
        }

        std::cout << Cas::formatReportKeyValues<Cas::RebuildReport>(Cas::rebuildReportFields(), rep) << "\n";
    }
};

CommandPtr makeCommandCaGcRebuild()
{
    return std::make_shared<DB::CommandCaGcRebuild>();
}

}
