#ifndef AEREBORN_CORE_COMMAND_QUEUE_H
#define AEREBORN_CORE_COMMAND_QUEUE_H

#include "error_handling.h"
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace aereborn
{

/// @brief Single-threaded serialized command queue with steady-clock timers.
/// @note All submitted commands, timers, and the optional stop hook execute sequentially
///       on one dedicated worker thread.
/// @note Unrepresentable timer deadlines are clamped to Clock::time_point::max().
/// @note Real-time Node::process() paths must not call sync() or post(); use pre-allocated
///       handoff primitives instead. ActiveBackend callbacks must not call sync().
class CommandQueue
{
  public:
    using Clock = std::chrono::steady_clock;
    using Duration = std::chrono::milliseconds;
    using Task = std::function<void()>;
    using TimerId = std::uint64_t;
    using WakeHandler = void (*)(void *);

    /// @brief Construct the queue and launch its worker thread.
    /// @note Thread creation exceptions propagate without leaving a running worker.
    CommandQueue();

    /// @brief Stop the queue and join the worker thread.
    /// @pre Serialize destruction with stop() on the owning side. External calls must have returned.
    ~CommandQueue() { stop(); }

    CommandQueue(const CommandQueue &) = delete;
    CommandQueue &operator=(const CommandQueue &) = delete;

    /// @brief Stop accepting commands and selecting timers. Finish in-flight work, drain accepted
    ///        immediate commands, drop pending timers, optionally run on_stop, and join.
    /// @param on_stop Optional cleanup task run on the worker thread after draining queued
    ///        commands and destroying dropped timers. The callback must not throw.
    /// @pre Must not be called from this queue's worker thread. Serialize calls to stop() and
    ///      destruction on the owning side.
    /// @note Idempotent after the worker has joined; subsequent calls ignore on_stop.
    /// @note A timer becomes in flight when selected under the queue mutex. Its callback may
    ///       begin or finish after shutdown closes submissions.
    void stop(Task on_stop = {}) noexcept;

    /// @brief Report whether the caller is currently executing on this queue's worker thread.
    bool on_thread() const noexcept;

    /// @brief Execute fn synchronously on the worker thread and return its result.
    /// @tparam Fn Callable invoked as an lvalue without copying or moving it.
    /// @return Result of fn. The caller is responsible for the lifetime of any returned reference.
    /// @throws Error RetCode::ESTATE if an external submission finds the queue stopped or stopping.
    /// @note Submitting and waiting for accepted work requires no heap allocation. Exceptions from fn propagate.
    /// @note Executes inline without queueing if already on the worker thread (including inside on_stop).
    template <class Fn> auto sync(Fn &&fn) -> decltype(fn())
    {
        if (on_thread())
            return fn();

        using R = decltype(fn());
        struct Call final : SyncTask
        {
            explicit Call(Fn &callable) noexcept : fn(callable) {}

            Fn &fn;
            SyncResult<R> result;
            std::exception_ptr error;

            void run() noexcept override
            {
                try
                {
                    result.invoke(fn);
                }
                catch (...)
                {
                    error = std::current_exception();
                }
            }
        } call(fn);
        submit_sync(call);
        if (call.error)
            std::rethrow_exception(call.error);
        return call.result.take();
    }

    /// @brief Submit an asynchronous command without waiting for execution to finish.
    /// @param task Callable to execute; must not throw uncaught exceptions.
    /// @return True if queued, false if task is empty or the queue is stopping.
    /// @note Always queues even when called from the worker thread. May briefly lock or allocate.
    bool post(Task task);

    /// @brief Install or clear the queue's allocation-free wake handler on its control thread.
    /// @note The caller owns the context. The handler runs on the control thread and must not throw.
    void set_wake_handler(WakeHandler handler, void *context) noexcept;

    /// @brief Signal the wake handler once for pending work without allocating a command.
    /// @note May briefly lock. Calls after shutdown begins are ignored.
    void wake() noexcept;

    /// @brief Set the handler's next one-shot deadline from the control thread. Max clears it.
    void wake_at(Clock::time_point deadline) noexcept;

    /// @brief Schedule a one-shot delayed command on the worker thread.
    /// @param delay Delay before execution (negative values are clamped to zero).
    /// @param task Callable to execute; must not throw uncaught exceptions.
    /// @return Nonzero timer ID on success, or 0 if task is empty or the queue is stopping.
    TimerId post_after(Duration delay, Task task);

    /// @brief Schedule a periodic command on the worker thread.
    /// @param interval Positive interval between executions (rescheduled after each execution).
    /// @param task Callable to execute (preserved across firings without copying); must not throw.
    /// @return Nonzero timer ID on success, or 0 if interval <= 0, task is empty, or stopping.
    TimerId post_every(Duration interval, Task task);

    /// @brief Cancel a pending timer.
    /// @param id Timer ID returned by post_after() or post_every() (0 or unknown ID is a no-op).
    /// @note Safe to call from any thread, including inside the timer's own callback.
    /// @note A callback already selected by the worker runs to completion. Cancellation prevents
    ///       future firings. The caller releases any pending callback it removes outside the mutex.
    void cancel(TimerId id) noexcept;

  private:
    template <class R, class = void> struct SyncResult
    {
        template <class Fn> void invoke(Fn &fn) { value = ::new (&storage) R(fn()); }
        R &&take() noexcept { return std::move(*value); }
        ~SyncResult()
        {
            if (value)
                value->~R();
        }

        typename std::aligned_storage<sizeof(R), alignof(R)>::type storage;
        R *value = nullptr;
    };

    template <class R> struct SyncResult<R, typename std::enable_if<std::is_reference<R>::value>::type>
    {
        template <class Fn> void invoke(Fn &fn)
        {
            auto &&reference = fn();
            value = std::addressof(reference);
        }
        R take() const noexcept { return static_cast<R>(*value); }

        typename std::remove_reference<R>::type *value = nullptr;
    };

    template <class R> struct SyncResult<R, typename std::enable_if<std::is_void<R>::value>::type>
    {
        template <class Fn> void invoke(Fn &fn) { fn(); }
        void take() const noexcept {}
    };

    struct SyncTask
    {
        virtual void run() noexcept = 0;
        SyncTask *next = nullptr;
        std::size_t preceding_posts = 0;
        bool done = false;

      protected:
        ~SyncTask() = default;
    };

    struct Timer
    {
        TimerId id = 0;
        Clock::time_point deadline;
        Duration interval{0}; // 0 = one-shot
        Task task;            // Empty while currently executing on the worker thread

        void swap(Timer &other) noexcept
        {
            std::swap(id, other.id);
            std::swap(deadline, other.deadline);
            std::swap(interval, other.interval);
            task.swap(other.task);
        }
    };

    TimerId add_timer(Duration delay, Duration interval, Task task);
    std::vector<Timer>::iterator find_timer(TimerId id) noexcept;
    std::vector<Timer>::iterator earliest_timer() noexcept;
    void erase_timer(std::vector<Timer>::iterator it) noexcept;
    void submit_sync(SyncTask &task);
    void run_batch(std::vector<Task> &batch, SyncTask *sync) noexcept;
    void run() noexcept;

    std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable sync_cv_;
    std::vector<Task> queue_;
    SyncTask *sync_head_ = nullptr;
    SyncTask *sync_tail_ = nullptr;
    std::vector<Timer> timers_;
    WakeHandler wake_handler_ = nullptr;
    void *wake_context_ = nullptr;
    Clock::time_point wake_deadline_ = Clock::time_point::max();
    bool wake_pending_ = false;
    Task on_stop_;
    TimerId next_timer_id_ = 1;
    bool stopping_ = false;
    std::thread worker_;
};

} // namespace aereborn

#endif // AEREBORN_CORE_COMMAND_QUEUE_H
