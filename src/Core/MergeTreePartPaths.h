#pragma once

namespace DB::MergeTreePartPaths
{

/// MergeTree publishes temporary text-index segments in this directory of the result part.
/// CAS may discard a manifest consisting solely of files under this directory when publishing the part.
inline constexpr char TEXT_INDEX_TMP_DIR[] = "text_index_tmp";

}
