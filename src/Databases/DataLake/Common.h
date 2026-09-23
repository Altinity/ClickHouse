#pragma once

#include <Core/NamesAndTypes.h>
#include <Core/Types.h>
<<<<<<< HEAD
#include <Poco/Dynamic/Var.h>

#include <optional>
#include <string_view>
=======
#include <Interpreters/Context_fwd.h>
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)

namespace DataLake
{

String trim(const String & str);

/// Returned views point into `type_str`.
std::vector<std::string_view> splitTypeArguments(std::string_view type_str);

<<<<<<< HEAD
DB::DataTypePtr getType(std::string_view type_name, bool nullable, const String & prefix = "");

/// Converts Iceberg types to Glue/Hive strings; ClickHouse reads exact types from `metadata.json`.
String icebergTypeToGlueType(const Poco::Dynamic::Var & type);
=======
DB::DataTypePtr getType(const String & type_name, bool nullable, DB::ContextPtr context, const String & prefix = "");
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)

/// Parse a string, containing at least one dot, into a two substrings:
/// A.B.C.D.E -> A.B.C.D and E, where
/// `A.B.C.D` is a table "namespace".
/// `E` is a table name.
std::pair<std::string, std::string> parseTableName(const std::string & name);

std::optional<std::pair<std::string, std::string>> tryParseTableName(const std::string & name);

}
