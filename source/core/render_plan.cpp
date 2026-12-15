#include "audio_engine.h"
#include <algorithm>
#include <cassert>

using namespace aereborn;

namespace
{

std::size_t pool_units_per_channel(SampleFormat format, std::size_t frames) noexcept
{
    return format == SampleFormat::F32P ? frames : frames * sample_bytes(format);
}

struct PoolSize
{
    const std::size_t limit;
    std::size_t outputs = 0;
    std::size_t silence = 0;
    std::size_t offset = 0;

    void count(PortSpec spec, BlockPeriod period, bool input)
    {
        const auto units = pool_units_per_channel(spec.format, max_block_frames(spec.bandwidth, period));
        const auto available = input ? limit - outputs : limit - outputs - silence;
        if (spec.channels > available / units)
            throw Error(RetCode::TOOLARGE);
        const auto size = spec.channels * units;
        if (input)
            silence = std::max(silence, size);
        else
            outputs += size;
    }
};
struct PoolLayout
{
    PoolSize floats;
    PoolSize bytes;
    std::size_t input_count = 0;
    std::size_t output_count = 0;

    PoolSize &for_format(SampleFormat format) noexcept
    {
        return format == SampleFormat::F32P ? floats : bytes;
    }
};

template <class T>
View<T> port_range(T *data, std::size_t first, std::size_t count) noexcept
{
    if (count == 0)
        return {};
    return {data + first, count};
}

} // namespace

/// @brief Own the fixed render steps, block views, buffers and node lifetimes for one plan.
struct Engine::RenderPlan
{
    struct Step
    {
        const NodeEntry *entry;
        std::size_t first_input;
        std::size_t input_count;
        std::size_t first_output;
        std::size_t output_count;
    };

    OBBlock block(PortSpec spec, std::size_t frames, std::size_t offset) noexcept
    {
        auto *data = spec.format == SampleFormat::F32P
                         ? reinterpret_cast<std::uint8_t *>(float_pool.data() + offset)
                         : byte_pool.data() + offset;
        return {data, spec, frames};
    }

    void render(BlockPeriod period, std::uint64_t tick, std::chrono::steady_clock::time_point tick_time) noexcept
    {
        if (has_fractional_ports)
        {
            const auto refresh_frames = [period, tick](auto &block) noexcept {
                const auto spec = block.spec();
                block = {block.byte_view().data(), spec, block_frames(spec.bandwidth, period, tick)};
            };
            for (auto &input : inputs)
                refresh_frames(input);
            for (auto &output : outputs)
                refresh_frames(output);
        }

        for (const auto &step : steps)
        {
            const auto input_mutes = step.entry->input_mutes.snapshot();
            std::uint8_t active = step.input_count == 0;
            for (std::size_t port = 0; port < step.input_count; ++port)
            {
                const auto i = step.first_input + port;
                const auto src = input_sources[i];
                const std::uint8_t enabled = (output_active[src] && !input_mutes[port]) ? 1 : 0;
                active |= enabled;
                // Inputs start on silence. Rebind only when the effective activity changes.
                if (input_active[i] != enabled)
                {
                    input_active[i] = enabled;
                    const auto &source = outputs[src - 1];
                    inputs[i] = enabled ? source : block(source.spec(), source.frames(), 0);
                }
            }

            const auto output_flags = port_range(output_active.data() + 1, step.first_output, step.output_count);
            for (auto &flag : output_flags)
                flag = active != 0;
            step.entry->node->process({period, tick,
                                       port_range(inputs.data(), step.first_input, step.input_count),
                                       port_range(outputs.data(), step.first_output, step.output_count),
                                       port_range(input_active.data(), step.first_input, step.input_count),
                                       output_flags, tick_time});
            const auto output_mutes = step.entry->output_mutes.snapshot();
            if (output_mutes.any())
            {
                for (std::size_t port = 0; port < step.output_count; ++port)
                    if (output_mutes[port])
                        output_flags[port] = 0;
            }
        }
    }

