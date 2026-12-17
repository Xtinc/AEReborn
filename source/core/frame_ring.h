#ifndef AEREBORN_CORE_FRAME_RING_H
#define AEREBORN_CORE_FRAME_RING_H

#include "audio_primitives.h"
#include "platform.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstring>
#include <limits>
#include <thread>

namespace aereborn
{
/// @brief Size an endpoint ring from the maximum graph block and I/O batch lengths.
/// @pre The block length comes from a supported graph period and sample rate.
inline std::size_t endpoint_ring_capacity(std::size_t block_frames, std::uint64_t io_frames)
{
    if (io_frames > std::numeric_limits<std::size_t>::max() / 2 - block_frames)
        throw Error(RetCode::TOOLARGE);
    // At half fill there is room for an I/O batch plus a graph block in either direction.
    return static_cast<std::size_t>(2 * std::max<std::uint64_t>(2 * block_frames, io_frames + block_frames));
}

/// @brief Round an I/O batch up to whole frames, allowing for clock drift.
/// @pre The sample rate and period are valid. Drift is less than one million ppm.
inline std::uint64_t io_frame_budget(BandWidth bandwidth, std::chrono::microseconds io_period, std::uint64_t drift_ppm)
{
    const auto rate = static_cast<std::uint32_t>(bandwidth);
    const auto us = static_cast<std::uint64_t>(io_period.count());
    if (us > std::numeric_limits<std::uint64_t>::max() / rate)
        throw Error(RetCode::TOOLARGE);

    assert(drift_ppm < micros_per_second);
    return frames_ceil(bandwidth, io_period, micros_per_second - drift_ppm);
}

/// @brief SPSC storage for planar float frames.
/// @note Call write() from one producer and read() from one consumer.
/// @note Prepare and clear with both sides stopped. Query fill from either owning side.
class FrameRing
{
  public:
    /// @brief Allocate storage and clear the queue on success.
    void prepare(std::size_t channels, std::size_t capacity)
    {
        // Buffer's float storage limit also bounds the cursor arithmetic below.
        storage_.resize(channels, capacity);
        capacity_ = capacity;
        clear();
    }

    void clear() noexcept
    {
        read_.value.store(0, std::memory_order_relaxed);
        write_.value.store(0, std::memory_order_relaxed);
    }

    std::size_t capacity() const noexcept { return capacity_; }

    std::size_t available() const noexcept
    {
        const auto read = read_.value.load(std::memory_order_acquire);
        return queued(write_.value.load(std::memory_order_acquire), read);
    }

    /// @brief Sample queue occupancy from outside the producer and consumer.
    /// @return False if the independently sampled cursors yield an out-of-range result.
    /// @pre Serialize with prepare().
    bool estimate(std::size_t &frames) const noexcept
    {
        frames = available();
        return frames <= capacity_;
    }

    /// @pre The ring is prepared and the input matches its layout.
    std::size_t write(IFBlock input) noexcept
    {
        assert(capacity_ && input.valid() && input.channels() == storage_.block(0).channels());
        const auto write = write_.value.load(std::memory_order_relaxed);
        const auto frames =
            std::min(input.frames(), capacity_ - queued(write, read_.value.load(std::memory_order_acquire)));
        if (frames)
        {
            copy(input, storage_.block(capacity_), write, frames, true);
            write_.value.store(advance(write, frames), std::memory_order_release);
        }
        return frames;
    }

    /// @pre The ring is prepared and the output matches its layout.
    std::size_t read(OFBlock output) noexcept
    {
        assert(capacity_ && output.valid() && output.channels() == storage_.block(0).channels());
        const auto read = read_.value.load(std::memory_order_relaxed);
        const auto frames = std::min(output.frames(), queued(write_.value.load(std::memory_order_acquire), read));
        if (frames)
        {
            copy(storage_.block(capacity_), output, read, frames, false);
            read_.value.store(advance(read, frames), std::memory_order_release);
        }
        return frames;
    }

  private:
    void copy(IFBlock input, OFBlock output, std::size_t cursor, std::size_t frames, bool writing) noexcept
    {
        // Cursors wrap at twice the capacity.
        const auto offset = cursor < capacity_ ? cursor : cursor - capacity_;
        const auto first = std::min(frames, capacity_ - offset);
        const auto second = frames - first;
        const auto src_first = writing ? std::size_t{0} : offset;
        const auto dst_first = writing ? offset : std::size_t{0};
        const auto src_second = writing ? first : std::size_t{0};
        const auto dst_second = writing ? std::size_t{0} : first;
        for (std::size_t ch = 0; ch < input.channels(); ++ch)
        {
            const auto *src = input.channel(ch);
            auto *dst = output.channel(ch);
            std::memcpy(dst + dst_first, src + src_first, first * sizeof(float));
            if (second)
                std::memcpy(dst + dst_second, src + src_second, second * sizeof(float));
        }
    }

    std::size_t queued(std::size_t write, std::size_t read) const noexcept
    {
        return write >= read ? write - read : 2 * capacity_ + write - read;
    }

    std::size_t advance(std::size_t cursor, std::size_t frames) const noexcept
    {
        const auto next = cursor + frames;
        return next < 2 * capacity_ ? next : next - 2 * capacity_;
    }

    // Keep producer/consumer cursors on separate cache lines without over-aligning heap objects in C++14.
    struct PaddedCursor
    {
        std::atomic<std::size_t> value{0};
        char pad[AEREBORN_CACHELINE_SIZE - sizeof(std::atomic<std::size_t>)]{};
    };
    static_assert(sizeof(PaddedCursor) >= AEREBORN_CACHELINE_SIZE,
                  "Ring cursors must span separate cache lines");

    Buffer storage_;
    std::size_t capacity_ = 0;
    PaddedCursor read_;
    PaddedCursor write_;
};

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
