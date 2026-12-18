#pragma once

#include <string>
#include <vector>
#include <boost/noncopyable.hpp>
#include <Disks/IDisk.h>
#include <sys/types.h>
#include <Disks/DiskCommitTransactionOptions.h>

namespace DB
{

namespace ErrorCodes
{
    extern const int NOT_IMPLEMENTED;
}

struct RemoveRequest
{
    std::string path; /// Relative path.
    bool if_exists = false;

    explicit RemoveRequest(std::string path_, bool if_exists_ = false)
        : path(std::move(path_)), if_exists(std::move(if_exists_))
    {
    }
};

using RemoveBatchRequest = std::vector<RemoveRequest>;

/// Simple interface batch execution of write disk operations.
/// Method are almost equal to disk methods.
struct IDiskTransaction : private boost::noncopyable
{
public:
    virtual void commit() = 0;

    virtual TransactionCommitOutcomeVariant tryCommit(const TransactionCommitOptionsVariant &)
    {
        throw Exception(ErrorCodes::NOT_IMPLEMENTED, "Commit with ZK connection not implemented");
    }

    virtual void undo() noexcept = 0;

    virtual ~IDiskTransaction() = default;

    /// Create directory.
    virtual void createDirectory(const std::string & path) = 0;

    /// Create directory and all parent directories if necessary.
    virtual void createDirectories(const std::string & path) = 0;

    /// Move directory from `from_path` to `to_path`.
    virtual void moveDirectory(const std::string & from_path, const std::string & to_path) = 0;

    virtual void moveFile(const String & from_path, const String & to_path) = 0;

    virtual void createFile(const String & path) = 0;

    /// Move the file from `from_path` to `to_path`.
    /// If a file with `to_path` path already exists, it will be replaced.
    virtual void replaceFile(const std::string & from_path, const std::string & to_path) = 0;

    /// Only copy of several files supported now. Disk interface support copy to another disk
    /// but it's impossible to implement correctly in transactions because other disk can
    /// use different metadata storage.
    /// TODO: maybe remove it at all, we don't want copies
    virtual void copyFile(
        const std::string & from_file_path,
        const std::string & to_file_path,
        const ReadSettings & read_settings,
        const WriteSettings & write_settings) = 0;

    /// Open the file for write and return WriteBufferFromFileBase object.
    virtual std::unique_ptr<WriteBufferFromFileBase> writeFileWithAutoCommit(
        const std::string & path,
        size_t buf_size,
        WriteMode mode,
        const WriteSettings & settings) = 0;

    /// Open the file for write and return WriteBufferFromFileBase object.
    virtual std::unique_ptr<WriteBufferFromFileBase> writeFile(
        const std::string & path,
        size_t buf_size,
        WriteMode mode,
        const WriteSettings & settings) = 0;

    /// Adoption registers a file of a part that already lives in another disk's object storage, naming its blob
    /// from a content hash the caller vouches for, so the bytes need not be read. `nullopt` means this transaction
    /// can adopt files of `source_disk`; otherwise the reason it cannot.
    virtual std::optional<String> whyCannotAdoptFilesFrom(IDisk & /*source_disk*/) const
    {
        return "the disk does not adopt files from another disk";
    }

    /// Whether `adoptFile` would take the file at `path` instead of the caller streaming it.
    virtual bool adoptsFile(const std::string & /*path*/) const { return false; }

    /// `content_hash_hex` is the hash of the file bytes that a `HashingWriteBuffer` over them reports, as 32 lowercase hex
    /// digits, and `size` the file size. Throws if the stored source differs in size.
    virtual void adoptFile(
        const std::string & /*path*/, IDisk & /*source_disk*/, const std::string & /*source_path*/,
        const std::string & /*content_hash_hex*/, uint64_t /*size*/)
    {
        throw Exception(ErrorCodes::NOT_IMPLEMENTED, "The disk transaction does not adopt files");
    }

    using WriteBlobFunction = std::function<size_t(const Strings & blob_path, WriteMode mode, const std::optional<ObjectAttributes> & object_attributes)>;

    /// Write a file using a custom function to write an object to the disk's object storage.
    virtual void writeFileUsingBlobWritingFunction(const String & path, WriteMode mode, WriteBlobFunction && write_blob_function) = 0;

    /// Remove file. Throws exception if file doesn't exists or it's a directory.
    virtual void removeFile(const std::string & path) = 0;

    /// Remove file if it exists.
    virtual void removeFileIfExists(const std::string & path) = 0;

