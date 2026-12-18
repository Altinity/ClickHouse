#include <gtest/gtest.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPartWriteTxn.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasEvent.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasServerRoot.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInMemoryBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasOwner.h>
#include <Disks/tests/cas_test_helpers.h>
#include <Interpreters/ContentAddressedLog.h>
#include <DataTypes/DataTypeLowCardinality.h>
#include <Common/typeid_cast.h>
#include <Common/Exception.h>
#include <Poco/Exception.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <utility>
#include <vector>
#include "cas_log_triples.h"
using namespace DB::Cas;
using DB::Cas::tests::idOf;
using DB::Cas::tests::u128Of;
using DB::Cas::tests::isTypedEvent;

namespace DB::ErrorCodes
{
extern const int ABORTED;
extern const int BAD_ARGUMENTS;
extern const int FILE_DOESNT_EXIST;
extern const int NETWORK_ERROR;
}

namespace DB::Cas
{
void configureMountRenewObservability(
    const String * server_root_id, const CasEventSink * event_sink, bool deferred) noexcept;
void reportMountRenewCompletion(const MountRenewResult & result) noexcept;
}

namespace
{

class RenewalEventBackend final : public InMemoryBackend
{
public:
    bool throw_before_next_write = false;
    bool throw_nonretryable_next_write = false;
    /// The write lands, and its answer is lost.
    bool throw_after_next_write = false;
    bool vanish_on_next_write = false;
    /// Runs inside the write that `vanish_on_next_write` armed, once the key is gone.
    std::function<void()> on_vanish;
    /// Runs just before an armed fault throws. The engine draws its inter-attempt backoff randomly and
    /// admits the reissue against that drawn duration, so a test that needs the ambiguity refused
    /// rather than reissued has to move the injected clock here -- from inside the attempt, the only
    /// point between admission and the resolve read a test can reach.
    std::function<void()> before_throw;

    void armResolveProbe()
    {
        std::lock_guard lock(resolve_mutex);
        observe_next_read = true;
        resolve_started = false;
    }

    bool resolveStarted()
    {
        std::lock_guard lock(resolve_mutex);
        return resolve_started;
    }

    /// A plain read/replace through the primitive surface, for fixtures that need to observe or seed
    /// state without going through the pool under test.
    std::optional<DB::Cas::Object> readForTest(const String & key)
    {
        DB::Cas::tests::OperationForTest op(*this);
        return (*op).read(key, Retry::standard());
    }

    bool replaceForTest(const String & key, const String & bytes, const Etag & expected)
    {
        DB::Cas::tests::OperationForTest op(*this);
        return std::holds_alternative<Committed>((*op).replace(key, bytes, expected, Retry::standard()));
    }

    /// The engine settles an ambiguous write by reading the key back, so the observation belongs on the
    /// READ PRIMITIVE -- the resolve read never reaches the legacy `get`.
    std::optional<Raw> read(const String & key, DB::Cas::TransportAccess & access) override
    {
        {
            std::lock_guard lock(resolve_mutex);
            if (observe_next_read)
            {
                resolve_started = true;
                observe_next_read = false;
            }
        }
        return InMemoryBackend::read(key, access);
    }

    /// The faults sit on the WRITE PRIMITIVE, and only on a CONDITIONAL write: a lease renewal is a
    /// replace, so the pool's own create-if-absent writes must not consume a one-shot fault.
    std::expected<String, RawConflict> write(
        const String & key,
        const String & bytes,
        const std::optional<String> & expected_value,
        DB::Cas::TransportAccess & access) override
    {
        if (!expected_value)
            return InMemoryBackend::write(key, bytes, expected_value, access);
        if (std::exchange(vanish_on_next_write, false))
        {
            (void)InMemoryBackend::remove(key, *expected_value, access);
            if (auto hook = std::exchange(on_vanish, nullptr))
                hook();
            return std::unexpected(RawConflict{});
        }
        if (std::exchange(throw_nonretryable_next_write, false))
            throw DB::Exception(DB::ErrorCodes::BAD_ARGUMENTS, "injected deterministic renewal rejection");
        if (std::exchange(throw_before_next_write, false))
        {
            if (before_throw)
                before_throw();
            throw Poco::TimeoutException("injected renewal timeout before commit");
        }
        if (std::exchange(throw_after_next_write, false))
        {
            (void)InMemoryBackend::write(key, bytes, expected_value, access);
            throw Poco::TimeoutException("injected renewal timeout after commit");
        }
        return InMemoryBackend::write(key, bytes, expected_value, access);
    }

private:
    std::mutex resolve_mutex;
    bool observe_next_read = false;
    bool resolve_started = false;
};

CasRequestBudget renewalEventBudget()
{
    return CasRequestBudget{
        .attempt_timeout_ms = 10,
        .lease_safety_margin_ms = 20,
        .connect_timeout_cap_ms = std::nullopt,
    };
}

/// `boot_ms` is a shared, heap-owned atomic, not a plain reference parameter: some callers mutate it
/// after the Pool exists, and the Pool can outlive this function's own call (a background publish
/// holds `shared_from_this()`), so a by-reference capture of a caller-local would dangle.
PoolPtr openRenewalEventPool(
    const std::shared_ptr<RenewalEventBackend> & backend,
    const std::shared_ptr<std::atomic<uint64_t>> & boot_ms,
    CasRequestBudget budget = renewalEventBudget(),
    String prefix = "renewal-events",
    String server_root_id = "test")
{
    /// What the request engine reserves per attempt is the BACKEND's attempt timeout, not the budget
    /// field alone; pair the two so the renewal-boundary math these tests drive matches what admits.
    backend->setAttemptTimeoutMs(budget.attempt_timeout_ms);
    return Pool::open(backend, PoolConfig{
        .pool_prefix = std::move(prefix),
        .server_root_id = std::move(server_root_id),
        .mount_lease_ttl_ms = std::chrono::milliseconds(1000),
        .cas_request_budget = budget,
        .boot_ms_fn = [boot_ms]
        {
            return boot_ms->load();
        },
    });
}

std::vector<CasEvent> watermarkRenewEvents(const std::vector<CasEvent> & events)
{
    std::vector<CasEvent> result;
    std::copy_if(events.begin(), events.end(), std::back_inserter(result), [](const CasEvent & event)
    {
        return isTypedEvent(event, CasLogEventType::MountLeaseRenew);
    });
    return result;
}

}

