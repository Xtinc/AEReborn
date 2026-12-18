#include "tests/support/audio_fixture.h"
#include "core/frame_ring.h"
#include "plugins/dsp_nodes.h"
#include <algorithm>
#include <future>

namespace
{
using namespace aereborn;
using namespace aereborn::test;
using namespace std::chrono_literals;
const PortSpec mono(rate, 1, SampleFormat::F32P);

static_assert(SampleFormat{} == SampleFormat::F32P, "Preserve the zero-initialized sample format");
static_assert(RetCode{} == RetCode::OK && RetCode::FAILED != RetCode{}, "Status values must be distinct");
static_assert(!NodeId::make(NodeId::max_node + 1), "Oversized node identities must not wrap");
constexpr auto largest_port = NodeId::make(NodeId::max_node, NodeId::auto_port - 1);
static_assert(largest_port.node() == NodeId::max_node && largest_port.port() == NodeId::auto_port - 1,
              "The largest valid node and port must round-trip");
static_assert(largest_port[NodeId::auto_port].port() == NodeId::invalid_port, "Numeric indices cannot select auto");
static_assert(largest_port.auto_input().port() == NodeId::auto_port, "Explicit automatic input must round-trip");
static_assert(!NodeId{}.auto_input(), "An empty handle stays empty");
static_assert(largest_port[0] == largest_port.base(), "Port zero is the base node handle");

void graph_constraints()
{
    Graph other;
    Graph graph;
    Engine engine(period);
    const Graph &draft = graph;
    check(draft.draft_nodes().empty(), "A new engine has no draft nodes");
    ClockedGraph clock(graph, engine);
    const auto gate = draft.draft_nodes().front();
    expect_error(RetCode::EPARAM, [] { Engine invalid(static_cast<BlockPeriod>(0)); });
    expect_error(RetCode::ESTATE, [&] { engine.start(); });
    const auto source = graph.emplace_node<FloatSource>(rate, 1, constant_samples(0.25f));
    const auto first = graph.emplace_node<Mixer>(rate, 1, 2);
    const auto second = graph.emplace_node<Matrix>(rate, 1);
    const auto stereo = graph.emplace_node<Matrix>(rate, 2);
    const auto foreign = other.emplace_node<FloatSource>(rate, 1, constant_samples(0.25f));
    const auto sink = graph.emplace_node<PacketSink>(mono);
    const auto source_name = "Node#" + std::to_string(source.node());
    const auto mixer_name = "Mixer#" + std::to_string(first.node());
    const auto matrix_name = "Matrix#" + std::to_string(second.node());
    const auto stereo_name = "Matrix#" + std::to_string(stereo.node());
    check(draft.draft_nodes() == std::vector<NodeId>{gate, source, first, second, stereo, sink},
          "Draft IDs are ordered and include nodes outside the plan");
    check(draft.node(source) == graph.node(source) && !draft.paused(second),
          "Const draft lookup returns the current node and initial pause state");
    for (const auto absent : {NodeId{}, foreign})
    {
        expect_error(RetCode::ENODE, [&] { draft.node(absent); },
                     {"node #" + std::to_string(absent.node()) + " not found"});
        expect_error(RetCode::ENODE, [&] { draft.paused(absent); });
    }
    const auto input = connect(graph, source, first);
    connect(graph, first, second);
    connect(graph, second, sink);
    expect_error(RetCode::DUPLICATE, [&] { connect(graph, source, first); },
                 {source_name + "[0] -> " + mixer_name + "[0]: already connected"});
    expect_error(RetCode::INPUTBUSY, [&] { connect(graph, second, first); },
                 {matrix_name + "[0] -> " + mixer_name + "[0]", "input already connected to " + source_name + "[0]"});
    expect_error(RetCode::EPORT, [&] { connect(graph, source, first, 2); },
                 {mixer_name + " input port 2 out of range (count=2)"});
    expect_error(RetCode::INVFMT, [&] { connect(graph, source, stereo); },
                 {source_name + "[0](48000Hz/1ch/F32P) -> " + stereo_name + "[0](48000Hz/2ch/F32P)"});
    expect_error(RetCode::ENODE, [&] { connect(graph, foreign, first, 1); });
    expect_error(RetCode::ETYPE, [&] { graph.node<Mixer>(source); },
                 {"node #" + std::to_string(source.node()) + " (Node): unexpected node type"});
    expect_error(RetCode::INVFMT, [&] { graph.replace_node(first, std::make_unique<Mixer>(rate, 1, 3)); },
                 {"replace " + mixer_name + ": input port count mismatch (2 vs 3)"});
    expect_error(RetCode::INVFMT, [&] {
        graph.replace_node(second, std::make_unique<Matrix>(rate, 1, 2, std::initializer_list<float>{1, 1}));
    }, {"replace " + matrix_name + ": output[0] mismatch (48000Hz/1ch/F32P vs 48000Hz/2ch/F32P)"});
    graph.set_paused(second, true);
    check(draft.paused(second), "Draft queries expose a staged pause before commit");
    expect_error(RetCode::CYCLE, [&] { connect(graph, second, first, 1); },
                 {matrix_name + "[0] -> " + mixer_name + "[1]: would create a cycle"});
    graph.set_paused(second, false);
    check(!draft.paused(second), "Draft queries expose a staged resume before commit");
    commit(graph, engine);
    clock.start();
    clock.advance();
    const auto *result = graph.node<PacketSink>(sink);
    check(result->frames == 240 && result->sample(1) > 0, "Rejected edits leave the valid route active");
    graph.disconnect(input);
    clock.commit();
    clock.advance();
    check(result->sample(1) == 0, "An unconnected mixer input renders silence");
    expect_error(RetCode::ECONN, [&] { graph.disconnect(input); },
                 {"disconnect connection #" + std::to_string(input.value) + ": not found"});
    expect_error(RetCode::ECONN, [&] { graph.disconnect(first[1]); },
                 {"disconnect " + mixer_name + "[1]: input is not connected"});
    graph.remove_node(stereo);
    expect_error(RetCode::ENODE, [&] { draft.node(stereo); });
    expect_error(RetCode::ENODE, [&] { draft.paused(stereo); });
    check(draft.draft_nodes() == std::vector<NodeId>{gate, source, first, second, sink},
          "Removing a draft node preserves ID order");
}

class SplitSignal final : public NodeT<2, 2>
{
  public:
    SplitSignal() : NodeT({mono, mono}, {mono, mono}) {}

