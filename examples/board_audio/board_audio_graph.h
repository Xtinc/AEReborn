#ifndef BOARD_AUDIO_GRAPH_H
#define BOARD_AUDIO_GRAPH_H

#include "board_audio_sdk.h"
#include "../example.h"

#define BA_LOOPBACK_IP "127.0.0.1"
#define BA_TX_TOKEN 66u
#define BA_RX_TOKEN 88u
#define BA_NODE_TX "tx"
#define BA_NODE_RX "rx"
#define BA_NODE_PLAYER "player"
#define BA_NODE_TX_GAIN "tx_gain"
#define BA_NODE_PLAYBACK_GAIN "playback_gain"
#define BA_NODE_APE_IN "APE.in"
#define BA_NODE_APE_OUT "APE.out"
#define BA_NODE_FSC_IN "FSCBT1104QI.in"
#define BA_NODE_FSC_OUT "FSCBT1104QI.out"

/* Real devices and the loopback test use the same stereo graph and control names. */
static inline ae_status start_board_graph(ae_center *audio, ae_node ape_in, ae_node ape_out,
                                         ae_node fsc_in, ae_node fsc_out)
{
    ae_status status;
    ae_node capture, gain, tx, rx, player, playback, playback_gain;
    AE_CHECK(ae_create_mixer(audio, 0, 0, 0, &capture));
    AE_CHECK(ae_create_gain(audio, 0, 0, 0.5f, &gain));
    AE_CHECK(ae_create_onet(audio, BA_TX_TOKEN, 0, 0, AE_PCM, &tx));
    AE_CHECK(ae_connect(audio, ape_in, ae_port_auto(capture)));
    AE_CHECK(ae_connect(audio, fsc_in, ae_port_auto(capture)));
    AE_CHECK(ae_connect(audio, capture, gain));
    AE_CHECK(ae_connect(audio, gain, tx));

    AE_CHECK(ae_create_inet(audio, BA_RX_TOKEN, 0, 0, &rx));
    AE_CHECK(ae_create_player(audio, 0, 0, &player));
    AE_CHECK(ae_create_mixer(audio, 0, 0, 0, &playback));
    AE_CHECK(ae_create_gain(audio, 0, 0, 1.0f, &playback_gain));
    AE_CHECK(ae_connect(audio, rx, ae_port_auto(playback)));
    AE_CHECK(ae_connect(audio, player, ae_port_auto(playback)));
    AE_CHECK(ae_connect(audio, playback, playback_gain));
    AE_CHECK(ae_connect(audio, playback_gain, ape_out));
    AE_CHECK(ae_connect(audio, playback_gain, fsc_out));

    AE_CHECK(ae_set_name(audio, ape_in, BA_NODE_APE_IN));
    AE_CHECK(ae_set_name(audio, ape_out, BA_NODE_APE_OUT));
    AE_CHECK(ae_set_name(audio, fsc_in, BA_NODE_FSC_IN));
    AE_CHECK(ae_set_name(audio, fsc_out, BA_NODE_FSC_OUT));
    AE_CHECK(ae_set_name(audio, player, BA_NODE_PLAYER));
    AE_CHECK(ae_set_name(audio, capture, "capture"));
    AE_CHECK(ae_set_name(audio, gain, BA_NODE_TX_GAIN));
    AE_CHECK(ae_set_name(audio, playback, "playback"));
    AE_CHECK(ae_set_name(audio, playback_gain, BA_NODE_PLAYBACK_GAIN));
    AE_CHECK(ae_set_name(audio, rx, BA_NODE_RX));
    AE_CHECK(ae_set_name(audio, tx, BA_NODE_TX));
    AE_CHECK(ae_start(audio));

cleanup:
    return status;
}

#endif
