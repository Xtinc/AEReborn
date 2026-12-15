#include "app/audio_center.h"
#include "core/audio_message.h"
#include "diag_service.h"
#include "net_service.h"
#include <cassert>
#include <cstdlib>
#include <exception>
#include <functional>
#include <utility>

using namespace aereborn;

namespace
{

bool diag_disabled_by_env() noexcept
{
#if defined(_MSC_VER)
    char buffer[16]{};
    std::size_t length = 0;
    if (::getenv_s(&length, buffer, sizeof(buffer), "AEREBORN_DIAG") != 0 || length <= 1)
        return false;
    const char *value = buffer;
#else
    const char *value = std::getenv("AEREBORN_DIAG");
    if (!value || !*value)
        return false;
#endif
    const auto eq_ci = [value](const char *literal) noexcept {
        for (std::size_t i = 0;; ++i)
        {
            auto a = static_cast<unsigned char>(value[i]);
            const auto b = static_cast<unsigned char>(literal[i]);
            if (a >= 'A' && a <= 'Z')
                a = static_cast<unsigned char>(a - 'A' + 'a');
            if (a != b)
                return false;
            if (!a)
                return true;
        }
    };
    return eq_ci("0") || eq_ci("false") || eq_ci("off") || eq_ci("no");
}

} // namespace

AudioCenter::AudioCenter(std::uint16_t diag_port, BlockPeriod period)
{
    commands.sync([&] {
        // Keep the graph local until both services can be published.
        auto initial_graph = std::make_unique<GraphService>(commands, period);
        devices = std::make_unique<DeviceService>(commands);
        graph = std::move(initial_graph);
    });
    if (!diag_disabled_by_env())
    {
        try
        {
            diag_ = std::make_unique<DiagService>(*this, diag_port);
        }
        catch (const std::exception &error)
        {
            // Diagnostics/control server failure logs an error and leaves the server unavailable without retry.
            AUDIO_ERROR_PRINT("diag server unavailable on 127.0.0.1:%u: %s",
                              static_cast<unsigned>(diag_port), error.what());
        }
    }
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
    return commands.sync([&] {
        if (network_)
            network_->require_configuration(port, session_ip);
        else
            network_ = std::make_unique<NetService>(port, session_ip, graph->block_period());
        return network_->listen_port();
    });
}

std::uint16_t AudioCenter::diag_port() const noexcept
{
    return diag_ ? diag_->port() : 0;
}

void AudioCenter::set_name(NodeId node, const std::string &name)
{
    commands.sync([&] { graph->set_name(node, name); });
}

NodeId AudioCenter::find_node(const std::string &name) const
{
    return commands.sync([&] { return graph->lookup(name); });
}

PortSpec AudioCenter::output_spec(NodeId port) const
{
    return commands.sync([&] { return graph->output_spec(port); });
}

void AudioCenter::connect(NodeId from, NodeId to)
{
    commands.sync([&] { graph->connect(from, to); });
}

void AudioCenter::disconnect(NodeId to)
{
    commands.sync([&] { graph->disconnect(to); });
}

void AudioCenter::remove(NodeId node)
{
    commands.sync([&] { graph->remove(node); });
}

void AudioCenter::commit()
{
    commands.sync([&] { graph->commit(); });
}

void AudioCenter::start()
{
    commands.sync([&] { graph->start(); });
}

void AudioCenter::stop() noexcept
{
    commands.sync([&]() noexcept { graph->stop(); });
}

void AudioCenter::set_paused(NodeId node, bool paused)
{
    commands.sync([&] { graph->set_paused(node, paused); });
}
