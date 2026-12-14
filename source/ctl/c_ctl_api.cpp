#include "aereborn_ctl.h"
#include "aereborn_ctl_cpp.h"
#include "core/c_api_guard.h"

#include <algorithm>
#include <chrono>
#include <cstring>

using namespace aereborn;

struct ae_ctl
{
    ControlClient client;
};

namespace
{

template <class Fn> ae_status call_ctl(ae_ctl *ctl, Fn fn) noexcept
{
    if (!ctl)
        return AE_EPARAM;
    return guarded([&] { return fn(ctl->client); });
}

} // namespace

extern "C" {

const char *ae_ctl_strerror(ae_status status)
{
    return RetCode(RetCode::Code(status)).what();
}

ae_status ae_ctl_create(ae_ctl **out)
{
    if (!out)
        return AE_EPARAM;
    return guarded([&] {
        *out = new ae_ctl();
        return RetCode::OK;
    });
}

void ae_ctl_destroy(ae_ctl *ctl)
{
    delete ctl;
}

ae_status ae_ctl_connect(ae_ctl *ctl, uint16_t port, uint32_t timeout_ms)
{
    return call_ctl(ctl, [&](ControlClient &client) {
        return timeout_ms ? client.connect(port, std::chrono::milliseconds(timeout_ms)) : client.connect(port);
    });
}

void ae_ctl_disconnect(ae_ctl *ctl)
{
    if (ctl)
        ctl->client.disconnect();
}

bool ae_ctl_connected(const ae_ctl *ctl)
{
    return ctl && ctl->client.connected();
}

uint16_t ae_ctl_port(const ae_ctl *ctl)
{
    return ctl ? ctl->client.port() : 0;
}

ae_status ae_ctl_find_node(ae_ctl *ctl, const char *name, ae_node *out)
{
    if (!out)
        return AE_EPARAM;
    return call_ctl(ctl, [&](ControlClient &client) {
        NodeId id;
        const auto result = client.find_node(name ? name : "", id);
        if (result)
            *out = id.raw;
        return result;
    });
}

ae_status ae_ctl_set_gain(ae_ctl *ctl, ae_node matrix, float gain)
{
    return call_ctl(ctl, [&](ControlClient &client) { return client.set_gain({matrix}, gain); });
}

ae_status ae_ctl_set_imute(ae_ctl *ctl, ae_node input, bool muted)
{
    return call_ctl(ctl, [&](ControlClient &client) { return client.set_imute({input}, muted); });
}

ae_status ae_ctl_set_omute(ae_ctl *ctl, ae_node output, bool muted)
{
    return call_ctl(ctl, [&](ControlClient &client) { return client.set_omute({output}, muted); });
}

ae_status ae_ctl_set_net_muted(ae_ctl *ctl, ae_node receiver, const char *session_ip,
                               const char *gateway_ip, uint8_t send_token, bool muted)
{
    return call_ctl(ctl, [&](ControlClient &client) {
        return client.set_net_muted({receiver}, {session_ip ? session_ip : "", gateway_ip ? gateway_ip : "", send_token},
                                    muted);
    });
}

ae_status ae_ctl_add_net_destination(ae_ctl *ctl, ae_node sender, const char *ip,
                                     uint16_t port, uint8_t recv_token)
{
    return call_ctl(ctl, [&](ControlClient &client) {
        return client.add_net_destination({sender}, {ip ? ip : "", port, recv_token});
    });
}

ae_status ae_ctl_remove_net_destination(ae_ctl *ctl, ae_node sender, const char *ip,
                                        uint16_t port, uint8_t recv_token)
{
    return call_ctl(ctl, [&](ControlClient &client) {
        return client.remove_net_destination({sender}, {ip ? ip : "", port, recv_token});
    });
}

ae_status ae_ctl_clear_net_destinations(ae_ctl *ctl, ae_node sender)
{
    return call_ctl(ctl, [&](ControlClient &client) { return client.clear_net_destinations({sender}); });
}

size_t ae_ctl_last_error(const ae_ctl *ctl, char *buffer, size_t buffer_size)
{
    if (!ctl)
    {
        if (buffer && buffer_size > 0)
            buffer[0] = '\0';
        return 0;
    }
    try
    {
        const auto message = ctl->client.last_error();
        if (buffer && buffer_size > 0)
        {
            const auto copied = std::min(message.size(), buffer_size - 1);
            if (copied > 0)
                std::memcpy(buffer, message.data(), copied);
            buffer[copied] = '\0';
        }
        return message.size();
    }
    catch (...)
    {
        if (buffer && buffer_size > 0)
            buffer[0] = '\0';
        return 0;
    }
}

} // extern "C"
