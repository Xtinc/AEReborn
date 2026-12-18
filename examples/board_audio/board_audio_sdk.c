#include "board_audio_sdk.h"
#include "../example.h"
#include "board_audio_graph.h"
#include "aereborn_ctl.h"

#include <stdlib.h>
#include <string.h>

struct ba_client
{
    ae_center *audio;
    ae_ctl *ctl;
    ae_node push_node;
    ba_capture_callback callback;
    void *user;
    char local_ip[sizeof("255.255.255.255")];
    ae_net_destination capture_dest;
};

/* Public PCM identifiers are passed through to the engine. */
_Static_assert((int)BA_S16LE == AE_S16LE && (int)BA_S24_3LE == AE_S24_3LE &&
               (int)BA_S24LE == AE_S24LE && (int)BA_S32LE == AE_S32LE &&
               (int)BA_F32LE == AE_F32LE, "PCM format mismatch");

static void forward_capture(const void *data, size_t frames, ae_spec spec, void *user)
{
    ba_client *client = user;
    const ba_spec format = {spec.rate, spec.channels, spec.format};
    client->callback(data, frames, format, client->user);
}

const char *ba_strerror(ba_status status)
{
    return ae_strerror(status);
}

ba_status ba_create(const ba_config *config, ba_client **out)
{
    if (!out)
        return AE_EPARAM;

    const ba_config defaults = {0};
    const ba_config *cfg = config ? config : &defaults;
    const ae_spec spec = {cfg->spec.rate, cfg->spec.channels, cfg->spec.format};
    const char *service_ip = cfg->service_ip && *cfg->service_ip ? cfg->service_ip : BA_LOOPBACK_IP;
    const char *local_ip = cfg->local_ip && *cfg->local_ip ? cfg->local_ip : BA_LOOPBACK_IP;
    const uint16_t control_port = cfg->control_port ? cfg->control_port : BA_DEFAULT_CONTROL_PORT;
    const uint16_t udp_port = cfg->service_udp_port ? cfg->service_udp_port : BA_DEFAULT_SERVICE_UDP_PORT;

    ba_client *client;
    const size_t length = strlen(local_ip);
    if (length >= sizeof(client->local_ip))
        return AE_EPARAM;
    client = calloc(1, sizeof(*client));
    if (!client)
        return AE_FAILED;

    ae_status status;
    AE_TRY(ae_create(NULL, 0, 0, &client->audio));
    AE_TRY(ae_configure_network(client->audio, local_ip, 0, &client->capture_dest.port));

    /* Write path: ba_push() -> NetTx -> board_service rx. */
    ae_node tx_node = 0;
    AE_TRY(ae_create_ipush(client->audio, spec, &client->push_node));
    AE_TRY(ae_create_onet(client->audio, BA_TX_TOKEN, spec.rate, spec.channels, AE_PCM, &tx_node));
    AE_TRY(ae_connect(client->audio, client->push_node, tx_node));
    const ae_net_destination board = {service_ip, udp_port, BA_RX_TOKEN};
    AE_TRY(ae_add_net_destination(client->audio, tx_node, board));

    /* Read path: board_service tx -> NetRx -> on_capture callback. */
    if (cfg->on_capture)
    {
        client->callback = cfg->on_capture;
        client->user = cfg->on_capture_user;
        memcpy(client->local_ip, local_ip, length + 1);
        client->capture_dest.ip = client->local_ip;
        client->capture_dest.token = BA_RX_TOKEN;
        ae_node rx_node, cb_node;
        AE_TRY(ae_create_inet(client->audio, client->capture_dest.token, spec.rate, spec.channels, &rx_node));
        AE_TRY(ae_create_ocallback(client->audio, spec, forward_capture, client, 0, &cb_node));
        AE_TRY(ae_connect(client->audio, rx_node, cb_node));
    }

    AE_TRY(ae_start(client->audio));
    AE_TRY(ae_ctl_open(service_ip, control_port, &client->ctl));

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

    if (ba_connected(client))
        (void)ba_stop_capture(client);

    ae_ctl_destroy(client->ctl);
    ae_destroy(client->audio);
    free(client);
}

bool ba_connected(const ba_client *client)
{
    return client && ae_ctl_connected(client->ctl);
}

ba_status ba_start_capture(ba_client *client)
{
    if (!client)
        return AE_EPARAM;
    if (!client->capture_dest.ip)
        return AE_ESTATE;

    ae_status status = ae_ctl_add_net_destination(client->ctl, BA_NODE_TX, client->capture_dest);
    return status == AE_DUPLICATE ? AE_OK : status;
}

ba_status ba_stop_capture(ba_client *client)
{
    if (!client)
        return AE_EPARAM;
    if (!client->capture_dest.ip)
        return AE_OK;

    ae_status status = ae_ctl_remove_net_destination(client->ctl, BA_NODE_TX, client->capture_dest);
    return status == AE_ECONN ? AE_OK : status;
}

size_t ba_push(ba_client *client, const void *data, size_t frames)
{
    return client ? ae_push(client->audio, client->push_node, data, frames) : 0;
}

ba_status ba_play_file(ba_client *client, const char *path, int repeat, float gain)
{
    if (!client || !path || path[0] == '\0')
        return AE_EPARAM;
    return ae_ctl_play(client->ctl, BA_NODE_PLAYER, path, repeat, false, gain);
}

ba_status ba_stop_file(ba_client *client, const char *path)
{
    if (!client)
        return AE_EPARAM;
    return ae_ctl_stop_play(client->ctl, BA_NODE_PLAYER, path);
}

ba_status ba_set_mute(ba_client *client, ba_endpoint endpoint, bool muted)
{
    if (!client)
        return AE_EPARAM;

    switch (endpoint)
    {
    case BA_APE_IN:
        return ae_ctl_set_omute(client->ctl, BA_NODE_APE_IN, 0, muted);
    case BA_FSC_IN:
        return ae_ctl_set_omute(client->ctl, BA_NODE_FSC_IN, 0, muted);
    case BA_APE_OUT:
        return ae_ctl_set_imute(client->ctl, BA_NODE_APE_OUT, 0, muted);
    case BA_FSC_OUT:
        return ae_ctl_set_imute(client->ctl, BA_NODE_FSC_OUT, 0, muted);
    default:
        return AE_EPARAM;
    }
}

ba_status ba_set_capture_gain(ba_client *client, float gain)
{
    if (!client)
        return AE_EPARAM;
    return ae_ctl_set_gain(client->ctl, BA_NODE_TX_GAIN, gain);
}

ba_status ba_set_playback_gain(ba_client *client, float gain)
{
    if (!client)
        return AE_EPARAM;
    return ae_ctl_set_gain(client->ctl, BA_NODE_PLAYBACK_GAIN, gain);
}