/// Round-B opt §6: `reason` is templated rationale (a handful of distinct strings repeated across
/// every row), unlike `object_hash`/`token` which are genuinely per-row varied -- it belongs alongside
/// the log's other LowCardinality columns (event_type/object_kind/outcome), not as a full String.
TEST(CASContentAddressedLog, ReasonColumnIsLowCardinality)
{
    const auto columns = DB::ContentAddressedLogElement::getColumnsDescription();
    const auto & reason_col = columns.get("reason");
    EXPECT_TRUE(typeid_cast<const DB::DataTypeLowCardinality *>(reason_col.type.get()))
        << "reason column must be LowCardinality(String) (Round-B opt §6)";
}
TEST(CASEvent, PoolEmitsToSink)
{
    auto b = std::make_shared<InMemoryBackend>();
    /// Heap-owned, not a plain local: declaring it before the Pool (ASan 2026-07-09) only protects
    /// against an ordinary same-thread unwind, not a detached background completion holding an extra
    /// `shared_from_this()` that can still be running on another thread after this frame returns.
    auto seen = std::make_shared<DB::Cas::tests::SharedEventLog>();
    auto s = Pool::open(b, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    s->setEventSink([seen](const CasEvent & e)
    {
        seen->push(e);
    });
    CasEvent e;
    classifyEvent(e, CasLogEventType::BlobWrite, CasEventStatus::Ok);
    e.blob_hash = "h";
    s->emitEvent(std::move(e));
    ASSERT_EQ(seen->snapshot().size(), 1u);
    EXPECT_EQ(seen->snapshot()[0].event_type, CasLogEventType::BlobWrite);
    /// null sink => no-op (no crash, no row); a fresh event, not the one already moved above.
    s->setEventSink(nullptr);
    CasEvent e2;
    classifyEvent(e2, CasLogEventType::BlobWrite, CasEventStatus::Ok);
    s->emitEvent(std::move(e2));
    EXPECT_EQ(seen->snapshot().size(), 1u);
}

TEST(CASEvent, FirstAttemptRenewalIsSilent)
{
    auto backend = std::make_shared<RenewalEventBackend>();
    auto boot_ms = std::make_shared<std::atomic<uint64_t>>(100);
    /// Heap-owned, not a plain local: the Pool can outlive this stack frame (a background publish holds
    /// `shared_from_this()`), so a by-reference capture of a local would dangle.
    auto events = std::make_shared<DB::Cas::tests::SharedEventLog>();
    auto store = openRenewalEventPool(backend, boot_ms);
    store->setEventSink([events](CasEvent event)
    {
        events->push(std::move(event));
    });

    EXPECT_NO_THROW(store->renewWatermarkOnce());
    EXPECT_TRUE(watermarkRenewEvents(events->snapshot()).empty());
}

TEST(CASEvent, WatermarkRenewEventsAreBoundedAndComplete)
{
    auto backend = std::make_shared<RenewalEventBackend>();
    auto boot_ms = std::make_shared<std::atomic<uint64_t>>(100);
    /// Heap-owned, not a plain local: the Pool can outlive this stack frame (a background publish holds
    /// `shared_from_this()`), so a by-reference capture of a local would dangle.
    auto events = std::make_shared<DB::Cas::tests::SharedEventLog>();
    auto store = openRenewalEventPool(backend, boot_ms);
    store->setEventSink([events](CasEvent event)
    {
        events->push(std::move(event));
    });

    backend->throw_before_next_write = true;
    EXPECT_NO_THROW(store->renewWatermarkOnce());

    const std::vector<CasEvent> renewals = watermarkRenewEvents(events->snapshot());
    /// ONE event per logical renewal, whatever the physical attempts cost: the engine owns its own
    /// reissues, and the terminal event carries their count rather than announcing each one.
    ASSERT_EQ(renewals.size(), 1u);
    EXPECT_EQ(renewals[0].status, CasEventStatus::Ok);
    EXPECT_EQ(renewals[0].reason, CasReasonCode::AttemptRetried);
    EXPECT_EQ(renewals[0].attempts, 2u);
    EXPECT_EQ(renewals[0].writer_epoch, store->writerEpoch());
    EXPECT_EQ(renewals[0].lease_renewal_number, 2u);
    EXPECT_TRUE(renewals[0].duration_microseconds.has_value());
    EXPECT_EQ(renewals[0].remount_number, 0u);
    EXPECT_EQ(renewals[0].old_writer_epoch, 0u);
    EXPECT_EQ(renewals[0].error_code, 0);
    EXPECT_TRUE(renewals[0].error.empty()) << renewals[0].error;
    EXPECT_LT(renewals[0].lease_write_id.size(), 32u);
    /// Both attempts sent the same body, so the event names the id the lease actually landed with --
    /// a reissue that minted a fresh id would leave the two disagreeing.
    const MountLease landed = decodeMountLease(backend->readForTest(store->layout().mountKey("test"))->bytes);
    EXPECT_EQ(renewals[0].lease_write_id, u128ToHex(landed.write_attempt_id).substr(0, 12));
}

/// An attempt that spends the lease it was admitted under must not START the resolving read. That read
/// is the only thing that can prove the ambiguous attempt landed, and issuing it past the lease-safe
/// bound would be a request made without the authority it was admitted under -- so the renewal reports
/// the deadline that refused it instead of resolving anything.
TEST(CASEvent, AnAmbiguityPastTheLeaseBoundNeverStartsTheResolvingRead)
{
    auto backend = std::make_shared<RenewalEventBackend>();
    auto boot_ms = std::make_shared<std::atomic<uint64_t>>(100);
    /// Heap-owned, not a plain local: the Pool can outlive this stack frame (a background publish holds
    /// `shared_from_this()`), so a by-reference capture of a local would dangle.
    auto events = std::make_shared<DB::Cas::tests::SharedEventLog>();
    auto store = openRenewalEventPool(
        backend, boot_ms, renewalEventBudget(), "renewal-inflight-ambiguity");
    store->setEventSink([events](CasEvent event)
    {
        events->push(std::move(event));
    });

    /// The lease was anchored at 100 with a 1000 ms TTL, so the fence expires at 1100 and holds a 20 ms
    /// safety margin. At 1081 only 19 ms remain, and admission refuses the resolve read.
    backend->before_throw = [boot_ms]
    {
        boot_ms->store(1'081);
    };
    backend->throw_before_next_write = true;
    backend->armResolveProbe();
    EXPECT_THROW(store->renewWatermarkOnce(), DB::Exception);

    EXPECT_FALSE(backend->resolveStarted())
        << "an attempt that consumed the lease must not start the resolving read";
    const std::vector<CasEvent> renewals = watermarkRenewEvents(events->snapshot());
    ASSERT_EQ(renewals.size(), 1u);
    EXPECT_EQ(renewals[0].status, CasEventStatus::Failed);
    EXPECT_EQ(renewals[0].reason, CasReasonCode::LeaseDeadlineExceeded);
    EXPECT_EQ(renewals[0].attempts, 1u);
    EXPECT_EQ(renewals[0].error_code, DB::ErrorCodes::NETWORK_ERROR);
    EXPECT_NE(renewals[0].error.find("did not retain the lease"), String::npos) << renewals[0].error;
}

/// Ten renewals nested through each other's first write attempt, against an eight-slot observation stack.
/// The two calls beyond the stack get no rich event -- and must still report their own physical attempt
/// count, which rides the write result rather than the suppressed observation.
TEST(CASEvent, DeepReentrancyPreservesDeterministicPhysicalAttemptTruth)
{
    constexpr size_t depth = 10;
    constexpr size_t observation_stack_capacity = 8;
    std::array<std::shared_ptr<RenewalEventBackend>, depth> backends;
    std::array<std::unique_ptr<Layout>, depth> layouts;
    std::array<std::unique_ptr<CasRequests>, depth> planes;
    std::array<std::unique_ptr<MountLeaseRenewer>, depth> renewers;
    std::array<String, depth> server_root_ids;
    std::array<CasEventSink, depth> sinks;
    std::array<uint32_t, depth> renew_events{};
    uint64_t wall_ms = 100;
    uint64_t boot_ms = 100;
    std::optional<MountRenewResult> deepest_result;
    std::function<MountRenewResult(size_t)> renew_at;

    renew_at = [&](size_t index)
    {
        configureMountRenewObservability(&server_root_ids[index], &sinks[index], /*deferred=*/false);
        MountRenewOperationEnvironment environment;
        environment.requests.on_write_attempt = [&, index](uint32_t attempts_sent)
        {
            if (attempts_sent != 1 || index + 1 >= depth)
                return;
            MountRenewResult child_result = renew_at(index + 1);
            if (index + 2 == depth)
                deepest_result = std::move(child_result);
        };
        MountRenewResult result = renewers[index]->renew(environment);
        reportMountRenewCompletion(result);
        return result;
    };

    for (size_t index = 0; index < depth; ++index)
    {
        backends[index] = std::make_shared<RenewalEventBackend>();
        layouts[index] = std::make_unique<Layout>(fmt::format("deep-renewal-{}", index));
        server_root_ids[index] = fmt::format("deep-{}", index);
        sinks[index] = [&, index](CasEvent event)
        {
            if (isTypedEvent(event, CasLogEventType::MountLeaseRenew))
                ++renew_events[index];
        };
        /// One open-fence plane per renewer, on the same injected clock the renewer anchors its lease
        /// against, and with a sleep that advances it: the deepest renewal reissues, and no unit test
        /// may serve the engine's jittered backoff for real.
        planes[index] = std::make_unique<CasRequests>(
            backends[index], Fence::open(), [&] { return boot_ms; }, [&](uint64_t ms) { boot_ms += ms; }, nullptr, DB::Cas::kDefaultRequestWindowMs);
        renewers[index] = std::make_unique<MountLeaseRenewer>(
            *planes[index],
            *planes[index],
            *layouts[index],
            server_root_ids[index],
            UInt128(index + 1),
            7, /*last_unclean_epoch=*/0,
            std::chrono::milliseconds(1000),
            [&] { return wall_ms; },
            [] { return uint64_t{0}; },
            sinks[index],
            std::chrono::milliseconds(0),
            [&] { return boot_ms; });
        renewers[index]->start();

        if (index + 1 < depth)
        {
            const String key = layouts[index]->mountKey(server_root_ids[index]);
            auto observed = backends[index]->readForTest(key);
            ASSERT_TRUE(observed.has_value());
            MountLease foreign = decodeMountLease(observed->bytes);
            foreign.server_uuid = UInt128(100 + index);
            ASSERT_TRUE(backends[index]->replaceForTest(key, encodeMountLease(foreign), observed->etag));
        }
    }
    /// The deepest slot is the only one nobody took, so its renewal can recover: the attempt is lost
    /// before its answer, the resolve read finds the precondition intact, and the reissue commits.
    backends.back()->throw_before_next_write = true;

    const MountRenewResult outer_result = renew_at(0);
    EXPECT_EQ(outer_result.outcome, MountRenewOutcome::Terminal);
    ASSERT_TRUE(deepest_result.has_value());
    EXPECT_EQ(deepest_result->outcome, MountRenewOutcome::Committed);
    EXPECT_EQ(deepest_result->attempts_sent, 2u)
        << "nesting beyond the rich-event stack must not erase physical attempt truth";

    for (size_t index = 0; index < depth; ++index)
        EXPECT_EQ(renew_events[index], index < observation_stack_capacity ? 1u : 0u)
            << "renewal " << index << " is " << (index < observation_stack_capacity ? "on" : "beyond")
            << " the observation stack";
}

namespace
{

/// One started renewer on its own open-fence plane and injected clocks; `renew` reports through the
/// observation stack the way the mount runtime does.
struct DirectRenewal
{
    uint64_t request_window_ms;
    std::shared_ptr<RenewalEventBackend> backend = std::make_shared<RenewalEventBackend>();
    Layout layout{"direct-renewal"};
    String srid = "direct";
    uint64_t wall_ms = 100;
    uint64_t boot_ms = 100;
    std::vector<CasEvent> events;
    CasEventSink sink = [this](CasEvent event) { events.push_back(std::move(event)); };
    CasRequests plane{backend, Fence::open(), [this] { return boot_ms; }, [this](uint64_t ms) { boot_ms += ms; }, nullptr,
                      request_window_ms};
    MountLeaseRenewer renewer{plane, plane, layout, srid, UInt128(1), /*writer_epoch_=*/7, /*last_unclean_epoch_=*/0,
                              std::chrono::milliseconds(1000), [this] { return wall_ms; }, [] { return uint64_t{0}; }, sink,
                              std::chrono::milliseconds(0), [this] { return boot_ms; }};

    explicit DirectRenewal(uint64_t request_window_ms_ = DB::Cas::kDefaultRequestWindowMs) : request_window_ms(request_window_ms_)
    {
        renewer.start();
        events.clear();
    }

    MountRenewResult renew(const MountRenewOperationEnvironment & environment = {})
    {
        configureMountRenewObservability(&srid, &sink, /*deferred=*/false);
        MountRenewResult result = renewer.renew(environment);
        reportMountRenewCompletion(result);
        return result;
    }

    /// Replaces the slot body out of band.
    void rewriteSlot(const std::function<void(MountLease &)> & change)
    {
        const String key = layout.mountKey(srid);
        const auto current = backend->readForTest(key);
        ASSERT_TRUE(current.has_value());
        MountLease body = decodeMountLease(current->bytes);
        change(body);
        ASSERT_TRUE(backend->replaceForTest(key, encodeMountLease(body), current->etag));
    }

    CasEvent onlyRow() const
    {
        const std::vector<CasEvent> renewals = watermarkRenewEvents(events);
        if (renewals.size() != 1)
            throw std::runtime_error(fmt::format("expected one renewal row, got {}", renewals.size()));
        return renewals[0];
    }
};

}

/// The renewal endings the other tests here do not reach, each with its own reason code.
TEST(CASEvent, RenewalEndingsWriteTheirTypedRows)
{
    {
        SCOPED_TRACE("our pair advanced under us");
        DirectRenewal renewal;
        renewal.rewriteSlot([](MountLease & body) { body.seq += 5; });
        EXPECT_EQ(renewal.renew().outcome, MountRenewOutcome::Terminal);
        const CasEvent row = renewal.onlyRow();
        EXPECT_EQ(row.status, CasEventStatus::Conflict);
        EXPECT_EQ(row.reason, CasReasonCode::SlotStateUncertain);
        EXPECT_EQ(row.old_writer_epoch, 7u);
        EXPECT_EQ(row.error_code, DB::ErrorCodes::ABORTED);
        EXPECT_EQ(row.attempts, 1u);
    }
    {
        SCOPED_TRACE("a newer epoch of ours holds the slot");
        DirectRenewal renewal;
        renewal.rewriteSlot([](MountLease & body) { body.writer_epoch = 10; });
        EXPECT_EQ(renewal.renew().outcome, MountRenewOutcome::Terminal);
        const CasEvent row = renewal.onlyRow();
        EXPECT_EQ(row.status, CasEventStatus::Conflict);
        EXPECT_EQ(row.reason, CasReasonCode::HolderEpochNewer);
        EXPECT_EQ(row.writer_epoch, 7u);
        EXPECT_EQ(row.old_writer_epoch, 10u);
        EXPECT_EQ(row.error_code, DB::ErrorCodes::ABORTED);
    }
    {
        SCOPED_TRACE("the fence was lost before the renewal");
        DirectRenewal renewal;
        MountRenewOperationEnvironment environment;
        environment.live = [] { return false; };
        EXPECT_EQ(renewal.renew(environment).outcome, MountRenewOutcome::Terminal);
        const CasEvent row = renewal.onlyRow();
        EXPECT_EQ(row.status, CasEventStatus::Failed);
        EXPECT_EQ(row.reason, CasReasonCode::FenceLost);
        EXPECT_EQ(row.attempts, 0u);
        EXPECT_EQ(row.error_code, DB::ErrorCodes::NETWORK_ERROR);
    }
    {
        SCOPED_TRACE("the server stops after an unclear attempt");
        DirectRenewal renewal;
        bool stopping = false;
        renewal.backend->before_throw = [&stopping] { stopping = true; };
        renewal.backend->throw_before_next_write = true;
        MountRenewOperationEnvironment environment;
        environment.live = [&stopping] { return !stopping; };
        environment.cancelled = [&stopping] { return stopping; };
        EXPECT_EQ(renewal.renew(environment).outcome, MountRenewOutcome::Terminal);
        const CasEvent row = renewal.onlyRow();
        EXPECT_EQ(row.status, CasEventStatus::Failed);
        EXPECT_EQ(row.reason, CasReasonCode::ServerStopping);
        EXPECT_EQ(row.attempts, 1u);
        EXPECT_EQ(row.error_code, DB::ErrorCodes::NETWORK_ERROR);
    }
    {
        SCOPED_TRACE("the request window ends before the lease");
        DirectRenewal renewal(/*request_window_ms=*/200);
        renewal.backend->before_throw = [&renewal] { renewal.boot_ms += 300; };
        renewal.backend->throw_before_next_write = true;
        EXPECT_EQ(renewal.renew().outcome, MountRenewOutcome::Terminal);
        const CasEvent row = renewal.onlyRow();
        EXPECT_EQ(row.status, CasEventStatus::Failed);
        EXPECT_EQ(row.reason, CasReasonCode::RequestDeadlineExceeded);
        EXPECT_EQ(row.attempts, 1u);
        EXPECT_EQ(row.error_code, DB::ErrorCodes::NETWORK_ERROR);
    }
    {
        SCOPED_TRACE("an owner stops the renewal after an unclear attempt");
        DirectRenewal renewal;
        auto stopped = std::make_shared<bool>(false);
        renewal.backend->before_throw = [stopped] { *stopped = true; };
        renewal.backend->throw_before_next_write = true;
        const auto scope = DB::Cas::OwnerScope::background([stopped]
        {
            if (*stopped)
                throw DB::Exception(DB::ErrorCodes::NETWORK_ERROR, "injected owner stop");
        });
        EXPECT_EQ(renewal.renew().outcome, MountRenewOutcome::Terminal);
        const CasEvent row = renewal.onlyRow();
        EXPECT_EQ(row.status, CasEventStatus::Failed);
        EXPECT_EQ(row.reason, CasReasonCode::OutcomeUnresolved);
        EXPECT_EQ(row.attempts, 1u);
        EXPECT_EQ(row.error_code, DB::ErrorCodes::NETWORK_ERROR);
    }
    {
        SCOPED_TRACE("the answer was lost and a read proved the commit");
        DirectRenewal renewal;
        renewal.backend->throw_after_next_write = true;
        EXPECT_EQ(renewal.renew().outcome, MountRenewOutcome::Committed);
        const CasEvent row = renewal.onlyRow();
        EXPECT_EQ(row.status, CasEventStatus::Ok);
        EXPECT_EQ(row.reason, CasReasonCode::OutcomeReadBack);
        EXPECT_EQ(row.attempts, 1u);
        EXPECT_EQ(row.lease_renewal_number, 2u);
        EXPECT_EQ(row.error_code, 0);
    }
}

TEST(CASEvent, WatermarkRenewSinkFailureCannotChangeOutcome)
{
    auto backend = std::make_shared<RenewalEventBackend>();
    auto boot_ms = std::make_shared<std::atomic<uint64_t>>(100);
    auto store = openRenewalEventPool(backend, boot_ms);
    const String mount_key = store->layout().mountKey("test");
    const uint64_t seq_before = decodeMountLease(backend->readForTest(mount_key)->bytes).seq;
    store->setEventSink([](const CasEvent & event)
    {
        if (isTypedEvent(event, CasLogEventType::MountLeaseRenew))
            throw DB::Exception(DB::ErrorCodes::NETWORK_ERROR, "injected renewal event sink failure");
    });

    backend->throw_before_next_write = true;
    EXPECT_NO_THROW(store->renewWatermarkOnce());
    EXPECT_EQ(decodeMountLease(backend->readForTest(mount_key)->bytes).seq, seq_before + 1);
    EXPECT_TRUE(store->mayMutate());
}

/// The two terminal endings a renewal reaches without ever settling its write: the store refusing it
/// outright, and the lease refusing to admit it. There is no attempt-count ending -- the engine bounds a
/// write by time, never by a number of tries -- and the deadline ending that DOES send an attempt first
/// is `AnAmbiguityPastTheLeaseBoundNeverStartsTheResolvingRead`.
TEST(CASEvent, TerminalRenewalDetailsPreservePhysicalTruthAndClassification)
{
    const auto one_failed_event = [](const std::vector<CasEvent> & events) -> std::optional<CasEvent>
    {
        const std::vector<CasEvent> renewals = watermarkRenewEvents(events);
        const auto failed = std::find_if(renewals.begin(), renewals.end(), [](const CasEvent & event)
        {
            return event.status != CasEventStatus::Ok;
        });
        if (failed == renewals.end())
            return std::nullopt;
        return *failed;
    };

    {
        auto backend = std::make_shared<RenewalEventBackend>();
        auto boot_ms = std::make_shared<std::atomic<uint64_t>>(100);
        /// Heap-owned, not a plain local: the Pool can outlive this stack frame (a background publish
        /// holds `shared_from_this()`), so a by-reference capture of a local would dangle.
        auto events = std::make_shared<DB::Cas::tests::SharedEventLog>();
        auto store = openRenewalEventPool(backend, boot_ms, renewalEventBudget(), "renewal-deterministic-details");
        store->setEventSink([events](CasEvent event)
        {
            events->push(std::move(event));
        });
        backend->throw_nonretryable_next_write = true;

        EXPECT_THROW(store->renewWatermarkOnce(), DB::Exception);
        const std::optional<CasEvent> failed = one_failed_event(events->snapshot());
        ASSERT_TRUE(failed.has_value()) << "the store's refusal must reach the event log";
        /// A deterministic failure reaches the renewer as the exception the engine refuses to reissue,
        /// and an exception carries no attempt count -- so the classification is all this ending states.
        EXPECT_EQ(failed->status, CasEventStatus::Failed);
        EXPECT_EQ(failed->reason, CasReasonCode::ErrorPermanent);
        EXPECT_EQ(failed->error_code, DB::ErrorCodes::BAD_ARGUMENTS) << failed->error;
    }

    {
        auto backend = std::make_shared<RenewalEventBackend>();
        auto boot_ms = std::make_shared<std::atomic<uint64_t>>(100);
        /// Heap-owned, not a plain local: the Pool can outlive this stack frame (a background publish
        /// holds `shared_from_this()`), so a by-reference capture of a local would dangle.
        auto events = std::make_shared<DB::Cas::tests::SharedEventLog>();
        auto store = openRenewalEventPool(backend, boot_ms, renewalEventBudget(), "renewal-deadline-details");
        store->setEventSink([events](CasEvent event)
        {
            events->push(std::move(event));
        });
        /// The lease was anchored at 100 with a 1000 ms TTL and holds a 20 ms safety margin, so 1090
        /// leaves 10 ms of it and admission refuses the renewal before its first attempt.
        boot_ms->store(1090);

        EXPECT_THROW(store->renewWatermarkOnce(), DB::Exception);
        const std::optional<CasEvent> failed = one_failed_event(events->snapshot());
        ASSERT_TRUE(failed.has_value()) << "the refused admission must reach the event log";
        EXPECT_EQ(failed->status, CasEventStatus::Failed);
        EXPECT_EQ(failed->reason, CasReasonCode::LeaseDeadlineExceeded);
        EXPECT_EQ(failed->attempts, 0u);
    }
}

TEST(CASEvent, ReentrantRenewalSinkPreservesOuterObservationIdentity)
{
    auto backend = std::make_shared<RenewalEventBackend>();
    auto boot_ms = std::make_shared<std::atomic<uint64_t>>(100);
    /// Heap-owned, not a plain local: the Pool can outlive this stack frame (a background publish holds
    /// `shared_from_this()`), so a by-reference capture of a local would dangle.
    auto events = std::make_shared<DB::Cas::tests::SharedEventLog>();
    PoolPtr store = openRenewalEventPool(backend, boot_ms, renewalEventBudget(), "renewal-reentrant-sink");
    auto reentered = std::make_shared<std::atomic<bool>>(false);
    /// `store` is captured as a raw pointer (`store.get()`), not by reference and not by `shared_ptr`: a
    /// `shared_ptr` capture here would make the Pool's own `event_sink` hold a permanent reference to
    /// its owning Pool, a cycle that leaks it; a by-reference capture of the local `store` would dangle
    /// once this frame returns. Validity is the same invariant every self-referencing hook in the
    /// production code relies on (e.g. `CasPool.cpp`'s `[s = store.get()]`): the hook can only run while
    /// some other `shared_ptr` keeps the Pool alive.
    Pool * const store_ptr = store.get();
    store->setEventSink([events, reentered, store_ptr](CasEvent event)
    {
        if (!isTypedEvent(event, CasLogEventType::MountLeaseRenew))
            return;
        events->push(event);
        if (event.status == CasEventStatus::Ok && !reentered->exchange(true))
            store_ptr->renewWatermarkOnce();
    });

    backend->throw_before_next_write = true;
    EXPECT_NO_THROW(store->renewWatermarkOnce());

    ASSERT_TRUE(reentered->load());
    /// The nested renewal commits on its first attempt, which is silent, so the outer recovery is the
    /// only event -- and it still names the outer renewal's own seq while the durable lease has already
    /// moved past it. An observation the nested call reused would report seq 3 here.
    const std::vector<CasEvent> observed_events = events->snapshot();
    ASSERT_EQ(observed_events.size(), 1u);
    EXPECT_EQ(observed_events[0].reason, CasReasonCode::AttemptRetried);
    EXPECT_EQ(observed_events[0].attempts, 2u);
    EXPECT_EQ(observed_events[0].lease_renewal_number, 2u);
    EXPECT_EQ(decodeMountLease(backend->readForTest(store->layout().mountKey("test"))->bytes).seq, 3u)
        << "the nested first-attempt success must run without replacing the outer observation";
}

TEST(CASEvent, PreCompletionConflictReentrancyPreservesOuterTerminalObservation)
{
    auto inner_backend = std::make_shared<RenewalEventBackend>();
    auto inner_boot_ms = std::make_shared<std::atomic<uint64_t>>(100);
    auto inner = openRenewalEventPool(
        inner_backend, inner_boot_ms, renewalEventBudget(), "renewal-reentrant-inner", "inner");

    auto outer_backend = std::make_shared<RenewalEventBackend>();
    auto outer_boot_ms = std::make_shared<std::atomic<uint64_t>>(100);
    auto outer = openRenewalEventPool(
        outer_backend, outer_boot_ms, renewalEventBudget(), "renewal-reentrant-outer", "outer");
    /// Heap-owned, not plain locals: `outer`'s `event_sink` mutates them, and the Pool can outlive this
    /// stack frame (a background publish holds `shared_from_this()`), so a by-reference capture of a
    /// local would dangle. `inner` (a DIFFERENT Pool from `outer`) is captured by value -- a `shared_ptr`
    /// copy here is not a self-reference cycle, unlike capturing `outer` into its own sink would be.
    auto outer_events = std::make_shared<DB::Cas::tests::SharedEventLog>();
    auto reentered = std::make_shared<std::atomic<bool>>(false);
    outer->setEventSink([outer_events](CasEvent event)
    {
        outer_events->push(std::move(event));
    });
    /// The inner renewal runs inside the outer renewal's write, before the outer one has decided.
    outer_backend->on_vanish = [reentered, inner]
    {
        reentered->store(true);
        inner->renewWatermarkOnce();
    };

    /// The inner renewal loses its first attempt's answer and recovers on a reissue, so it has its own
    /// identity and its own classification to report. Both must stay off the outer observation.
    inner_backend->throw_before_next_write = true;
    outer_backend->vanish_on_next_write = true;
    EXPECT_THROW(outer->renewWatermarkOnce(), DB::Exception);

    ASSERT_TRUE(reentered->load());
    const std::vector<CasEvent> renewals = watermarkRenewEvents(outer_events->snapshot());
    ASSERT_EQ(renewals.size(), 1u);
    EXPECT_EQ(renewals[0].status, CasEventStatus::Conflict);
    EXPECT_EQ(renewals[0].reason, CasReasonCode::ObjectAbsent);
    EXPECT_EQ(renewals[0].writer_epoch, outer->writerEpoch());
    EXPECT_EQ(renewals[0].attempts, 1u);
    EXPECT_EQ(renewals[0].old_writer_epoch, 0u);
    EXPECT_EQ(renewals[0].error_code, DB::ErrorCodes::FILE_DOESNT_EXIST) << renewals[0].error;
    EXPECT_NE(renewals[0].error.find("vanished while renewing"), String::npos) << renewals[0].error;
}

/// Round-B opt §6: `emitEvent` takes the event BY VALUE (moved-through, not `const &`), so a
/// caller's local is genuinely moved-from -- not merely copied via a const reference -- by the time
/// the sink runs. Mirrors `makeCasEventSink`'s own move-out-of-the-by-value-event idiom (a small test
/// double stands in for the `ContentAddressedLogElement` it would normally build).
TEST(CASEvent, EmitEventMovesSourceIntoSink)
{
    auto b = std::make_shared<InMemoryBackend>();
    /// Heap-owned, mutex-guarded, not plain locals: the Pool can outlive this stack frame (a background
    /// publish holds `shared_from_this()`), so a by-reference capture of a local would dangle, and a
    /// background emit could race the foreground read below.
    struct Captured
    {
        std::mutex mutex;
        String blob_hash;
    };
    auto captured = std::make_shared<Captured>();
    auto s = Pool::open(b, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    s->setEventSink([captured](CasEvent ev)
    {
        std::lock_guard lock(captured->mutex);
        captured->blob_hash = std::move(ev.blob_hash);
    });
    CasEvent e;
    classifyEvent(e, CasLogEventType::BlobWrite, CasEventStatus::Ok);
    e.blob_hash = "sentinel-hash";
    s->emitEvent(std::move(e));
    {
        std::lock_guard lock(captured->mutex);
        EXPECT_EQ(captured->blob_hash, "sentinel-hash");
    }
    /// the source event must be MOVED-FROM after emit, not merely aliased/copied through -- reading
    /// `e` here is the whole point of the test, not an oversight.
    EXPECT_TRUE(e.blob_hash.empty()); // NOLINT(bugprone-use-after-move, hicpp-invalid-access-moved)
}

namespace
{

/// A single-blob part: upload one blob, stage a one-entry manifest naming it, precommit + promote the
/// ref. Returns the blob's object_hash (lowercase hex) so the test can filter the captured rows by it.
String publishOneBlobPart(const PoolPtr & s, const String & ns, const String & ref, const String & payload)
{
    const RootNamespace nsr{ns};
    PartWriteInfo info;
    info.intended_ref = ns + "/" + ref;
    auto build = s->beginPartWrite(info);
    ManifestEntry e;
    e.path = "data.bin";
    e.placement = EntryPlacement::Blob;
    e.ref = DB::Cas::BlobRef{DB::Cas::BlobHashAlgo::CityHash128, DB::Cas::BlobDigest::fromU128(u128Of(payload))};

    e.blob_size = payload.size();
    const ManifestId id = build->stageManifest({e});
    build->precommitAdd(nsr, ref, id);
    build->putBlob(idOf(payload), BlobSource::fromString(payload));
    build->promote(nsr, ref, build->buildId(), id);
    /// Phase 3 (mixed-algo pools): every blob-content-hash event render is `blobIdOf(ref)`
    /// ("<algoName>:<hex>"), never a bare hex -- the prime directive that a digest never appears
    /// without its algo.
    return DB::Cas::blobIdOf(e.ref);
}

/// Whether the CURRENT retired list (any gc-shard) still holds an entry (ack-floor pipeline in flight).
bool anyRetiredPending(const PoolPtr & s)
{
    /// Condemned state rides the adopted fold seal's RunMarker::Condemned rows, not a
    /// separate retired list — reconstruct the in-flight set from the seal.
    return DB::Cas::tests::anyCondemnedInSeal(*s->poolBackendPtr(), s->layout());
}

/// Drive regular GC to a fixpoint over the ACK-FLOOR round (renew the store's mount ack after each round;
/// stay alive while any work counter is nonzero OR an in-flight retired entry remains).
void runGcToFixpoint(const PoolPtr & s, Gc & gc, size_t max_rounds = 64)
{
    for (size_t r = 0; r < max_rounds; ++r)
    {
        const RoundReport rep = DB::Cas::tests::runRegularRoundReclaiming(gc);
        if (!rep.acquired_lease)
            continue;
        s->renewWatermarkOnce();
        const bool no_work = rep.candidates == 0 && rep.deleted == 0 && rep.absent == 0
            && rep.replaced == 0 && rep.spared == 0;
        if (no_work && !anyRetiredPending(s))
            break;
    }
}

}

/// B170 Task 4 acceptance: drive a full publish -> drop -> GC-to-delete lifecycle through a capturing
/// sink and assert (a) the taxonomy of events is emitted, (b) EVERY event carries a non-empty reason,
/// (c) the deleted blob's rows reconstruct its activate/release/condemn/delete chain in order.
TEST(CASEvent, LifecycleReconstructionFromRows)
{
    auto b = std::make_shared<InMemoryBackend>();
    /// Heap-owned, not a plain local: the Pool's background retired-view syncer can emit (e.g. a
    /// view-advance event) right up to the Pool's destructor, and a background publish can hold an
    /// extra `shared_from_this()` past this frame's return regardless of declaration order relative to
    /// the Pool (found by ASan 2026-07-09; the production sink captures the Context shared_ptr by value
    /// and is immune) -- a by-reference capture of a local would dangle.
    auto events = std::make_shared<DB::Cas::tests::SharedEventLog>();
    auto s = Pool::open(b, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});

    s->setEventSink([events](const CasEvent & e)
    {
        events->push(e);
    });

    const RootNamespace ns{"srv1/tbl"};
    const String ref = "all_0_0_0";
    const String payload = "the-doomed-blob-payload";

    /// publish -> the blob's whole closure is born and a ref names it.
    const String blob_hash = publishOneBlobPart(s, ns.string(), ref, payload);

    /// drop the ref and advance the watermark so the now-unreferenced closure is collectable.
    s->dropRef(ns, ref);
    s->renewWatermarkOnce();

    /// GC reclaims the tree and the blob to a fixpoint.
    Gc gc(s, u128Of("gc-event-log"));
    runGcToFixpoint(s, gc);

    /// The blob must actually be gone (the delete fired).
    {
        DB::Cas::tests::OperationForTest blob_op(b);
        ASSERT_FALSE((*blob_op).head(s->layout().blobKey(BlobRef{BlobHashAlgo::CityHash128, BlobDigest::fromU128(u128Of(payload))}), Retry::standard()).has_value())
            << "GC must have deleted the now-unreferenced blob";
    }

    /// (a) the expected taxonomy was emitted across the lifecycle (manifest model: no standalone trees).
    const std::vector<CasEvent> observed_events = events->snapshot();
    EXPECT_FALSE(events->typed(CasLogEventType::BlobWrite).empty());
    const auto drops = events->typed(CasLogEventType::RefDrop);
    ASSERT_EQ(drops.size(), 1u);
    EXPECT_EQ(drops[0].status, CasEventStatus::Ok);
    EXPECT_EQ(drops[0].reason, CasReasonCode::None);
    EXPECT_EQ(drops[0].namespace_, ns.string());
    EXPECT_EQ(drops[0].ref_name, ref);
    EXPECT_FALSE(drops[0].manifest_id.empty());
    EXPECT_EQ(drops[0].attempts, std::optional<UInt64>(1));
    EXPECT_TRUE(parseRefTxnId(drops[0].ref_log_id).has_value()) << drops[0].ref_log_id;

    /// (b) completeness mandate: every emitted event is a known triple, which the documentation explains.
    for (const auto & e : observed_events)
    {
        EXPECT_TRUE(DB::Cas::tests::isKnownCasLogTriple(e.event_type, e.status, e.reason))
            << "event " << static_cast<int>(e.event_type) << " is not a known triple";
    }

    /// (c) lifecycle reconstruction: the dropped manifest's activate and release rows name the blob, and the
    /// blob's own rows, in time order, are its condemnation and then its delete.
    const auto names_blob = [&](const CasEvent & e)
    {
        return std::ranges::any_of(e.files, [&](const CasLogFile & file) { return file.blob_hash == blob_hash; });
    };
    std::vector<CasLogEventType> chain;
    for (const auto & e : observed_events)
    {
        if (e.status != CasEventStatus::Ok)
            continue;
        const bool manifest_row = (e.event_type == CasLogEventType::ManifestActivate || e.event_type == CasLogEventType::ManifestRelease)
            && e.manifest_id == drops[0].manifest_id && names_blob(e);
        const bool blob_row = (e.event_type == CasLogEventType::BlobCondemn || e.event_type == CasLogEventType::BlobDelete)
            && e.blob_hash == blob_hash;
        if (manifest_row || blob_row)
            chain.push_back(e.event_type);
    }
    EXPECT_EQ(chain, (std::vector<CasLogEventType>{
        CasLogEventType::ManifestActivate, CasLogEventType::ManifestRelease, CasLogEventType::BlobCondemn, CasLogEventType::BlobDelete}))
        << "the blob " << blob_hash << " must be activated, released, condemned and deleted, once each and in that order";
}

namespace
{

/// A sink whose destination log can be switched on and off, the way `cas_log` is absent until the
/// system logs are initialized. `delivered` counts events that reached the sink.
struct SwitchableSink
{
    std::shared_ptr<std::atomic<bool>> enabled = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<size_t>> delivered = std::make_shared<std::atomic<size_t>>(0);
    std::shared_ptr<DB::Cas::tests::SharedEventLog> seen = std::make_shared<DB::Cas::tests::SharedEventLog>();

    CasEventSink make() const
    {
        return CasEventSink(
            [counter = delivered, log = seen](CasEvent event)
            {
                ++*counter;
                log->push(std::move(event));
            },
            [flag = enabled] { return flag->load(); });
    }
};

}

TEST(CASEventSink, IsTruthyOnlyWhileInstalledAndEnabled)
{
    EXPECT_FALSE(static_cast<bool>(CasEventSink{}));
    EXPECT_FALSE(CasEventSink{}.installed());

    const SwitchableSink sink;
    const CasEventSink built = sink.make();
    EXPECT_TRUE(built.installed());
    EXPECT_FALSE(static_cast<bool>(built));
    *sink.enabled = true;
    EXPECT_TRUE(static_cast<bool>(built));

    /// A plain callable has no switch: it is enabled whenever it is installed.
    EXPECT_TRUE(static_cast<bool>(CasEventSink([](CasEvent) {})));
}

TEST(CASEvent, DisabledLogDeliversNothingOnPartWriteGcOrMountAndEnablingLaterDelivers)
{
    auto b = std::make_shared<InMemoryBackend>();
    const SwitchableSink sink;
    auto s = Pool::open(b, PoolConfig{.pool_prefix = "p", .server_root_id = "test", .event_sink = sink.make()});

    /// The sink is installed but its log is not enabled. Only the standalone `EventEmitter` call below observes
    /// event construction; the part, GC and mount paths are checked by delivery count only.
    EXPECT_FALSE(s->hasEventSink());
    EXPECT_FALSE(static_cast<bool>(s->mountEventSink()));
    EventEmitter(*s).emit([](CasEvent &) { FAIL() << "an event was built while the log is disabled"; });

    const RootNamespace ns{"srv1/tbl"};
    publishOneBlobPart(s, ns.string(), "all_0_0_0", "disabled-log-payload");
    s->dropRef(ns, "all_0_0_0");
    s->renewWatermarkOnce();
    Gc gc(s, u128Of("gc-disabled-log"));
    runGcToFixpoint(s, gc);
    EXPECT_EQ(sink.delivered->load(), 0u) << "events reached a sink whose log is disabled, first: "
        << (sink.seen->snapshot().empty() ? 0 : static_cast<int>(sink.seen->snapshot().front().event_type));

    /// The log appears after the pool was opened: the same pool starts delivering.
    *sink.enabled = true;
    EXPECT_TRUE(s->hasEventSink());
    EXPECT_TRUE(static_cast<bool>(s->mountEventSink()));
    publishOneBlobPart(s, ns.string(), "all_1_1_0", "enabled-log-payload");
    EXPECT_GT(sink.delivered->load(), 0u);
}

TEST(CASEvent, MountClaimDeliversNothingWhileTheLogIsDisabled)
{
    auto b = std::make_shared<InMemoryBackend>();
    const SwitchableSink sink;
    const Layout l("p");
    DB::Cas::tests::OperationForTest op(b);
    const ObserveRefCatalog empty_catalog = [] { return RefCatalog{}; };
    claimOwnerOrThrow(*op, l, "r", UInt128(1), empty_catalog);
    ASSERT_EQ(claimMount(*op, l, "r", UInt128(1), /*our_epoch=*/1, /*now_ms=*/1000, /*ttl_ms=*/30000,
                  /*proven_dead_incarnation=*/{}, sink.make()).kind,
              MountClaimResult::Claimed);
    EXPECT_EQ(sink.delivered->load(), 0u);

    *sink.enabled = true;
    ASSERT_EQ(claimMount(*op, l, "r2", UInt128(2), /*our_epoch=*/1, /*now_ms=*/1000, /*ttl_ms=*/30000,
                  /*proven_dead_incarnation=*/{}, sink.make()).kind,
              MountClaimResult::Claimed);
    EXPECT_EQ(sink.delivered->load(), 1u) << "one MountClaim event per mint";
}
