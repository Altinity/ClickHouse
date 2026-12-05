#include "config.h"

#if USE_SSL

#include <gtest/gtest.h>

#include <Common/Base64.h>
#include <Common/Exception.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/Encryption.h>

#include <Poco/AutoPtr.h>
#include <Poco/JSON/Parser.h>
#include <Poco/Util/XMLConfiguration.h>

#include <sstream>

using namespace DB;
using namespace DB::Iceberg;

/// A table written by iceberg-java with `StandardEncryptionManager`, from the fixture of
/// https://github.com/apache/iceberg-cpp/pull/1071 (`src/iceberg/test/resources/encryption/table`).
/// The master key `keyA` is `0123456789012345`.

namespace
{

const char * metadata_json = R"({
    "properties": {
        "encryption.key-id": "keyA"
    },
    "encryption-keys": [
        {
            "key-id": "6kMyWaTMFqk5FVecTafB8w==",
            "encrypted-key-metadata": "BA3fkOhBo//37HfxBA1lUEbSrgrv3k06ovUGyi70AINLvvCU9iCUdhwR9lM=",
            "encrypted-by-id": "keyA",
            "properties": {
                "KEY_TIMESTAMP": "1791460593549"
            }
        },
        {
            "key-id": "9Dpe+fdlQ+4lMH5jW0q1YQ==",
            "encrypted-key-metadata": "UTlv697ZHJpwrMe7rfBpOBNsbrSKKZuHLJm2i/V0DiJmtTR3RxxBhYlxxBaDH6K9kpFRZ1YrkRCYLhgrY5pAyvj9KA==",
            "encrypted-by-id": "6kMyWaTMFqk5FVecTafB8w=="
        },
        {
            "key-id": "LU90Mju0jbgvcsbifDCF0A==",
            "encrypted-key-metadata": "2VLA6waTLBagemORlfjUdPRjmo3M3fPei7WkwX/q4S8aEM8CnAW8gllBDpEPXa/70jzMCvlVXkdg5x0CCmzoBKaSkA==",
            "encrypted-by-id": "6kMyWaTMFqk5FVecTafB8w=="
        },
        {
            "key-id": "ZkXVnuHz4Qlemc4wNaI8Eg==",
            "encrypted-key-metadata": "qz9eUQScTKPymZ8tV+csNKXRhBF2hDHU7s0d7+AbbG10T6Zgqc/BVKXfL5FjYJ2KNQdCxpp4CAm3HlXpFbxR5HA+Kw==",
            "encrypted-by-id": "6kMyWaTMFqk5FVecTafB8w=="
        },
        {
            "key-id": "VTWjHxdPbZFKJheX7XsR/Q==",
            "encrypted-key-metadata": "EgZwxa5QZHjIWGAyrWOZiTfZEzOuQ1elzfuKke1DqxTQmGSHUTSNSxE0piZMRisSN/Ijp1EF7jbohWPi9OEr0BuBjQ==",
            "encrypted-by-id": "6kMyWaTMFqk5FVecTafB8w=="
        }
    ]
})";

const char * snapshot_json = R"({"snapshot-id": 564307663132197943, "key-id": "9Dpe+fdlQ+4lMH5jW0q1YQ=="})";

/// `snap-564307663132197943-1-511c33d0-d9b9-4c80-bce0-b6fe4679785b.avro`, an encrypted manifest list.
const char * manifest_list_base64 =
    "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";

Poco::JSON::Object::Ptr parseObject(const std::string & json)
{
    Poco::JSON::Parser parser;
    return parser.parse(json).extract<Poco::JSON::Object::Ptr>();
}

Poco::AutoPtr<Poco::Util::XMLConfiguration> makeConfig(const std::string & master_key_base64)
{
    std::istringstream xml( // STYLE_CHECK_ALLOW_STD_STRING_STREAM
        "<clickhouse><iceberg_encryption_master_keys><key id=\"keyA\">" + master_key_base64
        + "</key></iceberg_encryption_master_keys></clickhouse>");
    return new Poco::Util::XMLConfiguration(xml);
}

}

TEST(IcebergEncryption, DecryptsJavaManifestList)
{
    auto config = makeConfig("MDEyMzQ1Njc4OTAxMjM0NQ==");
    auto key_metadata = getManifestListKeyMetadata(parseObject(metadata_json), parseObject(snapshot_json), *config);
    ASSERT_TRUE(key_metadata.has_value());

    const String manifest_list = base64Decode(manifest_list_base64);
    const String decrypted = decryptAesGcmStream(manifest_list, *key_metadata, "manifest_list.avro");
    EXPECT_EQ(decrypted.substr(0, 4), std::string("Obj\x01", 4));
}

TEST(IcebergEncryption, UnencryptedSnapshot)
{
    auto config = makeConfig("MDEyMzQ1Njc4OTAxMjM0NQ==");
    EXPECT_FALSE(getManifestListKeyMetadata(parseObject(metadata_json), parseObject(R"({"snapshot-id": 1})"), *config).has_value());
}

TEST(IcebergEncryption, WrongMasterKey)
{
    auto config = makeConfig("MTExMTExMTExMTExMTExMQ==");
    EXPECT_THROW(getManifestListKeyMetadata(parseObject(metadata_json), parseObject(snapshot_json), *config), Exception);
}

TEST(IcebergEncryption, TruncatedStream)
{
    auto config = makeConfig("MDEyMzQ1Njc4OTAxMjM0NQ==");
    auto key_metadata = getManifestListKeyMetadata(parseObject(metadata_json), parseObject(snapshot_json), *config);
    ASSERT_TRUE(key_metadata.has_value());

    String manifest_list = base64Decode(manifest_list_base64);
    manifest_list.pop_back();
    EXPECT_THROW(decryptAesGcmStream(manifest_list, *key_metadata, "manifest_list.avro"), Exception);
}

#endif
