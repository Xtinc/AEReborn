#include "graph.h"
#include "audio_primitives.h"
#include <algorithm>
#include <atomic>
#include <set>

using namespace aereborn;

namespace
{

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

template <class Nodes> auto find_node(Nodes &nodes, NodeId id)
{
    const auto found = nodes.find(id);
    if (found != nodes.end())
        return found;
    if (id.port() != 0)
        throw Error(RetCode::EPORT, "node #" + std::to_string(id.node()) + " requires port 0, got port " +
                                       std::to_string(id.port()));
    throw Error(RetCode::ENODE, "node #" + std::to_string(id.node()) + " not found");
}

} // namespace

void aereborn::throw_unexpected_node_type(NodeId id, const Node &node)
{
    throw Error(RetCode::ETYPE, "node #" + std::to_string(id.node()) + " (" + node.type_name() +
                                   "): unexpected node type");
}

PortSpec Graph::output_spec(NodeId port) const
{
    const auto &source = entry(port.base());
    const auto spec = source.outputs[checked_port_index(*source.node, port, "output", source.outputs.size())];
    if (spec == PortSpec{})
        throw Error(RetCode::ESTATE, "output specification is pending the first connection");
    return spec;
}

void Graph::set_name(NodeId id, const std::string &name)
{
    auto &entry = *find_node(nodes_, id)->second.entry;
    if (entry.name == name)
        return;
    if (!name.empty() && find_by_name(name))
        throw Error(RetCode::DUPLICATE, "duplicate node name");
    entry.name = name;
}

NodeId Graph::find_by_name(const std::string &name) const
{
    const auto result = validate_node_name(name);
    if (!result)
        throw Error(result, "invalid node name");
    for (const auto &item : nodes_)
        if (item.second.entry->name == name)
            return item.first;
    return {};
}

NodeId Graph::lookup(const std::string &name) const
{
    if (const auto id = find_by_name(name))
        return id;
    throw Error(RetCode::ENODE, "node name not found");
}

NodeId Graph::add_node(std::unique_ptr<Node> instance, BlockPeriod prepare_period)
{
    if (!instance)
        throw Error(RetCode::EPARAM);
    const auto inputs = instance->inputs();
    const auto outputs = instance->outputs();
    if (inputs.empty() && outputs.empty())
        throw Error(RetCode::EPARAM);
    const bool prepare_now = prepare_period != BlockPeriod{};
    for (const auto ports : {inputs, outputs})
    {
        if (ports.size() > max_node_ports)
            throw Error(RetCode::TOOLARGE);
        for (const auto &port : ports)
        {
            if (port.valid())
                continue;
            if (prepare_now || port != PortSpec{} || !dynamic_cast<AutoSpecNode *>(instance.get()))
                throw Error(RetCode::EPARAM);
        }
    }

    if (prepare_now)
        instance->prepare(prepare_period);

    std::vector<ConnId> links(inputs.size());
    const auto id = NodeId::make(next_identifier());
    auto entry = std::make_shared<NodeEntry>(id, std::move(instance), inputs, outputs, prepare_now);
    nodes_.emplace(id, DraftNode{std::move(entry), std::move(links)});
    dirty_ = true;
    return id;
}

void Graph::remove_node(NodeId id)
{
    const auto found = find_node(nodes_, id);
    for (auto it = connections_.begin(); it != connections_.end();)
        if (it->second.from.base() == id || it->second.to.base() == id)
            it = erase_connection(it);
        else
            ++it;
    dirty_ = true;
    nodes_.erase(found);
}

void Graph::replace_node(NodeId id, std::unique_ptr<Node> replacement)
{
    const auto found = find_node(nodes_, id);
    if (!replacement)
        throw Error(RetCode::EPARAM);
    const auto inputs = replacement->inputs();
    const auto outputs = replacement->outputs();
    auto &current = found->second.entry;
    check_replacement_ports(*current->node, id, "input", current->inputs, inputs);
    check_replacement_ports(*current->node, id, "output", current->outputs, outputs);
    auto entry = std::make_shared<NodeEntry>(id, std::move(replacement), inputs, outputs, false, current->name);
    dirty_ = true;
    current = std::move(entry);
}

void Graph::set_paused(NodeId id, bool paused)
{
    const auto found = find_node(nodes_, id);
    dirty_ |= found->second.paused != paused;
    found->second.paused = paused;
}

void Graph::set_imute(NodeId input, bool muted)
{
    auto &entry = *find_node(nodes_, input.base())->second.entry;
    const auto index = checked_port_index(*entry.node, input, "input", entry.inputs.size());
    entry.input_mutes.set(index, muted);
}

