#include "aereborn_ctl.h"
#include "diag/control_client.h"

using namespace aereborn;

struct ae_ctl
{
    ControlClient client;
};

namespace
{

template <class Fn> ae_status call_ctl(ae_ctl *ctl, const char *name, Fn fn) noexcept
{
    if (!ctl || !name)
        return AE_EPARAM;
    return guarded([&] { return fn(ctl->client); });
}

} // namespace

extern "C" {

ae_status ae_ctl_open(const char *ip, uint16_t port, ae_ctl **out)
{
    if (!port || !out)
        return AE_EPARAM;
    ae_ctl *ctl;
    const auto created = ae_ctl_create(&ctl);
    if (created != AE_OK)
        return created;
    const auto status = ae_ctl_connect(ctl, ip, port);
    if (status == AE_OK)
        *out = ctl;
    else
        ae_ctl_destroy(ctl);
    return status;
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

ae_status ae_ctl_connect(ae_ctl *ctl, const char *ip, uint16_t port)
{
    if (!ctl)
        return AE_EPARAM;
    return guarded([&] { return ctl->client.connect(ip ? ip : "", port); });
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

ae_status ae_ctl_set_gain(ae_ctl *ctl, const char *matrix, float gain)
{
    return call_ctl(ctl, matrix, [&](ControlClient &client) { return client.set_gain(matrix, gain); });
}

ae_status ae_ctl_set_imute(ae_ctl *ctl, const char *name, size_t port, bool muted)
{
    return call_ctl(ctl, name, [&](ControlClient &client) { return client.set_imute(name, port, muted); });
}

ae_status ae_ctl_set_omute(ae_ctl *ctl, const char *name, size_t port, bool muted)
{
    return call_ctl(ctl, name, [&](ControlClient &client) { return client.set_omute(name, port, muted); });
}

ae_status ae_ctl_set_net_muted(ae_ctl *ctl, const char *receiver, const char *session_ip,
                               const char *gateway_ip, uint8_t send_token, bool muted)
{
    return call_ctl(ctl, receiver, [&](ControlClient &client) {
        return client.set_net_muted(receiver, {session_ip ? session_ip : "", gateway_ip ? gateway_ip : "", send_token},
                                    muted);
    });
}

ae_status ae_ctl_add_net_destination(ae_ctl *ctl, const char *sender, const char *ip,
                                     uint16_t port, uint8_t recv_token)
{
    return call_ctl(ctl, sender, [&](ControlClient &client) {
        return client.add_net_destination(sender, {ip ? ip : "", port, recv_token});
    });
}

ae_status ae_ctl_remove_net_destination(ae_ctl *ctl, const char *sender, const char *ip,
                                        uint16_t port, uint8_t recv_token)
{
    return call_ctl(ctl, sender, [&](ControlClient &client) {
        return client.remove_net_destination(sender, {ip ? ip : "", port, recv_token});
    });
}

ae_status ae_ctl_clear_net_destinations(ae_ctl *ctl, const char *sender)
{
    return call_ctl(ctl, sender, [&](ControlClient &client) { return client.clear_net_destinations(sender); });
}

ae_status ae_ctl_play(ae_ctl *ctl, const char *player, const char *path,
                      int repeat, bool high, float gain)
{
    if (!path)
        return AE_EPARAM;
    return call_ctl(ctl, player, [&](ControlClient &client) {
        return client.play(player, path, repeat, high, gain);
    });
}

ae_status ae_ctl_stop_play(ae_ctl *ctl, const char *player, const char *path)
{
    return call_ctl(ctl, player, [&](ControlClient &client) {
        return client.stop_play(player, path ? path : "");
    });
}

} // extern "C"
