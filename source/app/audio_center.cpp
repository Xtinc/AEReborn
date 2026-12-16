#include "app/audio_center.h"
#include "core/audio_message.h"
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
        auto initial_graph = std::make_unique<GraphService>(commands, period);
        devices = std::make_unique<DeviceService>(commands);
        graph = std::move(initial_graph);
    });
}

// Delegation runs the normal command-thread teardown if starting diagnostics throws.
AudioCenter::AudioCenter(std::uint16_t diag_port, BlockPeriod period) : AudioCenter(period)
{
    diag_ = std::make_unique<DiagService>(*this, diag_port);
    AUDIO_INFO_PRINT("audio center created period=%ums", static_cast<unsigned>(period));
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
        AUDIO_INFO_PRINT("audio center shutdown");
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
        network_ = std::make_unique<NetService>(port, session_ip, graph->block_period());
    return network_->listen_port();
}

std::uint16_t AudioCenter::diag_port() const noexcept
{
    return diag_->port();
}
