#pragma once
#include "config.h"

#if USE_AZURE_BLOB_STORAGE
#include <azure/core/http/http.hpp>
#include <base/types.h>

namespace DB
{

bool isRetryableAzureException(const Azure::Core::RequestFailedException & e);

<<<<<<< HEAD
/// `HttpStatusCode::None` (a transport error) is 0, which `system.blob_storage_log` reserves for success.
Int32 getAzureErrorCodeForLog(const Azure::Core::RequestFailedException & e);
=======
bool isAzureAccessTokenExpiredError(const Azure::Core::RequestFailedException & e);
>>>>>>> b0a8a7e8b9e (Merge pull request #2382 from Altinity/feature/antalya-26.8/ClickHouse-ClickHouse-pr-107960)

}

#endif
