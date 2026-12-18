#include "render_plan.h"

using namespace aereborn;

namespace
{

template <class T>
View<T> port_range(T *data, std::size_t first, std::size_t count) noexcept
{
    if (count == 0)
        return {};
    return {data + first, count};
}

} // namespace

OBBlock RenderPlan::block(PortSpec spec, std::size_t frames, std::size_t offset) noexcept
{
    auto *data = spec.format == SampleFormat::F32P
                     ? reinterpret_cast<std::uint8_t *>(float_pool.data() + offset)
                     : byte_pool.data() + offset;
    return {data, spec, frames};
}

void RenderPlan::render(std::uint64_t tick, std::chrono::steady_clock::time_point tick_time) noexcept
{
    if (has_fractional_ports)
    {
        const auto refresh_frames = [this, tick](auto &block) noexcept {
            const auto spec = block.spec();
            block = {block.byte_view().data(), spec, block_frames(spec.bandwidth, period, tick)};
        };
        for (auto &input : inputs)
            refresh_frames(input);
        for (auto &output : outputs)
            refresh_frames(output);
    }

    for (const auto &step : steps)
    {
        const auto input_count = step.entry->inputs.size();
        const auto output_count = step.entry->outputs.size();
        const auto input_mutes = step.entry->input_mutes.snapshot();
        std::uint8_t active = input_count == 0;
        for (std::size_t port = 0; port < input_count; ++port)
        {
            const auto i = step.first_input + port;
            const auto src = input_sources[i];
            const std::uint8_t enabled = (output_active[src] && !input_mutes[port]) ? 1 : 0;
            active |= enabled;
            // Inputs start on silence. Rebind only when the effective activity changes.
            if (input_active[i] != enabled)
            {
                input_active[i] = enabled;
                const auto &source = outputs[src - 1];
                inputs[i] = enabled ? source : block(source.spec(), source.frames(), 0);
            }
        }

        const auto output_flags = port_range(output_active.data() + 1, step.first_output, output_count);
        for (auto &flag : output_flags)
            flag = active != 0;
        step.entry->node->process({period, tick,
                                   port_range(inputs.data(), step.first_input, input_count),
                                   port_range(outputs.data(), step.first_output, output_count),
                                   port_range(input_active.data(), step.first_input, input_count),
                                   output_flags, tick_time});
        const auto output_mutes = step.entry->output_mutes.snapshot();
        if (output_mutes.any())
        {
            for (std::size_t port = 0; port < output_count; ++port)
                if (output_mutes[port])
                    output_flags[port] = 0;
        }
    }
}
