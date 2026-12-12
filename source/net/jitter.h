#ifndef AEREBORN_NET_JITTER_H
#define AEREBORN_NET_JITTER_H

#include "net_policy.h"
#include "net_protocol.h"
#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace aereborn
{

class JitterBuffer
{
  public:
    static constexpr std::size_t slots = net_jitter_slots;
    enum class Admission { Accept, Late, Duplicate, OutsideWindow };
    enum class Next { Packet, Missing, Empty };

    struct Contiguous
    {
        std::size_t frames = 0;
        std::size_t packets = 0;
    };

    struct QueuedPacket
    {
        std::size_t frames = 0;
        View<const std::uint8_t> payload;
        bool high = false;
    };

    void ensure_capacity(std::size_t payload_bytes);
    void reset(std::uint32_t next) noexcept;
    Admission classify(std::uint32_t sequence) const noexcept;
    // The packet matches the prepared format and its sequence has been admitted.
    void push(const AudioPacket &packet) noexcept;
    // Report the cursor state and optionally borrow the packet until the buffer is modified.
    Next front(QueuedPacket *packet) const noexcept;
    // Borrow a packet at an offset from the cursor until the buffer is next modified.
    bool peek(std::size_t offset, QueuedPacket &packet) const noexcept;
    void advance() noexcept;
    std::uint32_t next_sequence() const noexcept { return next_; }
    std::size_t buffered_frames() const noexcept { return frames_; }
    Contiguous contiguous() const noexcept;

    // Advance to the first stored packet if a discontinuity leaves an empty prefix.
    void skip_gap() noexcept;

  private:
    struct Slot
    {
        std::uint32_t frames = 0;
        std::uint32_t bytes = 0;
        bool high = false;
    };
    QueuedPacket read_slot(std::size_t index) const noexcept;

    std::array<Slot, slots> packets_{};
    std::size_t stride_ = 0;
    std::vector<std::uint8_t> payloads_;
    std::size_t frames_ = 0;
    std::uint32_t next_ = 0;
};

class Histogram
{
  public:
    enum class Arrival { InWindow, Late, Recovery };

    void reset() noexcept;
    // Start a new timing segment while retaining the distribution and estimated clock skew.
    void break_timing() noexcept;
    // Late packets can fill a measured gap, but only packets in the playout window can anchor timing.
    void observe(NetTimePoint arrival, std::uint32_t sequence, std::uint64_t send_ms,
                 double packet_ms, double engine_ms, Arrival kind = Arrival::InWindow) noexcept;
    void advance_target(NetTimePoint now, double packet_ms, double engine_ms, bool recovering = false) noexcept;

    double target_ms() const noexcept { return smoothed_target_ms_; }
    double queue_delay_ms() const noexcept { return queue_delay_ms_; }
    // q is a fraction in [0, 1].
    double quantile_ms(double q) const noexcept;
    double median_ms() const noexcept { return quantile_ms(0.50); }
    double tail_ms() const noexcept { return tail_ms_; }
    // Positive skew means the sender clock runs faster than the receiver clock.
    double skew_ppm() const noexcept;
    static double floor_ms(double packet_ms, double engine_ms) noexcept;

  private:
    // 1 ms resolution through 80 ms, then 4 ms through the target ceiling.
    static constexpr std::size_t fine_bins = 80;
    static constexpr std::size_t coarse_width = 4;
    static_assert(net_target_ceiling_ms >= fine_bins, "The histogram must cover the fine bins");
    static constexpr std::size_t coarse_span = static_cast<std::size_t>(net_target_ceiling_ms) - fine_bins;
    static constexpr std::size_t bin_count = fine_bins + (coarse_span + coarse_width - 1) / coarse_width + 1;
    static double bin_ms(std::size_t bin) noexcept
    {
        // A partial final bucket saturates at the configured ceiling.
        if (bin == bin_count - 1)
            return net_target_ceiling_ms;
        return bin <= fine_bins ? bin : fine_bins + coarse_width * (bin - fine_bins);
    }
    class SkewEstimator
    {
      public:
        void break_segment() noexcept;
        void start(NetTimePoint arrival) noexcept;
        void update(NetTimePoint arrival, double media_step_ms) noexcept;
        double value() const noexcept { return skew_; }

      private:
        static constexpr std::size_t history_size = 24;
        static constexpr std::size_t step_windows = 3;

        struct Anchor
        {
            double media_ms = 0.0;
            NetTimePoint arrival{};
            double offset_from(const Anchor &origin) const noexcept;
        };

        struct History
        {
            const Anchor &at(std::size_t index) const noexcept;
            void push(const Anchor &anchor) noexcept;

            std::array<Anchor, history_size> anchors{};
            std::size_t oldest = 0;
            std::size_t count = 0;
            double mean_media_ms = 0.0;
            double mean_offset_ms = 0.0;
            bool fitted = false;
        };

        void submit(const Anchor &anchor) noexcept;
        void fit() noexcept;

        Anchor start_;
        Anchor minimum_;
        double media_ms_ = 0.0;
        double min_offset_ms_ = 0.0;
        double skew_ = 0.0;
        History history_;
        std::array<Anchor, step_windows> pending_{};
        std::size_t pending_count_ = 0;
        bool pending_late_ = false;
    };

    void add_sample(double delay_ms, double packet_ms, double media_step_ms) noexcept;

    NetTimePoint previous_arrival_{};
    std::uint32_t previous_sequence_ = 0;
    std::uint64_t previous_send_ms_ = 0;
    // Bit zero is the gap one sequence behind the latest forward packet.
    std::bitset<net_jitter_slots> missing_sequences_;
    double previous_packet_ms_ = 0.0;
    bool has_previous_ = false;

    SkewEstimator skew_;
    double queue_delay_ms_ = 0.0;
    std::array<float, bin_count> bins_{};
    double weight_ = 0.0;
    double tail_ms_ = 0.0;

    NetTimePoint target_at_{};
    double smoothed_target_ms_ = 0.0;
};

} // namespace aereborn

#endif // AEREBORN_NET_JITTER_H
