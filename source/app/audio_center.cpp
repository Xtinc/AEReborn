#include "app/audio_center.h"
#include "diag_service.h"
#include "net_service.h"
#include <cassert>
#include <functional>
#include <utility>

using namespace aereborn;

AudioCenter::AudioCenter(BlockPeriod period)
{
    commands.sync([&] {
        // Keep the graph local until both services can be published.
        auto initial_graph = std::make_unique<GraphService>(commands, period, journal);
        devices = std::make_unique<DeviceService>(commands, journal);
        graph = std::move(initial_graph);
    });
}

// Delegation runs the normal command-thread teardown if starting diagnostics throws.
AudioCenter::AudioCenter(const std::string &diag_ip, std::uint16_t diag_port, BlockPeriod period) : AudioCenter(period)
{
    diag_ = std::make_unique<DiagService>(*this, diag_ip, diag_port);
}

AudioCenter::~AudioCenter() noexcept
{
    // Let any dump waiting on commands.sync() finish before stopping the command worker.
    diag_.reset();
    const auto shutdown = [this]() noexcept {
        devices->shutdown();
        if (network_)
            network_->shutdown();
        graph.reset(); // Unbind while the device, network and player services are still alive.
        devices.reset();
    };
    commands.stop(std::cref(shutdown)); // stop() joins before the borrowed callable goes out of scope.
}

std::string AudioCenter::dump_json()
{
    assert(commands.on_thread());
    if (network_)
        network_->capture_snapshot();
    return graph->dump_json();
}

NetService &AudioCenter::net()
{
    assert(commands.on_thread());
    if (!network_)
        throw Error(RetCode::ESTATE);
    return *network_;
}

std::uint16_t AudioCenter::configure_network(std::uint16_t port, const std::string &session_ip)
{
    assert(commands.on_thread());
    if (network_)
        network_->require_configuration(port, session_ip);
    else
        network_ = std::make_unique<NetService>(port, session_ip, graph->block_period(), journal);
    return network_->listen_port();
}

NodeId AudioCenter::create_onet(std::uint8_t token, BandWidth bandwidth, std::size_t channels, NetCodec codec)
{
    const auto spec = net_spec(bandwidth, channels);
    return net().create_tx(*graph, token, spec, codec);
}

NodeId AudioCenter::create_inet(std::uint8_t token, BandWidth bandwidth, std::size_t channels)
{
    const auto spec = net_spec(bandwidth, channels);
    return net().create_rx(*graph, token, spec);
}

std::uint16_t AudioCenter::diag_port() const noexcept
{
    return diag_->port();
}
