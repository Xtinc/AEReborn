#ifndef AEREBORN_CORE_AUDIO_ENGINE_H
#define AEREBORN_CORE_AUDIO_ENGINE_H

#include "render_plan.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>

namespace aereborn
{

/// @brief Run compiled audio plans on a fixed-period software clock.
/// @note Serialize control calls and destruction. Clock callbacks cannot call control methods.
/// @note block_period() and tick_position() may run concurrently while the Engine is alive.
class Engine
{
  public:
    /// @brief Lifecycle state, as observed on the control side.
    enum class State
    {
        Unprepared,
        Ready,
        Running
    };

    /// @brief Construct an engine without a plan.
    /// @param block_period Fixed duration of each tick.
    /// @throws Error RetCode::EPARAM if the period is unsupported.
    explicit Engine(BlockPeriod block_period);

    /// @brief Stop the clock and release all plans and nodes.
    ~Engine();

    Engine(const Engine &) = delete;
    Engine &operator=(const Engine &) = delete;

    /// @brief Install a compiled plan, waiting for block-boundary takeover when running.
    /// @pre Submit the latest candidate on the control thread. Nodes may only run on one clock.
    /// @throws Error RetCode::EPARAM for a null plan or a plan compiled for a different period.
    /// @return The retired plan, safe to inspect and release on the control thread.
    std::unique_ptr<RenderPlan> submit(std::unique_ptr<RenderPlan> plan);

    /// @brief Start with a new plan or resume the published one at the current tick position.
    /// @throws Error RetCode::ESTATE without a plan, EPARAM on period mismatch, BUSY if running.
    /// @note Thread creation failure leaves the published plan and generation unchanged.
    void start(std::unique_ptr<RenderPlan> plan = {});

    /// @brief Stop the clock and wait for any in-flight block.
    /// @throws Error RetCode::BUSY if called from this engine's clock thread.
    void stop();

    /// @brief Reset nodes and the tick position while stopped.
    /// @throws Error RetCode::BUSY while running.
    /// @note Resets the current plan nodes and sets the next tick to zero.
    void reset();

    /// @brief Query the fixed block period.
    /// @return The duration supplied to the constructor.
    BlockPeriod block_period() const noexcept
    {
        return period_;
    }

    /// @brief Query the current tick position.
    /// @return The zero-based position of the next tick, advanced after each completed block.
    std::uint64_t tick_position() const noexcept;

    /// @brief Return the current lifecycle state on the serialized control side.
    State state() const;

    /// @brief Count published render plans. Each successful submission increments this once.
    std::uint64_t plan_generation() const;

    /// @brief Count software-clock periods skipped since construction or reset.
    /// @note May be read concurrently with rendering.
    std::uint64_t missed_periods() const noexcept { return missed_periods_.load(std::memory_order_relaxed); }

    /// @brief Estimate the most recent tick time in microseconds, including clock bookkeeping.
    /// @note May be read concurrently with rendering. Zero until sampled after construction or reset.
    std::uint64_t last_tick_us() const noexcept { return last_tick_us_.load(std::memory_order_relaxed); }

    /// @brief Borrow the published schedule on the control thread until the next submission.
    const RenderPlan *current_plan() const
    {
        require_control_thread();
        return current_.get();
    }

  private:
    class Clock
    {
      public:
        ~Clock() { stop(); }
        bool running() const noexcept { return thread_.joinable(); }

        /// Keep the first tick blocked until the caller has installed the initial plan.
        std::unique_lock<std::mutex> start(Engine &engine);
        void stop() noexcept;

        /// @brief Publish a plan under the clock mutex and wait for takeover.
        /// @param submitted Slot that the clock clears after taking the plan.
        /// @param plan New plan. The caller keeps ownership throughout the wait.
        /// @pre The clock is running and the control side is the sole submitter.
        void submit_and_wait(std::atomic<RenderPlan *> &submitted, RenderPlan *plan)
        {
            std::unique_lock<std::mutex> lock(mutex_);
            submitted.store(plan, std::memory_order_release);
            applied_.wait(lock, [&submitted]() noexcept { return submitted.load(std::memory_order_acquire) == nullptr; });
        }

      private:
        std::mutex mutex_;
        std::condition_variable changed_;
        std::condition_variable applied_;
        bool stopping_ = false;
        std::thread thread_;
    };

    void require_control_thread() const;
    std::unique_ptr<RenderPlan> install(std::unique_ptr<RenderPlan> plan) noexcept;
    bool tick(std::chrono::steady_clock::time_point tick_time) noexcept;

    const BlockPeriod period_;
    std::atomic<std::uint64_t> position_{0};
    std::uint64_t plan_generation_ = 0;
    std::atomic<std::uint64_t> missed_periods_{0};
    std::atomic<std::uint64_t> last_tick_us_{0};
    std::unique_ptr<RenderPlan> current_; // Control thread owns and retires plans.
    std::atomic<RenderPlan *> submitted_{nullptr};
    RenderPlan *rendering_ = nullptr; // Clock thread only while running.
    Clock clock_; // Joins before the plan is destroyed.
};

} // namespace aereborn

#endif // AEREBORN_CORE_AUDIO_ENGINE_H
