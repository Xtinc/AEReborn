#include "audio_engine.h"
#include "audio_message.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#if AEREBORN_OS_LINUX
#include <sys/mman.h>
#include <sys/resource.h>
#endif

using namespace aereborn;

namespace
{

thread_local const Engine *clock_engine = nullptr;

BlockPeriod checked_period(BlockPeriod period)
{
    if (!is_block_period(period))
        throw Error(RetCode::EPARAM);
    return period;
}

void require_base_node_id(NodeId id)
{
    if (id.port() != 0)
        throw Error(RetCode::EPORT, "node #" + std::to_string(id.node()) + " requires port 0, got port " +
                                       std::to_string(id.port()));
}

std::string node_name(const Node &node, NodeId id)
{
    return std::string(node.type_name()) + '#' + std::to_string(id.node());
}

std::string port_name(const Node &node, NodeId port)
{
    return node_name(node, port) + '[' + std::to_string(port.port()) + ']';
}

std::string spec_name(PortSpec spec)
{
    return std::to_string(static_cast<std::uint32_t>(spec.bandwidth)) + "Hz/" +
           std::to_string(spec.channels) + "ch/" + sample_format_name(spec.format);
}

std::size_t checked_port_index(const Node &node, NodeId port, const char *direction, std::size_t count)
{
    const auto index = port.port();
    if (index >= count)
        throw Error(RetCode::EPORT, node_name(node, port) + ' ' + direction + " port " + std::to_string(index) +
                                       " out of range (count=" + std::to_string(count) + ')');
    return index;
}

std::uint64_t next_identifier()
{
    static std::atomic<std::uint64_t> next{1};
    auto id = next.load(std::memory_order_relaxed);
    do
    {
        if (id > NodeId::max_node)
            throw Error(RetCode::TOOLARGE);
    } while (!next.compare_exchange_weak(id, id + 1, std::memory_order_relaxed));
    return id;
}

void check_replacement_ports(const Node &node, NodeId id, const char *direction,
                             View<const PortSpec> current, View<const PortSpec> replacement)
{
    if (current.size() != replacement.size())
        throw Error(RetCode::INVFMT, "replace " + node_name(node, id) + ": " + direction +
                                         " port count mismatch (" + std::to_string(current.size()) + " vs " +
                                         std::to_string(replacement.size()) + ')');
    const auto mismatch = std::mismatch(current.begin(), current.end(), replacement.begin());
    if (mismatch.first != current.end())
        throw Error(RetCode::INVFMT, "replace " + node_name(node, id) + ": " + direction + '[' +
                                         std::to_string(mismatch.first - current.begin()) + "] mismatch (" +
                                         spec_name(*mismatch.first) + " vs " + spec_name(*mismatch.second) + ')');
}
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

    void count(PortSpec spec, BlockPeriod period, bool unconnected)
    {
        const auto units = pool_units_per_channel(spec.format, max_block_frames(spec.bandwidth, period));
        const auto available = unconnected ? limit - outputs : limit - outputs - silence;
        if (spec.channels > available / units)
            throw Error(RetCode::TOOLARGE);
        const auto size = spec.channels * units;
        if (unconnected)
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
struct NodeEntry
{
    NodeEntry(NodeId id, std::unique_ptr<Node> instance, View<const PortSpec> inputs, View<const PortSpec> outputs,
              bool prepared = false)
        : id(id), node(std::move(instance)), inputs(inputs), outputs(outputs), prepared(prepared)
    {
    }
    const NodeId id;
    std::unique_ptr<Node> node;
    const View<const PortSpec> inputs;
    const View<const PortSpec> outputs;
    bool prepared;
    bool reset_on_entry = false; // Control-thread only, set when this instance leaves a published plan.
};

struct Link
{
    static constexpr auto unconnected = std::numeric_limits<std::size_t>::max();
    std::size_t node_index = unconnected;
    std::size_t port_index = 0;
};

struct Topology
{
    std::vector<std::shared_ptr<NodeEntry>> nodes;
    std::vector<Link> links;
    std::vector<Connection> connections;
};
} // namespace

void aereborn::throw_unexpected_node_type(NodeId id, const Node &node)
{
    throw Error(RetCode::ETYPE, "node #" + std::to_string(id.node()) + " (" + node.type_name() +
                                   "): unexpected node type");
}

class Engine::Graph
{
  public:
    NodeId add_node(std::unique_ptr<Node> instance, BlockPeriod prepare_period = {})
    {
        if (!instance)
            throw Error(RetCode::EPARAM);
        const auto inputs = instance->inputs();
        const auto outputs = instance->outputs();
        if (inputs.empty() && outputs.empty())
            throw Error(RetCode::EPARAM);
        for (const auto ports : {inputs, outputs})
        {
            if (ports.size() > NodeId::invalid_port)
                throw Error(RetCode::TOOLARGE);
            for (const auto &port : ports)
                if (!port.valid())
                    throw Error(RetCode::EPARAM);
        }

        const bool prepare_now = prepare_period != BlockPeriod{};
        if (prepare_now)
            instance->prepare(prepare_period);

        std::vector<ConnId> links(inputs.size());
        const auto id = NodeId::make(next_identifier());
        auto entry = std::make_shared<NodeEntry>(id, std::move(instance), inputs, outputs, prepare_now);
        nodes_.emplace(id, DraftNode{std::move(entry), std::move(links)});
        dirty_ = true;
        return id;
    }

