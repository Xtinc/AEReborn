#include "board_audio_sdk.h"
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

/* Predefined protocol constants matching examples/board_audio_service.c. */
#define BA_LOOPBACK_IP "127.0.0.1"
#define BA_ENGINE_PERIOD_MS 10u
#define BA_DEFAULT_RATE 48000u
#define BA_DEFAULT_CHANNELS 2u
#define BA_DEFAULT_FORMAT AE_S16LE

#define BA_BOARD_RX_TOKEN 88u
#define BA_SDK_TX_TOKEN 66u
#define BA_SDK_RX_TOKEN 88u

#define BA_NODE_TX "tx"
#define BA_NODE_RX "rx"
#define BA_NODE_PLAYER "player"
#define BA_NODE_TX_GAIN "tx_gain"
#define BA_NODE_PLAYBACK_GAIN "playback_gain"
#define BA_NODE_APE_IN "APE.in"
#define BA_NODE_APE_OUT "APE.out"
#define BA_NODE_FSC_IN "FSCBT1104QI.in"
#define BA_NODE_FSC_OUT "FSCBT1104QI.out"

struct ba_client
{
    ae_center *audio;
    ae_ctl *ctl;
    ae_node push_node;
    uint16_t local_udp_port;
    bool has_capture_cb;
    ba_flag capturing;
};

static ae_spec resolve_spec(ae_spec spec)
{
    ae_spec resolved;
    resolved.rate = spec.rate ? spec.rate : BA_DEFAULT_RATE;
    resolved.channels = spec.channels ? spec.channels : BA_DEFAULT_CHANNELS;
    resolved.format = spec.format ? spec.format : BA_DEFAULT_FORMAT;
    return resolved;
}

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
    const ae_spec capture_spec = resolve_spec(cfg->capture_spec);
    const ae_spec playback_spec = resolve_spec(cfg->playback_spec);

    ba_client *client = (ba_client *)calloc(1, sizeof(*client));
    if (!client)
        return AE_FAILED;
    BA_FLAG_INIT(client->capturing, false);

    ae_status status = ae_create(0, BA_ENGINE_PERIOD_MS, &client->audio);
    if (status != AE_OK)
        goto cleanup;

    status = ae_configure_network(client->audio, cfg->local_udp_port, BA_LOOPBACK_IP, &client->local_udp_port);
    if (status != AE_OK)
        goto cleanup;

    /* Write path: ba_push() -> NetTx -> board_audio_service rx. */
    ae_node tx_node = 0;
    status = ae_create_ipush(client->audio, playback_spec, &client->push_node);
    if (status != AE_OK)
        goto cleanup;
    status = ae_create_onet(client->audio, BA_SDK_TX_TOKEN, playback_spec.rate, playback_spec.channels, AE_PCM,
                            &tx_node);
    if (status != AE_OK)
        goto cleanup;
    status = ae_connect(client->audio, client->push_node, tx_node);
    if (status != AE_OK)
        goto cleanup;
    status = ae_add_net_destination(client->audio, tx_node, BA_LOOPBACK_IP, service_udp_port, BA_BOARD_RX_TOKEN);
    if (status != AE_OK)
        goto cleanup;

    /* Read path: board_audio_service tx -> NetRx -> on_capture callback. */
    ae_node rx_node = 0;
    status = ae_create_inet(client->audio, BA_SDK_RX_TOKEN, capture_spec.rate, capture_spec.channels, &rx_node);
    if (status != AE_OK)
        goto cleanup;

    if (cfg->on_capture)
    {
        ae_node cb_node = 0;
        status = ae_create_ocallback(client->audio, capture_spec, cfg->on_capture, cfg->on_capture_user,
                                     cfg->callback_frames, &cb_node);
        if (status != AE_OK)
            goto cleanup;
        status = ae_connect(client->audio, rx_node, cb_node);
        if (status != AE_OK)
            goto cleanup;
        (void)ae_set_name(client->audio, cb_node, "sdk.callback");
        client->has_capture_cb = true;
    }

    (void)ae_set_name(client->audio, client->push_node, "sdk.push");
    (void)ae_set_name(client->audio, tx_node, "sdk.tx");
    (void)ae_set_name(client->audio, rx_node, "sdk.rx");

    status = ae_start(client->audio);
    if (status != AE_OK)
        goto cleanup;

    status = ae_ctl_create(&client->ctl);
    if (status != AE_OK)
        goto cleanup;
    status = ae_ctl_connect(client->ctl, control_port);
    if (status != AE_OK)
        goto cleanup;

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

    if (BA_FLAG_LOAD(client->capturing) && client->ctl && ae_ctl_connected(client->ctl))
    {
        (void)ae_ctl_remove_net_destination(client->ctl, BA_NODE_TX, BA_LOOPBACK_IP, client->local_udp_port,
                                            BA_SDK_RX_TOKEN);
        BA_FLAG_STORE(client->capturing, false);
    }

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
                                                  BA_SDK_RX_TOKEN);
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
                                                     BA_SDK_RX_TOKEN);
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
