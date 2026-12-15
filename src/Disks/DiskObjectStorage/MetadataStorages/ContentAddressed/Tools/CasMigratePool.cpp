#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Tools/CasMigratePool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasEtag.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasOwner.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasProbe.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequests.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasBlobMetaFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFoldSealFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasGcStateFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasLayout.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasPoolMetaFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasRecordStreamFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasServerRootFormats.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasBlobInDegree.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasBlobIntents.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasRefCatalog.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasServerRoot.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasBoundedRun.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Tools/CasExclusiveAdmission.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Tools/CasFsck.h>
#include <Common/Exception.h>
#include <Common/thread_local_rng.h>

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <set>
#include <vector>

namespace DB
{
namespace ErrorCodes
{
    extern const int ABORTED;
    extern const int BAD_ARGUMENTS;
    extern const int CORRUPTED_DATA;
    extern const int INVALID_STATE;
    extern const int NOT_IMPLEMENTED;
}
}

namespace DB::Cas
{

namespace
{

/// Three: a late commit of a stopped leader and a concurrent run of the tool can each move `gc/state` once, plus one
/// spare. The cap only keeps a GC that never stops from restarting the tool forever; a rerun counts again.
constexpr size_t kMaxRunsAfterGcStateConflict = 3;

/// The recovery of a lost `gc/state` by a build below generation 4, as an operator types it.
constexpr std::string_view kGcRebuildCommandLine
    = "clickhouse-disks --config-file READ_ONLY_CONFIG_FILE --disk DISK_NAME --query 'cas-gc-rebuild'";

/// Ten seconds on the tool's clock: a long step reports before it looks hung, and seldom enough to stay readable.
constexpr uint64_t kProgressEveryMs = 10'000;

/// One `LIST` page: what M4, M5 and M9 send and hold at once, so the tool's memory does not grow with the pool.
constexpr size_t kBatchKeys = CasOperation::kCasListPageKeys;

/// Where the run is when a member is seen moving: before the floor the run stops and a rerun redoes it; right after
/// it nothing can be undone, so the operator must stop the member if it is an older build.
enum class Window : uint8_t
{
    BeforeFloor,
    AfterFloor,
};

String whatToDo(Window window)
{
    switch (window)
    {
        case Window::BeforeFloor:
            return "stop that server and run the tool again";
        case Window::AfterFloor:
            return "the pool is already migrated and the tool cannot undo it: if that server runs an older build, stop it now";
    }
    UNREACHABLE();
}

struct InheritedRow
{
    BlobRef ref;
    PersistedEtag token;
    bool pending = false;
};

/// What M4 found: only the markers that are not `Clean` are kept, the rest is counted.
struct MarkerScan
{
    std::set<BlobRef> not_clean;
    uint64_t markers = 0;
    uint64_t bodies = 0;
    /// Bodies handed to the intent creation, counted per page as the run converts them.
    uint64_t candidates = 0;
    uint64_t converted = 0;
    uint64_t elapsed_ms = 0;
};

/// Whether a legacy marker says `Clean`. Only bytes that do not decode count as not `Clean`, since they may hide a
/// condemnation; a marker that needs a newer reader, or a failed read, stops the run before the intents of its page.
bool markerIsClean(const String & key, const String & bytes)
{
    try
    {
        return decodeBlobMeta(bytes).state == MetaState::Clean;
    }
    catch (Exception & e)
    {
        if (e.code() == ErrorCodes::CORRUPTED_DATA)
            return false;
        e.addMessage("reading the legacy marker `{}` at M4; the run stops before the intents of its page", key);
        throw;
    }
}

class Migration
{
public:
    Migration(Pool & pool_, const MigratePoolOptions & options_, const std::function<void(std::string_view)> & progress_)
        : pool(pool_)
        , options(options_)
        , progress(progress_)
        , layout(pool.layout())
        , op(pool.openRequests().admit())
        , concurrency(std::max<size_t>(1, options.concurrency ? options.concurrency : pool.poolConfig().gc_io_concurrency))
        , io_pool(makeBoundedPool(concurrency))
        , grace_ms(options.grace_ms.value_or(defaultAdmissionGraceMs(pool)))
        , admission(pool, op, AdmissionWording{.step = "M2", .activity = "the migration"}, options.poll_step_ms,
                    [this](const String & line) { say(line); })
    {
    }

