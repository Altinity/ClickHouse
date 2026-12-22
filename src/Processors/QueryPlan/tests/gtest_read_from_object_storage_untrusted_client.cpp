#include <gtest/gtest.h>

#include <Core/Block.h>
#include <Core/ProtocolDefines.h>
#include <DataTypes/DataTypesNumber.h>
#include <IO/ReadBufferFromString.h>
#include <IO/VarInt.h>
#include <IO/WriteBufferFromString.h>
#include <IO/WriteHelpers.h>
#include <Interpreters/Context.h>
#include <Interpreters/SetSerialization.h>
#include <Processors/QueryPlan/QueryPlan.h>
#include <Processors/QueryPlan/QueryPlanSerializationSettings.h>
#include <Processors/QueryPlan/QueryPlanStepRegistry.h>
#include <Processors/QueryPlan/ReadFromObjectStorageStep.h>
#include <Processors/QueryPlan/Serialization.h>
#include <Common/Exception.h>
#include <Common/tests/gtest_global_context.h>
#include <Common/tests/gtest_global_register.h>

using namespace DB;

namespace DB
{
namespace ErrorCodes
{
    extern const int ACCESS_DENIED;
}

void registerReadFromObjectStorageStep(QueryPlanStepRegistry & registry);
}

namespace
{

void tryRegisterReadFromObjectStorageStep()
{
    static struct Register
    {
        Register()
        {
            registerReadFromObjectStorageStep(QueryPlanStepRegistry::instance());
        }
    } registered;
}

}

TEST(ReadFromObjectStorageStep, RejectsUntrustedClientDirect)
{
    String empty;
    ReadBufferFromString in(empty);
    DeserializedSetsRegistry registry;
    QueryPlanSerializationSettings settings;
    SharedHeaders input_headers;
    auto type = std::make_shared<DataTypeUInt64>();
    auto output_header = std::make_shared<const Block>(Block({ColumnWithTypeAndName(type->createColumn(), type, "x")}));
    ContextPtr context = getContext().context;

    IQueryPlanStep::Deserialization ctx{
        .in = in,
        .registry = registry,
        .storage_holders = {},
        .context = context,
        .input_headers = input_headers,
        .output_header = output_header,
        .settings = settings,
        .max_type_complexity = 0,
        .version = DBMS_QUERY_PLAN_SERIALIZATION_VERSION,
        .skipping = false,
        .from_untrusted_client = true,
    };

    try
    {
        ReadFromObjectStorageStep::deserialize(ctx);
        FAIL() << "Expected ACCESS_DENIED when deserializing ReadFromObjectStorageStep from untrusted client";
    }
    catch (const Exception & e)
    {
        EXPECT_EQ(e.code(), ErrorCodes::ACCESS_DENIED);
    }
}

TEST(ReadFromObjectStorageStep, RejectsUntrustedClientViaQueryPlanDeserialize)
{
    /// `registerStep` rejects duplicate names, and other tests in this binary register
    /// overlapping subsets. Register only the step deserialized in this test file.
    tryRegisterReadFromObjectStorageStep();

    /// Build a minimal QueryPlan wire stream with a single ReadFromObjectStorage step
    /// matching QueryPlan::deserialize framing, and verify that QueryPlan::deserialize
    /// propagates from_untrusted_client = true into ReadFromObjectStorageStep::deserialize.
    WriteBufferFromOwnString out;
    writeVarUInt(DBMS_QUERY_PLAN_SERIALIZATION_VERSION, out);
    if constexpr (DBMS_QUERY_PLAN_SERIALIZATION_VERSION >= DBMS_MIN_QUERY_PLAN_SERIALIZATION_VERSION_WITH_EXECUTION_LIMITS)
    {
        writeVarUInt(0, out); /// plan.max_threads
        writeBinary(false, out); /// plan.concurrency_control
    }
    writeVarUInt(0, out); /// num_children
    writeStringBinary("ReadFromObjectStorage", out); /// step_name
    writeStringBinary("", out); /// step_description
    writeVarUInt(0, out); /// output_header (0 columns)
    QueryPlanSerializationSettings settings;
    settings.writeChangedBinary(out);

    ReadBufferFromString in(out.str());
    ContextPtr context = getContext().context;

    try
    {
        QueryPlan::deserialize(in, context, /*max_type_complexity=*/ 0, /*skip_data=*/ false, /*from_untrusted_client=*/ true);
        FAIL() << "Expected ACCESS_DENIED when deserializing QueryPlan with ReadFromObjectStorage from untrusted client";
    }
    catch (const Exception & e)
    {
        EXPECT_EQ(e.code(), ErrorCodes::ACCESS_DENIED);
    }
}