    void remove_node(NodeId id)
    {
        const auto found = find_node(id);
        for (auto it = connections_.begin(); it != connections_.end();)
            if (it->second.from.base() == id || it->second.to.base() == id)
                it = erase_connection(it);
            else
                ++it;
        dirty_ = true;
        nodes_.erase(found);
    }

    void replace_node(NodeId id, std::unique_ptr<Node> replacement)
    {
        const auto found = find_node(id);
        if (!replacement)
            throw Error(RetCode::EPARAM);
        const auto inputs = replacement->inputs();
        const auto outputs = replacement->outputs();
        auto &current = found->second.entry;
        check_replacement_ports(*current->node, id, "input", current->inputs, inputs);
        check_replacement_ports(*current->node, id, "output", current->outputs, outputs);
        auto entry = std::make_shared<NodeEntry>(id, std::move(replacement), inputs, outputs);
        dirty_ = true;
        current = std::move(entry);
    }

    void set_paused(NodeId id, bool paused)
    {
        const auto found = find_node(id);
        dirty_ |= found->second.paused != paused;
        found->second.paused = paused;
    }

    Node *node(NodeId id) const
    {
        return find_node(id)->second.entry->node.get();
    }

    const Node *node_if_present(NodeId id) const noexcept
    {
        const auto found = nodes_.find(id);
        return found == nodes_.end() ? nullptr : found->second.entry->node.get();
    }

    bool paused(NodeId id) const
    {
        return find_node(id)->second.paused;
    }

    ConnId connect(NodeId from, NodeId to)
    {
        const auto &source = *find_node(from.base())->second.entry;
        const auto &output_spec = source.outputs[checked_port_index(*source.node, from, "output", source.outputs.size())];
        auto &destination = find_node(to.base())->second;
        const auto &target = *destination.entry;
        const auto input_index = checked_port_index(*target.node, to, "input", target.inputs.size());
        const auto &input_spec = target.inputs[input_index];
        if (output_spec != input_spec)
            throw Error(RetCode::INVFMT, "connect " + port_name(*source.node, from) + '(' + spec_name(output_spec) +
                                             ") -> " + port_name(*target.node, to) + '(' + spec_name(input_spec) +
                                             "): format mismatch");

        const auto connection_name = [&] {
            return "connect " + port_name(*source.node, from) + " -> " + port_name(*target.node, to);
        };
        auto &input = destination.inputs[input_index];
        if (input)
        {
            const auto existing = source_of(input);
            if (existing == from)
                throw Error(RetCode::DUPLICATE, connection_name() + ": already connected");
            throw Error(RetCode::INPUTBUSY, connection_name() + ": input already connected to " +
                                              port_name(*find_node(existing.base())->second.entry->node, existing));
        }
        if (would_cycle(source.id, target.id))
            throw Error(RetCode::CYCLE, connection_name() + ": would create a cycle");
        const ConnId id{next_identifier()};
        connections_.emplace(id, ConnectionPorts{from, to});
        input = id;
        dirty_ = true;
        return id;
    }

    void disconnect(ConnId id)
    {
        const auto found = connections_.find(id);
        if (found == connections_.end())
            throw Error(RetCode::ECONN, "disconnect connection #" + std::to_string(id.value) + ": not found");
        erase_connection(found);
        dirty_ = true;
    }

    void disconnect_input(NodeId to)
    {
        const auto &destination = find_node(to.base())->second;
        const auto &node = *destination.entry->node;
        const auto input = destination.inputs[checked_port_index(node, to, "input", destination.inputs.size())];
        if (!input)
            throw Error(RetCode::ECONN, "disconnect " + port_name(node, to) + ": input is not connected");
        disconnect(input);
    }