    MigratePoolReport run()
    {
        if (layout.poolPrefix().size() > Layout::maxPoolPrefixBytesForBlobIntents())
            throw Exception(ErrorCodes::BAD_ARGUMENTS,
                "pool prefix of {} bytes leaves no room for blob intent keys; the limit is {}",
                layout.poolPrefix().size(), Layout::maxPoolPrefixBytesForBlobIntents());

        report.dry_run = options.dry_run;
        const PoolMeta meta = readPoolMeta();
        report.floor_read = meta.min_reader_generation;
        if (meta.min_reader_generation >= G_BLOB_INTENTS)
        {
            requireGeneration4Pool(meta, op.backendDialect());
            report.migrated = true;
            say(fmt::format("M1: the pool is at reader generation {} with token dialect {}: it is migrated; only markers are left "
                "to remove, and servers may run meanwhile", meta.min_reader_generation, dialectWord(op.backendDialect())));
            if (options.dry_run)
                return countMarkersOfAMigratedPool();
            if (options.keep_markers)
            {
                say("M9: skipped: --keep-markers");
                return report;
            }
            removeMarkers();
            report.completed = true;
            return report;
        }

        /// A clean marker proves nothing about a pool whose history the tool cannot see, so by default every body
        /// gets an intent. Below generation 3 a marker proves nothing about the GC that ran: then always.
        bool all_bodies = !options.trust_clean_markers;
        if (meta.min_reader_generation < G_REF_CHAIN)
        {
            if (options.trust_clean_markers)
                say(fmt::format("M1: --trust-clean-markers is ignored: reader generation {} is below {}, so a marker proves "
                    "nothing; every body gets an intent", meta.min_reader_generation, G_REF_CHAIN));
            all_bodies = true;
        }
        say(all_bodies ? String("M1: every body gets an intent")
                       : String("M1: --trust-clean-markers: only a body a marker or a GC row condemns gets an intent"));

        if (options.dry_run)
            return dryRun(all_bodies, meta);

        runProbe();
        say(fmt::format("M1: pool at reader generation {}, token dialect {}", meta.min_reader_generation,
            dialectWord(op.backendDialect())));
        stepDone(1);

        for (size_t attempt = 1;; ++attempt)
        {
            const Admitted admitted = admission.waitForNoLiveMember(grace_ms, whatToDo(Window::BeforeFloor));
            report.slots_read = admitted.slots_listed;
            const SlotTokens & slots = admitted.slots;
            const GcPairs & pairs = admitted.pairs;
            stepDone(2);

            const std::optional<Object> stored_state = op.read(layout.gcStateKey(), Retry::standard());
            const std::optional<GcState> state = stored_state ? std::optional<GcState>(decodeGcState(stored_state->bytes)) : std::nullopt;
            const std::vector<InheritedRow> rows = readCondemnedRows(state, meta);
            stepDone(3);

            std::atomic<uint64_t> confirmed{0};
            std::optional<BodyCandidates> candidates;
            if (all_bodies)
                candidates.emplace(BodyCandidates{rows, &confirmed});
            const MarkerScan markers = readMarkers(candidates);
            stepDone(4);

            createIntents(rows, markers, confirmed);
            stepDone(5);

            std::optional<Etag> state_token = stored_state ? std::optional<Etag>(stored_state->etag) : std::nullopt;
            /// The run that wrote header 4 had finished M5 first.
            if (state && state->header_generation >= G_BLOB_INTENTS)
            {
                say("M6: gc/state is already at generation 4; skipped");
            }
            else
            {
                /// After M5: the raise erases the floor that forced an intent for every body. The floor is read again
                /// because an earlier attempt of this run, or another run, may have raised it already.
                if (readPoolMeta().min_reader_generation < G_REF_CHAIN)
                {
                    say(fmt::format("M6: raising the reader floor to {}; after this write a 26.6 build can no longer open this pool",
                        G_REF_CHAIN));
                    pool.raiseReaderFloorToRefChain();
                    ++report.control_objects_written;
                    say(fmt::format("M6: reader floor raised to {}", G_REF_CHAIN));
                }
                say("M6: rewriting gc/state at generation 4; after this write a GC of an older build is refused");
                state_token = rewriteGcState(stored_state, state, meta);
                if (!state_token)
                {
                    if (attempt >= kMaxRunsAfterGcStateConflict)
                        throw Exception(ErrorCodes::INVALID_STATE,
                            "gc/state changed under the migration {} times: a GC of an older build still runs; stop it and run "
                            "the tool again", attempt);
                    say("M6: gc/state changed since M3 read it, a late commit of a stopped GC; restart from M2");
                    continue;
                }
                ++report.control_objects_written;
                say("M6: gc/state rewritten at generation 4: a GC of an older build is refused from now on");
            }
            stepDone(6);

            admission.recheck(slots, pairs, state_token, whatToDo(Window::BeforeFloor));
            report.slots_reread = slots.size();
            say("M7: no mount slot, GC lease or gc/state moved");
            stepDone(7);

            say(fmt::format("M8: raising the reader floor to {} with token dialect {}; after this write an older build can no "
                "longer open this pool", G_BLOB_INTENTS, dialectWord(op.backendDialect())));
            report.floor_raised = PoolMeta::raiseToGeneration4(op, layout);
            report.migrated = true;
            say(fmt::format("M8: reader floor at {} with token dialect {}", G_BLOB_INTENTS, dialectWord(op.backendDialect())));
            /// A member that read `_pool_meta` before the raise and claimed its slot after M7 shows here.
            admission.recheck(slots, pairs, state_token, whatToDo(Window::AfterFloor));
            say("M8: the pool is migrated: servers of this build may start now; marker removal needs no downtime");
            stepDone(8);

            if (options.keep_markers)
            {
                say("M9: skipped: --keep-markers; a rerun or `cas-fsck --fix legacy-markers` removes the markers");
                return report;
            }
            removeMarkers();
            report.completed = true;
            stepDone(9);
            noteMembersAfterMarkers(slots, pairs, state_token);
            return report;
        }
    }

private:
    /// Counts what a long step did and, on the tool's clock, reports every `kProgressEveryMs` with an estimate.
    class Meter
    {
    public:
        Meter(Migration & migration_, String step_, String what_, uint64_t expected_)
            : migration(migration_), step(std::move(step_)), what(std::move(what_)), expected(expected_)
            , started_ms(migration.pool.bootMsNow()), last_ms(started_ms)
        {
        }

