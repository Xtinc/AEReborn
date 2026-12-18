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
    Engine engine(period), other(period);
    const Engine &draft = engine;
    check(draft.draft_nodes().empty(), "A new engine has no draft nodes");
    ClockedGraph clock(engine);
    const auto gate = draft.draft_nodes().front();
    expect_error(RetCode::EPARAM, [] { Engine invalid(static_cast<BlockPeriod>(0)); });
    expect_error(RetCode::ESTATE, [&] { engine.start(); });
    const auto source = engine.emplace_node<FloatSource>(rate, 1, constant_samples(0.25f));
    const auto first = engine.emplace_node<Mixer>(rate, 1, 2);
    const auto second = engine.emplace_node<Matrix>(rate, 1);
    const auto stereo = engine.emplace_node<Matrix>(rate, 2);
    const auto foreign = other.emplace_node<FloatSource>(rate, 1, constant_samples(0.25f));
    const auto sink = engine.emplace_node<PacketSink>(mono);
    const auto source_name = "Node#" + std::to_string(source.node());
    const auto mixer_name = "Mixer#" + std::to_string(first.node());
    const auto matrix_name = "Matrix#" + std::to_string(second.node());
    const auto stereo_name = "Matrix#" + std::to_string(stereo.node());
    check(draft.draft_nodes() == std::vector<NodeId>{gate, source, first, second, stereo, sink},
          "Draft IDs are ordered and include nodes outside the plan");
    check(draft.node(source) == engine.node(source) && !draft.paused(second),
          "Const draft lookup returns the current node and initial pause state");
    for (const auto absent : {NodeId{}, foreign})
    {
        expect_error(RetCode::ENODE, [&] { draft.node(absent); },
                     {"node #" + std::to_string(absent.node()) + " not found"});
        expect_error(RetCode::ENODE, [&] { draft.paused(absent); });
    }
    const auto input = connect(engine, source, first);
    connect(engine, first, second);
    connect(engine, second, sink);
    expect_error(RetCode::DUPLICATE, [&] { connect(engine, source, first); },
                 {source_name + "[0] -> " + mixer_name + "[0]: already connected"});
    expect_error(RetCode::INPUTBUSY, [&] { connect(engine, second, first); },
                 {matrix_name + "[0] -> " + mixer_name + "[0]", "input already connected to " + source_name + "[0]"});
    expect_error(RetCode::EPORT, [&] { connect(engine, source, first, 2); },
                 {mixer_name + " input port 2 out of range (count=2)"});
    expect_error(RetCode::INVFMT, [&] { connect(engine, source, stereo); },
                 {source_name + "[0](48000Hz/1ch/F32P) -> " + stereo_name + "[0](48000Hz/2ch/F32P)"});
    expect_error(RetCode::ENODE, [&] { connect(engine, foreign, first, 1); });
    expect_error(RetCode::ETYPE, [&] { engine.node<Mixer>(source); },
                 {"node #" + std::to_string(source.node()) + " (Node): unexpected node type"});
    expect_error(RetCode::INVFMT, [&] { engine.replace_node(first, std::make_unique<Mixer>(rate, 1, 3)); },
                 {"replace " + mixer_name + ": input port count mismatch (2 vs 3)"});
    expect_error(RetCode::INVFMT, [&] {
        engine.replace_node(second, std::make_unique<Matrix>(rate, 1, 2, std::initializer_list<float>{1, 1}));
    }, {"replace " + matrix_name + ": output[0] mismatch (48000Hz/1ch/F32P vs 48000Hz/2ch/F32P)"});
    engine.set_paused(second, true);
    check(draft.paused(second), "Draft queries expose a staged pause before commit");
    expect_error(RetCode::CYCLE, [&] { connect(engine, second, first, 1); },
                 {matrix_name + "[0] -> " + mixer_name + "[1]: would create a cycle"});
    engine.set_paused(second, false);
    check(!draft.paused(second), "Draft queries expose a staged resume before commit");
    engine.commit();
    clock.start();
    clock.advance();
    const auto *result = engine.node<PacketSink>(sink);
    check(result->frames == 240 && result->sample(1) > 0, "Rejected edits leave the valid route active");
    engine.disconnect(input);
    clock.commit();
    clock.advance();
    check(result->sample(1) == 0, "An unconnected mixer input renders silence");
    expect_error(RetCode::ECONN, [&] { engine.disconnect(input); },
                 {"disconnect connection #" + std::to_string(input.value) + ": not found"});
    expect_error(RetCode::ECONN, [&] { engine.disconnect(first[1]); },
                 {"disconnect " + mixer_name + "[1]: input is not connected"});
    engine.remove_node(stereo);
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
    Engine engine(period);
    const auto source = engine.emplace_node<FloatSource>(rate, 1, constant_samples(0.25f));
    const auto split = engine.emplace_node<SplitSignal>();
    const auto mix = engine.emplace_node<Mixer>(rate, 1, 2);
    const auto sink = engine.emplace_node<PacketSink>(mono);
    engine.connect(source, split[1]);
    const auto route = engine.connect(split[1], mix[1]);
    engine.connect(mix, sink.auto_input());
    engine.commit();

    expect_error(RetCode::EPORT, [&] { engine.connect(source, mix[NodeId::auto_port]); });
    expect_error(RetCode::EPORT, [&] { engine.connect(mix, source.auto_input()); }, {"has no input ports"});
    expect_error(RetCode::EPORT, [&] { engine.connect(source, mix[65536]); });
    expect_error(RetCode::EPORT, [&] { engine.connect(split[65536], mix); });
    expect_error(RetCode::EPORT, [&] { engine.connect(sink, source); });
    expect_error(RetCode::EPORT, [&] { engine.connect(mix, source); });
    expect_error(RetCode::EPORT, [&] { engine.remove_node(mix[1]); });
    expect_error(RetCode::EPORT, [&] { engine.replace_node(mix[1], std::make_unique<Mixer>(rate, 1, 2)); });
    expect_error(RetCode::EPORT, [&] { engine.set_paused(mix[1], true); });
    expect_error(RetCode::EPORT, [&] { engine.node(mix[1]); });
    const Engine &draft = engine;
    expect_error(RetCode::EPORT, [&] { draft.node(mix[1]); });
    expect_error(RetCode::EPORT, [&] { draft.paused(mix[1]); });
    const auto plan = engine.plan_nodes();
    check(!engine.dirty() && std::find(plan.begin(), plan.end(), mix) != plan.end(),
          "Rejected edits leave the graph intact");
    const auto connections = engine.plan_connections();
    check(connections.size() == 3 && connections[1].id == route && connections[1].from == split[1] &&
              connections[1].to == mix[1],
          "The committed connection preserves both port indices");

    engine.remove_node(split);
    expect_error(RetCode::ECONN, [&] { engine.disconnect(route); });
    engine.connect(source, mix[1]);
    engine.commit();
    check(engine.plan_connections().size() == 2, "Removing a node clears links at nonzero ports");
}

