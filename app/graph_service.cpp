#include "graph_service.h"
#include "core/command_queue.h"
#include "diag/graph_diagnostics.h"
#include <algorithm>
#include <cassert>
#include <utility>
#include <vector>

namespace aereborn
{
namespace
{

bool contains_node(View<const NodeId> nodes, NodeId id) noexcept
{
    return !nodes.empty() && std::find(nodes.begin(), nodes.end(), id) != nodes.end();
}

} // namespace

DeviceStatus NodeBinding::device_status() const noexcept
{
    return {};
}

GraphService::GraphService(CommandQueue &commands, BlockPeriod period)
    : commands_(commands), engine_(period)
{
}

GraphService::~GraphService()
{
    assert(commands_.on_thread());
    // External calls have already returned, so teardown can unbind directly.
    for (auto it = bindings_.rbegin(); it != bindings_.rend(); ++it)
        it->second->unbind();
    engine_.stop();
}

NodeId GraphService::add_node(std::unique_ptr<Node> node)
{
    assert(commands_.on_thread());
    return engine_.add_node(std::move(node));
}

NodeId GraphService::add_endpoint(std::unique_ptr<Node> endpoint, std::shared_ptr<NodeBinding> binding)
{
    assert(commands_.on_thread());
    if (!endpoint || !binding)
        throw Error(RetCode::EPARAM);
    auto &node = *endpoint;
    node.prepare(engine_.block_period());
    const auto id = engine_.add_node(std::move(endpoint));
    auto remove_node = make_scope_exit([&]() noexcept { engine_.remove_node(id); });
    // Reserve the binding entry before bind() can create a file.
    const auto entry = bindings_.emplace(id, nullptr).first;
    auto unbind = make_scope_exit([&]() noexcept {
        binding->unbind();
        bindings_.erase(entry);
    });
    binding->bind(node);
    if (binding->caller_driven())
    {
        const std::lock_guard<std::mutex> lock(transfers_mutex_);
        transfers_.emplace(id, binding);
    }
    entry->second = std::move(binding);
    unbind.dismiss();
    remove_node.dismiss();
    return id;
}

std::shared_ptr<NodeBinding> GraphService::find_transfer_binding(NodeId node) noexcept
{
    const std::lock_guard<std::mutex> lock(transfers_mutex_);
    const auto entry = transfers_.find(node);
    return entry == transfers_.end() ? nullptr : entry->second;
}

NodeBinding *GraphService::binding(NodeId node)
{
    assert(commands_.on_thread());
    if (auto *found = find_binding(node))
        return found;
    engine_.node(node); // Distinguish an unbound node from an invalid handle.
    return nullptr;
}

void GraphService::assert_on_thread() const noexcept
{
    assert(commands_.on_thread());
}

PortSpec GraphService::output_spec(NodeId port)
{
    assert(commands_.on_thread());
    const auto ports = engine_.node(port.base())->outputs();
    if (port.port() >= ports.size())
        throw Error(RetCode::EPORT);
    return ports[port.port()];
}

void GraphService::connect(NodeId from, NodeId to)
{
    assert(commands_.on_thread());
    engine_.connect(from, to);
}

void GraphService::disconnect(NodeId from, NodeId to)
{
    assert(commands_.on_thread());
    engine_.disconnect(from, to);
}

void GraphService::disconnect(NodeId to)
{
    assert(commands_.on_thread());
    engine_.disconnect(to);
}

void GraphService::remove(NodeId node)
{
    assert(commands_.on_thread());
    const auto entry = bindings_.find(node);
    if (entry != bindings_.end())
    {
        const auto &endpoint = entry->second;
        if (endpoint->caller_driven())
        {
            const std::lock_guard<std::mutex> lock(transfers_mutex_);
            transfers_.erase(node);
        }
        endpoint->unbind();
        bindings_.erase(entry);
    }
    engine_.remove_node(node);
}

NodeBinding *GraphService::find_binding(NodeId node) const noexcept
{
    const auto entry = bindings_.find(node);
    return entry == bindings_.end() ? nullptr : entry->second.get();
}

void GraphService::commit()
{
    assert(commands_.on_thread());
    if (engine_.state() != Engine::State::Running)
    {
        engine_.commit();
        return;
    }
    if (!engine_.dirty())
        return;

    const auto plan = engine_.plan_nodes();
    std::vector<NodeId> previous;
    if (!plan.empty())
        previous.assign(plan.begin(), plan.end());

    engine_.commit();
    const auto current = engine_.plan_nodes();
    const View<const NodeId> old_plan{previous.data(), previous.size()};
    auto rollback = make_scope_exit([this]() noexcept { stop(); });
    for (auto it = previous.rbegin(); it != previous.rend(); ++it)
        if (auto *endpoint = find_binding(*it))
            if (!contains_node(current, *it))
                endpoint->stop();
    for (const auto id : current)
        if (auto *endpoint = find_binding(id))
            if (!contains_node(old_plan, id))
                endpoint->start();
    rollback.dismiss();
    notify_started(current, old_plan);
}

void GraphService::start()
{
    assert(commands_.on_thread());
    if (engine_.state() == Engine::State::Running)
        throw Error(RetCode::BUSY);
    engine_.commit();
    auto rollback = make_scope_exit([this]() noexcept { stop(); });
    for (const auto id : engine_.plan_nodes())
        if (auto *endpoint = find_binding(id))
            endpoint->start();
    engine_.start();
    rollback.dismiss();
    notify_started(engine_.plan_nodes(), {});
}

void GraphService::notify_started(View<const NodeId> current, View<const NodeId> previous) noexcept
{
    for (const auto &entry : bindings_)
        if (contains_node(current, entry.first) && !contains_node(previous, entry.first))
            entry.second->on_started();
}

void GraphService::stop() noexcept
{
    assert(commands_.on_thread());
    for (auto it = bindings_.rbegin(); it != bindings_.rend(); ++it)
        it->second->stop();
    engine_.stop();
}

void GraphService::set_paused(NodeId node, bool paused)
{
    assert(commands_.on_thread());
    engine_.set_paused(node, paused);
}

std::string GraphService::dump_json()
{
    assert(commands_.on_thread());
    std::vector<const Backend *> drivers;
    std::vector<ConfiguredNode> nodes;
    const auto draft = engine_.draft_nodes();
    const auto connections = engine_.draft_connections();
    nodes.reserve(draft.size());
    for (const auto &entry : draft)
    {
        DeviceStatus status{};
        if (const auto *endpoint = find_binding(entry.id))
        {
            status = endpoint->device_status();
            if (const auto *backend = endpoint->backend())
                drivers.push_back(backend);
        }
        nodes.push_back({entry.id, entry.node, entry.paused, status});
    }
    return aereborn::dump_json(engine_, {nodes.data(), nodes.size()}, {connections.data(), connections.size()},
                              {drivers.data(), drivers.size()});
}

} // namespace aereborn
