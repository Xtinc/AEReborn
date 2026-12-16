#ifndef AEREBORN_APP_AUDIO_CENTER_H
#define AEREBORN_APP_AUDIO_CENTER_H

#include "device_service.h"
#include "graph_service.h"
#include "player_service.h"
#include "net/net_protocol.h"
#include <memory>

namespace aereborn
{

class DiagService;
class NetService;

class AudioCenter
{
  public:
    // Successful construction guarantees a bound loopback port. Bind failure throws IOFAILED.
    explicit AudioCenter(std::uint16_t diag_port, BlockPeriod period = BlockPeriod::INR_10MS);

    ~AudioCenter() noexcept;

    AudioCenter(const AudioCenter &) = delete;
    AudioCenter &operator=(const AudioCenter &) = delete;

    std::uint16_t diag_port() const noexcept;

    // Graph and device bindings are created and released on the command worker.
    // Only caller-driven PCM transfers may look up a binding off that thread.
    mutable CommandQueue commands;
    PlayerService player;
    std::unique_ptr<DeviceService> devices;
    std::unique_ptr<GraphService> graph;

    std::uint16_t configure_network(std::uint16_t listen_port, const std::string &session_ip);

    // These operations run on the command worker.
    std::string dump_json();
    NetService &net();

  private:
    explicit AudioCenter(BlockPeriod period);
    std::unique_ptr<NetService> network_;
    std::unique_ptr<DiagService> diag_;
};

// Application PCM

inline ae_spec describe(PortSpec spec)
{
    return {uint32_t(spec.bandwidth), spec.channels, uint32_t(spec.format)};
}

namespace io
{

NodeId create_icallback(GraphService &graph, PortSpec spec, ae_icallback callback, void *user_data, std::size_t frames);

NodeId create_ocallback(GraphService &graph, PortSpec spec, ae_ocallback callback, void *user_data, std::size_t frames);

NodeId create_ipush(GraphService &graph, PortSpec spec);

NodeId create_opull(GraphService &graph, PortSpec spec);

// WAV files

NodeId create_iwav(GraphService &graph, const std::string &path, int repeat);

NodeId create_owav(GraphService &graph, const std::string &path, PortSpec spec, std::chrono::seconds segment_duration);

} // namespace io

std::size_t push(AudioCenter &center, NodeId node, const void *data, std::size_t frames) noexcept;

std::size_t pull(AudioCenter &center, NodeId node, void *data, std::size_t frames) noexcept;

} // namespace aereborn

#endif // AEREBORN_APP_AUDIO_CENTER_H