    bool has_fractional_ports = false;
    // The zero-filled prefix of each pool is shared by inactive inputs.
    std::vector<float> float_pool;
    std::vector<std::uint8_t> byte_pool;
    std::vector<IBBlock> inputs;
    std::vector<OBBlock> outputs;
    std::vector<std::uint8_t> input_active;
    std::vector<std::uint8_t> output_active; // Slot zero is shared by inputs without a source.
    std::vector<std::size_t> input_sources;
    std::vector<Step> steps;
    std::vector<std::shared_ptr<NodeEntry>> owners;
    std::vector<NodeId> node_ids;
    NodeIndex node_index;
    std::vector<Connection> connections;

    View<const NodeId> nodes() const noexcept { return {node_ids.data(), node_ids.size()}; }
    bool contains(NodeId id) const noexcept { return node_index.count(id.base()) != 0; }

    /// @brief Measure buffer capacity and record each node's port offsets.
    /// @param plan Plan receiving the execution steps and fractional-frame flag.
    /// @param topology Node order and input links used by those steps.
    /// @param period Block duration used to size each port at its maximum frame count.
    /// @param layout Pool limits and accumulated port and storage counts.
    /// @throws Error TooLarge if a step or port table or buffer pool would exceed capacity.
    static void measure_layout(RenderPlan &plan, const Topology &topology, BlockPeriod period, PoolLayout &layout)
    {
        const auto period_ms = static_cast<std::uint32_t>(period);
        const auto fractional = [period_ms](PortSpec spec) {
            return (static_cast<std::uint32_t>(spec.bandwidth) * period_ms) % 1000 != 0;
        };
        if (topology.nodes.size() > plan.steps.max_size())
            throw Error(RetCode::TOOLARGE);
        const auto max_inputs = std::min({plan.inputs.max_size(), plan.input_active.max_size(),
                                          plan.input_sources.max_size()});
        const auto max_outputs = std::min(plan.outputs.max_size(), plan.output_active.max_size() - 1);
        plan.steps.reserve(topology.nodes.size());
        plan.node_ids.reserve(topology.nodes.size());
        for (const auto &entry : topology.nodes)
        {
            const auto inputs = entry->inputs;
            const auto outputs = entry->outputs;
            if (inputs.size() > max_inputs - layout.input_count || outputs.size() > max_outputs - layout.output_count)
                throw Error(RetCode::TOOLARGE);
            plan.node_ids.push_back(entry->id);
            plan.steps.push_back({entry.get(), layout.input_count, inputs.size(), layout.output_count, outputs.size()});

            for (const auto spec : outputs)
            {
                layout.for_format(spec.format).count(spec, period, false);
                plan.has_fractional_ports |= fractional(spec);
            }
            // Reserve the shared silence prefix for every input so muted or inactive inputs can substitute it in O(1).
            for (const auto spec : inputs)
            {
                layout.for_format(spec.format).count(spec, period, true);
                plan.has_fractional_ports |= fractional(spec);
            }
            layout.input_count += inputs.size();
            layout.output_count += outputs.size();
        }
    }

    /// @brief Allocate buffers and bind their input and output views.
    /// @param plan Plan owning the buffers and measured execution steps.
    /// @param topology Input links and port specifications in execution order.
    /// @param period Block duration used to size each bound block.
    /// @param layout Measured capacity and pool offsets advanced during binding.
    /// @pre measure_layout() succeeded for the same plan, topology, and period.
    static void bind_blocks(RenderPlan &plan, const Topology &topology, BlockPeriod period, PoolLayout &layout)
    {
        plan.inputs.resize(layout.input_count);
        plan.outputs.resize(layout.output_count);
        plan.input_active.resize(layout.input_count);
        plan.output_active.resize(layout.output_count + 1);
        plan.input_sources.resize(layout.input_count);
        plan.float_pool.resize(layout.floats.silence + layout.floats.outputs);
        plan.byte_pool.resize(layout.bytes.silence + layout.bytes.outputs);
        layout.floats.offset = layout.floats.silence;
        layout.bytes.offset = layout.bytes.silence;
        for (std::size_t node_index = 0; node_index < topology.nodes.size(); ++node_index)
        {
            const auto &entry = *topology.nodes[node_index];
            const auto &step = plan.steps[node_index];
            for (std::size_t port = 0; port < step.output_count; ++port)
            {
                const auto spec = entry.outputs[port];
                const auto frames = max_block_frames(spec.bandwidth, period);
                auto &pool = layout.for_format(spec.format);
                plan.outputs[step.first_output + port] = plan.block(spec, frames, pool.offset);
                pool.offset += spec.channels * pool_units_per_channel(spec.format, frames);
            }
            for (std::size_t port = 0; port < step.input_count; ++port)
            {
                const auto input_index = step.first_input + port;
                const auto spec = entry.inputs[port];
                plan.inputs[input_index] = plan.block(spec, max_block_frames(spec.bandwidth, period), 0);
                const auto link = topology.links[input_index];
                if (link.node_index != Link::unconnected)
                    plan.input_sources[input_index] = plan.steps[link.node_index].first_output + link.port_index + 1;
            }
        }
    }
};

