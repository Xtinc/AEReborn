#include "aereborn_ctl_cpp.h"

#include "diag/diag_commands.h"
#include "diag/diag_transport.h"
#include "net/ip_address.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <thread>

using namespace aereborn;
namespace control = aereborn::control_command;

namespace
{
constexpr auto initial_delay = std::chrono::milliseconds(200);
constexpr auto max_delay = std::chrono::milliseconds(2000);
} // namespace

struct ControlClient::State
{
    ~State()
    {
        if (!worker.joinable())
            return;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
            wake.notify_one();
        }
        worker.join();
    }

    RetCode try_connect() noexcept
    {
        try
        {
            std::string detail;
            return transport.connect(target, detail);
        }
        catch (...)
        {
            transport.disconnect();
            return RetCode::FAILED;
        }
    }

    // Only the caller performs an exchange. The worker never holds a pending request or replays one.
    void monitor()
    {
        std::unique_lock<std::mutex> lock(mutex);
        while (!stopping)
        {
            if (!target)
            {
                wake.wait(lock);
                continue;
            }
            if (wake.wait_for(lock, delay) != std::cv_status::timeout || stopping || !target)
                continue;
            if (transport.port())
                transport.check_idle();
            else
                delay = try_connect() ? initial_delay : std::min(delay * 2, max_delay);
        }
    }

    RetCode execute(const std::string &name, const std::string &command)
    {
        // Fail immediately even while a background connect holds the transport lock.
        if (!transport.port())
            return target ? RetCode::IOFAILED : RetCode::ESTATE;
        const std::lock_guard<std::mutex> lock(mutex);
        if (!transport.port())
            return target ? RetCode::IOFAILED : RetCode::ESTATE;
        try
        {
            std::string reply, detail;
            const auto result = transport.exec_named(name, command, reply, detail);
            if (!result || reply == control::ok)
                return result;
            transport.disconnect();
            return RetCode::IOFAILED;
        }
        catch (...)
        {
            // A partial frame cannot be reused after a failed allocation.
            transport.disconnect();
            return RetCode::FAILED;
        }
    }

    RetCode set_port_mute(const char *verb, const std::string &name, std::size_t port, bool muted)
    {
        if (port >= static_cast<std::size_t>(NodeId::invalid_port))
            return RetCode::EPORT;
        return execute(name, control::port_mute_request(verb, port, muted));
    }

    RetCode update_destination(const char *verb, const std::string &sender, const NetDestination &dest)
    {
        asio::ip::address_v4 ip;
        if (!dest.port || !parse_ipv4(dest.ip, ip) || !is_unicast(ip))
            return RetCode::EPARAM;
        return execute(sender, control::net_dest_request(verb, ip.to_string(), dest.port, dest.recv_token));
    }

    std::mutex mutex;
    std::condition_variable wake;
    DiagTransport transport;
    std::atomic<std::uint16_t> target{0};
    std::chrono::milliseconds delay = initial_delay;
    bool stopping = false;
    std::thread worker;
};

ControlClient::ControlClient() : state_(std::make_unique<State>()) {}
ControlClient::~ControlClient() noexcept = default;
ControlClient::ControlClient(ControlClient &&other) noexcept = default;
ControlClient &ControlClient::operator=(ControlClient &&other) noexcept = default;

RetCode ControlClient::connect(std::uint16_t port)
{
    if (!state_)
        return RetCode::ESTATE;
    if (!port)
        return RetCode::EPARAM;
    auto &s = *state_;
    const std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.worker.joinable())
        s.worker = std::thread(&State::monitor, &s);
    s.target = port;
    s.delay = initial_delay;
    s.wake.notify_one();
    return s.try_connect();
}

void ControlClient::disconnect() noexcept
{
    if (!state_)
        return;
    const std::lock_guard<std::mutex> lock(state_->mutex);
    state_->target = 0;
    state_->transport.disconnect();
    state_->wake.notify_one();
}

bool ControlClient::connected() const noexcept
{
    return state_ && state_->transport.port() != 0;
}

RetCode ControlClient::set_gain(const std::string &matrix, float gain)
{
    if (!state_)
        return RetCode::ESTATE;
    if (!std::isfinite(gain))
        return RetCode::EPARAM;
    return state_->execute(matrix, control::gain_request(gain));
}

RetCode ControlClient::set_imute(const std::string &name, std::size_t port, bool muted)
{
    return state_ ? state_->set_port_mute(control::imute, name, port, muted) : RetCode::ESTATE;
}

RetCode ControlClient::set_omute(const std::string &name, std::size_t port, bool muted)
{
    return state_ ? state_->set_port_mute(control::omute, name, port, muted) : RetCode::ESTATE;
}

RetCode ControlClient::set_net_muted(const std::string &receiver, const NetSourceId &source, bool muted)
{
    if (!state_)
        return RetCode::ESTATE;
    std::string session, gateway;
    if (!source.session_ip.empty())
    {
        asio::ip::address_v4 addr;
        if (!parse_ipv4(source.session_ip, addr))
            return RetCode::EPARAM;
        session = addr.to_string();
    }
    if (!source.gateway_ip.empty())
    {
        asio::ip::address_v4 addr;
        if (!parse_ipv4(source.gateway_ip, addr))
            return RetCode::EPARAM;
        gateway = addr.to_string();
    }
    return state_->execute(receiver, control::net_mute_request(session, gateway, source.send_token, muted));
}

RetCode ControlClient::add_net_destination(const std::string &sender, const NetDestination &dest)
{
    return state_ ? state_->update_destination(control::net_add, sender, dest) : RetCode::ESTATE;
}

RetCode ControlClient::remove_net_destination(const std::string &sender, const NetDestination &dest)
{
    return state_ ? state_->update_destination(control::net_remove, sender, dest) : RetCode::ESTATE;
}

RetCode ControlClient::clear_net_destinations(const std::string &sender)
{
    return state_ ? state_->execute(sender, control::net_clear) : RetCode::ESTATE;
}

RetCode ControlClient::play(const std::string &player, const std::string &path,
                            int repeat, bool high_priority, float gain)
{
    if (!state_)
        return RetCode::ESTATE;
    if (path.empty() || path.find('\0') != std::string::npos || !std::isfinite(gain) || gain < 0.0f)
        return RetCode::EPARAM;
    return state_->execute(player, control::play_request(repeat, high_priority, gain, path));
}

RetCode ControlClient::stop_play(const std::string &player, const std::string &path)
{
    if (!state_)
        return RetCode::ESTATE;
    if (path.find('\0') != std::string::npos)
        return RetCode::EPARAM;
    return state_->execute(player, control::stop_play_request(path));
}
