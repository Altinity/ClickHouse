#include <Disks/DiskObjectStorage/DiskObjectStorage.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedMetadataStorage.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Common/Exception.h>
#include <ICommand.h>
#include <Utils.h>

#include <iostream>

namespace DB
{

namespace ErrorCodes
{
    extern const int ABORTED;
    extern const int BAD_ARGUMENTS;
    extern const int CORRUPTED_DATA;
}

class CommandCaGcDryRun final : public ICommand
{
public:
    CommandCaGcDryRun() : ICommand("CommandCaGcDryRun")
    {
        command_name = "cas-gc-dryrun";
        exits_nonzero_on_error = true;
        description = "Preview the next GC round's deletes for a content-addressed pool "
            "(the disk must be opened read-only; nothing is written). "
            "The preview reads the adopted snapshot, so it can over-report while writes are active. "
            "Prints `blobs_previewed=N` and `is_snapshot_adopted=0|1`, "
            "then one `gc_shard=<shard> blobs_previewed=<count|NULL> status=<Ok|Failed> reason_code=<None|GCRunCorrupted>` line per shard "
            "of `gc/state`, when present (a shard a round would refuse is `Failed`, has `NULL` in place of the count and carries its "
            "refusal as `detail`), "
            "then one `blob_state<TAB>object_key<TAB>stored_bytes` row per previewed candidate; "
            "`stored_bytes` is: for `Unreachable`, the observed stored size; "
            "for `Pending` and `Candidate`, the recorded body size including its envelope; "
            "for `Standing`, the expected deletion-intent size. "
            "`is_snapshot_adopted=0` means no baseline yet. "
            "`1` means the fold seal named by `gc/state` was read; the result can be empty. "
            "When a round would refuse the runs of a GC shard as corrupt, "
            "prints the rest of the preview, then fails with `CORRUPTED_DATA`. "
            "Fails with `ABORTED` when the snapshot was not read: `gc/state` kept moving, vanished, or went back a generation. "
            "Fails with `CORRUPTED_DATA` when `gc/state` names a fold seal that is absent and `gc/state` did not move. "
            "A non-interactive invocation exits with status 1 when the command fails.";
    }

    void executeImpl(const CommandLineOptions &, DisksClient & client) override
    {
        auto disk = client.getCurrentDiskWithPath().getDisk();
        auto * ca = &contentAddressedStorageOf(*disk, "cas-gc-dryrun");

        if (!ca->isReadOnly())
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "cas-gc-dryrun: open the CA disk read-only");

        /// A non-leader, read-only Gc handle: previewDeletes never acquires the lease or writes.
        Cas::Gc gc(ca->store(), UInt128(1));
        const auto preview = gc.previewDeletes();
        if (!preview.unread.empty())
            throw Exception(ErrorCodes::ABORTED, "cas-gc-dryrun: {}; run it again", preview.unread);

        if (preview.snapshot == Cas::Gc::SnapshotVerdict::SealMissing)
            throw Exception(ErrorCodes::CORRUPTED_DATA,
                "cas-gc-dryrun: {}. Details: /antalya/cas/operations/debugging#gc-bookkeeping-corrupt", preview.missing_seal);

        preview.writeTo(std::cout);
        if (preview.refused_shards.empty())
            return;
        throw Exception(ErrorCodes::CORRUPTED_DATA,
            "cas-gc-dryrun: a GC round refuses the runs of {} GC shard(s) as corrupt; their rows are not previewed",
            preview.refused_shards.size());
    }
};

CommandPtr makeCommandCaGcDryRun()
{
    return std::make_shared<DB::CommandCaGcDryRun>();
}

}
