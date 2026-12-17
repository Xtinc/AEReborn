#include "graph_service.h"
#include "core/command_queue.h"
#include "diag/graph_diagnostics.h"
#include <algorithm>
#include <cassert>
#include <utility>
#include <vector>

using namespace aereborn;

GraphService::GraphService(CommandQueue &commands, BlockPeriod period, DiagJournal &journal)
    : journal_(journal), commands_(commands), engine_(period)
{
}

GraphService::~GraphService()
{
    assert_on_thread();
    // External calls have already returned, so teardown can unbind directly.
    for (auto it = bindings_.rbegin(); it != bindings_.rend(); ++it)
        it->second->unbind();
    for (auto &entry : transfers_)
        entry.second->unbind();
    engine_.stop();
}

NodeId GraphService::add_node(std::unique_ptr<Node> node)
{
    assert_on_thread();
    return engine_.add_node(std::move(node));
}

NodeId GraphService::add_endpoint(std::unique_ptr<Node> endpoint, std::unique_ptr<NodeBinding> binding)
{
    assert_on_thread();
    if (!binding)
        throw Error(RetCode::EPARAM);
    auto *node = endpoint.get();
    const bool dirty = engine_.dirty();
    const auto id = engine_.add_prepared_node(std::move(endpoint));
    auto remove_node = make_scope_exit([&]() noexcept { engine_.discard_new_node(id, dirty); });

    // Reserve the entry before bind() can create a file.
    const auto entry = bindings_.emplace(id, nullptr).first;
    auto rollback = make_scope_exit([&]() noexcept {
        binding->unbind();
        bindings_.erase(entry);
    });
    binding->bind(id, *node);
    entry->second = std::move(binding);
    rollback.dismiss();
    remove_node.dismiss();
    return id;
}

NodeId GraphService::add_transfer_endpoint(std::unique_ptr<Node> endpoint, std::unique_ptr<TransferBinding> binding)
{
    assert_on_thread();
    if (!binding)
        throw Error(RetCode::EPARAM);
    auto *node = endpoint.get();
    const bool dirty = engine_.dirty();
    const auto id = engine_.add_prepared_node(std::move(endpoint));
    auto remove_node = make_scope_exit([&]() noexcept { engine_.discard_new_node(id, dirty); });

    std::shared_ptr<TransferBinding> shared(std::move(binding));
    auto unbind = make_scope_exit([&]() noexcept { shared->unbind(); });
    shared->bind(id, *node);
    // Keep shared alive across a failed emplace so rollback can still unbind it.
    {
        const std::lock_guard<std::mutex> guard(transfers_mutex_);
        transfers_.emplace(id.raw, shared);
    }
    unbind.dismiss();
    remove_node.dismiss();
    return id;
}

void GraphService::set_name(NodeId id, const std::string &name)
{
    assert_on_thread();
    engine_.set_name(id, name);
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
        auto binding = std::move(entry->second);
        bindings_.erase(entry);
        binding->unbind();
    }
    else
    {
        const auto transfer = transfers_.find(node.raw);
        if (transfer != transfers_.end())
        {
            std::shared_ptr<TransferBinding> binding;
            {
                const std::lock_guard<std::mutex> lock(transfers_mutex_);
                binding = std::move(transfer->second);
                transfers_.erase(transfer);
            }
            binding->unbind();
        }
    }
    engine_.remove_node(node);
}

NodeBinding *GraphService::find_binding(NodeId node) const noexcept
{
    const auto entry = bindings_.find(node);
    if (entry != bindings_.end())
        return entry->second.get();
    const auto transfer = transfers_.find(node.raw);
    return transfer == transfers_.end() ? nullptr : transfer->second.get();
}

void GraphService::commit()
{
    assert_on_thread();
    if (engine_.state() != Engine::State::Running)
    {
        const auto before = engine_.plan_generation();
        engine_.commit();
        if (before != engine_.plan_generation())
            record_plan();
    }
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

void GraphService::record_plan() const noexcept
{
    journal_.record(JournalLevel::Info, "graph", {}, {}, "plan=%llu nodes=%zu conns=%zu",
                    static_cast<unsigned long long>(engine_.plan_generation()), engine_.plan_nodes().size(),
                    engine_.plan_connections().size());
}

void GraphService::apply_plan(bool start_clock)
{
    auto plan = engine_.prepare();
    if (!plan && !start_clock)
        return;

    // Finish all allocations before a backend can start doing I/O.
    std::vector<std::pair<NodeId, NodeBinding *>> joining;
    std::vector<NodeBinding *> leaving;
    const auto next = plan ? plan.nodes() : engine_.plan_nodes();
    for (auto id : next)
        if (start_clock || !engine_.in_plan(id))
            if (auto *binding = find_binding(id))
                joining.emplace_back(id, binding);
    if (!start_clock)
        for (auto id : engine_.plan_nodes())
            if (!plan.contains(id))
                if (auto *binding = find_binding(id))
                    leaving.push_back(binding);

    std::size_t attempted = 0;
    auto rollback = make_scope_exit([&]() noexcept {
        while (attempted)
            joining[--attempted].second->stop();
    });
    // Include a partially started endpoint in the rollback.
    while (attempted < joining.size())
        joining[attempted++].second->start();
    if (plan)
    {
        engine_.publish(std::move(plan));
        record_plan();
    }
    if (start_clock)
    {
        engine_.start();
        journal_.record(JournalLevel::Info, "graph", {}, {}, "engine started");
    }
    rollback.dismiss();

    for (auto it = leaving.rbegin(); it != leaving.rend(); ++it)
        (*it)->stop();
    std::sort(joining.begin(), joining.end());
    for (const auto &entry : joining)
        entry.second->on_started();
}

void GraphService::stop() noexcept
{
    assert_on_thread();
    for (auto it = bindings_.rbegin(); it != bindings_.rend(); ++it)
        it->second->stop();
    for (auto &entry : transfers_)
        entry.second->stop();
    const bool running = engine_.state() == Engine::State::Running;
    engine_.stop();
    if (running)
        journal_.record(JournalLevel::Info, "graph", {}, {}, "engine stopped missed=%llu",
                        static_cast<unsigned long long>(engine_.missed_periods()));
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
    drivers.reserve(bindings_.size() + transfers_.size());
    for (const auto id : engine_.draft_nodes())
        if (const auto *binding = find_binding(id))
            if (const auto *backend = binding->backend())
                drivers.push_back(backend);

    const auto inspect_binding = [](NodeId id, DiagWriter &out, void *context) {
        if (const auto *binding = static_cast<const GraphService *>(context)->find_binding(id))
            binding->inspect(out);
    };
    return aereborn::dump_json(engine_, {drivers.data(), drivers.size()},
                              DiagScope::Draft, inspect_binding, this, journal_.summary());
}