        void add(uint64_t n)
        {
            done += n;
            const uint64_t now = migration.pool.bootMsNow();
            if (now < last_ms + kProgressEveryMs)
                return;
            last_ms = now;
            migration.say(fmt::format("{}: {} {}{}", step, done, what, estimate(now)));
        }

        uint64_t elapsedMs() const { return migration.pool.bootMsNow() - started_ms; }
        uint64_t count() const { return done; }

    private:
        String estimate(uint64_t now) const
        {
            if (expected <= done || done == 0 || now <= started_ms)
                return "";
            const uint64_t left_ms = (expected - done) * (now - started_ms) / done;
            return fmt::format(" of about {}, about {} s left", expected, left_ms / 1000);
        }

        Migration & migration;
        const String step;
        const String what;
        const uint64_t expected;
        const uint64_t started_ms;
        uint64_t last_ms;
        uint64_t done = 0;
    };

    Pool & pool;
    const MigratePoolOptions & options;
    const std::function<void(std::string_view)> & progress;
    const Layout & layout;
    CasOperation op;
    const size_t concurrency;
    const std::unique_ptr<ThreadPool> io_pool;
    const uint64_t grace_ms;
    ExclusiveAdmission admission;
    MigratePoolReport report;

    void say(const String & line)
    {
        if (progress)
            progress(line);
    }

    void stepDone(size_t step)
    {
        if (options.stop_after_step_for_test == step)
            throw Exception(ErrorCodes::ABORTED, "cas-migrate-pool stopped after step M{} for a test", step);
    }

    /// A request of one job of a bounded run: each job has an operation of its own.
    CasOperation jobOperation() { return pool.openRequests().resume(op.generation()); }

    PoolMeta readPoolMeta()
    {
        const std::optional<Object> stored = op.read(layout.poolMetaKey(), Retry::standard());
        if (!stored)
            Pool::throwNoPoolToMigrate(pool.poolConfig());
        return decodePoolMeta(stored->bytes);
    }

    /// The gates and the battery a writable `Pool::open` runs before it writes, then what the servers need after M8.
    void runProbe()
    {
        Backend & backend = pool.openRequests().backendForCapabilityPredicates();
        if (pool.poolConfig().skip_access_check)
        {
            backend.checkSkipAccessCheckSupport();
            backend.checkConditionalWriteSingleAttemptSupport();
        }
        else
        {
            backend.checkPoolPreconditions();
            backend.checkConditionalWriteSingleAttemptSupport();
            const UInt128 probe_uid = (static_cast<UInt128>(thread_local_rng()) << 64) | thread_local_rng();
            /// The tool pins no capability, so a batch probe would only spend requests.
            runCapabilityProbe(op, layout.poolPrefix() + "/_probe/" + u128ToHex(probe_uid), /*probe_conditional_batch_delete=*/false);
            report.probes_run = 1;
        }
        /// Not skipped with `skip_access_check`: the pool cannot go back after M8, and its servers then need both.
        requireCanonicalTokens();
        runIntentPrefixProbe(op, layout, IntentPrefixRights::ReadWrite);
    }

    /// The token form the capability battery checks, read from `_pool_meta`: blob identities exist only in the
    /// canonical spelling, so a store whose tokens have none cannot run the protocol of generation 4.
    void requireCanonicalTokens()
    {
        const std::optional<Meta> meta = op.head(layout.poolMetaKey(), Retry::standard());
        if (!meta)
            Pool::throwNoPoolToMigrate(pool.poolConfig());
        if (!meta->etag.canonical())
            throw Exception(ErrorCodes::NOT_IMPLEMENTED,
                "M1: the store returns a token that cannot serve as a blob identity: {}; the pool cannot be migrated to this "
                "store", meta->etag.render());
    }

