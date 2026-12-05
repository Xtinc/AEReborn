#include "audio_center.h"
#include "center_access.h"
#include "core/audio_message.h"
#include "device_service.h"
#include "diag_service.h"
#include "net_service.h"
#include "player_service.h"
#include <exception>
#include <functional>
#include <utility>

using namespace aereborn;

AudioCenter::State::State(BlockPeriod period)
{
    commands_.sync([&] {
        auto graph = std::make_unique<GraphService>(commands_, period);
        auto devices = std::make_unique<DeviceService>(commands_, *graph);
        auto player = std::make_unique<PlayerService>();
        devices_ = std::move(devices);
        player_ = std::move(player);
        graph_ = std::move(graph);
    });
    try
    {
        diag_ = std::make_unique<DiagService>(commands_, *graph_);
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
    // Let any dump waiting on commands_.sync() finish before stopping the command worker.
    diag_.reset();
    const auto shutdown = [this]() noexcept {
        devices_->shutdown();
        if (net_)
            net_->shutdown();
        graph_.reset();
        net_.reset();
        player_.reset();
        devices_.reset();
        AUDIO_INFO_PRINT("audio center shutdown");
    };
    commands_.stop(std::cref(shutdown)); // stop() joins before the borrowed callable goes out of scope.
}

NetService &CenterAccess::net(AudioCenter &center)
{
    assert(center.state_->commands_.on_thread());
    const auto &service = center.state_->net_;
    if (!service)
        throw Error(RetCode::ESTATE);
    return *service;
}

std::uint16_t CenterAccess::configure_net(AudioCenter &center, std::uint16_t port, const std::string &session_ip)
{
    assert(center.state_->commands_.on_thread());
    auto &service = center.state_->net_;
    if (service)
        service->require_configuration(port, session_ip);
    else
        service = std::make_unique<NetService>(port, session_ip, center.state_->graph_->block_period());
    return service->listen_port();
}

AudioCenter::AudioCenter(BlockPeriod period) : state_(std::make_unique<State>(period))
{
}

AudioCenter::~AudioCenter() noexcept = default;

PortSpec AudioCenter::output_spec(NodeId port) const
{
    return state_->commands_.sync([&] { return state_->graph_->output_spec(port); });
}

void AudioCenter::connect(NodeId from, NodeId to)
{
    state_->commands_.sync([&] { state_->graph_->connect(from, to); });
}

void AudioCenter::disconnect(NodeId to)
{
    state_->commands_.sync([&] { state_->graph_->disconnect(to); });
}

void AudioCenter::remove(NodeId node)
{
    state_->commands_.sync([&] { state_->graph_->remove(node); });
}

void AudioCenter::commit()
{
    state_->commands_.sync([&] { state_->graph_->commit(); });
}

void AudioCenter::start()
{
    state_->commands_.sync([&] { state_->graph_->start(); });
}

void AudioCenter::stop() noexcept
{
    state_->commands_.sync([&]() noexcept { state_->graph_->stop(); });
}

void AudioCenter::set_paused(NodeId node, bool paused)
{
    state_->commands_.sync([&] { state_->graph_->set_paused(node, paused); });
}

std::string AudioCenter::dump_json() const
{
    return state_->commands_.sync([&] { return state_->graph_->dump_json(); });
}
