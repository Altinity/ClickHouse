#include <gtest/gtest.h>

#include <Processors/Executors/ExecutingGraph.h>
#include <Processors/ResizeProcessor.h>
#include <Processors/Sinks/NullSink.h>
#include <Processors/Sources/NullSource.h>
#include <Common/Stopwatch.h>

using namespace DB;

/// Many sources connected to a single processor with as many inputs, like the merge of many
/// temporary files after external aggregation. Building the graph must not be quadratic in the number of ports.
TEST(Processors, ExecutingGraphManyInputPorts)
{
    constexpr size_t num_sources = 200000;

    auto header = std::make_shared<const Block>();
    auto processors = std::make_shared<Processors>();

    auto resize = std::make_shared<ResizeProcessor>(header, num_sources, 1);
    auto input = resize->getInputs().begin();
    for (size_t i = 0; i < num_sources; ++i, ++input)
    {
        auto source = std::make_shared<NullSource>(header);
        connect(source->getPort(), *input);
        processors->emplace_back(std::move(source));
    }

    auto sink = std::make_shared<NullSink>(header);
    connect(resize->getOutputs().front(), sink->getPort());
    processors->emplace_back(std::move(resize));
    processors->emplace_back(std::move(sink));

    Stopwatch watch;
    ExecutingGraph graph(processors, false);
    double elapsed = watch.elapsedSeconds();

    ASSERT_LT(elapsed, 5) << "Building ExecutingGraph with " << num_sources << " input ports took " << elapsed << " sec";
}