    MigratePoolReport dryRun(bool all_bodies, const PoolMeta & meta)
    {
        /// A dry run writes nothing, so it checks only the read side of the rights the real run proves.
        requireCanonicalTokens();
        runIntentPrefixProbe(op, layout, IntentPrefixRights::Read);
        say(fmt::format("dry run: the token form is canonical, and GET and LIST on {} are allowed; not checked: the "
            "conditional create and replace rights and the unconditional delete right, which the run checks at M1 before it writes",
            layout.blobIntentsPrefix()));
        const std::vector<NonTerminalMountSlot> held = probeNonTerminalMountSlots(op, layout);
        report.slots_read = admission.listSlotKeys().size();
        for (const NonTerminalMountSlot & slot : held)
            say(fmt::format("M2 (dry run): server root '{}' {}", slot.server_root_id, slot.detail));
        const std::optional<Object> stored_state = op.read(layout.gcStateKey(), Retry::standard());
        const std::vector<InheritedRow> rows
            = readCondemnedRows(stored_state ? std::optional<GcState>(decodeGcState(stored_state->bytes)) : std::nullopt, meta);
        std::optional<BodyCandidates> candidates;
        if (all_bodies)
            candidates.emplace(BodyCandidates{rows, nullptr});
        const MarkerScan markers = readMarkers(candidates);
        std::set<BlobRef> targets = markers.not_clean;
        for (const InheritedRow & row : rows)
            targets.insert(row.ref);
        say(fmt::format("dry run: {} mount slot(s) not terminal, {} bod(ies) listed, about {} blob(s) would get an intent if "
            "present: {}; nothing was written", held.size(), markers.bodies, markers.candidates + targets.size(),
            all_bodies ? "each listed body, each blob a marker names and each condemned blob" : "each condemned blob"));
        return report;
    }

    /// Holds live only in fold seals under `gc/gen/`, so a `gc/state` that names none must not hide one. An absent state
    /// beside any GC object was lost. A present state at generation 0 is GC's own record that it adopted no fold, so
    /// `gc/hb` and the janitor cursor, which carry no hold, are not checked.
    void requireNoGcHistory(const std::optional<GcState> & state)
    {
        const bool state_present = state.has_value();
        const String generation_prefix = layout.gcGenPrefix(0);
        const String generations = generation_prefix.substr(0, generation_prefix.size() - 2);
        std::vector<String> found;
        for (const ListedKey & listed : op.list(generations, /*cursor*/ "", /*limit*/ 1, Retry::standard()).keys)
            found.push_back(listed.key);
        if (!state_present)
            for (const String & key : {layout.gcHbKey(), layout.gcMaintenanceStateKey()})
                if (op.head(key, Retry::standard()))
                    found.push_back(key);
        if (found.empty())
            return;
        const bool lease_held = state_present && state->lease.owner != 0;
        String what;
        if (!state_present)
            what = fmt::format("gc/state is absent, but GC has run on this pool: `{}` exists", fmt::join(found, "`, `"));
        else if (lease_held)
            what = fmt::format("gc/state names no fold seal and GC owner {} holds its lease, but `{}` exists: an interrupted "
                "`cas-gc-rebuild` or GC round left a fold the state does not name", u128ToHex(state->lease.owner),
                fmt::join(found, "`, `"));
        else
            what = fmt::format("gc/state names no fold seal, but `{}` exists: an interrupted `cas-gc-rebuild` or GC round left "
                "a fold the state does not name", fmt::join(found, "`, `"));
        constexpr std::string_view keep_offline = "restore the pool from a consistent backup taken while its gc/state was "
            "intact. Until then keep the pool offline or serve it read-only: a writable older server with GC enabled starts "
            "folding at generation zero without the lost holds";
        /// `Dialect::Emulated` is local object storage, where the read-only disk the old rebuild needs refuses its writes.
        const String recovery = lease_held
            ? fmt::format("An older `cas-gc-rebuild` refuses this state with `another GC leader holds the lease`, because it "
                "takes a fresh identity and does not steal the lease: {}", keep_offline)
            : op.backendDialect() == Dialect::Emulated
            ? fmt::format("On local object storage `cas-gc-rebuild` cannot complete, because a read-only local store refuses "
                "its writes: {}", keep_offline)
            : fmt::format("Recover gc/state with the build that last ran GC on this pool: `{}`, with a configuration that "
                "opens the disk read-only, which `cas-gc-rebuild` requires. Then run this tool again without "
                "--trust-clean-markers", kGcRebuildCommandLine);
        throw Exception(ErrorCodes::INVALID_STATE,
            "M3: {}, and a gc/state written now would name none of the runs and holds GC left. {}", what, recovery);
    }

