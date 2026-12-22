#ifndef AEREBORN_PLUGINS_USER_DSP_H
#define AEREBORN_PLUGINS_USER_DSP_H

#include "core/frame_ring.h"
#include "core/graph_node.h"
#include <thread>
#if AEREBORN_OS_LINUX
#include <semaphore.h>
#endif

namespace aereborn
{

/// @brief Aggregate engine ticks into PCM batches with at most one callback in flight.
class UserDsp final : public NodeT<1, 1>
{
  public:
    UserDsp(PortSpec input, std::size_t output_channels, std::uint32_t period_multiplier,
            ae_dsp_callback callback, void *user);
    ~UserDsp() override;

    const char *type_name() const noexcept override { return "UserDSP"; }
    void prepare(BlockPeriod period) override;
    void process(const ProcessContext &context) noexcept override;
    void inspect(DiagWriter &out) const override;

    /// @brief Start on the control thread after preparation.
    void start();
    /// @brief Close graph access and join any in-flight callback on the control thread.
    void stop() noexcept;
    /// @brief A worker must never wait on the control thread that joins it.
    static bool on_worker() noexcept;

  private:
    enum class State { Idle, Busy, Ready, Failed };
    void run() noexcept;
    void signal() noexcept;
    bool wait() noexcept;

    const PortSpec input_spec_, output_spec_;
    const std::uint32_t period_multiplier_;
    const ae_dsp_callback callback_;
    void *const user_;
    GraphGate gate_;
    std::thread worker_;
#if AEREBORN_OS_LINUX
    sem_t wake_;
#else
    void *wake_;
#endif
    std::atomic<State> state_{State::Idle};
    const char *failure_ = nullptr; // Published with State::Failed.

    // The graph fills one slot while the other is being processed or played.
    Buffer slots_[2];
    unsigned worker_slot_ = 0;
    std::uint32_t pending_ticks_ = 0;
    std::size_t pending_frames_ = 0;
    bool playing_ = false;
    std::vector<std::uint8_t> input_pcm_, output_pcm_;
    std::size_t worker_frames_ = 0;
    std::uint64_t submitted_ = 0;
    std::uint64_t engine_period_us_ = 0;

    // Diagnostic samples only. Slot ownership is synchronized by state_.
    std::atomic<std::int64_t> started_us_{0};
    std::atomic<std::uint64_t> last_us_{0}, missed_{0};
};

} // namespace aereborn
#endif
