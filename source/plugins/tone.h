#ifndef AEREBORN_PLUGIN_TONE_H
#define AEREBORN_PLUGIN_TONE_H

#include "core/graph_node.h"
#include <atomic>

namespace aereborn
{

class Tone final : public NodeT<0, 1>
{
  public:
    Tone(BandWidth rate, std::size_t channels, float frequency = 440.0f, float gain = 0.25f);

    const char *type_name() const noexcept override { return "Tone"; }
    void inspect(DiagWriter &out) const override;
    void prepare(BlockPeriod period) override;
    void process(const ProcessContext &context) noexcept override;
    void reset() noexcept override;

    void set_frequency(float frequency);
    float frequency() const noexcept { return frequency_.load(std::memory_order_acquire); }
    void set_gain(float gain);
    float gain() const noexcept { return gain_.load(std::memory_order_acquire); }

  private:
    std::atomic<float> frequency_;
    std::atomic<float> gain_;
    double phase_ = 0.0;
};

} // namespace aereborn

#endif
