#include <IO/ExpectPreconditionFailedResponseScope.h>

#include <base/defines.h>

namespace DB
{

namespace
{

thread_local size_t expected_precondition_failed_scope_count = 0;

}

ExpectPreconditionFailedResponseScope::ExpectPreconditionFailedResponseScope()
    : initial_thread_id(std::this_thread::get_id())
{
    ++expected_precondition_failed_scope_count;
}

ExpectPreconditionFailedResponseScope::~ExpectPreconditionFailedResponseScope()
{
    chassert(initial_thread_id == std::this_thread::get_id());
    chassert(expected_precondition_failed_scope_count);
    --expected_precondition_failed_scope_count;
}

bool ExpectPreconditionFailedResponseScope::isPreconditionFailedExpected()
{
    return expected_precondition_failed_scope_count != 0;
}

}
