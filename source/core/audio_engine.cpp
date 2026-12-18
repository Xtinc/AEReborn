#include "audio_engine.h"

#include <utility>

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

/// @brief Launch the worker that drives the engine's ticks.
/// @param engine Engine to drive, kept alive until the worker joins.
std::unique_lock<std::mutex> Engine::Clock::start(Engine &engine)
{
    std::unique_lock<std::mutex> startup(mutex_);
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
    return startup;
}

void Engine::Clock::stop() noexcept
{
    if (!running())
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

// The clock is destroyed first and joins before the plan is destroyed.
Engine::~Engine() = default;

void Engine::require_control_thread() const
{
    if (clock_engine == this)
        throw Error(RetCode::BUSY);
}

bool Engine::tick(std::chrono::steady_clock::time_point tick_time) noexcept
{
    const auto tick = position_.load(std::memory_order_relaxed);
    const auto plan = submitted_.load(std::memory_order_acquire);
    if (plan)
    {
        rendering_ = plan;
        // The control side may now retire the previous plan.
        submitted_.store(nullptr, std::memory_order_release);
    }
    rendering_->render(tick, tick_time);
    position_.store(tick + 1, std::memory_order_release);
    return plan != nullptr;
}

std::unique_ptr<RenderPlan> Engine::submit(std::unique_ptr<RenderPlan> plan)
{
    require_control_thread();
    if (!plan || plan->period != period_)
        throw Error(RetCode::EPARAM);
    if (clock_.running())
        clock_.submit_and_wait(submitted_, plan.get());
    return install(std::move(plan));
}

std::unique_ptr<RenderPlan> Engine::install(std::unique_ptr<RenderPlan> plan) noexcept
{
    if (current_)
        for (const auto &step : current_->steps)
            step.entry->reset_on_entry = true;
    for (const auto &step : plan->steps)
        step.entry->reset_on_entry = false;
    current_.swap(plan);
    ++plan_generation_;
    return plan;
}

void Engine::start(std::unique_ptr<RenderPlan> plan)
{
    require_control_thread();
    if (clock_.running())
        throw Error(RetCode::BUSY);
    if (plan && plan->period != period_)
        throw Error(RetCode::EPARAM);
    if (!plan && !current_)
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
    const auto startup = clock_.start(*this);
    if (plan)
        install(std::move(plan));
    rendering_ = current_.get();
}

void Engine::stop()
{
    require_control_thread();
    clock_.stop();
}

void Engine::reset()
{
    require_control_thread();
    if (clock_.running())
        throw Error(RetCode::BUSY);
    if (current_)
        for (const auto &step : current_->steps)
            step.entry->node->reset();
    position_.store(0, std::memory_order_release);
    missed_periods_.store(0, std::memory_order_relaxed);
    last_tick_us_.store(0, std::memory_order_relaxed);
}

Engine::State Engine::state() const
{
    require_control_thread();
    if (clock_.running())
        return State::Running;
    return current_ ? State::Ready : State::Unprepared;
}

std::uint64_t Engine::plan_generation() const
{
    require_control_thread();
    return plan_generation_;
}

std::uint64_t Engine::tick_position() const noexcept
{
    return position_.load(std::memory_order_acquire);
}