    void process(const ProcessContext &context) noexcept override
    {
        const auto first = context.inputs[0].f32p_view();
        const auto second = context.inputs[1].f32p_view();
        const auto generated = context.outputs[0].f32p_view();
        const auto copied = context.outputs[1].f32p_view();
        const bool copy = copy_enabled.load(std::memory_order_relaxed);
        for (std::size_t frame = 0; frame < copied.frames(); ++frame)
        {
            const auto sample = first.channel(0)[frame] + second.channel(0)[frame];
            generated.channel(0)[frame] = sample + 0.25f;
            copied.channel(0)[frame] = copy ? sample : 0.0f;
        }
        context.set_output_active(0, true);
        if (!copy)
            context.set_output_active(1, false);
    }

    std::atomic<bool> copy_enabled{true};
};

void composite_node_id()
{
    Graph graph;
    Engine engine(period);
    const auto source = graph.emplace_node<FloatSource>(rate, 1, constant_samples(0.25f));
    const auto split = graph.emplace_node<SplitSignal>();
    const auto mix = graph.emplace_node<Mixer>(rate, 1, 2);
    const auto sink = graph.emplace_node<PacketSink>(mono);
    graph.connect(source, split[1]);
    const auto route = graph.connect(split[1], mix[1]);
    graph.connect(mix, sink.auto_input());
    commit(graph, engine);

    expect_error(RetCode::EPORT, [&] { graph.connect(source, mix[NodeId::auto_port]); });
    expect_error(RetCode::EPORT, [&] { graph.connect(mix, source.auto_input()); }, {"has no input ports"});
    expect_error(RetCode::EPORT, [&] { graph.connect(source, mix[65536]); });
    expect_error(RetCode::EPORT, [&] { graph.connect(split[65536], mix); });
    expect_error(RetCode::EPORT, [&] { graph.connect(sink, source); });
    expect_error(RetCode::EPORT, [&] { graph.connect(mix, source); });
    expect_error(RetCode::EPORT, [&] { graph.remove_node(mix[1]); });
    expect_error(RetCode::EPORT, [&] { graph.replace_node(mix[1], std::make_unique<Mixer>(rate, 1, 2)); });
    expect_error(RetCode::EPORT, [&] { graph.set_paused(mix[1], true); });
    expect_error(RetCode::EPORT, [&] { graph.node(mix[1]); });
    const Graph &draft = graph;
    expect_error(RetCode::EPORT, [&] { draft.node(mix[1]); });
    expect_error(RetCode::EPORT, [&] { draft.paused(mix[1]); });
    check(!graph.dirty() && engine.current_plan()->contains(mix),
          "Rejected edits leave the graph intact");
    const auto connections = engine.current_plan()->routes();
    check(connections.size() == 3 && connections[1].id == route && connections[1].from == split[1] &&
              connections[1].to == mix[1],
          "The committed connection preserves both port indices");

    graph.remove_node(split);
    expect_error(RetCode::ECONN, [&] { graph.disconnect(route); });
    graph.connect(source, mix[1]);
    commit(graph, engine);
    check(engine.current_plan()->routes().size() == 2, "Removing a node clears links at nonzero ports");
}

void port_activity()
{
    Graph graph;
    Engine engine(period);
    ClockedGraph clock(graph, engine);
    const auto input = graph.emplace_node<FloatSource>(rate, 1, constant_samples(0.125f));
    const auto silence = graph.emplace_node<FloatSource>(rate, 1, constant_samples(0.0f));
    const auto split = graph.emplace_node<SplitSignal>();
    const auto mixer = graph.emplace_node<Mixer>(rate, 1, 1);
    const auto mixed = graph.emplace_node<PacketSink>(mono);
    const auto direct = graph.emplace_node<PacketSink>(mono);
    const auto copied = graph.emplace_node<PacketSink>(mono);
    const auto fanout = graph.emplace_node<PacketSink>(mono);
    const auto source = graph.emplace_node<PacketSink>(mono);
    connect(graph, input, source);
    connect(graph, split, mixer);
    connect(graph, mixer, mixed);
    connect(graph, split, direct);
    graph.connect(split[1], copied);
    graph.connect(split[1], fanout);
    commit(graph, engine);
    const auto *mixed_result = graph.node<PacketSink>(mixed);
    const auto *direct_result = graph.node<PacketSink>(direct);
    const auto *copied_result = graph.node<PacketSink>(copied);
    const auto *fanout_result = graph.node<PacketSink>(fanout);
    const auto *source_result = graph.node<PacketSink>(source);
    const auto check_gap = [&] {
        check(mixed_result->active && direct_result->active && mixed_result->sample(1) == 0.25f &&
                  direct_result->sample(1) == 0.25f,
              "An explicit active flag keeps the generated signal on both routes");
        check(!copied_result->active && !fanout_result->active && copied_result->sample(1) == 0.0f &&
                  fanout_result->sample(1) == 0.0f,
              "With all inputs inactive, both readers see the inactive default and zero samples");
    };
    const auto check_signal = [&] {
        check(source_result->active && source_result->sample(1) > 0.0f,
              "A source with no inputs defaults to active");
        check(copied_result->active && fanout_result->active &&
                  copied_result->sample(1) == source_result->sample(1) &&
                  fanout_result->sample(1) == source_result->sample(1),
              "An active second input restores the output default on both readers");
    };

    clock.start();
    clock.advance();
    check_gap();
    connect(graph, input, split, 1);
    clock.commit();
    clock.advance();
    check_signal();
    auto &copy_enabled = graph.node<SplitSignal>(split)->copy_enabled;
    copy_enabled.store(false, std::memory_order_relaxed);
    clock.advance();
    check(!copied_result->active && copied_result->sample(1) == 0.0f,
          "An inactive output clears samples left by the last active block");
    copy_enabled.store(true, std::memory_order_relaxed);
    clock.advance();
    check_signal();
    graph.set_paused(input, true);
    clock.commit();
    clock.advance();
    check_gap();
    check(!source_result->active, "A paused source leaves its directly connected sink inactive");
    connect(graph, silence, split);
    clock.commit();
    clock.advance();
    check(copied_result->active && fanout_result->active && copied_result->sample(1) == 0.0f,
          "An active first input propagates even when its samples are all zero");
    graph.set_paused(input, false);
    clock.commit();
    clock.advance();
    check_signal();
}

class PreparingGain final : public NodeT<1, 1>
{
  public:
    PreparingGain() : NodeT({mono}, {mono}) {}
    void prepare(BlockPeriod) override
    {
        ++prepares;
        if (fail)
            throw Error(RetCode::IOFAILED);
    }
    void process(const ProcessContext &context) noexcept override
    {
        ++calls;
        const auto input = context.inputs[0].f32p_view();
        const auto output = context.outputs[0].f32p_view();
        for (std::size_t frame = 0; frame < output.frames(); ++frame)
            output.channel(0)[frame] = 2.0f * input.channel(0)[frame];
    }
    void reset() noexcept override { ++resets; }