    /// M3: every condemned row of the runs the adopted fold seal names. The state, the seal and the runs pass the checks
    /// GC of this build applies when it adopts them, because after the floor is raised no older build can repair them.
    std::vector<InheritedRow> readCondemnedRows(const std::optional<GcState> & state, const PoolMeta & meta)
    {
        if (state && state->gc_shards != meta.gc_shards)
            throw Exception(ErrorCodes::CORRUPTED_DATA,
                "M3: gc/state names {} GC shard(s), but _pool_meta names {}; GC of this build refuses such a state. The run "
                "stopped before the floor was raised to 4", state->gc_shards, meta.gc_shards);
        if (!state || state->snap_generation == 0)
            requireNoGcHistory(state);
        std::vector<InheritedRow> rows;
        if (state && state->snap_generation != 0)
        {
            const String seal_key = layout.foldSealKey(state->snap_generation, state->snap_attempt);
            const std::optional<Object> seal_bytes = op.read(seal_key, Retry::standard());
            if (!seal_bytes)
                throw Exception(ErrorCodes::CORRUPTED_DATA, "gc/state names the fold seal `{}`, which is absent", seal_key);
            CasFoldSeal seal;
            try
            {
                seal = decodeFoldSeal(seal_bytes->bytes, layout, meta.gc_shards, state->snap_generation);
            }
            catch (Exception & e)
            {
                e.addMessage("M3: GC of this build refuses the fold seal `{}` that gc/state adopts. The run stopped before the "
                    "floor was raised to 4", seal_key);
                throw;
            }
            std::vector<std::vector<RunRef>> runs_of_shard(meta.gc_shards);
            for (const RunRef & run : seal.blob_target_runs)
                runs_of_shard[run.shard].push_back(run);
            for (uint64_t shard = 0; shard < meta.gc_shards; ++shard)
            {
                const AdoptedRunContext parent{.gc_shards = meta.gc_shards, .parent_round = state->round,
                                               .summary = seal.condemned_summary.at(shard)};
                AdoptedRunReader reader(op, runs_of_shard[shard], shard, parent);
                try
                {
                    SourceEdgeRecord rec;
                    while (reader.next(rec))
                        if (rec.marker == RunMarker::Condemned)
                            rows.push_back(InheritedRow{.ref = rec.ref, .token = rec.token, .pending = rec.delete_pending});
                }
                catch (Exception & e)
                {
                    if (e.code() != ErrorCodes::CORRUPTED_DATA)
                        throw;
                    addMessageUnlessQueryStoredCause(e, "M3: GC of this build refuses a source-edge run of the fold seal that "
                        "gc/state adopts. The run stopped before the floor was raised to 4");
                    throw;
                }
            }
        }
        size_t pending = 0;
        for (const InheritedRow & row : rows)
            pending += row.pending;
        report.condemned_rows = rows.size();
        say(fmt::format("M3: {} condemned row(s), {} pending", rows.size(), pending));
        return rows;
    }

    /// M6: `gc/state` at header 4 with every field as read, or created at header 4 when absent. Nothing on a conflict.
    std::optional<Etag> rewriteGcState(const std::optional<Object> & stored, const std::optional<GcState> & state, const PoolMeta & meta)
    {
        GcState next;
        if (state)
            next = *state;
        else
            next.gc_shards = meta.gc_shards;
        next.header_generation = G_BLOB_INTENTS;
        const String bytes = encodeGcState(next);
        WriteResult written = stored ? op.replace(layout.gcStateKey(), bytes, stored->etag, Retry::standard())
                                     : op.create(layout.gcStateKey(), bytes, Retry::standard());
        if (std::holds_alternative<Conflict>(written))
            return std::nullopt;
        const std::optional<Etag> token = orThrow(std::move(written), "CAS gc/state rewrite at generation 4");
        if (!token)
            throw Exception(ErrorCodes::INVALID_STATE, "CAS gc/state rewrite at generation 4 reported no token");
        return token;
    }

    /// What M4 needs to take each body it lists or a marker names as a candidate: M5 converts the bodies the rows name.
    /// Without `confirmed`, as in a dry run, the candidates are only counted.
    struct BodyCandidates
    {
        const std::vector<InheritedRow> & rows;
        std::atomic<uint64_t> * confirmed;
    };

