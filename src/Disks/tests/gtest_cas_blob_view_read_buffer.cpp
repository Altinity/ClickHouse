#include <gtest/gtest.h>

#include "config.h"

#if USE_AWS_S3

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Parts/CasBlobViewReadBuffer.h>

#include <Disks/IO/AsynchronousBoundedReadBuffer.h>
#include <Disks/IO/ThreadPoolRemoteFSReader.h>
#include <IO/ReadBufferFromFileBase.h>
#include <IO/ReadHelpers.h>
#include <IO/S3Common.h>
#include <base/scope_guard.h>
#include <Common/CurrentMemoryTracker.h>
#include <Common/CurrentThread.h>
#include <Common/Exception.h>
#include <Common/MemoryTracker.h>
#include <Common/ProfileEvents.h>
#include <Common/ThreadStatus.h>

#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <typeinfo>
#include <type_traits>
#include <vector>

namespace ProfileEvents
{
extern const Event CASBlobReadAbsent;
extern const Event CASBlobReadAbsentRowsSuppressed;
}

namespace DB::ErrorCodes
{
extern const int FILE_DOESNT_EXIST;
extern const int S3_ERROR;
extern const int S3_OBJECT_CHANGED_DURING_READ;
}

namespace
{

using namespace DB;
using namespace DB::Cas;

constexpr size_t HEADER_LEN = 4;
const String PAYLOAD = "payload-A";
const String BLOB_BODY = "HEAD" + PAYLOAD;

/// Hooks the test arms after the view is built; the view's constructor already seeks and bounds the stub.
struct StubControl
{
    std::function<void()> on_next;
    std::function<void()> on_seek;
    std::function<void()> on_set_read_until;
};

/// A seekable buffer over memory with the position accounting `ReadBufferFromFileView` relies on:
/// `file_offset` is the absolute offset of `working_buffer.end()`.
class StubBuffer : public ReadBufferFromFileBase
{
public:
    StubBuffer(String data_, std::shared_ptr<StubControl> control_)
        : ReadBufferFromFileBase(4, nullptr, 0), data(std::move(data_)), control(std::move(control_))
    {
    }

    String getFileName() const override { return "blob"; }
    std::optional<size_t> tryGetFileSize() override { return data.size(); }
    size_t getFileOffsetOfBufferEnd() const override { return file_offset; }
    off_t getPosition() override { return file_offset - available(); }

    off_t seek(off_t off, int /*whence*/) override
    {
        if (control && control->on_seek)
            control->on_seek();
        resetWorkingBuffer();
        file_offset = off;
        return off;
    }

    void setReadUntilPosition(size_t position) override
    {
        if (control && control->on_set_read_until)
            control->on_set_read_until();
        read_until = position;
    }

    void setReadUntilEnd() override { read_until = data.size(); }

private:
    bool nextImpl() override
    {
        if (control && control->on_next)
            control->on_next();
        const size_t limit = std::min(read_until.value_or(data.size()), data.size());
        if (file_offset >= limit)
            return false;
        const size_t n = std::min(limit - file_offset, internal_buffer.size());
        memcpy(internal_buffer.begin(), data.data() + file_offset, n);
        working_buffer = Buffer(internal_buffer.begin(), internal_buffer.begin() + n);
        file_offset += n;
        return true;
    }

    String data;
    std::shared_ptr<StubControl> control;
    size_t file_offset = 0;
    std::optional<size_t> read_until;
};

[[noreturn]] void throwNoSuchKey()
{
    throw S3Exception("The specified key does not exist: bucket pool-bucket key blobs/a", Aws::S3::S3Errors::NO_SUCH_KEY);
}

struct CollectedRows
{
    std::mutex mutex;
    std::vector<CasEvent> rows;
    std::vector<std::thread::id> threads;