    std::vector<NodeId> draft_nodes() const
    {
        std::vector<NodeId> result;
        result.reserve(nodes_.size());
        for (const auto &item : nodes_)
            result.push_back(item.first);
        return result;
    }

    std::vector<Connection> draft_connections() const
    {
        std::vector<Connection> result;
        result.reserve(connections_.size());
        for (const auto &item : connections_)
            result.push_back({item.first, item.second.from, item.second.to});
        return result;
    }

    Topology resolve() const
    {
        Topology topology;
        NodeIndex node_index;
        for (const auto &item : nodes_)
            if (!item.second.paused && item.second.entry->outputs.empty())
                visit(item.second, topology, node_index);

        for (const auto &item : connections_)
        {
            const auto &connection = item.second;
            if (node_index.count(connection.from.base()) && node_index.count(connection.to.base()))
                topology.connections.push_back({item.first, connection.from, connection.to});
        }
        return topology;
    }

    bool owns(const NodeEntry &entry) const noexcept
    {
        const auto found = nodes_.find(entry.id);
        return found != nodes_.end() && found->second.entry.get() == &entry;
    }

    void reset_nodes() noexcept
    {
        for (const auto &item : nodes_)
            item.second.entry->node->reset();
    }

    bool dirty() const noexcept
    {
        return dirty_;
    }

    void mark_clean() noexcept
    {
        dirty_ = false;
    }

  private:
    struct DraftNode
    {
        std::shared_ptr<NodeEntry> entry;
        std::vector<ConnId> inputs;
        bool paused = false;
    };
    struct ConnectionPorts
    {
        NodeId from;
        NodeId to;
    };
    using Nodes = std::map<NodeId, DraftNode>;
    using Connections = std::map<ConnId, ConnectionPorts>;
    using NodeIndex = std::map<NodeId, std::size_t>;
    Nodes::iterator find_node(NodeId id)
    {
        const auto found = nodes_.find(id);
        if (found == nodes_.end())
            throw Error(RetCode::ENODE, "node #" + std::to_string(id.node()) + " not found");
        return found;
    }

    Nodes::const_iterator find_node(NodeId id) const
    {
        const auto found = nodes_.find(id);
        if (found == nodes_.end())
            throw Error(RetCode::ENODE, "node #" + std::to_string(id.node()) + " not found");
        return found;
    }

    NodeId source_of(ConnId id) const noexcept
    {
        return id ? connections_.find(id)->second.from : NodeId{};
    }

    bool would_cycle(NodeId from, NodeId to) const
    {
        std::vector<NodeId> stack{from};
        std::set<NodeId> visited{from};
        while (!stack.empty())
        {
            const auto id = stack.back();
            stack.pop_back();
            if (id == to)
                return true;
            for (const auto input : nodes_.find(id)->second.inputs)
            {
                const auto upstream = source_of(input).base();
                if (upstream && visited.insert(upstream).second)
                    stack.push_back(upstream);
            }
        }

        return false;
    }

    Connections::iterator erase_connection(Connections::iterator connection) noexcept
    {
        const auto to = connection->second.to;
        nodes_.find(to.base())->second.inputs[to.port()] = {};
        return connections_.erase(connection);
    }

    void visit(const DraftNode &draft, Topology &topology, NodeIndex &node_index) const
    {
        if (node_index.count(draft.entry->id))
            return;

        for (const auto input : draft.inputs)
            if (input)
            {
                const auto &source = nodes_.find(source_of(input).base())->second;
                if (!source.paused)
                    visit(source, topology, node_index);
            }

        node_index.emplace(draft.entry->id, topology.nodes.size());
        topology.nodes.push_back(draft.entry);

        // An absent source is unconnected or was excluded by pause.
        for (const auto input : draft.inputs)
        {
            const auto from = source_of(input);
            const auto source = from ? node_index.find(from.base()) : node_index.end();
            topology.links.push_back(source == node_index.end() ? Link{} : Link{source->second, from.port()});
        }
    }

    Nodes nodes_;
    Connections connections_;
    bool dirty_ = true;
};

class Engine::Clock
{
  public:
    ~Clock()
    {
        stop();
    }

