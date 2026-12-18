#include "graph_compiler.h"
#include <algorithm>
#include <limits>

namespace aereborn
{

namespace
{

std::size_t block_units(PortSpec spec, BlockPeriod period)
{
    const auto frames = max_block_frames(spec.bandwidth, period);
    const auto units = spec.format == SampleFormat::F32P ? frames : frames * sample_bytes(spec.format);
    if (spec.channels > std::numeric_limits<std::size_t>::max() / units)
        throw Error(RetCode::TOOLARGE);
    return spec.channels * units;
}

struct PoolSize
{
    const std::size_t limit;
    std::size_t silence = 0;
    std::size_t outputs = 0;

    std::size_t allocate(std::size_t units)
    {
        if (units > limit - silence - outputs)
            throw Error(RetCode::TOOLARGE);
        const auto offset = silence + outputs;
        outputs += units;
        return offset;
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

} // namespace

struct PlanBuilder
{
    const Graph &graph;
    RenderPlan &plan;
    PoolLayout layout;

    PlanBuilder(const Graph &graph, RenderPlan &plan)
        : graph(graph), plan(plan), layout{{plan.float_pool.max_size()}, {plan.byte_pool.max_size()}}
    {
    }

    // Postorder from unpaused sinks emits each reachable node exactly once.
    void visit(const Graph::DraftNode &draft)
    {
        const auto &entry = draft.entry;
        if (draft.paused || plan.contains(entry->id))
            return;
        for (const auto input : draft.inputs)
            if (input)
                visit(graph.nodes_.find(graph.source_of(input).base())->second);

        plan.node_index.emplace(entry->id, plan.steps.size());
        plan.steps.push_back({entry, layout.input_count, layout.output_count});
        layout.input_count += entry->inputs.size();
        layout.output_count += entry->outputs.size();
    }

    // Walk routes in ID order. Slot zero stays silent for missing or paused sources.
    std::vector<std::size_t> link_inputs()
    {
        std::vector<std::size_t> readers(layout.output_count);
        plan.input_sources.resize(layout.input_count);
        for (const auto &item : graph.connections_)
        {
            const auto &route = item.second;
            const auto from = plan.node_index.find(route.from.base());
            const auto to = plan.node_index.find(route.to.base());
            if (from == plan.node_index.end() || to == plan.node_index.end())
                continue;
            const auto output = plan.steps[from->second].first_output + route.from.port();
            const auto input = plan.steps[to->second].first_input + route.to.port();
            plan.input_sources[input] = output + 1;
            ++readers[output];
            plan.connections.push_back({item.first, route.from, route.to});
        }
        return readers;
    }

    // Logical outputs keep separate activity flags. Recycle storage only after
    // the final reader, never for that reader's own outputs.
    std::vector<std::size_t> assign_buffers(std::vector<std::size_t> readers)
    {
        // Keep separate free lists for each pool and exact maximum block size.
        using FreeList = std::vector<std::size_t>;
        std::map<std::pair<bool, std::size_t>, FreeList> free_lists;
        std::vector<FreeList *> recycle;
        std::vector<std::size_t> offsets;
        plan.output_buffers.resize(layout.output_count);
        const auto release = [&](std::size_t output) {
            const auto slot = plan.output_buffers[output] - 1;
            recycle[slot]->push_back(slot);
        };
        for (const auto &step : plan.steps)
        {
            for (std::size_t port = 0; port < step.entry->outputs.size(); ++port)
            {
                const auto spec = step.entry->outputs[port];
                const auto units = block_units(spec, plan.period);
                auto &available = free_lists[{spec.format == SampleFormat::F32P, units}];
                auto slot = offsets.size();
                if (available.empty())
                {
                    offsets.push_back(layout.for_format(spec.format).allocate(units));
                    recycle.push_back(&available);
                }
                else
                {
                    slot = available.back();
                    available.pop_back();
                }
                plan.output_buffers[step.first_output + port] = slot + 1;
            }

            for (std::size_t port = 0; port < step.entry->inputs.size(); ++port)
            {
                const auto src = plan.input_sources[step.first_input + port];
                if (src && --readers[src - 1] == 0)
                    release(src - 1);
            }
            for (std::size_t port = 0; port < step.entry->outputs.size(); ++port)
                if (readers[step.first_output + port] == 0)
                    release(step.first_output + port);
        }
        plan.slots = offsets.size();
        plan.silence_size = layout.floats.silence * sizeof(float) + layout.bytes.silence;
        return offsets;
    }

    void bind_blocks()
    {
        const auto offsets = assign_buffers(link_inputs());
        const auto period = plan.period;
        plan.inputs.resize(layout.input_count);
        plan.outputs.resize(layout.output_count);
        plan.input_active.resize(layout.input_count);
        plan.output_active.resize(layout.output_count + 1);
        plan.float_pool.resize(layout.floats.silence + layout.floats.outputs);
        plan.byte_pool.resize(layout.bytes.silence + layout.bytes.outputs);
        for (const auto &step : plan.steps)
        {
            for (std::size_t port = 0; port < step.entry->outputs.size(); ++port)
            {
                const auto spec = step.entry->outputs[port];
                const auto output = step.first_output + port;
                const auto offset = offsets[plan.output_buffers[output] - 1];
                plan.outputs[output] = plan.block(spec, max_block_frames(spec.bandwidth, period), offset);
            }
            for (std::size_t port = 0; port < step.entry->inputs.size(); ++port)
            {
                const auto spec = step.entry->inputs[port];
                plan.inputs[step.first_input + port] = plan.block(spec, max_block_frames(spec.bandwidth, period), 0);
            }
        }
    }

    void prepare()
    {
        const auto ms = static_cast<std::uint32_t>(plan.period);
        const auto fractional = [ms](PortSpec spec) {
            return (static_cast<std::uint32_t>(spec.bandwidth) * ms) % 1000 != 0;
        };
        for (const auto &step : plan.steps)
        {
            auto &entry = *step.entry;
            if (!entry.prepared)
            {
                entry.node->prepare(plan.period);
                entry.prepared = true;
            }
            for (const auto spec : entry.outputs)
                plan.has_fractional_ports |= fractional(spec);
            // Inactive inputs share a zero-filled prefix in each pool.
            for (const auto spec : entry.inputs)
            {
                auto &pool = layout.for_format(spec.format);
                pool.silence = std::max(pool.silence, block_units(spec, plan.period));
                if (pool.silence > pool.limit)
                    throw Error(RetCode::TOOLARGE);
                plan.has_fractional_ports |= fractional(spec);
            }
        }
    }

    static std::unique_ptr<RenderPlan> build(const Graph &graph, BlockPeriod period)
    {
        const auto started = std::chrono::steady_clock::now();
        std::unique_ptr<RenderPlan> plan(new RenderPlan(period));
        PlanBuilder builder(graph, *plan);
        for (const auto &item : graph.nodes_)
            if (item.second.entry->outputs.empty())
                builder.visit(item.second);
        builder.prepare();
        builder.bind_blocks();
        // Only departed nodes are quiescent. Finish all allocations before resetting them.
        for (const auto &step : plan->steps)
            if (step.entry->reset_on_entry)
                step.entry->node->reset();
        const auto elapsed = std::chrono::steady_clock::now() - started;
        plan->compilation_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
        return plan;
    }
};

std::unique_ptr<RenderPlan> compile(const Graph &graph, BlockPeriod period)
{
    if (!is_block_period(period))
        throw Error(RetCode::EPARAM);
    return PlanBuilder::build(graph, period);
}

} // namespace aereborn