    size_t size()
    {
        std::lock_guard lock(mutex);
        return rows.size();
    }
};

CasEventSink collectingSink(std::shared_ptr<CollectedRows> collected)
{
    return CasEventSink(
        [collected](CasEvent event)
        {
            std::lock_guard lock(collected->mutex);
            collected->rows.push_back(std::move(event));
            collected->threads.push_back(std::this_thread::get_id());
        });
}

UInt64 absentCount()
{
    return ProfileEvents::global_counters[ProfileEvents::CASBlobReadAbsent];
}

UInt64 suppressedCount()
{
    return ProfileEvents::global_counters[ProfileEvents::CASBlobReadAbsentRowsSuppressed];
}

BlobRef testBlobRef()
{
    return BlobRef{BlobHashAlgo::CityHash128, BlobDigest::fromU128(UInt128(7))};
}

/// One part with one blob file `data.bin`, window `[HEADER_LEN, HEADER_LEN + PAYLOAD.size())` of its blob.
struct Fixture
{
    Layout layout{"pool"};
    std::shared_ptr<CollectedRows> collected = std::make_shared<CollectedRows>();
    std::shared_ptr<StubControl> control = std::make_shared<StubControl>();
    std::shared_ptr<const PartFolderView> view;
    const ManifestEntry * entry = nullptr;
    std::shared_ptr<BlobReadReporter> reporter;

    explicit Fixture(CasEventSink sink = {})
    {
        auto manifest = std::make_shared<PartManifest>();
        ManifestEntry e;
        e.path = "data.bin";
        e.placement = EntryPlacement::Blob;
        e.ref = testBlobRef();
        e.blob_size = PAYLOAD.size();
        manifest->entries.push_back(e);
        view = std::make_shared<const PartFolderView>(
            PartRefKey{RootNamespace{"srv/t"}, "all_1_1_0"},
            ManifestId{RootNamespace{"srv/t"}, ManifestRef{1, 2, 3}},
            /*manifest_size=*/100,
            manifest);
        entry = view->findFile("data.bin");
        reporter = std::make_shared<BlobReadReporter>(sink.installed() ? std::move(sink) : collectingSink(collected), layout, "disk1");
    }

    BlobReadSite site() const { return BlobReadSite::of(*view, *entry); }

    std::unique_ptr<CasBlobViewReadBuffer> makeBuffer(std::unique_ptr<ReadBufferFromFileBase> impl) const
    {
        return std::make_unique<CasBlobViewReadBuffer>(
            std::move(impl), "data.bin", HEADER_LEN, HEADER_LEN + PAYLOAD.size(), site(), reporter);
    }

    std::unique_ptr<CasBlobViewReadBuffer> makeBuffer() const
    {
        return makeBuffer(std::make_unique<StubBuffer>(BLOB_BODY, control));
    }
};

void expectRowOfTheMissingBlob(const Fixture & f, const CasEvent & row, const S3Exception & thrown)
{
    EXPECT_EQ(row.event_type, CasLogEventType::BlobRead);
    EXPECT_EQ(row.status, CasEventStatus::Failed);
    EXPECT_EQ(row.reason, CasReasonCode::ObjectAbsent);
    EXPECT_EQ(row.namespace_, "srv/t");
    EXPECT_EQ(row.ref_name, "all_1_1_0");
    EXPECT_EQ(row.manifest_id, manifestRefDebugString(ManifestRef{1, 2, 3}));
    EXPECT_EQ(row.blob_hash, blobIdOf(testBlobRef()));
    EXPECT_EQ(row.object_key, f.layout.blobKey(testBlobRef()));
    EXPECT_EQ(row.payload_bytes, std::optional<UInt64>(PAYLOAD.size()));
    ASSERT_EQ(row.files.size(), 1u);
    EXPECT_EQ(row.files[0].name, "data.bin");
    EXPECT_EQ(row.files[0].storage, CasLogFileStorage::Blob);
    EXPECT_EQ(row.files[0].payload_bytes, PAYLOAD.size());
    EXPECT_EQ(row.files[0].blob_hash, blobIdOf(testBlobRef()));
    EXPECT_EQ(row.files_count, 1u);
    EXPECT_EQ(row.error_code, ErrorCodes::S3_ERROR);
    EXPECT_EQ(row.error, thrown.message());
    EXPECT_FALSE(row.attempts.has_value());
    EXPECT_FALSE(row.stored_bytes.has_value());
    EXPECT_FALSE(row.duration_microseconds.has_value());
    EXPECT_TRUE(row.transport.empty());
}

}