    /// M4: every listed marker read by its exact key, a page at a time, `concurrency` reads in flight. With
    /// `candidates`, each body the page lists or a marker of the page names gets its intent before the next page,
    /// unless a marker or a row condemns it: a listing may omit a body, and a second listing may omit one this one saw.
    MarkerScan readMarkers(const std::optional<BodyCandidates> & candidates = std::nullopt)
    {
        MarkerScan scan;
        Meter meter(*this, "M4", "marker(s) read", 0);
        Meter converted(*this, "M4", "blob(s) converted", 0);
        std::set<BlobRef> row_refs;
        if (candidates)
            for (const InheritedRow & row : candidates->rows)
                row_refs.insert(row.ref);
        std::vector<std::pair<String, BlobRef>> batch;
        std::vector<BlobRef> bodies;
        const auto flush = [&]
        {
            std::vector<std::optional<bool>> clean(batch.size());
            runBounded(*io_pool, ThreadName::UNKNOWN, batch.size(), [&](size_t i)
            {
                CasOperation job = jobOperation();
                if (const std::optional<Object> got = job.read(batch[i].first, Retry::standard()))
                    clean[i] = markerIsClean(batch[i].first, got->bytes);
            });
            for (size_t i = 0; i < batch.size(); ++i)
            {
                if (!clean[i])
                    continue;
                ++scan.markers;
                if (!*clean[i])
                    scan.not_clean.insert(batch[i].second);
            }
            meter.add(batch.size());
            if (candidates)
            {
                for (const auto & marker : batch)
                    bodies.push_back(marker.second);
                std::sort(bodies.begin(), bodies.end());
                bodies.erase(std::unique(bodies.begin(), bodies.end()), bodies.end());
                std::erase_if(bodies, [&](const BlobRef & ref) { return row_refs.contains(ref) || scan.not_clean.contains(ref); });
                scan.candidates += bodies.size();
                if (candidates->confirmed)
                    convert(bodies, *candidates->confirmed, converted);
            }
            batch.clear();
            bodies.clear();
        };
        /// A marker key extends its body's key, so it is listed right after the body: a page flushed after a marker or
        /// before a body holds each body with its marker.
        op.forEachListedKey(layout.blobsPrefix(), [&](const ListedKey & listed)
        {
            if (Layout::hasLegacyMarkerSuffix(listed.key))
            {
                if (const auto ref = layout.parseLegacyMarkerKey(listed.key))
                    batch.emplace_back(listed.key, *ref);
                if (batch.size() + bodies.size() >= kBatchKeys)
                    flush();
            }
            else if (const auto ref = layout.parseBlobKey(listed.key))
            {
                if (batch.size() + bodies.size() >= kBatchKeys)
                    flush();
                ++scan.bodies;
                if (candidates)
                    bodies.push_back(*ref);
            }
            return true;
        }, Retry::standard());
        flush();
        scan.converted = converted.count();
        scan.elapsed_ms = meter.elapsedMs();
        report.markers_read = scan.markers;
        report.bodies_listed = scan.bodies;
        say(fmt::format("M4: {} marker(s), {} not Clean; {} bod(ies) listed{}", scan.markers, scan.not_clean.size(), scan.bodies,
            candidates && candidates->confirmed ? fmt::format("; {} blob(s) converted", scan.converted) : String()));
        return scan;
    }

    /// Only a confirmed intent counts. One more create follows an unconfirmed one, since an unanswered create is often
    /// answered by the next; an occupant with other bytes is not, and fails the run before M6.
    void createIntent(CasOperation & job, const BlobRef & ref, const CanonicalIdentity & identity, std::atomic<uint64_t> & confirmed)
    {
        IntentCreateResult result;
        try
        {
            for (size_t attempt = 0; attempt < 2 && !result.confirmed(); ++attempt)
                result = createBlobIntent(job, layout, ref, identity, Retry::standard());
        }
        catch (Exception & e)
        {
            addMessageUnlessQueryStoredCause(e, "an intent create failed; nothing was written after the intents, and a rerun "
                "passes only once the store accepts the create");
            throw;
        }
        if (!result.confirmed())
            throw Exception(ErrorCodes::INVALID_STATE,
                "the intent of blob `{}` for {} tag {} could not be confirmed ({}); nothing was written after the intents, run the "
                "tool again", layout.blobKey(ref), dialectWord(identity.dialect), identity.tag_hex, result.detail);
        ++confirmed;
    }