    /// Remove directory. Throws exception if it's not a directory or if directory is not empty.
    virtual void removeDirectory(const std::string & path) = 0;

    /// Remove file or directory with all children. Use with extra caution. Throws exception if file doesn't exists.
    virtual void removeRecursive(const std::string & path) = 0;

    /// Remove file. Throws exception if file doesn't exists or if directory is not empty.
    /// Differs from removeFile for S3/HDFS disks
    /// Second bool param is a flag to remove (true) or keep (false) shared data on S3
    virtual void removeSharedFile(const std::string & path, bool /* keep_shared_data */) = 0;

    /// Remove file or directory with all children. Use with extra caution. Throws exception if file doesn't exists.
    /// Differs from removeRecursive for S3/HDFS disks
    /// Second bool param is a flag to remove (false) or keep (true) shared data on S3.
    /// Third param determines which files cannot be removed even if second is true.
    virtual void removeSharedRecursive(const std::string & path, bool /* keep_all_shared_data */, const NameSet & /* file_names_remove_metadata_only */) = 0;

    /// Remove file or directory if it exists.
    /// Differs from removeFileIfExists for S3/HDFS disks
    /// Second bool param is a flag to remove (true) or keep (false) shared data on S3
    virtual void removeSharedFileIfExists(const std::string & path, bool /* keep_shared_data */) = 0;

    /// Batch request to remove multiple files.
    /// May be much faster for blob storage.
    /// Second bool param is a flag to remove (true) or keep (false) shared data on S3.
    /// Third param determines which files cannot be removed even if second is true.
    virtual void removeSharedFiles(const RemoveBatchRequest & files, bool keep_all_batch_data, const NameSet & file_names_remove_metadata_only) = 0;

    /// Set last modified time to file or directory at `path`.
    virtual void setLastModified(const std::string & path, const Poco::Timestamp & timestamp) = 0;

    /// Just chmod.
    virtual void chmod(const String & path, mode_t mode) = 0;

    /// Set file at `path` as read-only.
    virtual void setReadOnly(const std::string & path) = 0;

    /// Create hardlink from `src_path` to `dst_path`.
    virtual void createHardLink(const std::string & src_path, const std::string & dst_path) = 0;

    /// Truncate file to the target size.
    virtual void truncateFile(const std::string & src_path, size_t size) = 0;

    /// Increment the reference count of a data blob shared between metadata files.
    virtual void incrementBlobRefCount(const std::string & /* blob */)
    {
        throw Exception(ErrorCodes::NOT_IMPLEMENTED, "Blob reference counting is not implemented for this disk transaction");
    }

    /// Decrement the reference count of a data blob; at zero the blob becomes eligible for removal.
    virtual void decrementBlobRefCount(const std::string & /* blob */)
    {
        throw Exception(ErrorCodes::NOT_IMPLEMENTED, "Blob reference counting is not implemented for this disk transaction");
    }

    /// In-flight read-your-writes for a part being assembled by THIS transaction. Forwarded to the
    /// metadata transaction by object-storage disk transactions; default (e.g. local disk) is no in-flight
    /// visibility, so a reader falls through to the committed path.
    virtual std::optional<StoredObjects> tryGetInFlightStorageObjects(const std::string & /*path*/) const { return {}; }
    virtual std::unique_ptr<ReadBufferFromFileBase> tryReadFileInFlight(
        const std::string & /*path*/, const ReadSettings & /*settings*/, std::optional<size_t> /*read_hint*/) const { return nullptr; }
    virtual std::optional<uint64_t> tryGetInFlightFileSize(const std::string & /*path*/) const { return {}; }
    /// In-flight read-your-writes at DIRECTORY granularity: true iff this transaction has STAGED at least one
    /// file under `path` for `path`'s part (mirrors the file trio above). Forwarded to the metadata
    /// transaction by object-storage disk transactions; default (e.g. local disk) is no in-flight directory
    /// visibility, so a reader falls through to the committed path.
    virtual bool hasInFlightDirectory(const std::string & /*path*/) const { return false; }
    /// In-flight read-your-writes directory ENUMERATION: the immediate-child names this transaction has
    /// STAGED directly under `path` (one level, the directory prefix stripped). Forwarded to the metadata
    /// transaction; default (e.g. local disk) is empty.
    virtual std::vector<std::string> listInFlightDirectory(const std::string & /*path*/) const { return {}; }
};

using DiskTransactionPtr = std::shared_ptr<IDiskTransaction>;

}