    bool fail = true;
    std::size_t prepares = 0, calls = 0, resets = 0;
};

void commit_failure_and_retry()
{
    Graph graph;
    Engine engine(period);
    ClockedGraph clock(graph, engine);
    const auto source = graph.emplace_node<FloatSource>(rate, 1, [](std::uint64_t, std::size_t) { return 0.125f; });
    const auto sink = graph.emplace_node<PacketSink>(mono);
    const auto direct = connect(graph, source, sink);
    check(commit(graph, engine), "The first commit publishes a plan");
    const auto original_generation = engine.plan_generation();
    check(!commit(graph, engine), "An unchanged commit skips publication");
    check(engine.plan_generation() == original_generation && !graph.dirty(),
          "An unchanged commit retains the active plan generation");
    auto *result = graph.node<PacketSink>(sink);
    clock.start();
    clock.advance();
    check(result->sample(1) == 0.125f, "The original graph is committed");
    const auto inserted = graph.emplace_node<PreparingGain>();
    auto *processor = graph.node<PreparingGain>(inserted);
    graph.disconnect(direct);
    connect(graph, source, inserted);
    connect(graph, inserted, sink);
    expect_error(RetCode::IOFAILED, [&] { commit(graph, engine); });
    const auto old_connections = engine.current_plan()->routes();
    check(old_connections.size() == 1 && old_connections[0].id == direct &&
              engine.plan_generation() == original_generation && graph.dirty(),
          "A failed commit preserves the published connections and generation");
    clock.advance();
    check(result->sample(1) == 0.125f && processor->calls == 0, "Failed preparation leaves the old plan live");
    processor->fail = false;
    clock.commit();
    clock.advance();
    check(result->sample(1) == 0.25f && processor->calls > 0, "Retry publishes the complete new route");
    graph.set_paused(inserted, true);
    clock.commit();
    const auto calls = processor->calls;
    clock.advance();
    check(result->sample(1) == 0 && processor->calls == calls, "Pause drops the branch from the current plan");
    graph.set_paused(inserted, false);
    clock.commit();
    clock.advance();
    check(result->sample(1) == 0.25f && processor->prepares == 2 && processor->resets == 1,
          "Resume resets the processor without preparing it again");
    graph.set_paused(inserted, true);
    graph.set_paused(inserted, false);
    clock.commit();
    check(processor->resets == 1, "A node retained across publication is not reset");
    clock.stop();
    engine.reset();
    check(engine.tick_position() == 0 && processor->resets == 2, "Reset restarts graph time and node state");
    auto replacement = std::make_unique<PreparingGain>();
    replacement->fail = false;
    const auto *new_processor = replacement.get();
    graph.replace_node(inserted, std::move(replacement));
    const Graph &draft = graph;
    check(draft.node(inserted) == new_processor && !draft.paused(inserted),
          "Const draft lookup sees the replacement before publication");
    const auto planned_processor = [&] { return engine.current_plan()->find(inserted)->node.get(); };
    check(planned_processor() == processor, "The active plan keeps the old instance through a draft replacement");
    const auto generation_before_replace = engine.plan_generation();
    commit(graph, engine);
    check(planned_processor() == new_processor && engine.plan_generation() == generation_before_replace + 1,
          "Publication changes the borrowed instance and generation together");
}

class InFlightSink final : public NodeT<1, 0>
{
  public:
    InFlightSink(std::promise<void> &entered, std::shared_future<void> release, std::atomic<bool> &destroyed)
        : NodeT({mono}, {}), entered_(entered), release_(std::move(release)), destroyed_(destroyed)
    {
    }
    ~InFlightSink() override { destroyed_.store(true); }

