#ifndef AEREBORN_CORE_COMMAND_QUEUE_H
#define AEREBORN_CORE_COMMAND_QUEUE_H

#include "error_handling.h"
#include <chrono>
#include <condition_variable>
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

/// @brief Serialized command queue with a single wake handler.
/// @note All submitted commands, wake callbacks, and the optional stop hook execute sequentially
///       on one dedicated worker thread.
/// @note Real-time Node::process() paths must not call sync() or post(); use pre-allocated
///       handoff primitives instead. ActiveBackend callbacks must not call sync().
class CommandQueue
{
  public:
    using Clock = std::chrono::steady_clock;
    using Task = std::function<void()>;
    using WakeHandler = void (*)(void *);

    /// @brief Construct the queue and launch its worker thread.
    /// @note Thread creation exceptions propagate without leaving a running worker.
    CommandQueue();

    /// @brief Stop the queue and join the worker thread.
    /// @pre Serialize destruction with stop() on the owning side. External calls must have returned.
    ~CommandQueue() { stop(); }

    CommandQueue(const CommandQueue &) = delete;
    CommandQueue &operator=(const CommandQueue &) = delete;

    /// @brief Close submissions, finish in-flight work, drain accepted commands, discard pending
    ///        wakes, optionally run on_stop, and join.
    /// @param on_stop Optional cleanup task run on the worker thread after draining queued commands.
    ///        The callback must not throw.
    /// @pre Must not be called from this queue's worker thread. Serialize calls to stop() and
    ///      destruction on the owning side.
    /// @note Idempotent after the worker has joined; subsequent calls ignore on_stop.
    /// @note A wake becomes in flight when selected under the queue mutex. Its callback may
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

    void submit_sync(SyncTask &task);
    void run_batch(std::vector<Task> &batch, SyncTask *sync) noexcept;
    void run() noexcept;

    std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable sync_cv_;
    std::vector<Task> queue_;
    SyncTask *sync_head_ = nullptr;
    SyncTask *sync_tail_ = nullptr;
    WakeHandler wake_handler_ = nullptr;
    void *wake_context_ = nullptr;
    Clock::time_point wake_deadline_ = Clock::time_point::max();
    bool wake_pending_ = false;
    Task on_stop_;
    bool stopping_ = false;
    std::thread worker_;
};

} // namespace aereborn

#endif // AEREBORN_CORE_COMMAND_QUEUE_H
