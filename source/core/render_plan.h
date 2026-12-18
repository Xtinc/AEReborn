#ifndef AEREBORN_CORE_RENDER_PLAN_H
#define AEREBORN_CORE_RENDER_PLAN_H

#include "node_entry.h"
#include <chrono>
#include <map>
#include <vector>

namespace aereborn
{

/// @brief A fixed execution schedule and its per-block storage. Only the clock mutates
/// the block views and activity flags while running. Moving the owner preserves all views.
class RenderPlan
{
  public:
    RenderPlan(const RenderPlan &) = delete;
    RenderPlan &operator=(const RenderPlan &) = delete;

    std::size_t size() const noexcept { return steps.size(); }
    const NodeEntry *find(NodeId id) const noexcept
    {
        const auto it = node_index.find(id.base());
        return it == node_index.end() ? nullptr : steps[it->second].entry.get();
    }
    bool contains(NodeId id) const noexcept { return find(id) != nullptr; }
    View<const Connection> routes() const noexcept { return {connections.data(), connections.size()}; }
    const NodeEntry &entry_at(std::size_t index) const noexcept { return *steps[index].entry; }

    // Immutable layout metadata. Buffer zero denotes an unconnected (silent) input.
    std::size_t input_buffer(std::size_t step, std::size_t port) const noexcept
    {
        const auto source = input_sources[steps[step].first_input + port];
        return source ? output_buffers[source - 1] : 0;
    }
    std::size_t output_buffer(std::size_t step, std::size_t port) const noexcept
    {
        return output_buffers[steps[step].first_output + port];
    }
    std::size_t buffer_count() const noexcept { return slots; }
    std::size_t audio_bytes() const noexcept { return float_pool.size() * sizeof(float) + byte_pool.size(); }
    std::size_t silence_bytes() const noexcept { return silence_size; }
    std::uint64_t compile_ns() const noexcept { return compilation_ns; }

  private:
    friend struct PlanBuilder;
    friend class Engine;
    explicit RenderPlan(BlockPeriod period) noexcept : period(period) {}

    void render(std::uint64_t tick, std::chrono::steady_clock::time_point tick_time) noexcept;
    OBBlock block(PortSpec spec, std::size_t frames, std::size_t offset) noexcept;

    struct Step
    {
        std::shared_ptr<NodeEntry> entry;
        std::size_t first_input;
        std::size_t first_output;
    };

    const BlockPeriod period;
    bool has_fractional_ports = false;
    // The zero-filled prefix of each pool is shared by inactive inputs.
    std::vector<float> float_pool;
    std::vector<std::uint8_t> byte_pool;
    std::vector<IBBlock> inputs;
    std::vector<OBBlock> outputs;
    std::vector<std::uint8_t> input_active;
    std::vector<std::uint8_t> output_active; // Slot zero is shared by inputs without a source.
    std::vector<std::size_t> input_sources;
    std::vector<std::size_t> output_buffers;
    std::size_t slots = 0;
    std::size_t silence_size = 0;
    std::uint64_t compilation_ns = 0;
    std::vector<Step> steps;
    std::map<NodeId, std::size_t> node_index;
    std::vector<Connection> connections;
};

} // namespace aereborn

#endif // AEREBORN_CORE_RENDER_PLAN_H