namespace
{

struct SurfacingCase
{
    const char * name;
    std::function<void(StubControl &)> arm;
    std::function<void(CasBlobViewReadBuffer &)> call;
};

void checkAbsentKeyIsReported(const SurfacingCase & test_case)
{
    Fixture f;
    auto buf = f.makeBuffer();
    test_case.arm(*f.control);

    const UInt64 absent_before = absentCount();
    const UInt64 suppressed_before = suppressedCount();
    bool caught = false;
    try
    {
        test_case.call(*buf);
    }
    catch (const S3Exception & e)
    {
        caught = true;
        EXPECT_EQ(static_cast<const Exception &>(e).code(), ErrorCodes::S3_ERROR);
        EXPECT_EQ(e.getS3ErrorCode(), Aws::S3::S3Errors::NO_SUCH_KEY);
        EXPECT_EQ(e.message(), "The specified key does not exist: bucket pool-bucket key blobs/a");
        ASSERT_EQ(f.collected->size(), 1u);
        expectRowOfTheMissingBlob(f, f.collected->rows[0], e);
    }
    EXPECT_TRUE(caught) << "the original S3Exception must reach the caller";
    EXPECT_EQ(absentCount() - absent_before, 1u);
    EXPECT_EQ(suppressedCount() - suppressed_before, 0u);
}

}

/// Each of the four calls that reach the chain below the view must report, so each gets its own case.
TEST(CASBlobViewReadBuffer, AbsentKeyIsReportedAtEverySurfacingPoint)
{
    const std::vector<SurfacingCase> cases = {
        {"nextImpl",
         [](StubControl & c) { c.on_next = [] { throwNoSuchKey(); }; },
         [](CasBlobViewReadBuffer & b) { String s; readStringUntilEOF(s, b); }},
        {"seek",
         [](StubControl & c) { c.on_seek = [] { throwNoSuchKey(); }; },
         [](CasBlobViewReadBuffer & b) { b.seek(3, SEEK_SET); }},
        {"setReadUntilPosition",
         [](StubControl & c) { c.on_set_read_until = [] { throwNoSuchKey(); }; },
         [](CasBlobViewReadBuffer & b) { b.setReadUntilPosition(5); }},
        {"setReadUntilEnd",
         [](StubControl & c) { c.on_set_read_until = [] { throwNoSuchKey(); }; },
         [](CasBlobViewReadBuffer & b) { b.setReadUntilEnd(); }},
    };

    for (const auto & test_case : cases)
    {
        SCOPED_TRACE(test_case.name);
        checkAbsentKeyIsReported(test_case);
    }
}

namespace
{

enum class Surface
{
    SetReadUntilPosition,
    Seek,
    Read,
};

void checkFailedPrefetchIsReported(Surface surface)
{
    Fixture f;
    ThreadPoolRemoteFSReader remote_fs_reader(2, 0);
    auto control = std::make_shared<StubControl>();
    auto async_buffer = std::make_unique<AsynchronousBoundedReadBuffer>(
        std::make_unique<StubBuffer>(PAYLOAD, control), remote_fs_reader,
        /*buffer_size=*/64, /*min_bytes_for_seek=*/0, Priority{0}, /*page_cache_block_size=*/0, /*enable_prefetches_log=*/false);
    /// Window `[0, PAYLOAD.size())`: the async stage sits right below the view.
    CasBlobViewReadBuffer buf(std::move(async_buffer), "data.bin", 0, PAYLOAD.size(), f.site(), f.reporter);

    control->on_next = [] { throwNoSuchKey(); };
    buf.prefetch(Priority{0});
    remote_fs_reader.wait();

    const UInt64 absent_before = absentCount();
    bool caught = false;
    try
    {
        switch (surface)
        {
            case Surface::SetReadUntilPosition:
                buf.setReadUntilPosition(5);
                break;
            case Surface::Seek:
                buf.seek(5, SEEK_SET);
                break;
            case Surface::Read:
            {
                String s;
                readStringUntilEOF(s, buf);
                break;
            }
        }
    }
    catch (const S3Exception & e)
    {
        caught = true;
        EXPECT_EQ(e.getS3ErrorCode(), Aws::S3::S3Errors::NO_SUCH_KEY);
    }
    EXPECT_TRUE(caught);
    ASSERT_EQ(f.collected->size(), 1u);
    EXPECT_EQ(f.collected->threads[0], std::this_thread::get_id());
    EXPECT_EQ(f.collected->rows[0].event_type, CasLogEventType::BlobRead);
    EXPECT_EQ(absentCount() - absent_before, 1u);
}

}