Engine::Runner::Runner() noexcept = default;
Engine::Runner::~Runner() = default;

bool Engine::Runner::contains(NodeId id) const noexcept
{
    return current_ && current_->contains(id);
}

Engine::PreparedPlan::PreparedPlan() noexcept = default;
Engine::PreparedPlan::PreparedPlan(PreparedPlan &&) noexcept = default;
Engine::PreparedPlan::~PreparedPlan() = default;

View<const NodeId> Engine::PreparedPlan::nodes() const noexcept
{
    return plan_ ? plan_->nodes() : View<const NodeId>{};
}

bool Engine::PreparedPlan::contains(NodeId id) const noexcept
{
    return plan_ && plan_->contains(id);
}

Engine::PreparedPlan::PreparedPlan(Topology topology, BlockPeriod period)
    : plan_(std::make_unique<RenderPlan>())
{
    for (const auto &entry : topology.nodes)
        if (!entry->prepared)
        {
            entry->node->prepare(period);
            entry->prepared = true;
        }

    PoolLayout layout{{plan_->float_pool.max_size()}, {plan_->byte_pool.max_size()}};
    RenderPlan::measure_layout(*plan_, topology, period, layout);
    RenderPlan::bind_blocks(*plan_, topology, period, layout);

    plan_->node_index.swap(topology.index);
    plan_->connections = std::move(topology.connections);
    plan_->owners = std::move(topology.nodes);

    // Build the plan first so an allocation failure leaves the departed nodes' state intact.
    // Previously departed instances are quiescent until the new plan is published.
    for (const auto &entry : plan_->owners)
        if (entry->reset_on_entry)
            entry->node->reset();
}

void Engine::Runner::publish(std::unique_ptr<RenderPlan> &&plan, Clock *live_clock) noexcept
{
    if (live_clock)
        live_clock->submit_and_wait(submitted_, plan.get());
    else
        rendering_ = plan.get();

    if (current_)
        for (const auto &entry : current_->owners)
            entry->reset_on_entry = true;
    for (const auto &entry : plan->owners)
        entry->reset_on_entry = false;
    current_ = std::move(plan);
}

View<const NodeId> Engine::Runner::nodes() const noexcept
{
    return current_ ? current_->nodes() : View<const NodeId>{};
}

View<const Connection> Engine::Runner::connections() const noexcept
{
    if (!current_)
        return {};
    return {current_->connections.data(), current_->connections.size()};
}

const NodeEntry &Engine::Runner::entry_at(std::size_t index) const noexcept
{
    assert(current_ && index < current_->owners.size());
    return *current_->owners[index];
}

/// @brief Reset nodes held by the current plan after removal or replacement in the draft.
/// @param draft Graph whose node instances are reset separately.
/// @pre The clock is stopped.
void Engine::Runner::reset(const DraftGraph &draft) noexcept
{
    if (!current_)
        return;
    for (const auto &entry : current_->owners)
        if (!draft.owns(*entry))
            entry->node->reset();
}

bool Engine::Runner::render(BlockPeriod period, std::uint64_t tick, std::chrono::steady_clock::time_point tick_time) noexcept
{
    const auto plan = submitted_.load(std::memory_order_acquire);
    if (plan)
    {
        rendering_ = plan;
        // The control side may now retire the previous plan.
        submitted_.store(nullptr, std::memory_order_release);
    }

    rendering_->render(period, tick, tick_time);
    return plan != nullptr;
}