    /// @brief Publish a plan under the clock mutex and wait for takeover.
    /// @tparam Plan Type of the render plan exchanged with the clock.
    /// @param submitted Slot that the clock clears after taking the plan.
    /// @param plan New plan. The caller keeps ownership throughout the wait.
    /// @pre The clock is running and the control side is the sole submitter.
    template <class Plan> void submit_and_wait(std::atomic<Plan *> &submitted, Plan *plan)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        submitted.store(plan, std::memory_order_release);
        applied_.wait(lock, [&submitted]() noexcept { return submitted.load(std::memory_order_acquire) == nullptr; });
    }

    /// @brief Launch the worker that drives the engine's ticks.
    /// @param engine Engine to drive, kept alive until the worker joins.
    void start(Engine &engine)
    {
        stopping_ = false;
        const auto interval = std::chrono::milliseconds(static_cast<std::uint32_t>(engine.period_));
        const auto first_deadline = std::chrono::steady_clock::now() + interval;
        thread_ = std::thread([this, &engine, interval, deadline = first_deadline]() mutable {
            configure_audio_clock_thread();
            clock_engine = &engine;
            std::unique_lock<std::mutex> lock(mutex_);
            while (!changed_.wait_until(lock, deadline, [this] { return stopping_; }))
            {
                lock.unlock();
                const auto started = std::chrono::steady_clock::now();
                const bool swapped = engine.tick(deadline);
                lock.lock();
                if (swapped)
                    applied_.notify_one();
                const auto finished = std::chrono::steady_clock::now();
                const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(finished - started);
                engine.last_tick_us_.store(elapsed.count(), std::memory_order_relaxed);
                deadline += interval;
                if (finished >= deadline)
                {
                    const auto missed = (finished - deadline) / interval + 1;
                    engine.missed_periods_.fetch_add(missed, std::memory_order_relaxed);
                    deadline += interval * missed;
                }
            }
        });
    }

    void stop() noexcept
    {
        if (!thread_.joinable())
            return;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        changed_.notify_one();
        thread_.join();
    }

  private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::condition_variable applied_;
    bool stopping_ = false;
    std::thread thread_;
};

class Engine::Runner
{
  public:
    void commit(Topology topology, BlockPeriod period, Clock *live_clock)
    {
        auto plan = std::make_unique<Plan>();
        for (const auto &entry : topology.nodes)
            if (!entry->prepared)
            {
                entry->node->prepare(period);
                entry->prepared = true;
            }

        PoolLayout layout{{plan->float_pool.max_size()}, {plan->byte_pool.max_size()}};
        measure_layout(*plan, topology, period, layout);
        bind_blocks(*plan, topology, period, layout);

        plan->node_ids.reserve(topology.nodes.size());
        for (const auto &entry : topology.nodes)
            plan->node_ids.push_back(entry->id);
        plan->connections = std::move(topology.connections);
        plan->owners = std::move(topology.nodes);

        // Build the plan first so an allocation failure leaves the departed nodes' state intact.
        // Previously departed instances are quiescent until the new plan is published.
        for (const auto &entry : plan->owners)
            if (entry->reset_on_entry)
                entry->node->reset();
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

    View<const NodeId> nodes() const noexcept
    {
        if (!current_)
            return {};
        return {current_->node_ids.data(), current_->node_ids.size()};
    }

    View<const Connection> connections() const noexcept
    {
        if (!current_)
            return {};
        return {current_->connections.data(), current_->connections.size()};
    }

    const Node &node_at(std::size_t index) const noexcept
    {
        assert(current_ && index < current_->owners.size());
        return *current_->owners[index]->node;
    }

    /// @brief Reset nodes held by the current plan after removal or replacement in the draft.
    /// @param draft Graph whose node instances are reset separately.
    /// @pre The clock is stopped.
    void reset(const Graph &draft) noexcept
    {
        if (!current_)
            return;
        for (const auto &entry : current_->owners)
            if (!draft.owns(*entry))
                entry->node->reset();
    }

    bool render(BlockPeriod period, std::uint64_t tick, std::chrono::steady_clock::time_point tick_time) noexcept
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

  private:
    struct Step
    {
        Node *node;
        std::size_t first_input;
        std::size_t input_count;
        std::size_t first_output;
        std::size_t output_count;
    };
    struct Plan
    {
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
                std::uint8_t active = step.input_count == 0;
                for (std::size_t i = step.first_input; i < step.first_input + step.input_count; ++i)
                {
                    const auto flag = output_active[input_sources[i]];
                    input_active[i] = flag;
                    active |= flag;
                }

                const auto output_flags = port_range(output_active.data() + 1, step.first_output, step.output_count);
                for (auto &flag : output_flags)
                    flag = active != 0;
                step.node->process({period, tick, port_range(inputs.data(), step.first_input, step.input_count),
                                    port_range(outputs.data(), step.first_output, step.output_count),
                                    port_range(input_active.data(), step.first_input, step.input_count),
                                    output_flags, tick_time});
            }
        }

