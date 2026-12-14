#include "aereborn_ctl_cpp.h"

#include "diag/diag_commands.h"
#include "diag/diag_transport.h"
#include "net/ip_address.h"
#include <cmath>
#include <mutex>
#include <string>
#include <utility>

using namespace aereborn;
namespace control = aereborn::control_command;

struct ControlClient::State
{
    RetCode fail(RetCode code, const char *detail)
    {
        last_error = detail;
        return code;
    }

    RetCode execute(const std::string &command, NodeId *found = nullptr)
    {
        std::string reply;
        const auto result = transport.exec(command, reply, last_error);
        if (!result)
            return result;
        if (found)
        {
            if (const auto id = parse_id_reply(reply))
            {
                *found = id;
                return RetCode::OK;
            }
        }
        else if (reply == control::ok)
            return RetCode::OK;

        transport.disconnect();
        return fail(RetCode::IOFAILED, "invalid control response");
    }

    mutable std::mutex mutex;
    DiagTransport transport;
    std::string last_error;
};

ControlClient::ControlClient() : state_(std::make_unique<State>()) {}

ControlClient::~ControlClient() noexcept = default;

ControlClient::ControlClient(ControlClient &&other) noexcept = default;

ControlClient &ControlClient::operator=(ControlClient &&other) noexcept = default;

RetCode ControlClient::connect(std::uint16_t port, std::chrono::milliseconds timeout)
{
    if (!state_)
        return RetCode::ESTATE;
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->transport.connect(port, state_->last_error, timeout);
}

void ControlClient::disconnect() noexcept
{
    if (!state_)
        return;
    const std::lock_guard<std::mutex> lock(state_->mutex);
    state_->transport.disconnect();
    state_->last_error.clear();
}

bool ControlClient::connected() const noexcept
{
    return port() != 0;
}

std::uint16_t ControlClient::port() const noexcept
{
    return state_ ? state_->transport.port() : 0;
}

RetCode ControlClient::find_node(const std::string &name, NodeId &out)
{
    if (!state_)
        return RetCode::ESTATE;
    const std::lock_guard<std::mutex> lock(state_->mutex);
    if (name.empty())
        return state_->fail(RetCode::EPARAM, "empty node name");
    return state_->execute(control::find_request(name), &out);
}

template <class Fn> RetCode ControlClient::with_target(NodeId target, Fn fn, bool allow_port)
{
    if (!state_)
        return RetCode::ESTATE;
    const std::lock_guard<std::mutex> lock(state_->mutex);
    if (!target)
        return state_->fail(RetCode::EPARAM, "invalid node ID");
    if (allow_port ? target.port() == NodeId::invalid_port : target.port() != 0)
        return state_->fail(RetCode::EPORT, allow_port ? "port index out of range" : "node handle must select port 0");
    return fn(*state_);
}

RetCode ControlClient::set_gain(NodeId matrix, float gain)
{
    return with_target(matrix, [&](State &state) {
        if (!std::isfinite(gain))
            return state.fail(RetCode::EPARAM, "gain must be finite");
        return state.execute(control::gain_request(matrix, gain));
    });
}

RetCode ControlClient::set_imute(NodeId input, bool muted)
{
    return set_port_mute(control::imute, input, muted);
}

RetCode ControlClient::set_omute(NodeId output, bool muted)
{
    return set_port_mute(control::omute, output, muted);
}

RetCode ControlClient::set_port_mute(const char *verb, NodeId target, bool muted)
{
    return with_target(target, [&](State &state) {
        return state.execute(control::port_mute_request(verb, target, muted));
    }, true);
}

RetCode ControlClient::set_net_muted(NodeId receiver, const NetSourceId &source, bool muted)
{
    return with_target(receiver, [&](State &state) {
        if (!valid_source_ipv4(source.session_ip) || !valid_source_ipv4(source.gateway_ip))
            return state.fail(RetCode::EPARAM, "invalid IPv4 source address");
        return state.execute(control::net_mute_request(receiver, source.session_ip, source.gateway_ip,
                                                       source.send_token, muted));
    });
}

RetCode ControlClient::add_net_destination(NodeId sender, const NetDestination &dest)
{
    return update_destination(control::net_add, sender, dest);
}

RetCode ControlClient::remove_net_destination(NodeId sender, const NetDestination &dest)
{
    return update_destination(control::net_remove, sender, dest);
}

RetCode ControlClient::update_destination(const char *verb, NodeId sender, const NetDestination &dest)
{
    return with_target(sender, [&](State &state) {
        asio::ip::address_v4 ip;
        if (!dest.port || !parse_ipv4(dest.ip, ip) || !is_unicast(ip))
            return state.fail(RetCode::EPARAM, "invalid destination IPv4 or port");
        return state.execute(control::net_dest_request(verb, sender, dest.ip, dest.port, dest.recv_token));
    });
}

RetCode ControlClient::clear_net_destinations(NodeId sender)
{
    return with_target(sender, [&](State &state) { return state.execute(control::net_clear_request(sender)); });
}

std::string ControlClient::last_error() const
{
    if (!state_)
        return {};
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->last_error;
}
