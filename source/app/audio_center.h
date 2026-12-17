#ifndef AEREBORN_APP_AUDIO_CENTER_H
#define AEREBORN_APP_AUDIO_CENTER_H

#include "device_service.h"
#include "graph_service.h"
#include "player_service.h"
#include <memory>
#include <string>

namespace aereborn
{

class DiagService;
class NetService;

class AudioCenter
{
  public:
    // Successful construction guarantees a bound diagnostic port. Bind failure throws IOFAILED.
    AudioCenter(const std::string &diag_ip, std::uint16_t diag_port, BlockPeriod period = BlockPeriod::INR_10MS);

    ~AudioCenter() noexcept;

    AudioCenter(const AudioCenter &) = delete;
    AudioCenter &operator=(const AudioCenter &) = delete;

    std::uint16_t diag_port() const noexcept;

    // Graph and device bindings are created and released on the command worker.
    // Only caller-driven PCM transfers may look up a binding off that thread.
    DiagJournal journal;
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

} // namespace aereborn

#endif // AEREBORN_APP_AUDIO_CENTER_H