        bool has_fractional_ports = false;
        // The zero-filled prefix of each pool is shared by unconnected inputs.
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
        std::vector<Connection> connections;
    };

    /// @brief Measure buffer capacity and record each node's port offsets.
    /// @param plan Plan receiving the execution steps and fractional-frame flag.
    /// @param topology Node order and input links used by those steps.
    /// @param period Block duration used to size each port at its maximum frame count.
    /// @param layout Pool limits and accumulated port and storage counts.
    /// @throws Error TooLarge if a step or port table or buffer pool would exceed capacity.
    static void measure_layout(Plan &plan, const Topology &topology, BlockPeriod period, PoolLayout &layout)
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
        for (const auto &entry : topology.nodes)
        {
            const auto inputs = entry->inputs;
            const auto outputs = entry->outputs;
            if (inputs.size() > max_inputs - layout.input_count || outputs.size() > max_outputs - layout.output_count)
                throw Error(RetCode::TOOLARGE);
            plan.steps.push_back(
                {entry->node.get(), layout.input_count, inputs.size(), layout.output_count, outputs.size()});

            for (const auto spec : outputs)
            {
                layout.for_format(spec.format).count(spec, period, false);
                plan.has_fractional_ports |= fractional(spec);
            }
            for (std::size_t port = 0; port < inputs.size(); ++port)
            {
                if (topology.links[layout.input_count + port].node_index != Link::unconnected)
                    continue;
                const auto spec = inputs[port];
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
    static void bind_blocks(Plan &plan, const Topology &topology, BlockPeriod period, PoolLayout &layout)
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
        // Outputs are bound upstream first. Connected inputs copy the corresponding read-only view.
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
                const auto link = topology.links[input_index];
                if (link.node_index != Link::unconnected)
                {
                    const auto source = plan.steps[link.node_index].first_output + link.port_index;
                    plan.inputs[input_index] = plan.outputs[source];
                    plan.input_sources[input_index] = source + 1;
                }
                else
                {
                    const auto spec = entry.inputs[port];
                    plan.inputs[input_index] = plan.block(spec, max_block_frames(spec.bandwidth, period), 0);
                }
            }
        }
    }

    std::unique_ptr<Plan> current_;
    std::atomic<Plan *> submitted_{nullptr};
    // Only the clock thread accesses this while running.
    Plan *rendering_ = nullptr;
};

struct Engine::Impl
{
    Graph graph;
    Runner runner;
    Clock clock; // Its destructor joins before runner and graph are destroyed.
};

Engine::Engine(BlockPeriod period)
    : period_(checked_period(period)), impl_(std::make_unique<Impl>())
{
}

// The clock is destroyed first and joins before the runner or graph is destroyed.
Engine::~Engine() = default;

void Engine::require_control_thread() const
{
    if (clock_engine == this)
        throw Error(RetCode::BUSY);
}

bool Engine::tick(std::chrono::steady_clock::time_point tick_time) noexcept
{
    const auto tick = position_.load(std::memory_order_relaxed);
    const bool swapped = impl_->runner.render(period_, tick, tick_time);
    position_.store(tick + 1, std::memory_order_release);
    return swapped;
}

NodeId Engine::add_node(std::unique_ptr<Node> instance)
{
    require_control_thread();
    return insert_node(std::move(instance));
}

NodeId Engine::add_prepared_node(std::unique_ptr<Node> instance)
{
    require_control_thread();
    return impl_->graph.add_node(std::move(instance), period_);
}

NodeId Engine::insert_node(std::unique_ptr<Node> instance)
{
    return impl_->graph.add_node(std::move(instance));
}

void Engine::remove_node(NodeId id)
{
    require_control_thread();
    require_base_node_id(id);
    impl_->graph.remove_node(id);
}

void Engine::replace_node(NodeId id, std::unique_ptr<Node> replacement)
{
    require_control_thread();
    require_base_node_id(id);
    impl_->graph.replace_node(id, std::move(replacement));
}

void Engine::set_paused(NodeId id, bool paused)
{
    require_control_thread();
    require_base_node_id(id);
    impl_->graph.set_paused(id, paused);
}