/// A prefetch that failed on a pool thread surfaces on the consumer thread; the row is written there, once.
TEST(CASBlobViewReadBuffer, FailedPrefetchIsReportedOnceOnTheConsumerThread)
{
    SCOPED_TRACE("setReadUntilPosition");
    checkFailedPrefetchIsReported(Surface::SetReadUntilPosition);
    SCOPED_TRACE("seek");
    checkFailedPrefetchIsReported(Surface::Seek);
    SCOPED_TRACE("read");
    checkFailedPrefetchIsReported(Surface::Read);
}

namespace
{

/// The read must fail with a copy of `thrown` of the same dynamic type, code and message.
template <typename E>
void expectReportedOrIgnored(const char * label, const E & thrown, bool expect_report)
{
    SCOPED_TRACE(label);
    Fixture f;
    auto buf = f.makeBuffer();
    f.control->on_next = [thrown] { throw thrown; };
    const UInt64 absent_before = absentCount();
    const UInt64 suppressed_before = suppressedCount();
    String sink;
    bool caught = false;
    try
    {
        readStringUntilEOF(sink, *buf);
    }
    catch (const std::exception & e)
    {
        caught = true;
        EXPECT_EQ(typeid(e), typeid(E));
        EXPECT_STREQ(e.what(), thrown.what());
        if constexpr (std::is_base_of_v<Exception, E>)
            EXPECT_EQ(dynamic_cast<const Exception &>(e).code(), static_cast<const Exception &>(thrown).code());
    }
    EXPECT_TRUE(caught);
    EXPECT_EQ(f.collected->size(), expect_report ? 1u : 0u);
    EXPECT_EQ(absentCount() - absent_before, expect_report ? 1u : 0u);
    EXPECT_EQ(suppressedCount() - suppressed_before, 0u);
}

}

TEST(CASBlobViewReadBuffer, OnlyAbsentKeyAnswersAreReported)
{
    expectReportedOrIgnored("NO_SUCH_KEY", S3Exception("no key", Aws::S3::S3Errors::NO_SUCH_KEY), true);
    expectReportedOrIgnored("RESOURCE_NOT_FOUND", S3Exception("not found", Aws::S3::S3Errors::RESOURCE_NOT_FOUND), true);
    expectReportedOrIgnored("UNKNOWN named NoSuchKey", S3Exception("named", Aws::S3::S3Errors::UNKNOWN, "NoSuchKey"), true);

    expectReportedOrIgnored("NO_SUCH_BUCKET", S3Exception("no bucket", Aws::S3::S3Errors::NO_SUCH_BUCKET), false);
    expectReportedOrIgnored("NETWORK_CONNECTION", S3Exception("network", Aws::S3::S3Errors::NETWORK_CONNECTION), false);
    expectReportedOrIgnored("S3_OBJECT_CHANGED_DURING_READ", Exception(ErrorCodes::S3_OBJECT_CHANGED_DURING_READ, "changed"), false);
    expectReportedOrIgnored("FILE_DOESNT_EXIST", Exception(ErrorCodes::FILE_DOESNT_EXIST, "cache segment is gone"), false);
    expectReportedOrIgnored("std::runtime_error", std::runtime_error("not a DB exception"), false);
}

