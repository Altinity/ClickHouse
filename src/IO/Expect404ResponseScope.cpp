#include <IO/Expect404ResponseScope.h>

#include <base/defines.h>

namespace DB
{

thread_local size_t expected_404_scope_count = 0;
thread_local size_t skipping_404_scope_count = 0;

Expect404ResponseScope::Expect404ResponseScope(ErrorCounters error_counters_)
    : initial_thread_id(std::this_thread::get_id())
    , error_counters(error_counters_)
{
    ++expected_404_scope_count;
    if (error_counters == ErrorCounters::Skip)
        ++skipping_404_scope_count;
}

Expect404ResponseScope::~Expect404ResponseScope()
{
    // check that instance is destroyed in the same thread
    chassert(initial_thread_id == std::this_thread::get_id());
    chassert(expected_404_scope_count);
    --expected_404_scope_count;
    if (error_counters == ErrorCounters::Skip)
    {
        chassert(skipping_404_scope_count);
        --skipping_404_scope_count;
    }
}

bool Expect404ResponseScope::is404Expected()
{
    return expected_404_scope_count != 0;
}

bool Expect404ResponseScope::is404SkippedInErrorCounters()
{
    return skipping_404_scope_count != 0;
}

}
