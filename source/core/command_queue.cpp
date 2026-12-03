#include "command_queue.h"

#include <cassert>

using namespace aereborn;

namespace
{

thread_local const CommandQueue *current_queue = nullptr;

void run_nothrow(CommandQueue::Task &task) noexcept
{
    try
    {
        task();
    }
    catch (...)
    {
        assert(false && "CommandQueue async/stop task must not throw");
    }
}

} // namespace

CommandQueue::CommandQueue()
{
    queue_.reserve(16);
    worker_ = std::thread(&CommandQueue::run, this);
}

void CommandQueue::stop(Task on_stop) noexcept
{
    assert(!on_thread() && "Cannot stop CommandQueue from its own worker thread");
    if (!worker_.joinable())
        return;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
        on_stop_.swap(on_stop);
    }
    cv_.notify_one();
    worker_.join();
}

bool CommandQueue::on_thread() const noexcept
{
    return current_queue == this;
}

bool CommandQueue::post(Task task)
{
    if (!task)
        return false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_)
            return false;
        queue_.push_back(std::move(task));
    }
    cv_.notify_one();
    return true;
}

void CommandQueue::set_wake_handler(WakeHandler handler, void *context) noexcept
{
    assert(on_thread() && (!handler || !wake_handler_));
    const std::lock_guard<std::mutex> lock(mutex_);
    wake_handler_ = handler;
    wake_context_ = context;
    wake_deadline_ = Clock::time_point::max();
    wake_pending_ = false;
}

void CommandQueue::wake() noexcept
{
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_ || !wake_handler_ || wake_pending_)
            return;
        wake_pending_ = true;
    }
    cv_.notify_one();
}

void CommandQueue::wake_at(Clock::time_point deadline) noexcept
{
    assert(on_thread() && wake_handler_);
    wake_deadline_ = deadline;
}

void CommandQueue::submit_sync(SyncTask &task)
{
    std::unique_lock<std::mutex> lock(mutex_);
    if (stopping_)
        throw Error(RetCode::ESTATE);

    task.preceding_posts = queue_.size();
    if (sync_tail_)
        sync_tail_->next = &task;
    else
        sync_head_ = &task;
    sync_tail_ = &task;
    cv_.notify_one();
    sync_cv_.wait(lock, [&] { return task.done; });
}

void CommandQueue::run_batch(std::vector<Task> &batch, SyncTask *sync) noexcept
{
    std::size_t posted = 0;
    while (sync)
    {
        // The count is relative to this snapshot of the asynchronous queue.
        while (posted < sync->preceding_posts)
            run_nothrow(batch[posted++]);

        auto *task = sync;
        sync = task->next;
        task->run();
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            task->done = true;
        }
        sync_cv_.notify_all();
    }
    while (posted < batch.size())
        run_nothrow(batch[posted++]);
    batch.clear();
}

void CommandQueue::run() noexcept
{
    current_queue = this;
    auto clear_guard = make_scope_exit([]() noexcept { current_queue = nullptr; });

    constexpr auto no_deadline = Clock::time_point::max();
    std::vector<Task> batch;
    bool after_batch = false;

    for (;;)
    {
        SyncTask *sync = nullptr;
        bool wake_due = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            for (;;)
            {
                const bool has_commands = !queue_.empty() || sync_head_;
                if (stopping_ && !has_commands)
                {
                    Task on_stop;
                    on_stop.swap(on_stop_);
                    lock.unlock();
                    if (on_stop)
                        run_nothrow(on_stop);
                    return;
                }

                // Give a ready wake a turn after each command batch.
                if (!stopping_ && (after_batch || !has_commands) &&
                    (wake_pending_ || (wake_deadline_ != no_deadline && wake_deadline_ <= Clock::now())))
                {
                    wake_pending_ = false;
                    wake_deadline_ = no_deadline;
                    wake_due = true;
                    break;
                }

                if (has_commands)
                {
                    batch.swap(queue_);
                    sync = sync_head_;
                    sync_head_ = sync_tail_ = nullptr;
                    break;
                }

                if (wake_deadline_ == no_deadline)
                    cv_.wait(lock);
                else
                    cv_.wait_until(lock, wake_deadline_);
            }
        }

        if (wake_due)
            wake_handler_(wake_context_);
        else
            run_batch(batch, sync);
        after_batch = !wake_due;
    }
}
