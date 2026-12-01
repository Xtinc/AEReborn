#ifndef AEREBORN_CORE_FRAME_RING_H
#define AEREBORN_CORE_FRAME_RING_H

#include "audio_primitives.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <limits>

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

    constexpr auto micros_per_second = 1000000u;
    assert(drift_ppm < micros_per_second);
    const auto effective_second = micros_per_second - drift_ppm;
    const auto units = us * rate;
    return units / effective_second + (units % effective_second != 0);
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
        read_.store(0, std::memory_order_relaxed);
        write_.store(0, std::memory_order_relaxed);
    }

    std::size_t capacity() const noexcept { return capacity_; }

    std::size_t available() const noexcept
    {
        const auto read = read_.load(std::memory_order_acquire);
        return queued(write_.load(std::memory_order_acquire), read);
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
        const auto write = write_.load(std::memory_order_relaxed);
        const auto frames = std::min(input.frames(), capacity_ - queued(write, read_.load(std::memory_order_acquire)));
        if (frames)
        {
            copy(input, storage_.block(capacity_), write, frames, true);
            write_.store(advance(write, frames), std::memory_order_release);
        }
        return frames;
    }

    /// @pre The ring is prepared and the output matches its layout.
    std::size_t read(OFBlock output) noexcept
    {
        assert(capacity_ && output.valid() && output.channels() == storage_.block(0).channels());
        const auto read = read_.load(std::memory_order_relaxed);
        const auto frames = std::min(output.frames(), queued(write_.load(std::memory_order_acquire), read));
        if (frames)
        {
            copy(storage_.block(capacity_), output, read, frames, false);
            read_.store(advance(read, frames), std::memory_order_release);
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

    Buffer storage_;
    std::size_t capacity_ = 0;
    std::atomic<std::size_t> read_{0};
    std::atomic<std::size_t> write_{0};
};

} // namespace aereborn

#endif
