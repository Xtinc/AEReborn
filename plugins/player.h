#ifndef AEREBORN_PLUGINS_PLAYER_H
#define AEREBORN_PLUGINS_PLAYER_H

#include "backend/wav_file.h"
#include "core/fring.h"
#include "core/graph.h"
#include "core/resampler.h"
#include <atomic>
#include <chrono>
#include <deque>
#include <string>
#include <vector>

namespace aereborn
{

class PlayerService;

/// @brief Sum planar playback slots into normal (port 0) and high-priority (port 1) outputs.
/// @note Each slot has one producer. Serialize slot lifecycle and diagnostics with prepare().
class Player final : public NodeT<0, 2>
{
  public:
    static constexpr std::size_t default_voices = 6;
    static constexpr std::size_t max_voices = 64;

    /// @brief Create a player with at least one voice and an I/O budget of at least one frame.
    Player(BandWidth bandwidth, std::size_t channels, std::size_t voices = default_voices,
           std::chrono::microseconds io_period = std::chrono::milliseconds(10));

    /// @copydoc Node::type_name
    const char *type_name() const noexcept override { return "Player"; }
    /// @copydoc Node::prepare
    /// @note Changing the period requires a stopped render thread, closed slots, and a stopped binding if bound.
    void prepare(BlockPeriod period) override;
    /// @copydoc Node::process
    void process(const ProcessContext &context) noexcept override;

    struct SlotStatus
    {
        bool online;
        bool high_priority;
    };

    /// @brief One WAV voice and its queue to the render thread.
    class Slot
    {
      public:
        explicit Slot(const Player &player) noexcept : player(player) {}

        /// @brief Let the graph read buffered frames from a prepared, closed slot.
        void open(bool high_priority) noexcept;
        /// @brief Close the graph gate, wait for an in-flight read and clear the ring.
        /// @pre The slot is prepared and the producer has stopped writing. Call outside the render thread.
        void close() noexcept;
        /// @brief Buffer frames from the producer, including while the graph gate is closed.
        std::size_t write(IFBlock input) noexcept { return ring.write(input); }
        /// @brief Read occupancy from the producer or after it has stopped.
        std::size_t available() const noexcept { return ring.available(); }
        /// @brief Sample occupancy for diagnostics during render and refills.
        bool estimate(std::size_t &frames) const noexcept { return ring.estimate(frames); }
        /// @brief Read the graph gate and published priority together.
        SlotStatus status() const noexcept;

      private:
        friend class Player;
        friend class PlayerService;

        enum class Phase { Idle, Priming, Playing, Draining };

        std::size_t read(OFBlock output, std::size_t &port) noexcept;
        void prepare_stream(PortSpec source);
        bool can_pump() const noexcept { return available() <= fill_cap - chunk_output; }
        bool at_end() const noexcept { return !repeat && file.tell() == file.frame_count(); }
        Result<std::size_t> read_frames() noexcept;
        bool pump(const std::atomic<float> &default_gain) noexcept;
        void finish_slice(bool finished) noexcept;
        void reset_stream() noexcept;

        const Player &player;
        FrameRing ring;
        std::atomic<unsigned> gate{0};

        // The service mutex protects phase. The render thread only uses the ring and gate.
        Phase phase = Phase::Idle;
        std::string path;
        WavFile file;
        bool high_priority = false;
        int repeat = 0;
        std::size_t tail_remaining = 0;
        float requested_gain = -1.0f;
        float applied_gain = 1.0f;
        BandWidth cached_rate = BandWidth::Unknown;
        SincResampler resampler;
        std::vector<std::uint8_t> pcm;
        Buffer input;
        Buffer output;
        std::size_t chunk_input = 0;
        std::size_t chunk_output = 0;
        std::size_t fill_cap = 0;
    };

    PortSpec spec() const noexcept { return outputs()[0]; }
    std::size_t voice_count() const noexcept { return voice_count_; }
    std::size_t capacity() const noexcept { return slots_.empty() ? 0 : slots_.front().ring.capacity(); }
    /// @brief Borrow a prepared slot by index until the next successful period change or destruction.
    Slot &slot(std::size_t index) noexcept { return slots_[index]; }
    /// @copydoc slot(std::size_t)
    const Slot &slot(std::size_t index) const noexcept { return slots_[index]; }

  private:
    friend class PlayerService;

    std::size_t max_block_frames() const noexcept { return spec().max_frames(period_); }

    const std::chrono::microseconds io_period_;
    const std::size_t voice_count_;
    BlockPeriod period_{};
    std::deque<Slot> slots_;
    Buffer scratch_;
};

} // namespace aereborn

#endif // AEREBORN_PLUGINS_PLAYER_H
