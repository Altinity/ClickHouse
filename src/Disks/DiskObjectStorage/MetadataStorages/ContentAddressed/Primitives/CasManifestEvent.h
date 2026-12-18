#pragma once
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasPartManifestFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasEvent.h>
#include <vector>

namespace DB::Cas
{

/// Fills the content columns of a manifest row. The file list stops at `max_file_list_entries`, so a large
/// manifest never builds it whole; `files_count` and `payload_bytes` stay complete.
inline void fillManifestContents(CasEvent & event, const std::vector<ManifestEntry> & entries, size_t max_file_list_entries)
{
    UInt64 payload_bytes = 0;
    for (const ManifestEntry & entry : entries)
    {
        payload_bytes += entry.size();
        if (event.files.size() >= max_file_list_entries)
        {
            event.is_files_truncated = true;
            continue;
        }
        const bool is_blob = entry.placement == EntryPlacement::Blob;
        event.files.push_back(CasLogFile{
            .name = entry.path,
            .storage = is_blob ? CasLogFileStorage::Blob : CasLogFileStorage::Inline,
            .payload_bytes = entry.size(),
            .blob_hash = is_blob ? blobIdOf(entry.ref) : String()});
    }
    event.payload_bytes = payload_bytes;
    event.files_count = entries.size();
}

}
