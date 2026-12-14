#include "graph_service.h"
#include "core/command_queue.h"
#include "diag/graph_diagnostics.h"
#include <cassert>
#include <utility>
#include <vector>

using namespace aereborn;

GraphService::GraphService(CommandQueue &commands, BlockPeriod period)
    : commands_(commands), engine_(period)
{
}

GraphService::~GraphService()
{
    assert_on_thread();
    // External calls have already returned, so teardown can unbind directly.
    for (auto it = bindings_.rbegin(); it != bindings_.rend(); ++it)
        it->second.get()->unbind();
    engine_.stop();
}

NodeId GraphService::add_node(std::unique_ptr<Node> node, const std::string &name)
{
    assert_on_thread();
    return engine_.add_node(std::move(node), name);
}

NodeId GraphService::add_endpoint(std::unique_ptr<Node> endpoint, std::unique_ptr<NodeBinding> binding,
                                  NodeName name)
{
    return bind_endpoint(std::move(endpoint), std::move(binding), false, std::move(name));
}

NodeId GraphService::add_transfer_endpoint(std::unique_ptr<Node> endpoint, std::unique_ptr<NodeBinding> binding,
                                           const std::string &name)
{
    return bind_endpoint(std::move(endpoint), std::move(binding), true, {name});
}

NodeId GraphService::bind_endpoint(std::unique_ptr<Node> endpoint, std::unique_ptr<NodeBinding> binding,
                                   bool transfer, NodeName name)
{
    assert_on_thread();
    if (!binding)
        throw Error(RetCode::EPARAM);
    auto *node = endpoint.get();
    const bool dirty = engine_.dirty();
    const auto id = engine_.add_prepared_node(std::move(endpoint), std::move(name));
    auto remove_node = make_scope_exit([&]() noexcept { engine_.discard_new_node(id, dirty); });

    // Reserve the entry before bind() can create a file. A transfer becomes visible only after bind().
    std::unique_lock<std::mutex> lock(bindings_mutex_);
    const auto entry = bindings_.emplace(id, BindingEntry{}).first;
    lock.unlock();
    auto rollback = make_scope_exit([&]() noexcept {
        binding->unbind();
        const std::lock_guard<std::mutex> guard(bindings_mutex_);
        bindings_.erase(entry);
    });
    binding->bind(id, *node);
    if (transfer)
    {
        const std::lock_guard<std::mutex> guard(bindings_mutex_);
        entry->second.transfer = std::move(binding);
    }
    else
        entry->second.owned = std::move(binding);
    rollback.dismiss();
    remove_node.dismiss();
    return id;
}

NodeId GraphService::lookup(const std::string &name) const
{
    assert_on_thread();
    return engine_.lookup(name);
}

void GraphService::assert_on_thread() const noexcept
{
    assert(commands_.on_thread());
}

PortSpec GraphService::output_spec(NodeId port)
{
    assert_on_thread();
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
    return engine_.in_plan(node);
}

void GraphService::connect(NodeId from, NodeId to)
{
    assert_on_thread();
    engine_.connect(from, to);
}

void GraphService::disconnect(NodeId to)
{
    assert_on_thread();
    engine_.disconnect(to);
}

void GraphService::remove(NodeId node)
{
    assert_on_thread();
    const auto entry = bindings_.find(node);
    if (entry != bindings_.end())
    {
        std::unique_lock<std::mutex> lock(bindings_mutex_);
        auto binding = std::move(entry->second);
        bindings_.erase(entry);
        lock.unlock();
        binding.get()->unbind();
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
    assert_on_thread();
    if (engine_.state() != Engine::State::Running)
        engine_.commit();
    else
        apply_plan(false);
}

void GraphService::start()
{
    assert_on_thread();
    if (engine_.state() == Engine::State::Running)
        throw Error(RetCode::BUSY);
    apply_plan(true);
}

void GraphService::apply_plan(bool start_clock)
{
    // Preparation may fail without changing either the clock or the running bindings.
    PlanOrder previous;
    const bool published = engine_.commit(start_clock ? nullptr : &previous);
    if (!start_clock && !published)
        return;

    // After publication a failed start must stop the entire new plan.
    auto rollback = make_scope_exit([this]() noexcept { stop(); });
    for (auto it = previous.ids.rbegin(); it != previous.ids.rend(); ++it)
        if (!engine_.in_plan(*it))
            if (auto *binding = find_binding(*it))
                binding->stop();

    for (const auto id : engine_.plan_nodes())
        if (!previous.contains(id))
            if (auto *binding = find_binding(id))
                binding->start();
    if (start_clock)
        engine_.start();
    rollback.dismiss();

    // Publish notifications in stable node ID order only after every start succeeded.
    for (const auto &entry : bindings_)
        if (!previous.contains(entry.first) && engine_.in_plan(entry.first))
            entry.second.get()->on_started();
}

void GraphService::stop() noexcept
{
    assert_on_thread();
    for (auto it = bindings_.rbegin(); it != bindings_.rend(); ++it)
        it->second.get()->stop();
    engine_.stop();
}

void GraphService::set_paused(NodeId node, bool paused)
{
    assert_on_thread();
    engine_.set_paused(node, paused);
}

void GraphService::set_imute(NodeId input, bool muted)
{
    assert_on_thread();
    engine_.set_imute(input, muted);
}

void GraphService::set_omute(NodeId output, bool muted)
{
    assert_on_thread();
    engine_.set_omute(output, muted);
}

std::string GraphService::dump_json()
{
    assert_on_thread();
    std::vector<const Backend *> drivers;
    drivers.reserve(bindings_.size());
    for (const auto &entry : bindings_)
        if (const auto *backend = entry.second.get()->backend())
            drivers.push_back(backend);

    const auto inspect_binding = [](NodeId id, DiagWriter &out, void *context) {
        if (const auto *binding = static_cast<const GraphService *>(context)->find_binding(id))
            binding->inspect(out);
    };
    if (prepare_inspect_)
        prepare_inspect_(inspect_context_);
    return aereborn::dump_json(engine_, {drivers.data(), drivers.size()},
                              DiagScope::Draft, inspect_binding, this);
}
