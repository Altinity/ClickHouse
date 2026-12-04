#pragma once

#include <Access/ForwardedAuthToken.h>
#include <Core/NamesAndTypes.h>
#include <Core/SettingsEnums.h>
#include <Core/Types.h>
#include <Interpreters/Context_fwd.h>

#include <string_view>

namespace DataLake
{

String trim(const String & str);

/// Returned views point into `type_str`.
std::vector<std::string_view> splitTypeArguments(std::string_view type_str);

<<<<<<< HEAD
DB::DataTypePtr getType(const String & type_name, bool nullable, DB::ContextPtr context, const String & prefix = "");
=======
DB::DataTypePtr getType(std::string_view type_name, bool nullable, const String & prefix = "");
>>>>>>> v26.8.54.12-lts

/// Parse a string, containing at least one dot, into a two substrings:
/// A.B.C.D.E -> A.B.C.D and E, where
/// `A.B.C.D` is a table "namespace".
/// `E` is a table name.
std::pair<std::string, std::string> parseTableName(const std::string & name);

DB::ForwardedAuthTokenPtr getForwardedAuthToken(const DB::ContextPtr & context);

String constructTableLocation(
    const String & location_scheme,
    const String & storage_endpoint,
    const String & namespace_name,
    const String & table_name,
    DB::S3UriStyle uri_style = DB::S3UriStyle::AUTO);

}