void port_activity()
{
    Engine engine(period);
    ClockedGraph clock(engine);
    const auto input = engine.emplace_node<FloatSource>(rate, 1, constant_samples(0.125f));
    const auto silence = engine.emplace_node<FloatSource>(rate, 1, constant_samples(0.0f));
    const auto split = engine.emplace_node<SplitSignal>();
    const auto mixer = engine.emplace_node<Mixer>(rate, 1, 1);
    const auto mixed = engine.emplace_node<PacketSink>(mono);
    const auto direct = engine.emplace_node<PacketSink>(mono);
    const auto copied = engine.emplace_node<PacketSink>(mono);
    const auto fanout = engine.emplace_node<PacketSink>(mono);
    const auto source = engine.emplace_node<PacketSink>(mono);
    connect(engine, input, source);
    connect(engine, split, mixer);
    connect(engine, mixer, mixed);
    connect(engine, split, direct);
    engine.connect(split[1], copied);
    engine.connect(split[1], fanout);
    engine.commit();
    const auto *mixed_result = engine.node<PacketSink>(mixed);
    const auto *direct_result = engine.node<PacketSink>(direct);
    const auto *copied_result = engine.node<PacketSink>(copied);
    const auto *fanout_result = engine.node<PacketSink>(fanout);
    const auto *source_result = engine.node<PacketSink>(source);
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
    connect(engine, input, split, 1);
    clock.commit();
    clock.advance();
    check_signal();
    auto &copy_enabled = engine.node<SplitSignal>(split)->copy_enabled;
    copy_enabled.store(false, std::memory_order_relaxed);
    clock.advance();
    check(!copied_result->active && copied_result->sample(1) == 0.0f,
          "An inactive output clears samples left by the last active block");
    copy_enabled.store(true, std::memory_order_relaxed);
    clock.advance();
    check_signal();
    engine.set_paused(input, true);
    clock.commit();
    clock.advance();
    check_gap();
    check(!source_result->active, "A paused source leaves its directly connected sink inactive");
    connect(engine, silence, split);
    clock.commit();
    clock.advance();
    check(copied_result->active && fanout_result->active && copied_result->sample(1) == 0.0f,
          "An active first input propagates even when its samples are all zero");
    engine.set_paused(input, false);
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
    Engine engine(period);
    ClockedGraph clock(engine);
    const auto source = engine.emplace_node<FloatSource>(rate, 1, [](std::uint64_t, std::size_t) { return 0.125f; });
    const auto sink = engine.emplace_node<PacketSink>(mono);
    const auto direct = connect(engine, source, sink);
    check(engine.commit(), "The first commit publishes a plan");
    const auto original_generation = engine.plan_generation();
    check(!engine.commit(), "An unchanged commit skips publication");
    check(engine.plan_generation() == original_generation && !engine.dirty(),
          "An unchanged commit retains the active plan generation");
    auto *result = engine.node<PacketSink>(sink);
    clock.start();
    clock.advance();
    check(result->sample(1) == 0.125f, "The original graph is committed");
    const auto inserted = engine.emplace_node<PreparingGain>();
    auto *processor = engine.node<PreparingGain>(inserted);
    engine.disconnect(direct);
    connect(engine, source, inserted);
    connect(engine, inserted, sink);
    expect_error(RetCode::IOFAILED, [&] { engine.commit(); });
    const auto old_connections = engine.plan_connections();
    check(old_connections.size() == 1 && old_connections[0].id == direct &&
              engine.plan_generation() == original_generation && engine.dirty(),
          "A failed commit preserves the published connections and generation");
    clock.advance();
    check(result->sample(1) == 0.125f && processor->calls == 0, "Failed preparation leaves the old plan live");
    processor->fail = false;
    clock.commit();
    clock.advance();
    check(result->sample(1) == 0.25f && processor->calls > 0, "Retry publishes the complete new route");
    engine.set_paused(inserted, true);
    clock.commit();
    const auto calls = processor->calls;
    clock.advance();
    check(result->sample(1) == 0 && processor->calls == calls, "Pause drops the branch from the current plan");
    engine.set_paused(inserted, false);
    clock.commit();
    clock.advance();
    check(result->sample(1) == 0.25f && processor->prepares == 2 && processor->resets == 1,
          "Resume resets the processor without preparing it again");
    engine.set_paused(inserted, true);
    engine.set_paused(inserted, false);
    clock.commit();
    check(processor->resets == 1, "A node retained across publication is not reset");
    clock.stop();
    engine.reset();
    check(engine.tick_position() == 0 && processor->resets == 2, "Reset restarts graph time and node state");
    auto replacement = std::make_unique<PreparingGain>();
    replacement->fail = false;
    const auto *new_processor = replacement.get();
    engine.replace_node(inserted, std::move(replacement));
    const Engine &draft = engine;
    check(draft.node(inserted) == new_processor && !draft.paused(inserted),
          "Const draft lookup sees the replacement before publication");
    const auto planned_processor = [&]() -> const Node * {
        const auto nodes = engine.plan_nodes();
        const auto position = std::find(nodes.begin(), nodes.end(), inserted);
        return position == nodes.end() ? nullptr
                                       : &engine.plan_node_at(static_cast<std::size_t>(position - nodes.begin()));
    };
    check(planned_processor() == processor, "The active plan keeps the old instance through a draft replacement");
    const auto generation_before_replace = engine.plan_generation();
    engine.commit();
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
    for (const bool commit : {false, true})
    {
        std::promise<void> entered, release;
        std::atomic<bool> destroyed{false};
        Engine engine(period);
        const auto sink = engine.emplace_node<InFlightSink>(entered, release.get_future().share(), destroyed);
        engine.commit();
        engine.start();
        check(entered.get_future().wait_for(2s) == std::future_status::ready, "The old plan enters rendering");
        engine.remove_node(sink);
        std::promise<void> calling;
        auto started = calling.get_future();
        auto completion = std::async(std::launch::async, [&] {
            calling.set_value();
            if (commit)
                engine.commit();
            else
                engine.stop();
        });
        started.wait();
        const auto blocked = completion.wait_for(25ms) == std::future_status::timeout;
        const auto alive = !destroyed.load();
        release.set_value();
        completion.get();
        check(blocked && alive, "Control waits until the in-flight block releases the old node");
        if (!commit)
            engine.commit();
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
    Engine engine(period);
    ClockedGraph clock(engine);
    const auto src_a = engine.emplace_node<FloatSource>(rate, 1, constant_samples(0.5f));
    const auto src_b = engine.emplace_node<FloatSource>(rate, 1, constant_samples(0.25f));
    const auto mixer = engine.emplace_node<Mixer>(rate, 1, 2);
    const auto direct_a = engine.emplace_node<PacketSink>(mono);
    const auto direct_b = engine.emplace_node<PacketSink>(mono);
    const auto mixed_out = engine.emplace_node<PacketSink>(mono);
    engine.connect(src_a, direct_a);
    engine.connect(src_a, direct_b);
    engine.connect(src_a, mixer[0]);
    engine.connect(src_b, mixer[1]);
    engine.connect(mixer, mixed_out);
    engine.node<Mixer>(mixer)->set_high_priority(1, true);
    engine.commit();

    const auto &input_mutes = engine.draft_entry(direct_a).input_mutes;
    const auto &output_mutes = engine.draft_entry(src_a).output_mutes;
    expect_error(RetCode::ENODE, [&] { engine.set_imute(NodeId::make(999999), true); });
    expect_error(RetCode::ENODE, [&] { engine.set_omute(NodeId::make(999999), true); });
    expect_error(RetCode::EPORT, [&] { engine.set_imute(src_a, true); });
    expect_error(RetCode::EPORT, [&] { engine.set_omute(direct_a, true); });
    expect_error(RetCode::EPORT, [&] { engine.set_imute(mixer[2], true); });
    expect_error(RetCode::EPORT, [&] { engine.set_omute(src_a[1], true); });
    check(!engine.dirty() && !input_mutes.snapshot()[0] && !output_mutes.snapshot()[0],
          "Invalid port mute calls fail cleanly without dirtying the draft");

    const auto *sink_a = engine.node<PacketSink>(direct_a);
    const auto *sink_b = engine.node<PacketSink>(direct_b);
    const auto *sink_mix = engine.node<PacketSink>(mixed_out);
    const auto *source_a = engine.node<FloatSource>(src_a);
    clock.start();

    clock.advance();
    clock.advance(); // Allow the priority fade to settle.
    check(sink_a->active && sink_a->sample(0) == 0.5f && sink_b->active && sink_b->sample(0) == 0.5f,
          "Fan-out branches receive the active source");
    check(sink_mix->active && sink_mix->sample(0) == 0.25f && engine.node<Mixer>(mixer)->suppressed(0),
          "Active high-priority input suppresses normal input");

    engine.set_imute(direct_a, true);
    check(!engine.dirty() && input_mutes.snapshot()[0], "imute takes effect without dirtying draft");
    clock.advance();
    check(!sink_a->active && sink_a->sample(0) == 0.0f && sink_b->active && sink_b->sample(0) == 0.5f,
          "imute silences only the targeted input port with zeros");

    engine.set_imute(mixer[1], true);
    clock.advance();
    clock.advance(); // Allow the priority fade to settle.
    check(!engine.node<Mixer>(mixer)->suppressed(0) && sink_mix->sample(0) == 0.5f,
          "imute on a Mixer high-priority input releases suppression");

    const auto calls_before = source_a->calls;
    engine.set_imute(direct_a, false);
    engine.set_omute(src_a, true);
    check(!engine.dirty() && output_mutes.snapshot()[0], "omute takes effect without dirtying draft");
    clock.advance();
    check(source_a->calls == calls_before + 1 && !sink_a->active && sink_a->sample(0) == 0.0f &&
              !sink_b->active && sink_b->sample(0) == 0.0f && !sink_mix->active && sink_mix->sample(0) == 0.0f,
          "omute silences every downstream branch with zero samples while upstream keeps running");

    engine.set_omute(src_a, false);
    engine.set_imute(mixer[1], false);
    clock.advance();
    check(sink_a->active && sink_a->sample(0) == 0.5f && sink_b->active && sink_b->sample(0) == 0.5f,
          "Clearing omute immediately restores downstream branches");

    engine.set_imute(direct_a, true);
    engine.set_omute(src_a, true);
    clock.stop();
    engine.reset();
    check(input_mutes.snapshot()[0] && output_mutes.snapshot()[0], "Engine::reset preserves port mute state");
    engine.replace_node(src_a, std::make_unique<FloatSource>(rate, 1, constant_samples(0.5f)));
    check(engine.draft_entry(src_a).output_mutes.snapshot().none(), "replace_node starts the replacement unmuted");

    std::array<PortSpec, max_node_ports> ports;
    ports.fill(mono);
    const auto wide = engine.emplace_node<WideNode<max_node_ports>>(ports);
    const auto &entry = engine.draft_entry(wide);
    const auto last = wide[max_node_ports - 1];
    engine.set_imute(wide, true);
    engine.set_imute(last, true);
    engine.set_omute(last, true);
    const auto inputs = entry.input_mutes.snapshot();
    const auto outputs = entry.output_mutes.snapshot();
    check(inputs[0] && inputs[last.port()] && !outputs[0] && outputs[last.port()],
          "The first and last ports have independent input and output mutes");
    engine.set_imute(last, false);
    engine.set_omute(last, false);
    check(entry.input_mutes.snapshot() == PortMask{1} && entry.output_mutes.snapshot().none(),
          "Clearing the highest mute bit preserves other ports");
    expect_error(RetCode::EPORT, [&] { engine.set_imute(wide[max_node_ports], true); });
    expect_error(RetCode::EPORT, [&] { engine.set_omute(wide[max_node_ports], true); });

    std::array<PortSpec, max_node_ports + 1> too_many;
    too_many.fill(mono);
    expect_error(RetCode::TOOLARGE, [&] { engine.emplace_node<WideNode<max_node_ports + 1>>(too_many); });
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
