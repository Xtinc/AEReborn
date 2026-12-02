#ifndef AEREBORN_PLUGINS_PLAYER_H
#define AEREBORN_PLUGINS_PLAYER_H

#include "core/graph_node.h"
#include "playback_slot.h"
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

    using Slot = PlaybackSlot;

    PortSpec spec() const noexcept { return outputs()[0]; }
    std::size_t voice_count() const noexcept { return voice_count_; }
    std::size_t capacity() const noexcept { return slots_.empty() ? 0 : slots_.front().capacity(); }
    /// @brief Borrow a prepared slot by index until the next successful period change or destruction.
    Slot &slot(std::size_t index) noexcept { return slots_[index]; }
    /// @copydoc slot(std::size_t)
    const Slot &slot(std::size_t index) const noexcept { return slots_[index]; }

    /// @brief Pin prepared slots for one producer binding on the control thread.
    void attach_producer() noexcept;
    /// @brief Release pinned slots on the control thread after stopping all producer writes.
    void detach_producer() noexcept;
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
