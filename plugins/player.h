#ifndef AEREBORN_PLUGINS_PLAYER_H
#define AEREBORN_PLUGINS_PLAYER_H

#include "core/fring.h"
#include "core/graph.h"
#include <chrono>
#include <deque>

namespace aereborn
{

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
    /// @note Changing the period requires a stopped render thread, closed slots and stopped producers.
    void prepare(BlockPeriod period) override;
    /// @copydoc Node::process
    void process(const ProcessContext &context) noexcept override;

    PortSpec spec() const noexcept { return outputs()[0]; }
    std::size_t max_block_frames() const noexcept { return spec().max_frames(period_); }
    std::chrono::microseconds io_period() const noexcept { return io_period_; }
    std::size_t voice_count() const noexcept { return slots_.size(); }
    std::size_t capacity() const noexcept { return slots_.front().ring.capacity(); }

    /// @brief Let the graph read the slot. Any frames already buffered become readable.
    /// @pre Prepared, with a valid index and a closed graph gate.
    void open_slot(std::size_t index, bool high_priority) noexcept;
    /// @brief Close the graph gate, wait for an in-flight read and clear the ring.
    /// @pre The producer has stopped writing. Call outside the render thread.
    void close_slot(std::size_t index) noexcept;
    /// @brief Buffer frames from the producer, including before opening the slot for graph reads.
    /// @pre Prepared and input matches the slot's channel count.
    std::size_t write_slot(std::size_t index, IFBlock input) noexcept;

    struct SlotStatus
    {
        bool online;
        bool high_priority;
    };
    /// @brief Read a slot's graph gate and priority together.
    SlotStatus slot_status(std::size_t index) const noexcept;
    /// @brief Read occupancy from the producer or after the producer has stopped.
    std::size_t slot_available(std::size_t index) const noexcept;
    /// @brief Sample occupancy for diagnostics while the producer and graph are running.
    bool estimate_slot_frames(std::size_t index, std::size_t &frames) const noexcept;

  private:
    struct Slot
    {
        FrameRing ring;
        std::atomic<unsigned> gate{0};
    };

    const std::chrono::microseconds io_period_;
    BlockPeriod period_{};
    std::deque<Slot> slots_;
    Buffer scratch_;
};

} // namespace aereborn

#endif // AEREBORN_PLUGINS_PLAYER_H
