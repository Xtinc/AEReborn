#include "control_client.h"

#include "core/audio_primitives.h"
#include "diag/diag_commands.h"
#include "net/net_protocol.h"
#include <algorithm>
#include <cmath>

using namespace aereborn;
namespace control = aereborn::control_command;

namespace
{
constexpr auto initial_delay = std::chrono::milliseconds(200);
constexpr auto max_delay = std::chrono::milliseconds(2000);
} // namespace

ControlClient::~ControlClient() noexcept
{
    if (!worker_.joinable())
        return;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
        wake_.notify_one();
    }
    worker_.join();
}

RetCode ControlClient::try_connect() noexcept
{
    try
    {
        std::string detail;
        return transport_.connect(target_ip_, target_, detail);
    }
    catch (...)
    {
        transport_.disconnect();
        return RetCode::FAILED;
    }
}

// Only the caller performs an exchange. The worker never holds a pending request or replays one.
void ControlClient::monitor()
{
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stopping_)
    {
        if (!target_)
        {
            wake_.wait(lock);
            continue;
        }
        if (wake_.wait_for(lock, delay_) != std::cv_status::timeout || stopping_ || !target_)
            continue;
        if (transport_.port())
            transport_.check_idle();
        else
            delay_ = try_connect() ? initial_delay : std::min(delay_ * 2, max_delay);
    }
}

RetCode ControlClient::execute(const std::string &name, const std::string &command)
{
    // Fail immediately even while a background connect holds the transport lock.
    if (!transport_.port())
        return target_ ? RetCode::IOFAILED : RetCode::ESTATE;
    const std::lock_guard<std::mutex> lock(mutex_);
    if (!transport_.port())
        return target_ ? RetCode::IOFAILED : RetCode::ESTATE;
    try
    {
        std::string reply, detail;
        const auto result = transport_.exec_named(name, command, reply, detail);
        if (!result || reply == control::ok)
            return result;
        transport_.disconnect();
        return RetCode::IOFAILED;
    }
    catch (...)
    {
        // A partial frame cannot be reused after a failed allocation.
        transport_.disconnect();
        return RetCode::FAILED;
    }
}

RetCode ControlClient::set_port_mute(const char *verb, const std::string &name, std::size_t port, bool muted)
{
    if (port >= NodeId::auto_port)
        return RetCode::EPORT;
    return execute(name, control::port_mute_request(verb, port, muted));
}

RetCode ControlClient::update_destination(const char *verb, const std::string &sender, const NetDestination &dest)
{
    asio::ip::address_v4 ip;
    if (!dest.port || !parse_ipv4(dest.ip, ip) || !is_unicast(ip))
        return RetCode::EPARAM;
    return execute(sender, control::net_dest_request(verb, ip.to_string(), dest.port, dest.recv_token));
}

RetCode ControlClient::connect(const std::string &ip, std::uint16_t port)
{
    asio::ip::address_v4 address;
    if (!port || !parse_diag_target(ip, address))
        return RetCode::EPARAM;
    const std::lock_guard<std::mutex> lock(mutex_);
    if (!worker_.joinable())
        worker_ = std::thread(&ControlClient::monitor, this);
    target_ip_ = ip;
    target_ = port;
    delay_ = initial_delay;
    wake_.notify_one();
    return try_connect();
}

void ControlClient::disconnect() noexcept
{
    const std::lock_guard<std::mutex> lock(mutex_);
    target_ip_.clear();
    target_ = 0;
    transport_.disconnect();
    wake_.notify_one();
}

bool ControlClient::connected() const noexcept
{
    return transport_.port() != 0;
}

RetCode ControlClient::set_gain(const std::string &matrix, float gain)
{
    if (!std::isfinite(gain))
        return RetCode::EPARAM;
    return execute(matrix, control::gain_request(gain));
}

RetCode ControlClient::set_imute(const std::string &name, std::size_t port, bool muted)
{
    return set_port_mute(control::imute, name, port, muted);
}

RetCode ControlClient::set_omute(const std::string &name, std::size_t port, bool muted)
{
    return set_port_mute(control::omute, name, port, muted);
}

RetCode ControlClient::set_net_muted(const std::string &receiver, const NetSourceId &source, bool muted)
{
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
    return execute(receiver, control::net_mute_request(session, gateway, source.send_token, muted));
}

RetCode ControlClient::add_net_destination(const std::string &sender, const NetDestination &dest)
{
    return update_destination(control::net_add, sender, dest);
}

RetCode ControlClient::remove_net_destination(const std::string &sender, const NetDestination &dest)
{
    return update_destination(control::net_remove, sender, dest);
}

RetCode ControlClient::clear_net_destinations(const std::string &sender)
{
    return execute(sender, control::net_clear);
}

RetCode ControlClient::play(const std::string &player, const std::string &path,
                            int repeat, bool high_priority, float gain)
{
    if (!valid_play_args(path, gain))
        return RetCode::EPARAM;
    return execute(player, control::play_request(repeat, high_priority, gain, path));
}

RetCode ControlClient::stop_play(const std::string &player, const std::string &path)
{
    if (path.find('\0') != std::string::npos)
        return RetCode::EPARAM;
    return execute(player, control::stop_play_request(path));
}
