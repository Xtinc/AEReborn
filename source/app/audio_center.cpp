#include "aereborn_cpp.h"
#include "center_access.h"
#include "core/audio_message.h"
#include "diag_service.h"
#include "net_service.h"
#include <exception>
#include <functional>
#include <utility>

using namespace aereborn;

AudioCenter::State::State(BlockPeriod period)
{
    commands.sync([&] {
        // Keep the graph local until both services can be published.
        auto initial_graph = std::make_unique<GraphService>(commands, period);
        devices = std::make_unique<DeviceService>(commands);
        graph = std::move(initial_graph);
    });
    try
    {
        diag_ = std::make_unique<DiagService>(commands, *graph);
    }
    catch (const std::exception &error)
    {
        // Diagnostics are optional, including when allocation or io_context construction fails.
        AUDIO_ERROR_PRINT("diag server unavailable: %s", error.what());
    }
    AUDIO_INFO_PRINT("audio center created period=%ums", static_cast<unsigned>(period));
}

AudioCenter::State::~State() noexcept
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

NetService &AudioCenter::State::net()
{
    if (!network_)
        throw Error(RetCode::ESTATE);
    return *network_;
}

std::uint16_t AudioCenter::State::configure_net(std::uint16_t port, const std::string &session_ip)
{
    if (network_)
        network_->require_configuration(port, session_ip);
    else
        network_ = std::make_unique<NetService>(port, session_ip, graph->block_period());
    return network_->listen_port();
}

AudioCenter::AudioCenter(BlockPeriod period) : state_(std::make_unique<State>(period))
{
}

AudioCenter::~AudioCenter() noexcept = default;

PortSpec AudioCenter::output_spec(NodeId port) const
{
    return state_->commands.sync([&] { return state_->graph->output_spec(port); });
}

void AudioCenter::connect(NodeId from, NodeId to)
{
    state_->commands.sync([&] { state_->graph->connect(from, to); });
}

void AudioCenter::disconnect(NodeId to)
{
    state_->commands.sync([&] { state_->graph->disconnect(to); });
}

void AudioCenter::remove(NodeId node)
{
    state_->commands.sync([&] { state_->graph->remove(node); });
}

void AudioCenter::commit()
{
    state_->commands.sync([&] { state_->graph->commit(); });
}

void AudioCenter::start()
{
    state_->commands.sync([&] { state_->graph->start(); });
}

void AudioCenter::stop() noexcept
{
    state_->commands.sync([&]() noexcept { state_->graph->stop(); });
}

void AudioCenter::set_paused(NodeId node, bool paused)
{
    state_->commands.sync([&] { state_->graph->set_paused(node, paused); });
}
