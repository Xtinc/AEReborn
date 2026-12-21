#include "graph_service.h"
#include "core/command_queue.h"
#include "core/graph_compiler.h"
#include "diag/graph_diagnostics.h"
#include "plugins/dsp_nodes.h"
#include "plugins/user_dsp.h"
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

void GraphService::set_name(NodeId id, const std::string &name)
{
    if (name.empty() && find_node<UserDsp>(id))
        throw Error(RetCode::EPARAM);
    draft().set_name(id, name);
}

NodeId GraphService::add_endpoint(std::unique_ptr<Node> endpoint, std::unique_ptr<NodeBinding> binding,
                                  const std::string &name)
{
    assert_on_thread();
    if (!binding)
        throw Error(RetCode::EPARAM);
    auto *node = endpoint.get();
    const bool dirty = graph_.dirty();
    const auto id = graph_.add_node(std::move(endpoint), block_period());
    auto remove_node = make_scope_exit([&]() noexcept { graph_.discard_new_node(id, dirty); });
    set_name(id, name);

    if (dynamic_cast<TransferBinding *>(binding.get()))
    {
        // Publish only after bind. Keep an owner alive if insertion fails.
        std::shared_ptr<NodeBinding> shared(std::move(binding));
        auto unbind = make_scope_exit([&]() noexcept { shared->unbind(); });
        shared->bind(id, *node);
        const std::lock_guard<std::mutex> lock(transfers_mutex_);
        transfers_.emplace(id.raw, std::static_pointer_cast<TransferBinding>(shared));
        unbind.dismiss();
    }
    else
    {
        // Reserve storage before bind() can create a file.
        const auto entry = bindings_.emplace(id, nullptr).first;
        auto rollback = make_scope_exit([&]() noexcept {
            binding->unbind();
            bindings_.erase(entry);
        });
        binding->bind(id, *node);
        entry->second = std::move(binding);
        rollback.dismiss();
    }
    remove_node.dismiss();
    return id;
}

void GraphService::assert_on_thread() const noexcept
{
    assert(commands_.on_thread());
}

void GraphService::remove(NodeId node)
{
    assert_on_thread();
    // Reserve ownership before editing so allocation failure leaves the entire draft intact.
    if (find_binding(node))
        pending_removals_.push_back(graph_.retain_entry(node));
    graph_.remove_node(node);
}

void GraphService::finish_removals() noexcept
{
    for (const auto &entry : pending_removals_)
        unbind(entry->id);
    pending_removals_.clear();
}

void GraphService::unbind(NodeId node) noexcept
{
    const auto entry = bindings_.find(node);
    if (entry != bindings_.end())
    {
        auto binding = std::move(entry->second);
        bindings_.erase(entry);
        binding->unbind();
    }
    else
    {
        std::unique_lock<std::mutex> lock(transfers_mutex_);
        const auto transfer = transfers_.find(node.raw);
        if (transfer != transfers_.end())
        {
            auto binding = std::move(transfer->second);
            transfers_.erase(transfer);
            lock.unlock();
            binding->unbind();
        }
    }
}

NodeBinding *GraphService::find_binding(NodeId node) const noexcept
{
    const auto entry = bindings_.find(node);
    if (entry != bindings_.end())
        return entry->second.get();
    const auto transfer = transfers_.find(node.raw);
    return transfer == transfers_.end() ? nullptr : transfer->second.get();
}

void GraphService::apply_plan(bool start_clock)
{
    assert_on_thread();
    const bool dirty = graph_.dirty();
    if (!start_clock && !dirty)
        return;
    const bool running = engine_.state() == Engine::State::Running;
    if (start_clock && running)
        throw Error(RetCode::BUSY);

    auto plan = dirty ? compile(graph_, block_period()) : nullptr;
    const auto *current = engine_.current_plan();
    const auto *next = plan ? plan.get() : current;

    // A stopped commit needs no endpoint transitions. Allocate before starting any I/O.
    std::vector<std::pair<NodeId, NodeBinding *>> joining;
    if (start_clock || running)
        for (std::size_t i = 0; i < next->size(); ++i)
        {
            const auto id = next->entry_at(i).id;
            if (running && current->contains(id))
                continue;
            if (auto *binding = find_binding(id))
                joining.emplace_back(id, binding);
        }

    std::size_t attempted = 0;
    auto rollback = make_scope_exit([&]() noexcept {
        while (attempted)
            joining[--attempted].second->stop();
    });
    // Include a partially started endpoint in the rollback.
    while (attempted < joining.size())
        joining[attempted++].second->start();
    std::unique_ptr<RenderPlan> retired;
    if (start_clock)
        engine_.start(std::move(plan));
    else
        retired = engine_.submit(std::move(plan));
    rollback.dismiss();

    // Publication is the last fallible operation.
    if (dirty)
    {
        graph_.mark_clean();
        journal_.record(JournalLevel::Info, "graph", {}, {}, "plan=%llu nodes=%zu conns=%zu",
                        static_cast<unsigned long long>(engine_.plan_generation()), next->size(), next->routes().size());
    }
    if (start_clock)
        journal_.record(JournalLevel::Info, "graph", {}, {}, "engine started");
    if (running)
        stop_departed(*retired, next);
    finish_removals();

    std::sort(joining.begin(), joining.end());
    for (const auto &entry : joining)
        entry.second->on_started();
}

void GraphService::stop_departed(const RenderPlan &previous, const RenderPlan *next) noexcept
{
    for (auto i = previous.size(); i > 0; --i)
    {
        const auto id = previous.entry_at(i - 1).id;
        if (next && next->contains(id))
            continue;
        if (auto *binding = find_binding(id))
            binding->stop();
    }
}

void GraphService::stop() noexcept
{
    assert_on_thread();
    if (engine_.state() != Engine::State::Running)
        return;
    stop_departed(*engine_.current_plan(), nullptr);
    engine_.stop();
    journal_.record(JournalLevel::Info, "graph", {}, {}, "engine stopped missed=%llu",
                    static_cast<unsigned long long>(engine_.missed_periods()));
}

void GraphService::set_gain(NodeId matrix, float gain)
{
    node<Matrix>(matrix).set_gain(gain);
}

void GraphService::set_high_priority(NodeId input, bool high)
{
    node<Mixer>(input.base()).set_high_priority(input.port(), high);
}

std::string GraphService::dump_json()
{
    assert_on_thread();
    std::vector<const Backend *> drivers;
    drivers.reserve(bindings_.size() + transfers_.size());
    for (const auto id : graph_.draft_nodes())
        if (const auto *binding = find_binding(id))
            if (const auto *backend = binding->backend())
                drivers.push_back(backend);

    const auto inspect_binding = [](NodeId id, DiagWriter &out, void *context) {
        if (const auto *binding = static_cast<const GraphService *>(context)->find_binding(id))
            binding->inspect(out);
    };
    return aereborn::dump_json(graph_, engine_, {drivers.data(), drivers.size()},
                              DiagScope::Draft, inspect_binding, this, journal_.summary());
}