TEST(CASBlobViewReadBuffer, RowBudgetBoundsRowsAndCountsEverything)
{
    Fixture f;
    f.control->on_next = [] { throwNoSuchKey(); };

    const UInt64 absent_before = absentCount();
    const UInt64 suppressed_before = suppressedCount();
    for (size_t i = 0; i < 20; ++i)
    {
        /// A buffer is cancelled by the exception of a read, so each failing read gets its own.
        auto buf = f.makeBuffer();
        String s;
        EXPECT_THROW(readStringUntilEOF(s, *buf), S3Exception);
    }
    EXPECT_EQ(f.collected->size(), 16u);
    EXPECT_EQ(absentCount() - absent_before, 20u);
    EXPECT_EQ(suppressedCount() - suppressed_before, 4u);

    /// The window is exactly 60 s long.
    BlobReadReporter timed(CasEventSink{}, Layout("pool"), "disk1");
    constexpr Int64 t = 1'000'000;
    for (size_t i = 0; i < 16; ++i)
        EXPECT_TRUE(timed.admit(t));
    EXPECT_FALSE(timed.admit(t));
    EXPECT_FALSE(timed.admit(t + 59'999));
    EXPECT_TRUE(timed.admit(t + 60'000));
}

/// A failing sink must not replace the read's exception, and the counter still counts.
TEST(CASBlobViewReadBuffer, SinkFailureNeverReplacesTheReadException)
{
    Fixture f(CasEventSink([](CasEvent) { throw std::runtime_error("sink is broken"); }));
    auto buf = f.makeBuffer();
    f.control->on_next = [] { throwNoSuchKey(); };

    const UInt64 absent_before = absentCount();
    bool caught = false;
    try
    {
        String s;
        readStringUntilEOF(s, *buf);
    }
    catch (const S3Exception & e)
    {
        caught = true;
        EXPECT_EQ(e.getS3ErrorCode(), Aws::S3::S3Errors::NO_SUCH_KEY);
    }
    EXPECT_TRUE(caught) << "the read's own exception must reach the caller";
    EXPECT_EQ(absentCount() - absent_before, 1u);
}

TEST(CASBlobViewReadBuffer, HealthyReadMatchesThePlainView)
{
    Fixture f;
    const auto make_plain = [&]
    {
        return std::make_unique<ReadBufferFromFileView>(
            std::make_unique<StubBuffer>(BLOB_BODY, nullptr), "data.bin", HEADER_LEN, HEADER_LEN + PAYLOAD.size());
    };
    const auto make_cas = [&] { return f.makeBuffer(std::make_unique<StubBuffer>(BLOB_BODY, nullptr)); };

    const auto read_all = [](ReadBufferFromFileView & b)
    {
        String s;
        readStringUntilEOF(s, b);
        return s;
    };
    const auto seek_then_read = [](ReadBufferFromFileView & b)
    {
        b.seek(8, SEEK_SET);
        String s;
        readStringUntilEOF(s, b);
        return s;
    };
    const auto bounded = [](ReadBufferFromFileView & b)
    {
        b.setReadUntilPosition(7);
        String head(7, '\0');
        b.readStrict(head.data(), 7);
        const bool at_bound = b.eof();
        b.setReadUntilEnd();
        String tail;
        readStringUntilEOF(tail, b);
        return head + "|" + std::to_string(at_bound) + "|" + tail;
    };

    const std::vector<std::function<String(ReadBufferFromFileView &)>> scenarios = {read_all, seek_then_read, bounded};
    for (const auto & scenario : scenarios)
    {
        auto plain = make_plain();
        auto cas = make_cas();
        EXPECT_EQ(scenario(*cas), scenario(*plain));
    }
    EXPECT_EQ(read_all(*make_cas()), PAYLOAD);
    EXPECT_EQ(f.collected->size(), 0u);
}

/// The buffer keeps what it reports and the reporter alive on its own, and releases the reporter when it is
/// destroyed. A weak pointer makes a raw-pointer buffer fail without a sanitizer.
TEST(CASBlobViewReadBuffer, BufferOutlivesItsOwners)
{
    auto collected = std::make_shared<CollectedRows>();
    auto control = std::make_shared<StubControl>();
    std::unique_ptr<CasBlobViewReadBuffer> buf;
    std::weak_ptr<BlobReadReporter> weak_reporter;
    {
        Fixture f;
        f.reporter = std::make_shared<BlobReadReporter>(collectingSink(collected), f.layout, "disk1");
        weak_reporter = f.reporter;
        buf = f.makeBuffer(std::make_unique<StubBuffer>(BLOB_BODY, control));
    }
    EXPECT_FALSE(weak_reporter.expired());

    control->on_next = [] { throwNoSuchKey(); };
    String s;
    EXPECT_THROW(readStringUntilEOF(s, *buf), S3Exception);
    ASSERT_EQ(collected->size(), 1u);
    EXPECT_EQ(collected->rows[0].ref_name, "all_1_1_0");
    EXPECT_EQ(collected->rows[0].blob_hash, blobIdOf(testBlobRef()));

    buf.reset();
    EXPECT_TRUE(weak_reporter.expired());
}

/// A buffer opened through the plan's factory keeps no decoded manifest alive, so a wide part opened many times with
/// the manifest caches off does not hold one decode per open stream. The reported row is unchanged.
TEST(CASBlobViewReadBuffer, OpenBufferDoesNotKeepTheDecodedManifestAlive)
{
    auto control = std::make_shared<StubControl>();
    std::weak_ptr<const PartManifest> weak_manifest;
    std::weak_ptr<const PartFolderView> weak_view;
    IContentAddressedExchange::BlobViewFactory factory;
    std::unique_ptr<ReadBufferFromFileView> buf;
    std::optional<Fixture> f;
    f.emplace();
    weak_manifest = f->view->manifest();
    weak_view = f->view;
    factory = makeBlobViewFactory(f->view, f->entry, f->reporter);
    ASSERT_TRUE(factory);
    buf = factory(std::make_unique<StubBuffer>(BLOB_BODY, control), "data.bin", HEADER_LEN, HEADER_LEN + PAYLOAD.size());

    const auto collected = f->collected;
    const Fixture * const fixture = &*f;
    f->view.reset();
    f->entry = nullptr;
    EXPECT_TRUE(weak_view.expired()) << "the opener held the last reference to the view";
    EXPECT_TRUE(weak_manifest.expired()) << "the buffer or its factory still holds the decoded manifest";

    const S3Exception thrown("no key", Aws::S3::S3Errors::NO_SUCH_KEY);
    control->on_next = [&] { throw thrown; };
    String s;
    EXPECT_THROW(readStringUntilEOF(s, *buf), S3Exception);
    ASSERT_EQ(collected->size(), 1u);
    expectRowOfTheMissingBlob(*fixture, collected->rows[0], thrown);
}

namespace
{

/// Allocates through the enforcing path while a `Global`-level tracker above this thread is over its hard limit,
/// by splicing that tracker in between this thread's tracker and its parent.
struct OverLimitProbe
{
    bool threw = false;
    Int64 counted = 0;
};

OverLimitProbe allocateOverTheGlobalLimit()
{
    constexpr Int64 bytes = 8 * 1024 * 1024;
    CurrentThread::flushUntrackedMemory();
    MemoryTracker & thread_tracker = *CurrentThread::getMemoryTracker();
    MemoryTracker * const parent = thread_tracker.getParent();
    MemoryTracker over_limit(parent, VariableContext::Global);
    over_limit.setHardLimit(1);
    thread_tracker.setParent(&over_limit);
    SCOPE_EXIT({ thread_tracker.setParent(parent); });

    OverLimitProbe result;
    const Int64 before = thread_tracker.get();
    try
    {
        std::ignore = CurrentMemoryTracker::alloc(bytes);
    }
    catch (...)
    {
        result.threw = true;
        return result;
    }
    result.counted = thread_tracker.get() - before;
    std::ignore = CurrentMemoryTracker::free(bytes);
    return result;
}

}

/// The report runs while the reader's exception is in flight; a memory limit hit there must not replace it.
/// The sink runs inside the report, so an allocation made by the sink sees the limit the report would.
TEST(CASBlobViewReadBuffer, MemoryLimitDoesNotReachTheReportPath)
{
    /// An earlier test of the binary may have left a `ThreadStatus` on this thread, and the constructor asserts there is none.
    ThreadStatus * const saved_thread = current_thread;
    current_thread = nullptr;
    SCOPE_EXIT({ current_thread = saved_thread; });
    ThreadStatus thread_status;
    std::optional<OverLimitProbe> probe;
    Fixture f(CasEventSink([&](CasEvent) { probe = allocateOverTheGlobalLimit(); }));
    auto buf = f.makeBuffer();
    f.control->on_next = [] { throwNoSuchKey(); };

    bool caught = false;
    try
    {
        String s;
        readStringUntilEOF(s, *buf);
    }
    catch (const S3Exception & e)
    {
        caught = true;
        EXPECT_EQ(e.getS3ErrorCode(), Aws::S3::S3Errors::NO_SUCH_KEY);
        EXPECT_EQ(e.message(), "The specified key does not exist: bucket pool-bucket key blobs/a");
    }
    EXPECT_TRUE(caught) << "the read's own exception must reach the caller";
    ASSERT_TRUE(probe.has_value());
    EXPECT_FALSE(probe->threw);
    EXPECT_EQ(probe->counted, 8 * 1024 * 1024);
}

#endif
