#include "board_audio_graph.h"
#include "aereborn_ctl.h"

#include <stdlib.h>

#if !defined(__STDC_NO_ATOMICS__)
#include <stdatomic.h>
typedef atomic_bool ba_flag;
#define BA_FLAG_INIT(f, v) atomic_init(&(f), (v))
#define BA_FLAG_LOAD(f) atomic_load_explicit(&(f), memory_order_acquire)
#define BA_FLAG_STORE(f, v) atomic_store_explicit(&(f), (v), memory_order_release)
#else
typedef bool ba_flag;
#define BA_FLAG_INIT(f, v) ((f) = (v))
#define BA_FLAG_LOAD(f) (f)
#define BA_FLAG_STORE(f, v) ((f) = (v))
#endif

struct ba_client
{
    ae_center *audio;
    ae_ctl *ctl;
    ae_node push_node;
    uint16_t local_udp_port;
    bool has_capture_cb;
    ba_flag capturing;
};

const char *ba_strerror(ae_status status)
{
    return ae_strerror(status);
}

ae_status ba_create(const ba_config *config, ba_client **out)
{
    if (!out)
        return AE_EPARAM;

    const ba_config defaults = {0};
    const ba_config *cfg = config ? config : &defaults;
    const uint16_t control_port = cfg->control_port ? cfg->control_port : (uint16_t)BA_DEFAULT_CONTROL_PORT;
    const uint16_t service_udp_port =
        cfg->service_udp_port ? cfg->service_udp_port : (uint16_t)BA_DEFAULT_SERVICE_UDP_PORT;
    const ae_spec playback_spec = cfg->playback_spec;

    ba_client *client = (ba_client *)calloc(1, sizeof(*client));
    if (!client)
        return AE_FAILED;
    BA_FLAG_INIT(client->capturing, false);

    ae_status status;
    AE_TRY(ae_create(0, 0, &client->audio));

    AE_TRY(ae_configure_network(client->audio, cfg->local_udp_port, BA_LOOPBACK_IP, &client->local_udp_port));

    /* Write path: ba_push() -> NetTx -> board_audio_service rx. */
    ae_node tx_node = 0;
    AE_TRY(ae_create_ipush(client->audio, playback_spec, &client->push_node));
    AE_TRY(ae_create_onet(client->audio, BA_TX_TOKEN, playback_spec.rate, playback_spec.channels, AE_PCM,
                            &tx_node));
    AE_TRY(ae_connect(client->audio, client->push_node, tx_node));
    AE_TRY(ae_add_net_destination(client->audio, tx_node, BA_LOOPBACK_IP, service_udp_port, BA_RX_TOKEN));

    /* Read path: board_audio_service tx -> NetRx -> on_capture callback. */
    if (cfg->on_capture)
    {
        const ae_spec capture_spec = cfg->capture_spec;
        ae_node rx_node, cb_node;
        AE_TRY(ae_create_inet(client->audio, BA_RX_TOKEN, capture_spec.rate, capture_spec.channels, &rx_node));
        (void)ae_set_name(client->audio, rx_node, "sdk.rx");
        AE_TRY(ae_create_ocallback(client->audio, capture_spec, cfg->on_capture, cfg->on_capture_user,
                                     cfg->callback_frames, &cb_node));
        AE_TRY(ae_connect(client->audio, rx_node, cb_node));
        (void)ae_set_name(client->audio, cb_node, "sdk.callback");
        client->has_capture_cb = true;
    }

    (void)ae_set_name(client->audio, client->push_node, "sdk.push");
    (void)ae_set_name(client->audio, tx_node, "sdk.tx");

    AE_TRY(ae_start(client->audio));

    AE_TRY(ae_ctl_open(control_port, &client->ctl));

    *out = client;
    return AE_OK;

cleanup:
    ba_destroy(client);
    return status;
}

