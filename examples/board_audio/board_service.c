#define _POSIX_C_SOURCE 200809L
#include "board_audio_graph.h"
#include "../example.h"
#include <pthread.h>
#include <signal.h>

static ae_status start_board_graph(ae_center *audio)
{
    ae_status status;
    ae_node ape_in, ape_out, fsc_in, fsc_out;
    const float weights[] = {1, 1};
    const ae_map mono = {1, 2, weights};
    ae_dev_config dev = {0};
    dev.flags = AE_RECOVERSOFT;

    dev.name = "hw:APE,0";
    AE_CHECK(ae_create_idev(audio, &dev, &ape_in));
    AE_CHECK(ae_create_odev(audio, &dev, &ape_out));
    dev.name = "hw:FSCBT1104QI,0";
    AE_CHECK(ae_create_odev(audio, &dev, &fsc_out));
    dev.primary_map = &mono;
    AE_CHECK(ae_create_idev(audio, &dev, &fsc_in));

    ae_node capture, gain, tx, rx, player, playback, playback_gain;
    /* Capture both cards, mix, adjust gain and transmit. */
    AE_CHECK(ae_create_mixer(audio, 0, 0, 0, &capture));
    AE_CHECK(ae_create_gain(audio, 0, 0, 0.5f, &gain));
    AE_CHECK(ae_create_onet(audio, BA_TX_TOKEN, 0, 0, AE_PCM, &tx));
    AE_CHECK(ae_connect(audio, ape_in, ae_port_auto(capture)));
    AE_CHECK(ae_connect(audio, fsc_in, ae_port_auto(capture)));
    AE_CHECK(ae_connect(audio, capture, gain));
    AE_CHECK(ae_connect(audio, gain, tx));

    /* Play the network stream and local WAV files on both cards. */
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

int main(int argc, char **argv)
{
    if (argc != 2)
    {
        fprintf(stderr, "Usage: %s <board_ipv4>\n", argv[0]);
        return 1;
    }

    /* Block before starting workers so the main thread handles shutdown. */
    sigset_t signals;
    int received;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    if (pthread_sigmask(SIG_BLOCK, &signals, NULL) != 0)
        return 1;

    ae_center *audio = NULL;
    ae_status status;
    AE_CHECK(ae_create(argv[1], BA_DEFAULT_CONTROL_PORT, 0, &audio));
    AE_CHECK(ae_configure_network(audio, argv[1], BA_DEFAULT_SERVICE_UDP_PORT, NULL));
    AE_TRY(start_board_graph(audio));
    printf("Board audio running, UDP %u, receive token %u, control %s:%u\n",
           BA_DEFAULT_SERVICE_UDP_PORT, BA_RX_TOKEN, argv[1], BA_DEFAULT_CONTROL_PORT);
    if (sigwait(&signals, &received) != 0)
        status = AE_FAILED;

cleanup:
    ae_destroy(audio);
    return status != AE_OK;
}
