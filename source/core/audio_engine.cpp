#include "audio_engine.h"
#include "audio_message.h"

#include <string>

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

} // namespace

void aereborn::throw_unexpected_node_type(NodeId id, const Node &node)
{
    throw Error(RetCode::ETYPE, "node #" + std::to_string(id.node()) + " (" + node.type_name() +
                                   "): unexpected node type");
}

/// @brief Launch the worker that drives the engine's ticks.
/// @param engine Engine to drive, kept alive until the worker joins.
void Engine::Clock::start(Engine &engine)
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

void Engine::Clock::stop() noexcept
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

Engine::Engine(BlockPeriod period)
    : period_(checked_period(period))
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
    const bool swapped = runner_.render(period_, tick, tick_time);
    position_.store(tick + 1, std::memory_order_release);
    return swapped;
}

NodeId Engine::add_node(std::unique_ptr<Node> instance)
{
    require_control_thread();
    return graph_.add_node(std::move(instance));
}

NodeId Engine::add_prepared_node(std::unique_ptr<Node> instance)
{
    require_control_thread();
    return graph_.add_node(std::move(instance), period_);
}

void Engine::set_name(NodeId id, const std::string &name)
{
    require_control_thread();
    graph_.set_name(id, name);
}

NodeId Engine::lookup(const std::string &name) const
{
    require_control_thread();
    return graph_.lookup(name);
}

void Engine::remove_node(NodeId id)
{
    require_control_thread();
    graph_.remove_node(id);
}

void Engine::replace_node(NodeId id, std::unique_ptr<Node> replacement)
{
    require_control_thread();
    graph_.replace_node(id, std::move(replacement));
}

void Engine::set_paused(NodeId id, bool paused)
{
    require_control_thread();
    graph_.set_paused(id, paused);
}

void Engine::set_imute(NodeId input, bool muted)
{
    require_control_thread();
    graph_.set_imute(input, muted);
}

void Engine::set_omute(NodeId output, bool muted)
{
    require_control_thread();
    graph_.set_omute(output, muted);
}

const NodeEntry &Engine::draft_entry(NodeId id) const
{
    require_control_thread();
    return graph_.entry(id);
}

Node *Engine::node(NodeId id)
{
    require_control_thread();
    return graph_.node(id);
}

const Node *Engine::node(NodeId id) const
{
    require_control_thread();
    return graph_.node(id);
}

const Node *Engine::find_node(NodeId id) const noexcept
{
    assert(clock_engine != this);
    return graph_.node_if_present(id);
}

PortSpec Engine::output_spec(NodeId port) const
{
    require_control_thread();
    return graph_.output_spec(port);
}

bool Engine::paused(NodeId id) const
{
    require_control_thread();
    return graph_.paused(id);
}

ConnId Engine::connect(NodeId from, NodeId to)
{
    require_control_thread();
    return graph_.connect(from, to);
}

void Engine::disconnect(ConnId id)
{
    require_control_thread();
    graph_.disconnect(id);
}

void Engine::disconnect(NodeId to)
{
    require_control_thread();
    graph_.disconnect_input(to);
}

std::vector<NodeId> Engine::draft_nodes() const
{
    require_control_thread();
    return graph_.draft_nodes();
}

std::vector<Connection> Engine::draft_connections() const
{
    require_control_thread();
    return graph_.draft_connections();
}

bool Engine::in_plan(NodeId node) const
{
    require_control_thread();
    return runner_.contains(node);
}

void Engine::discard_new_node(NodeId id, bool previously_dirty) noexcept
{
    graph_.discard_new_node(id, previously_dirty);
}

Engine::PreparedPlan Engine::prepare()
{
    require_control_thread();
    return graph_.dirty() ? PreparedPlan(graph_.resolve(), period_) : PreparedPlan{};
}

void Engine::publish(PreparedPlan plan) noexcept
{
    assert(clock_engine != this);
    assert(plan);
    runner_.publish(std::move(plan.plan_), state_ == State::Running ? &clock_ : nullptr);
    ++plan_generation_;
    graph_.mark_clean();
    if (state_ == State::Unprepared)
        state_ = State::Ready;
    AUDIO_INFO_PRINT("plan=%llu nodes=%zu conns=%zu", static_cast<unsigned long long>(plan_generation_),
                     runner_.nodes().size(), runner_.connections().size());
}

void Engine::commit()
{
    if (auto plan = prepare())
        publish(std::move(plan));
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
    clock_.start(*this);
    state_ = State::Running;
    AUDIO_INFO_PRINT("engine started period=%ums plan=%llu", static_cast<unsigned>(period_),
                     static_cast<unsigned long long>(plan_generation_));
}

void Engine::stop()
{
    require_control_thread();
    if (state_ == State::Running)
    {
        clock_.stop();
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
    runner_.reset(graph_);
    graph_.reset_nodes();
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
    return graph_.dirty();
}

std::uint64_t Engine::plan_generation() const
{
    require_control_thread();
    return plan_generation_;
}

View<const NodeId> Engine::plan_nodes() const
{
    require_control_thread();
    return runner_.nodes();
}

const Node &Engine::plan_node_at(std::size_t index) const
{
    return *plan_entry_at(index).node;
}

const NodeEntry &Engine::plan_entry_at(std::size_t index) const
{
    require_control_thread();
    return runner_.entry_at(index);
}

View<const Connection> Engine::plan_connections() const
{
    require_control_thread();
    return runner_.connections();
}

std::uint64_t Engine::tick_position() const noexcept
{
    return position_.load(std::memory_order_acquire);
}