    void process(const ProcessContext &) noexcept override
    {
        if (!reported_)
        {
            reported_ = true;
            entered_.set_value();
            release_.wait_for(3s);
        }
    }

  private:
    std::promise<void> &entered_;
    std::shared_future<void> release_;
    std::atomic<bool> &destroyed_;
    bool reported_ = false;
};

void clock_boundary_barriers()
{
    for (const bool submitting : {false, true})
    {
        std::promise<void> entered, release;
        std::atomic<bool> destroyed{false};
        Graph graph;
        Engine engine(period);
        const auto sink = graph.emplace_node<InFlightSink>(entered, release.get_future().share(), destroyed);
        commit(graph, engine);
        engine.start();
        check(entered.get_future().wait_for(2s) == std::future_status::ready, "The old plan enters rendering");
        graph.remove_node(sink);
        std::promise<void> calling;
        auto started = calling.get_future();
        auto completion = std::async(std::launch::async, [&] {
            calling.set_value();
            if (submitting)
                commit(graph, engine);
            else
                engine.stop();
        });
        started.wait();
        const auto blocked = completion.wait_for(25ms) == std::future_status::timeout;
        const auto alive = !destroyed.load();
        release.set_value();
        completion.get();
        check(blocked && alive, "Control waits until the in-flight block releases the old node");
        if (!submitting)
            commit(graph, engine);
        check(destroyed.load(), "Committing the removal releases the node");
    }
}

void fractional_frames_and_ring_wrap()
{
    const PortSpec spec(BandWidth::CDQuality, 2, SampleFormat::F32P);
    check(spec.valid() && !PortSpec{}.valid(), "Only the configured port has a valid format");
    check(max_block_frames(spec.bandwidth, period) == 221, "Capacity covers the largest fractional block");
    check(frames_floor(spec.bandwidth, 5ms) == 220 && frames_ceil(spec.bandwidth, 5000us) == 221 &&
              frames_floor(BandWidth::HalfCD, 2ms) == 44 && frames_ceil(BandWidth::HalfCD, 2000us) == 45,
          "Time conversions honor the requested rounding at fractional sample rates");
    const auto callback_duration = frame_duration_ceil(spec.bandwidth, 221);
    check(callback_duration == 5012us && frames_floor(spec.bandwidth, callback_duration) == 221 &&
              frames_floor(spec.bandwidth, callback_duration - 1us) == 220,
          "A callback duration rounds up to the first microsecond covering its full frame count");
    std::size_t total = 0;
    for (std::uint64_t tick = 0; tick < 200; ++tick)
    {
        const auto frames = block_frames(spec.bandwidth, period, tick);
        check(frames == (tick % 2 ? 220 : 221), "44100 Hz alternates 221 and 220 frames per tick");
        total += frames;
        check(frame_position(spec.bandwidth, period, tick + 1) == total, "Frame positions agree with accumulated blocks");
    }
    check(total == 44100, "The graph advances exactly one second of fractional blocks");
    static_assert(sizeof(FrameRing) >= 2 * AEREBORN_CACHELINE_SIZE,
                  "FrameRing cursors must be isolated across cache lines");
    FrameRing ring;
    ring.prepare(2, 5);
    Buffer input, output;
    input.resize(2, 8);
    output.resize(2, 5);
    auto source = input.block(8);
    auto result = output.block(5);
    for (std::size_t frame = 0; frame < 8; ++frame)
        for (std::size_t ch = 0; ch < 2; ++ch)
            source.channel(ch)[frame] = static_cast<float>(10 * ch + frame);
    check(ring.write(source) == 5 && ring.read(result.subblock(0, 3)) == 3 &&
              ring.write(source.subblock(5, 3)) == 3 && ring.read(result) == 5 && !ring.available(),
          "A full ring accepts only the free prefix and wraps across the storage boundary");
    for (std::size_t frame = 0; frame < 5; ++frame)
        for (std::size_t ch = 0; ch < 2; ++ch)
            check(result.channel(ch)[frame] == source.channel(ch)[frame + 3], "Planar ring wrap preserves channel order");
}

template <std::size_t N> struct WideNode final : NodeT<N, N>
{
    explicit WideNode(const std::array<PortSpec, N> &ports) : NodeT<N, N>(ports, ports) {}
    void process(const ProcessContext &) noexcept override {}
};

void port_mute_routing()
{
    Graph graph;
    Engine engine(period);
    ClockedGraph clock(graph, engine);
    const auto src_a = graph.emplace_node<FloatSource>(rate, 1, constant_samples(0.5f));
    const auto src_b = graph.emplace_node<FloatSource>(rate, 1, constant_samples(0.25f));
    const auto mixer = graph.emplace_node<Mixer>(rate, 1, 2);
    const auto direct_a = graph.emplace_node<PacketSink>(mono);
    const auto direct_b = graph.emplace_node<PacketSink>(mono);
    const auto mixed_out = graph.emplace_node<PacketSink>(mono);
    graph.connect(src_a, direct_a);
    graph.connect(src_a, direct_b);
    graph.connect(src_a, mixer[0]);
    graph.connect(src_b, mixer[1]);
    graph.connect(mixer, mixed_out);
    graph.node<Mixer>(mixer)->set_high_priority(1, true);
    commit(graph, engine);

    const auto &input_mutes = graph.entry(direct_a).input_mutes;
    const auto &output_mutes = graph.entry(src_a).output_mutes;
    expect_error(RetCode::ENODE, [&] { graph.set_imute(NodeId::make(999999), true); });
    expect_error(RetCode::ENODE, [&] { graph.set_omute(NodeId::make(999999), true); });
    expect_error(RetCode::EPORT, [&] { graph.set_imute(src_a, true); });
    expect_error(RetCode::EPORT, [&] { graph.set_omute(direct_a, true); });
    expect_error(RetCode::EPORT, [&] { graph.set_imute(mixer[2], true); });
    expect_error(RetCode::EPORT, [&] { graph.set_omute(src_a[1], true); });
    check(!graph.dirty() && !input_mutes.snapshot()[0] && !output_mutes.snapshot()[0],
          "Invalid port mute calls fail cleanly without dirtying the draft");

    const auto *sink_a = graph.node<PacketSink>(direct_a);
    const auto *sink_b = graph.node<PacketSink>(direct_b);
    const auto *sink_mix = graph.node<PacketSink>(mixed_out);
    const auto *source_a = graph.node<FloatSource>(src_a);
    clock.start();

    clock.advance();
    clock.advance(); // Allow the priority fade to settle.
    check(sink_a->active && sink_a->sample(0) == 0.5f && sink_b->active && sink_b->sample(0) == 0.5f,
          "Fan-out branches receive the active source");
    check(sink_mix->active && sink_mix->sample(0) == 0.25f && graph.node<Mixer>(mixer)->suppressed(0),
          "Active high-priority input suppresses normal input");

    graph.set_imute(direct_a, true);
    check(!graph.dirty() && input_mutes.snapshot()[0], "imute takes effect without dirtying draft");
    clock.advance();
    check(!sink_a->active && sink_a->sample(0) == 0.0f && sink_b->active && sink_b->sample(0) == 0.5f,
          "imute silences only the targeted input port with zeros");

    graph.set_imute(mixer[1], true);
    clock.advance();
    clock.advance(); // Allow the priority fade to settle.
    check(!graph.node<Mixer>(mixer)->suppressed(0) && sink_mix->sample(0) == 0.5f,
          "imute on a Mixer high-priority input releases suppression");

    const auto calls_before = source_a->calls;
    graph.set_imute(direct_a, false);
    graph.set_omute(src_a, true);
    check(!graph.dirty() && output_mutes.snapshot()[0], "omute takes effect without dirtying draft");
    clock.advance();
    check(source_a->calls == calls_before + 1 && !sink_a->active && sink_a->sample(0) == 0.0f &&
              !sink_b->active && sink_b->sample(0) == 0.0f && !sink_mix->active && sink_mix->sample(0) == 0.0f,
          "omute silences every downstream branch with zero samples while upstream keeps running");

    graph.set_omute(src_a, false);
    graph.set_imute(mixer[1], false);
    clock.advance();
    check(sink_a->active && sink_a->sample(0) == 0.5f && sink_b->active && sink_b->sample(0) == 0.5f,
          "Clearing omute immediately restores downstream branches");

    graph.set_imute(direct_a, true);
    graph.set_omute(src_a, true);
    clock.stop();
    engine.reset();
    check(input_mutes.snapshot()[0] && output_mutes.snapshot()[0], "Engine::reset preserves port mute state");
    graph.replace_node(src_a, std::make_unique<FloatSource>(rate, 1, constant_samples(0.5f)));
    check(graph.entry(src_a).output_mutes.snapshot().none(), "replace_node starts the replacement unmuted");

    std::array<PortSpec, max_node_ports> ports;
    ports.fill(mono);
    const auto wide = graph.emplace_node<WideNode<max_node_ports>>(ports);
    const auto &entry = graph.entry(wide);
    const auto last = wide[max_node_ports - 1];
    graph.set_imute(wide, true);
    graph.set_imute(last, true);
    graph.set_omute(last, true);
    const auto inputs = entry.input_mutes.snapshot();
    const auto outputs = entry.output_mutes.snapshot();
    check(inputs[0] && inputs[last.port()] && !outputs[0] && outputs[last.port()],
          "The first and last ports have independent input and output mutes");
    graph.set_imute(last, false);
    graph.set_omute(last, false);
    check(entry.input_mutes.snapshot() == PortMask{1} && entry.output_mutes.snapshot().none(),
          "Clearing the highest mute bit preserves other ports");
    expect_error(RetCode::EPORT, [&] { graph.set_imute(wide[max_node_ports], true); });
    expect_error(RetCode::EPORT, [&] { graph.set_omute(wide[max_node_ports], true); });

    std::array<PortSpec, max_node_ports + 1> too_many;
    too_many.fill(mono);
    expect_error(RetCode::TOOLARGE, [&] { graph.emplace_node<WideNode<max_node_ports + 1>>(too_many); });
}
} // namespace

int main(int argc, char **argv)
{
    return aereborn::test::run_tests(argc, argv, {{"graph_constraints", graph_constraints},
                                                {"composite_node_id", composite_node_id},
                                                {"port_activity", port_activity},
                                                {"commit_failure_and_retry", commit_failure_and_retry},
                                                {"clock_boundary_barriers", clock_boundary_barriers},
                                                {"fractional_frames_and_ring_wrap", fractional_frames_and_ring_wrap},
                                                {"port_mute_routing", port_mute_routing}});
}
