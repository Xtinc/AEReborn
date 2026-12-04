#ifndef AEREBORN_PLUGIN_METER_H
#define AEREBORN_PLUGIN_METER_H

#include "audio_plugins.h"
#include "core/graph_node.h"
#include <mutex>

namespace aereborn
{

class Meter final : public NodeT<1, 0>
{
  public:
    Meter(BandWidth rate, std::size_t channels);

    const char *type_name() const noexcept override { return "Meter"; }
    void inspect(DiagWriter &out) const override;
    void prepare(BlockPeriod period) override;
    void process(const ProcessContext &context) noexcept override;
    void reset() noexcept override;

    MeterStats stats() const noexcept;
    void reset_hold() noexcept;

  private:
    MeterStats local_{}; // Render-thread private when the node is in the plan.
    mutable std::mutex mutex_;
    MeterStats published_{};
    bool reset_pending_ = false;
};

} // namespace aereborn

#endif
