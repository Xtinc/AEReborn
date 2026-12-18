#include "aereborn_ctl.h"
#include "c_api.h"
#include "diag/control_client.h"
#include <memory>

using namespace aereborn;

struct ae_ctl final : ControlClient {};

namespace
{

template <class Fn> ae_status call_ctl(ae_ctl *ctl, const char *name, Fn fn) noexcept
{
    if (!ctl || !name)
        return AE_EPARAM;
    return guarded(fn);
}

} // namespace

extern "C" {

ae_status ae_ctl_open(const char *ip, uint16_t port, ae_ctl **out)
{
    if (!port || !out)
        return AE_EPARAM;
    return guarded([&] {
        auto ctl = std::make_unique<ae_ctl>();
        const auto status = ctl->connect(optional(ip), port);
        if (status)
            *out = ctl.release();
        return status;
    });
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
    return guarded([&] { return ctl->connect(optional(ip), port); });
}

void ae_ctl_disconnect(ae_ctl *ctl)
{
    if (ctl)
        ctl->disconnect();
}

bool ae_ctl_connected(const ae_ctl *ctl)
{
    return ctl && ctl->connected();
}

ae_status ae_ctl_set_gain(ae_ctl *ctl, const char *matrix, float gain)
{
    return call_ctl(ctl, matrix, [&] { return ctl->set_gain(matrix, gain); });
}

ae_status ae_ctl_set_imute(ae_ctl *ctl, const char *name, size_t port, bool muted)
{
    return call_ctl(ctl, name, [&] { return ctl->set_imute(name, port, muted); });
}

ae_status ae_ctl_set_omute(ae_ctl *ctl, const char *name, size_t port, bool muted)
{
    return call_ctl(ctl, name, [&] { return ctl->set_omute(name, port, muted); });
}

ae_status ae_ctl_set_net_muted(ae_ctl *ctl, const char *receiver, const char *session_ip,
                               const char *gateway_ip, uint8_t send_token, bool muted)
{
    return call_ctl(ctl, receiver, [&] {
        return ctl->set_net_muted(receiver, source_id(session_ip, gateway_ip, send_token), muted);
    });
}

ae_status ae_ctl_add_net_destination(ae_ctl *ctl, const char *sender, const char *ip,
                                     uint16_t port, uint8_t recv_token)
{
    return call_ctl(ctl, sender, [&] {
        return ctl->add_net_destination(sender, destination(ip, port, recv_token));
    });
}

ae_status ae_ctl_remove_net_destination(ae_ctl *ctl, const char *sender, const char *ip,
                                        uint16_t port, uint8_t recv_token)
{
    return call_ctl(ctl, sender, [&] {
        return ctl->remove_net_destination(sender, destination(ip, port, recv_token));
    });
}

ae_status ae_ctl_clear_net_destinations(ae_ctl *ctl, const char *sender)
{
    return call_ctl(ctl, sender, [&] { return ctl->clear_net_destinations(sender); });
}

ae_status ae_ctl_play(ae_ctl *ctl, const char *player, const char *path,
                      int repeat, bool high, float gain)
{
    return call_ctl(ctl, player, [&] {
        return ctl->play(player, required(path), repeat, high, gain);
    });
}

ae_status ae_ctl_stop_play(ae_ctl *ctl, const char *player, const char *path)
{
    return call_ctl(ctl, player, [&] {
        return ctl->stop_play(player, optional(path));
    });
}

} // extern "C"
