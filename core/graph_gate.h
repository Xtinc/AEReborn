#ifndef AEREBORN_CORE_GRAPH_GATE_H
#define AEREBORN_CORE_GRAPH_GATE_H

#include <atomic>
#include <cassert>
#include <thread>

namespace aereborn
{

/// @brief Gate one render thread's access to a queue and publish optional metadata with it.
class GraphGate
{
    static constexpr unsigned open_bit = 1;
    static constexpr unsigned active_bit = 2;
    static constexpr unsigned gate_bits = open_bit | active_bit;

  public:
    /// @brief Gate and metadata observed in one snapshot.
    struct Status
    {
        bool open;
        unsigned flags;
    };

    /// @brief Read the current gate and metadata.
    Status status() const noexcept
    {
        const auto state = state_.load(std::memory_order_acquire);
        return {(state & open_bit) != 0, state & ~gate_bits};
    }
    /// @brief Report an open gate or in-flight render access.
    bool busy() const noexcept { return state_.load(std::memory_order_acquire) != 0; }

    /// @brief Publish a prepared queue. Serialize open and close on the external side.
    void open(unsigned flags = 0) noexcept
    {
        assert(!(flags & gate_bits) && !busy());
        state_.store(open_bit | flags, std::memory_order_release);
    }

    /// @brief Prevent new access and wait for any in-flight render access outside the render thread.
    void close() noexcept
    {
        state_.fetch_and(active_bit, std::memory_order_acq_rel);
        while (state_.load(std::memory_order_acquire) & active_bit)
            std::this_thread::yield();
    }

    /// @brief Borrow queue access on the render thread until leaving scope.
    class Guard
    {
      public:
        explicit Guard(GraphGate &gate) noexcept : gate_(gate)
        {
            auto state = gate_.state_.load(std::memory_order_relaxed);
            if ((state & gate_bits) == open_bit &&
                gate_.state_.compare_exchange_strong(state, state | active_bit, std::memory_order_acquire,
                                                      std::memory_order_relaxed))
                state_ = state;
        }
        Guard(const Guard &) = delete;
        Guard &operator=(const Guard &) = delete;
        ~Guard()
        {
            if (state_)
                gate_.state_.fetch_and(~active_bit, std::memory_order_release);
        }
        explicit operator bool() const noexcept { return state_ != 0; }
        unsigned flags() const noexcept { return state_ & ~gate_bits; }

      private:
        GraphGate &gate_;
        unsigned state_ = 0;
    };

  private:
    std::atomic<unsigned> state_{0};
};

} // namespace aereborn

#endif