void Graph::set_omute(NodeId output, bool muted)
{
    auto &entry = *find_node(nodes_, output.base())->second.entry;
    const auto index = checked_port_index(*entry.node, output, "output", entry.outputs.size());
    entry.output_mutes.set(index, muted);
}

const NodeEntry &Graph::entry(NodeId id) const
{
    return *find_node(nodes_, id)->second.entry;
}

std::shared_ptr<const NodeEntry> Graph::retain_entry(NodeId id) const
{
    return find_node(nodes_, id)->second.entry;
}

Node *Graph::node(NodeId id)
{
    return entry(id).node.get();
}

const Node *Graph::node(NodeId id) const
{
    return entry(id).node.get();
}

const Node *Graph::node_if_present(NodeId id) const noexcept
{
    const auto found = nodes_.find(id);
    return found == nodes_.end() ? nullptr : found->second.entry->node.get();
}

bool Graph::paused(NodeId id) const
{
    return find_node(nodes_, id)->second.paused;
}

ConnId Graph::connect(NodeId from, NodeId to)
{
    auto &upstream = find_node(nodes_, from.base())->second;
    const auto &source = *upstream.entry;
    const auto &output_spec = source.outputs[checked_port_index(*source.node, from, "output", source.outputs.size())];
    auto &destination = find_node(nodes_, to.base())->second;
    const auto &target = *destination.entry;
    if (to.port() == NodeId::auto_port)
    {
        const auto &inputs = destination.inputs;
        if (inputs.empty())
            throw Error(RetCode::EPORT, node_name(*target.node, to) + " has no input ports");
        const auto free = std::find_if(inputs.begin(), inputs.end(), [](ConnId id) { return !id; });
        if (free == inputs.end())
            throw Error(RetCode::INPUTBUSY);
        to = to[static_cast<std::size_t>(free - inputs.begin())];
    }
    const auto input_index = checked_port_index(*target.node, to, "input", target.inputs.size());
    const auto &input_spec = target.inputs[input_index];
    DraftNode *pending = nullptr;
    if (output_spec == PortSpec{})
        pending = &upstream;
    else if (input_spec == PortSpec{})
        pending = &destination;
    else if (output_spec != input_spec)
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
                                          port_name(*node(existing.base()), existing));
    }
    if (would_cycle(source.id, target.id))
        throw Error(RetCode::CYCLE, connection_name() + ": would create a cycle");

    std::shared_ptr<NodeEntry> resolved;
    if (pending)
    {
        const auto spec = pending == &upstream ? input_spec : output_spec;
        if (spec == PortSpec{})
            throw Error(RetCode::ESTATE, connection_name() + ": connect a port with a known specification first");
        resolved = std::make_shared<NodeEntry>(*pending->entry, spec);
    }

    // Keep the original draft intact if allocating the connection fails.
    const ConnId id{next_identifier()};
    connections_.emplace(id, ConnectionPorts{from, to});
    if (pending)
        pending->entry = std::move(resolved);
    input = id;
    dirty_ = true;
    return id;
}

void Graph::disconnect(ConnId id)
{
    const auto found = connections_.find(id);
    if (found == connections_.end())
        throw Error(RetCode::ECONN, "disconnect connection #" + std::to_string(id.value) + ": not found");
    erase_connection(found);
    dirty_ = true;
}

void Graph::disconnect(NodeId to)
{
    const auto &destination = find_node(nodes_, to.base())->second;
    const auto &node = *destination.entry->node;
    const auto input = destination.inputs[checked_port_index(node, to, "input", destination.inputs.size())];
    if (!input)
        throw Error(RetCode::ECONN, "disconnect " + port_name(node, to) + ": input is not connected");
    disconnect(input);
}

std::vector<NodeId> Graph::draft_nodes() const
{
    std::vector<NodeId> result;
    result.reserve(nodes_.size());
    for (const auto &item : nodes_)
        result.push_back(item.first);
    return result;
}

std::vector<Connection> Graph::draft_connections() const
{
    std::vector<Connection> result;
    result.reserve(connections_.size());
    for (const auto &item : connections_)
        result.push_back({item.first, item.second.from, item.second.to});
    return result;
}

NodeId Graph::source_of(ConnId id) const noexcept
{
    return id ? connections_.find(id)->second.from : NodeId{};
}

bool Graph::would_cycle(NodeId from, NodeId to) const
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

Graph::Connections::iterator Graph::erase_connection(Connections::iterator connection) noexcept
{
    const auto to = connection->second.to;
    nodes_.find(to.base())->second.inputs[to.port()] = {};
    return connections_.erase(connection);
}