    /// The `HEAD` of each blob and the create of the intent of its current token, `concurrency` blobs at a time.
    /// `current`, when given, receives each blob's identity.
    void convert(const std::vector<BlobRef> & blobs, std::atomic<uint64_t> & confirmed, Meter & meter,
                 std::vector<std::optional<CanonicalIdentity>> * current = nullptr)
    {
        for (size_t begin = 0; begin < blobs.size(); begin += kBatchKeys)
        {
            const size_t n = std::min(kBatchKeys, blobs.size() - begin);
            runBounded(*io_pool, ThreadName::UNKNOWN, n, [&](size_t i)
            {
                CasOperation job = jobOperation();
                const BlobRef & ref = blobs[begin + i];
                const std::optional<Meta> head = job.head(layout.blobKey(ref), Retry::standard());
                std::optional<CanonicalIdentity> identity = head ? head->etag.canonical() : std::nullopt;
                if (identity)
                    createIntent(job, ref, *identity, confirmed);
                if (current)
                    (*current)[begin + i] = std::move(identity);
            });
            meter.add(n);
        }
    }

    /// M5: an intent for the current token of every blob a marker or a row condemns, and for the own token of every
    /// pending row whose body is absent or another incarnation. Every create is confirmed before the step returns, and
    /// the first one that is not stops the run.
    void createIntents(const std::vector<InheritedRow> & rows, const MarkerScan & markers, std::atomic<uint64_t> & confirmed)
    {
        std::set<BlobRef> targets = markers.not_clean;
        for (const InheritedRow & row : rows)
            targets.insert(row.ref);
        const std::vector<BlobRef> condemned(targets.begin(), targets.end());
        const uint64_t expected = condemned.size();
        /// M4 sent one read per marker and a `HEAD` and a create per converted body.
        const uint64_t m4_requests = markers.markers + 2 * markers.converted;
        String estimate;
        if (markers.elapsed_ms > 0 && m4_requests > 0)
            estimate = fmt::format("; at the M4 rate about {} s", 2 * expected * markers.elapsed_ms / m4_requests / 1000);
        say(fmt::format("M5: about {} blob(s), one HEAD and one create each, {} in flight{}", expected, concurrency, estimate));

        Meter meter(*this, "M5", "blob(s) converted", expected);
        std::vector<std::optional<CanonicalIdentity>> current(condemned.size());
        convert(condemned, confirmed, meter, &current);

        /// `runBounded` queues every job it is given, so these creates go in batches, as in `convert`.
        std::vector<std::pair<BlobRef, CanonicalIdentity>> own;
        const auto create_own = [&]
        {
            runBounded(*io_pool, ThreadName::UNKNOWN, own.size(), [&](size_t i)
            {
                CasOperation job = jobOperation();
                createIntent(job, own[i].first, own[i].second, confirmed);
            });
            own.clear();
        };
        for (const InheritedRow & row : rows)
        {
            if (!row.pending)
                continue;
            const std::optional<CanonicalIdentity> identity = row.token.canonical();
            const size_t at = std::lower_bound(condemned.begin(), condemned.end(), row.ref) - condemned.begin();
            if (identity && current[at] != identity)
                own.emplace_back(row.ref, *identity);
            if (own.size() >= kBatchKeys)
                create_own();
        }
        create_own();

        report.intents_confirmed = confirmed.load();
        say(fmt::format("M5: {} intent(s) confirmed for {} blob(s); until M6 an older build can still open and use this pool",
            report.intents_confirmed, markers.converted + meter.count()));
    }

    /// After the marker removal the pool is at generation 4 and an older build cannot open it, so a member that
    /// appeared since M8 is a server of this build that the operator started: listed, never an error.
    void noteMembersAfterMarkers(const SlotTokens & slots, const GcPairs & pairs, const std::optional<Etag> & state_token)
    {
        std::vector<String> seen;
        admission.forEachChangedSlot(slots, [&](const String & srid, bool gone)
        {
            seen.push_back(gone ? fmt::format("server root '{}' (its slot is gone)", srid) : fmt::format("server root '{}'", srid));
        });
        const std::optional<Object> stored_state = op.read(layout.gcStateKey(), Retry::standard());
        const bool state_moved = stored_state.has_value() != state_token.has_value()
            || (stored_state && !sameVersion(stored_state->etag, *state_token));
        if (const auto owner = admission.gcOwnerThatMoved(pairs); owner || state_moved)
            seen.push_back(owner ? fmt::format("GC lease of owner {}", u128ToHex(*owner)) : String("a change of gc/state"));
        if (seen.empty())
            return;
        say(fmt::format("M9: seen since the pool was migrated: {}; a server of this build may start after the M8 line, so this is "
            "expected; if one of them runs an older build, stop it now", fmt::join(seen, ", ")));
    }

