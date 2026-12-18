#include "core/graph_compiler.h"
#include "core/audio_engine.h"
#include "plugins/dsp_nodes.h"
#include "tests/support/audio_fixture.h"
#include <limits>

namespace
{
using namespace aereborn;
using namespace aereborn::test;

const PortSpec mono(rate, 1, SampleFormat::F32P);

void compile_schedule()
{
    Graph graph;
    // Create sinks first so creation order cannot accidentally satisfy dependency order.
    const auto a = graph.emplace_node<PacketSink>(mono);
    const auto b = graph.emplace_node<PacketSink>(mono);
    const auto gain = graph.emplace_node<Matrix>(rate, 1);
    const auto source = graph.emplace_node<FloatSource>(rate, 1, constant_samples(0.25f));
    const auto unused = graph.emplace_node<Matrix>(rate, 1);
    graph.connect(source, gain);
    graph.connect(gain, a);
    graph.connect(gain, b);
    graph.connect(source, unused);

    const auto plan = compile(graph, period);
    check(plan->size() == 4 && plan->entry_at(0).id == source && plan->entry_at(1).id == gain &&
              plan->entry_at(2).id == a && plan->entry_at(3).id == b,
          "Shared dependencies run once before both sinks");
    check(graph.dirty() && graph.draft_connections().size() == 4 && plan->routes().size() == 3 &&
              !plan->contains(unused) && !graph.entry(unused).prepared,
          "Compilation neither publishes nor prepares unreachable nodes");

    graph.set_paused(gain, true);
    const auto paused = compile(graph, period);
    check(paused->size() == 2 && paused->contains(a) && paused->contains(b) && paused->routes().empty(),
          "Pause cuts off upstream dependencies while both sinks remain scheduled");
    check(paused->buffer_count() == 0 && paused->audio_bytes() == paused->silence_bytes() &&
              paused->input_buffer(0, 0) == 0 && paused->input_buffer(1, 0) == 0,
          "Disconnected sinks only need shared silence");
    check(plan->contains(gain) && plan->routes().size() == 3, "A second compile preserves the first schedule");
}

void buffer_lifetimes()
{
    Graph graph;
    const auto source = graph.emplace_node<FloatSource>(rate, 1, constant_samples(0.5f));
    auto tail = source;
    for (int i = 0; i < 32; ++i)
    {
        const auto next = graph.emplace_node<Matrix>(rate, 1, i == 0 ? 0.5f : 1.0f);
        graph.connect(tail, next);
        tail = next;
    }
    const auto sink = graph.emplace_node<PacketSink>(mono);
    graph.connect(tail, sink);
    const auto chain = compile(graph, period);
    const auto bytes = max_block_frames(rate, period) * sizeof(float);
    check(chain->buffer_count() == 2 && chain->silence_bytes() == bytes && chain->audio_bytes() == 3 * bytes,
          "A chain of 33 outputs needs two audio blocks plus silence");
    for (std::size_t i = 1; i <= 32; ++i)
        check(chain->input_buffer(i, 0) == chain->output_buffer(i - 1, 0) &&
                  chain->input_buffer(i, 0) != chain->output_buffer(i, 0),
              "No step overwrites its input");

    // The final sink reads the original source after all 32 steps have executed.
    const auto monitor = graph.emplace_node<PacketSink>(mono);
    graph.connect(source, monitor);
    Engine engine(period);
    auto split = compile(graph, period);
    check(split->buffer_count() == 3 && split->input_buffer(34, 0) == split->output_buffer(0, 0),
          "A second reader keeps the source buffer live across the chain");
    engine.submit(std::move(split));
    engine.start();
    wait_for([&] { return engine.tick_position() >= 3; }, "Render the fan-out plan");
    engine.stop();
    check(graph.node<PacketSink>(sink)->sample(0) == 0.25f &&
              graph.node<PacketSink>(monitor)->sample(0) == 0.5f,
          "The final reader gets the original signal while downstream buffers are recycled");
}

void separate_pools()
{
    // Equal unit counts in different pools: 240 floats and 240 bytes per 5 ms.
    const PortSpec pcm(BandWidth::SemiSuperWide, 1, SampleFormat::S16LE);
    Graph graph;
    const auto source = graph.emplace_node<FloatSource>(rate, 1, constant_samples(0.5f));
    const auto gain = graph.emplace_node<Matrix>(rate, 1);
    const auto encode = graph.emplace_node<Convert>(mono, pcm);
    const auto decode = graph.emplace_node<Convert>(pcm, mono);
    graph.connect(source, gain);
    graph.connect(gain, encode);
    graph.connect(encode, decode);
    graph.connect(decode, graph.emplace_node<PacketSink>(mono));
    const auto plan = compile(graph, period);
    const auto units = max_block_frames(rate, period);
    const auto source_slot = plan->output_buffer(0, 0);
    const auto gain_slot = plan->output_buffer(1, 0);
    const auto pcm_slot = plan->output_buffer(2, 0);
    const auto decoded_slot = plan->output_buffer(3, 0);
    check(plan->buffer_count() == 3 && pcm_slot != source_slot && pcm_slot != gain_slot &&
              (decoded_slot == source_slot || decoded_slot == gain_slot),
          "PCM gets separate storage and the decoder reuses a released float buffer");
    check(plan->silence_bytes() == units * (sizeof(float) + 1) &&
              plan->audio_bytes() == units * (3 * sizeof(float) + 2),
          "Each pool has its own shared silence block");
}

void pool_limits()
{
    struct Sink final : NodeT<1, 0>
    {
        explicit Sink(std::size_t channels) : NodeT({PortSpec(rate, channels, SampleFormat::F32P)}, {}) {}
        void process(const ProcessContext &) noexcept override {}
    };
    // Reject both a wrapping frame count and a representable count too large for the float pool.
    const auto max = std::numeric_limits<std::size_t>::max();
    for (auto channels : {max, max / max_block_frames(rate, period)})
    {
        Graph graph;
        graph.emplace_node<Sink>(channels);
        expect_error(RetCode::TOOLARGE, [&] { compile(graph, period); });
    }
}

void detached_plan()
{
    std::unique_ptr<RenderPlan> plan;
    PacketSink *output = nullptr;
    {
        Graph graph;
        const auto source = graph.emplace_node<FloatSource>(rate, 1, constant_samples(0.25f));
        const auto sink = graph.emplace_node<PacketSink>(mono);
        graph.connect(source, sink);
        output = graph.node<PacketSink>(sink);
        plan = compile(graph, period);
    }

    Engine engine(period);
    engine.submit(std::move(plan));
    engine.start();
    wait_for([&] { return engine.tick_position() > 0; }, "The detached plan rendered");
    engine.stop();
    check(output->active && output->sample(0) == 0.25f, "The engine needs no graph to render a compiled plan");

    Graph empty;
    expect_error(RetCode::EPARAM, [&] { engine.submit(nullptr); });
    expect_error(RetCode::EPARAM, [&] { engine.submit(compile(empty, BlockPeriod::INR_10MS)); });
    check(engine.plan_generation() == 1 && engine.current_plan()->size() == 2,
          "Invalid submissions cannot replace the current plan");
    const auto retired = engine.submit(compile(empty, period));
    check(retired && retired->size() == 2 && retired->entry_at(1).node.get() == output,
          "The submitter owns the retired nodes through endpoint shutdown");
    check(engine.plan_generation() == 2 && engine.current_plan()->size() == 0, "An empty schedule is a valid plan");
}
} // namespace

int main(int argc, char **argv)
{
    return aereborn::test::run_tests(argc, argv, {{"compile_schedule", compile_schedule},
                                                {"buffer_lifetimes", buffer_lifetimes},
                                                {"separate_pools", separate_pools},
                                                {"pool_limits", pool_limits},
                                                {"detached_plan", detached_plan}});
}
