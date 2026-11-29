#ifndef AEREBORN_PLUGINS_PLAYER_H
#define AEREBORN_PLUGINS_PLAYER_H

#include "core/frame_ring.h"
#include "core/graph_node.h"
#include "core/graph_gate.h"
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
    /// @copydoc Node::inspect
    void inspect(DiagWriter &out) const override;
    /// @copydoc Node::prepare
    /// @note Changing the period requires a stopped render thread, closed slots, and no attached producer.
    void prepare(BlockPeriod period) override;
    /// @copydoc Node::process
    void process(const ProcessContext &context) noexcept override;

    struct SlotStatus
    {
        bool online;
        bool high_priority;
    };

    /// @brief One producer's queue to the render thread.
    class Slot
    {
      public:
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
        std::size_t read(OFBlock output, std::size_t &port) noexcept;

        FrameRing ring;
        GraphGate gate;
    };

    PortSpec spec() const noexcept { return outputs()[0]; }
    std::size_t voice_count() const noexcept { return voice_count_; }
    std::size_t capacity() const noexcept { return slots_.empty() ? 0 : slots_.front().ring.capacity(); }
    /// @brief Borrow a prepared slot by index until the next successful period change or destruction.
    Slot &slot(std::size_t index) noexcept { return slots_[index]; }
    /// @copydoc slot(std::size_t)
    const Slot &slot(std::size_t index) const noexcept { return slots_[index]; }

    /// @brief Pin prepared slots for one producer binding on the control thread.
    void attach_producer() noexcept;
    /// @brief Release pinned slots on the control thread after stopping all producer writes.
    void detach_producer() noexcept;
    std::chrono::microseconds io_period() const noexcept { return io_period_; }
    std::size_t max_block_frames() const noexcept { return spec().max_frames(period_); }

  private:
    const std::chrono::microseconds io_period_;
    const std::size_t voice_count_;
    BlockPeriod period_{};
    bool producer_attached_ = false;
    std::deque<Slot> slots_;
    Buffer scratch_;
};

} // namespace aereborn

#endif // AEREBORN_PLUGINS_PLAYER_H
