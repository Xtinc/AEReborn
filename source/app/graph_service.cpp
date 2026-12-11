#include "graph_service.h"
#include "core/command_queue.h"
#include "diag/graph_diagnostics.h"
#include <algorithm>
#include <cassert>
#include <utility>
#include <vector>

using namespace aereborn;

static bool contains_node(View<const NodeId> nodes, NodeId id) noexcept
{
    return std::find(nodes.begin(), nodes.end(), id) != nodes.end();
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
        it->second.get()->unbind();
    engine_.stop();
}

NodeId GraphService::add_node(std::unique_ptr<Node> node)
{
    assert(commands_.on_thread());
    return engine_.add_node(std::move(node));
}

NodeId GraphService::add_endpoint(std::unique_ptr<Node> endpoint, std::unique_ptr<NodeBinding> binding)
{
    return add_endpoint(std::move(endpoint), std::move(binding), {});
}

NodeId GraphService::add_transfer_endpoint(std::unique_ptr<Node> endpoint, std::shared_ptr<NodeBinding> binding)
{
    return add_endpoint(std::move(endpoint), {}, std::move(binding));
}

NodeId GraphService::add_endpoint(std::unique_ptr<Node> endpoint, std::unique_ptr<NodeBinding> owned,
                                  std::shared_ptr<NodeBinding> transfer)
{
    assert(commands_.on_thread());
    auto *binding = owned ? owned.get() : transfer.get();
    if (!binding)
        throw Error(RetCode::EPARAM);
    auto *node = endpoint.get();
    const auto id = engine_.add_prepared_node(std::move(endpoint));
    auto remove_node = make_scope_exit([&]() noexcept { engine_.remove_node(id); });
    // Reserve the binding entry before bind() can create a file.
    const auto entry = bindings_.emplace(id, BindingEntry{}).first;
    auto unbind = make_scope_exit([&]() noexcept {
        binding->unbind();
        bindings_.erase(entry);
    });
    binding->bind(id, *node);
    if (transfer)
    {
        const std::lock_guard<std::mutex> lock(transfers_mutex_);
        transfers_.emplace(id, transfer);
        entry->second.transfer = binding;
    }
    else
        entry->second.owned = std::move(owned);
    unbind.dismiss();
    remove_node.dismiss();
    return id;
}

void GraphService::assert_on_thread() const noexcept
{
    assert(commands_.on_thread());
}

PortSpec GraphService::output_spec(NodeId port)
{
    assert(commands_.on_thread());
    return engine_.output_spec(port);
}

bool GraphService::dirty() const
{
    assert_on_thread();
    return engine_.dirty();
}

bool GraphService::in_plan(NodeId node) const
{
    assert_on_thread();
    return contains_node(engine_.plan_nodes(), node.base());
}

void GraphService::connect(NodeId from, NodeId to)
{
    assert(commands_.on_thread());
    engine_.connect(from, to);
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
        auto endpoint = std::move(entry->second);
        bindings_.erase(entry);
        std::shared_ptr<NodeBinding> transfer;
        if (endpoint.transfer)
        {
            const std::lock_guard<std::mutex> lock(transfers_mutex_);
            const auto published = transfers_.find(node);
            transfer = std::move(published->second);
            transfers_.erase(published);
        }
        endpoint.get()->unbind();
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
            entry.second.get()->on_started();
}

void GraphService::stop() noexcept
{
    assert(commands_.on_thread());
    for (auto it = bindings_.rbegin(); it != bindings_.rend(); ++it)
        it->second.get()->stop();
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
    drivers.reserve(bindings_.size());
    for (const auto &entry : bindings_)
        if (const auto *backend = entry.second.get()->backend())
            drivers.push_back(backend);

    const auto inspect_binding = [](NodeId id, DiagWriter &out, void *context) {
        if (const auto *binding = static_cast<const GraphService *>(context)->find_binding(id))
            binding->inspect(out);
    };
    return aereborn::dump_json(engine_, {drivers.data(), drivers.size()},
                              DiagScope::Draft, inspect_binding, this);
}
