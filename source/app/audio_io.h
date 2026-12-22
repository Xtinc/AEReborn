#ifndef AEREBORN_APP_AUDIO_IO_H
#define AEREBORN_APP_AUDIO_IO_H

#include "aereborn.h"
#include "graph_service.h"

namespace aereborn
{

inline ae_spec describe(PortSpec spec)
{
    return {uint32_t(spec.bandwidth), spec.channels, uint32_t(spec.format)};
}

namespace io
{

NodeId create_icallback(GraphService &graph, PortSpec spec, ae_icallback callback, void *user_data, std::size_t frames);

NodeId create_ocallback(GraphService &graph, PortSpec spec, ae_ocallback callback, void *user_data, std::size_t frames);

NodeId create_dsp(GraphService &graph, const std::string &name, PortSpec input, std::size_t output_channels,
                  std::uint32_t period_multiplier, ae_dsp_callback callback, void *user);

NodeId create_ipush(GraphService &graph, PortSpec spec);

NodeId create_opull(GraphService &graph, PortSpec spec);

NodeId create_iwav(GraphService &graph, const std::string &path, int repeat);

NodeId create_owav(GraphService &graph, const std::string &path, PortSpec spec, std::chrono::seconds segment_duration);

// Passive transfers run on the caller thread, outside the command queue.
std::size_t push(GraphService &graph, NodeId node, const void *data, std::size_t frames) noexcept;

std::size_t pull(GraphService &graph, NodeId node, void *data, std::size_t frames) noexcept;

} // namespace io
} // namespace aereborn

#endif // AEREBORN_APP_AUDIO_IO_H