Node *Engine::node(NodeId id)
{
    require_control_thread();
    require_base_node_id(id);
    return impl_->graph.node(id);
}

const Node *Engine::node(NodeId id) const
{
    require_control_thread();
    require_base_node_id(id);
    return impl_->graph.node(id);
}

const Node *Engine::find_node(NodeId id) const noexcept
{
    assert(clock_engine != this);
    return id.port() == 0 ? impl_->graph.node_if_present(id) : nullptr;
}

PortSpec Engine::output_spec(NodeId port) const
{
    require_control_thread();
    const auto &instance = *impl_->graph.node(port.base());
    const auto ports = instance.outputs();
    return ports[checked_port_index(instance, port, "output", ports.size())];
}

bool Engine::paused(NodeId id) const
{
    require_control_thread();
    require_base_node_id(id);
    return impl_->graph.paused(id);
}

ConnId Engine::connect(NodeId from, NodeId to)
{
    require_control_thread();
    return impl_->graph.connect(from, to);
}

void Engine::disconnect(ConnId id)
{
    require_control_thread();
    impl_->graph.disconnect(id);
}

void Engine::disconnect(NodeId to)
{
    require_control_thread();
    impl_->graph.disconnect_input(to);
}

std::vector<NodeId> Engine::draft_nodes() const
{
    require_control_thread();
    return impl_->graph.draft_nodes();
}

std::vector<Connection> Engine::draft_connections() const
{
    require_control_thread();
    return impl_->graph.draft_connections();
}

void Engine::commit()
{
    require_control_thread();
    if (!impl_->graph.dirty())
        return;

    impl_->runner.commit(impl_->graph.resolve(), period_, state_ == State::Running ? &impl_->clock : nullptr);
    ++plan_generation_;
    impl_->graph.mark_clean();
    if (state_ == State::Unprepared)
        state_ = State::Ready;
    AUDIO_INFO_PRINT("plan=%llu nodes=%zu conns=%zu", static_cast<unsigned long long>(plan_generation_),
                     impl_->runner.nodes().size(), impl_->runner.connections().size());
}

void Engine::start()
{
    require_control_thread();
    if (state_ == State::Running)
        throw Error(RetCode::BUSY);
    if (state_ == State::Unprepared)
        throw Error(RetCode::ESTATE);
#if AEREBORN_OS_LINUX
    static const auto lock_result = [] {
        rlimit limit{};
        // A finite lock limit must leave room for subsequent graph and thread allocations.
        if (getrlimit(RLIMIT_MEMLOCK, &limit) == 0 && limit.rlim_cur == RLIM_INFINITY)
            return mlockall(MCL_CURRENT | MCL_FUTURE);
        return mlockall(MCL_CURRENT);
    }();
    (void)lock_result;
#endif
    impl_->clock.start(*this);
    state_ = State::Running;
    AUDIO_INFO_PRINT("engine started period=%ums plan=%llu", static_cast<unsigned>(period_),
                     static_cast<unsigned long long>(plan_generation_));
}

void Engine::stop()
{
    require_control_thread();
    if (state_ == State::Running)
    {
        impl_->clock.stop();
        state_ = State::Ready;
        AUDIO_INFO_PRINT("engine stopped ticks=%llu missed=%llu", static_cast<unsigned long long>(tick_position()),
                         static_cast<unsigned long long>(missed_periods()));
    }
}

void Engine::reset()
{
    require_control_thread();
    if (state_ == State::Running)
        throw Error(RetCode::BUSY);
    impl_->runner.reset(impl_->graph);
    impl_->graph.reset_nodes();
    position_.store(0, std::memory_order_release);
    missed_periods_.store(0, std::memory_order_relaxed);
    last_tick_us_.store(0, std::memory_order_relaxed);
}

Engine::State Engine::state() const
{
    require_control_thread();
    return state_;
}

bool Engine::dirty() const
{
    require_control_thread();
    return impl_->graph.dirty();
}

std::uint64_t Engine::plan_generation() const
{
    require_control_thread();
    return plan_generation_;
}

View<const NodeId> Engine::plan_nodes() const
{
    require_control_thread();
    return impl_->runner.nodes();
}

const Node &Engine::plan_node_at(std::size_t index) const
{
    require_control_thread();
    return impl_->runner.node_at(index);
}

View<const Connection> Engine::plan_connections() const
{
    require_control_thread();
    return impl_->runner.connections();
}

std::uint64_t Engine::tick_position() const noexcept
{
    return position_.load(std::memory_order_acquire);
}