    /// M9: every listed marker, a page at a time, through the one removal `cas-fsck --fix legacy-markers` uses too.
    void removeMarkers()
    {
        Meter meter(*this, "M9", "marker(s) processed", report.markers_read);
        std::vector<String> page;
        const auto flush = [&]
        {
            LegacyMarkerRemoval removal;
            try
            {
                removal = removeLegacyMarkers(pool, page, *io_pool);
            }
            catch (Exception & e)
            {
                addMessageUnlessQueryStoredCause(e, fmt::format("M9: {} marker(s) removed in earlier pages; the pool is migrated, and "
                    "a rerun or `cas-fsck --fix legacy-markers` removes the rest", report.legacy_markers_deleted));
                throw;
            }
            report.legacy_markers_deleted += removal.deleted;
            report.legacy_markers_changed += removal.changed;
            report.legacy_markers_absent += removal.absent;
            meter.add(removal.deleted + removal.absent + removal.changed);
            page.clear();
        };
        op.forEachListedKey(layout.blobsPrefix(), [&](const ListedKey & listed)
        {
            if (Layout::hasLegacyMarkerSuffix(listed.key))
                page.push_back(listed.key);
            if (page.size() >= kBatchKeys)
                flush();
            return true;
        }, Retry::standard());
        flush();
        say(fmt::format("M9: {} marker(s) removed, {} already gone, {} left because they changed during the removal; a rerun or "
            "`cas-fsck --fix legacy-markers` removes those", report.legacy_markers_deleted, report.legacy_markers_absent,
            report.legacy_markers_changed));
    }

    MigratePoolReport countMarkersOfAMigratedPool()
    {
        op.forEachListedKey(layout.blobsPrefix(), [&](const ListedKey & listed)
        {
            if (Layout::hasLegacyMarkerSuffix(listed.key))
                report.markers_read += layout.parseLegacyMarkerKey(listed.key).has_value();
            else
                report.bodies_listed += layout.parseBlobKey(listed.key).has_value();
            return true;
        }, Retry::standard());
        say(fmt::format("dry run: {} marker(s) would be removed; nothing was written", report.markers_read));
        return report;
    }
};

}

uint64_t migrateGraceMs(uint64_t seconds)
{
    if (seconds > kMaxMigrateGraceSeconds)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "--grace-seconds {} is above the limit of {}", seconds, kMaxMigrateGraceSeconds);
    return seconds * 1000;
}

MigratePoolReport migratePool(Pool & pool, const MigratePoolOptions & options, const std::function<void(std::string_view)> & progress)
{
    return Migration(pool, options, progress).run();
}

CasEventStatus migratePoolStatus(const MigratePoolReport & report)
{
    return report.dry_run ? CasEventStatus::Skipped : CasEventStatus::Ok;
}

MigratePoolReasonCode migratePoolReasonCode(const MigratePoolReport & report)
{
    if (report.dry_run)
        return MigratePoolReasonCode::DryRun;
    return report.completed ? MigratePoolReasonCode::None : MigratePoolReasonCode::MarkersKept;
}

std::span<const ReportField<MigratePoolReport>> migratePoolReportFields()
{
    using R = MigratePoolReport;
    static const std::vector<ReportField<R>> fields{
        {"status", ReportKind::Enum, [](const R & report) { return reportEnumCell(migratePoolStatus(report)); },
            reportEnumLabels<CasEventStatus>()},
        {"reason_code", ReportKind::Enum, [](const R & report) { return reportEnumCell(migratePoolReasonCode(report)); },
            reportEnumLabels<MigratePoolReasonCode>()},
        {"min_reader_generation", ReportKind::Count, reportCount<R, &R::floor_read>},
        {"probes_run", ReportKind::Count, reportCount<R, &R::probes_run>},
        {"slots_read", ReportKind::Count, reportCount<R, &R::slots_read>},
        {"blobs_condemned_read", ReportKind::Count, reportCount<R, &R::condemned_rows>},
        {"legacy_markers_read", ReportKind::Count, reportCount<R, &R::markers_read>},
        {"blobs_listed", ReportKind::Count, reportCount<R, &R::bodies_listed>},
        {"intents_confirmed", ReportKind::Count, reportCount<R, &R::intents_confirmed>},
        {"control_objects_written", ReportKind::Count, reportCount<R, &R::control_objects_written>},
        {"slots_reread", ReportKind::Count, reportCount<R, &R::slots_reread>},
        {"is_min_reader_generation_raised", ReportKind::Flag, reportFlag<R, &R::floor_raised>},
        {"legacy_markers_deleted", ReportKind::Count, reportCount<R, &R::legacy_markers_deleted>},
        {"legacy_markers_changed", ReportKind::Count, reportCount<R, &R::legacy_markers_changed>},
        {"legacy_markers_absent", ReportKind::Count, reportCount<R, &R::legacy_markers_absent>},
        {"is_migrated", ReportKind::Flag, reportFlag<R, &R::migrated>},
        {"is_completed", ReportKind::Flag, reportFlag<R, &R::completed>},
    };
    return fields;
}

String formatMigratePoolSummary(const MigratePoolReport & report)
{
    return formatReportKeyValues<MigratePoolReport>(migratePoolReportFields(), report);
}

}