void ba_destroy(ba_client *client)
{
    if (!client)
        return;

    if (BA_FLAG_LOAD(client->capturing) && ba_connected(client))
        (void)ba_stop_capture(client);

    ae_ctl_destroy(client->ctl);
    ae_destroy(client->audio);
    free(client);
}

bool ba_connected(const ba_client *client)
{
    return client && ae_ctl_connected(client->ctl);
}

ae_status ba_start_capture(ba_client *client)
{
    if (!client)
        return AE_EPARAM;
    if (!client->has_capture_cb)
        return AE_ESTATE;

    ae_status status = ae_ctl_add_net_destination(client->ctl, BA_NODE_TX, BA_LOOPBACK_IP, client->local_udp_port,
                                                  BA_RX_TOKEN);
    if (status == AE_OK || status == AE_DUPLICATE)
    {
        BA_FLAG_STORE(client->capturing, true);
        return AE_OK;
    }
    return status;
}

ae_status ba_stop_capture(ba_client *client)
{
    if (!client)
        return AE_EPARAM;

    ae_status status = ae_ctl_remove_net_destination(client->ctl, BA_NODE_TX, BA_LOOPBACK_IP, client->local_udp_port,
                                                     BA_RX_TOKEN);
    if (status == AE_OK || status == AE_ECONN)
    {
        BA_FLAG_STORE(client->capturing, false);
        return AE_OK;
    }
    return status;
}

size_t ba_push(ba_client *client, const void *data, size_t frames)
{
    if (!client || !client->push_node)
        return 0;
    return ae_push(client->audio, client->push_node, data, frames);
}

ae_status ba_play_file(ba_client *client, const char *path, int repeat, float gain)
{
    if (!client || !path || path[0] == '\0')
        return AE_EPARAM;
    return ae_ctl_play(client->ctl, BA_NODE_PLAYER, path, repeat, false, gain);
}

ae_status ba_stop_file(ba_client *client, const char *path)
{
    if (!client)
        return AE_EPARAM;
    return ae_ctl_stop_play(client->ctl, BA_NODE_PLAYER, path);
}

ae_status ba_set_mute(ba_client *client, ba_mute_target target, bool muted)
{
    if (!client)
        return AE_EPARAM;

    switch (target)
    {
    case BA_MUTE_CAPTURE:
        return ae_ctl_set_imute(client->ctl, BA_NODE_TX, 0, muted);
    case BA_MUTE_PLAYBACK:
        return ae_ctl_set_omute(client->ctl, BA_NODE_PLAYBACK_GAIN, 0, muted);
    case BA_MUTE_NET_RX:
        return ae_ctl_set_omute(client->ctl, BA_NODE_RX, 0, muted);
    case BA_MUTE_PLAYER:
        return ae_ctl_set_omute(client->ctl, BA_NODE_PLAYER, 0, muted);
    case BA_MUTE_APE_IN:
        return ae_ctl_set_omute(client->ctl, BA_NODE_APE_IN, 0, muted);
    case BA_MUTE_FSC_IN:
        return ae_ctl_set_omute(client->ctl, BA_NODE_FSC_IN, 0, muted);
    case BA_MUTE_APE_OUT:
        return ae_ctl_set_imute(client->ctl, BA_NODE_APE_OUT, 0, muted);
    case BA_MUTE_FSC_OUT:
        return ae_ctl_set_imute(client->ctl, BA_NODE_FSC_OUT, 0, muted);
    default:
        return AE_EPARAM;
    }
}

ae_status ba_set_gain(ba_client *client, ba_gain_target target, float gain)
{
    if (!client)
        return AE_EPARAM;

    switch (target)
    {
    case BA_GAIN_CAPTURE:
        return ae_ctl_set_gain(client->ctl, BA_NODE_TX_GAIN, gain);
    case BA_GAIN_PLAYBACK:
        return ae_ctl_set_gain(client->ctl, BA_NODE_PLAYBACK_GAIN, gain);
    default:
        return AE_EPARAM;
    }
}
