#define _POSIX_C_SOURCE 200809L
#include "aereborn.h"
#include <pthread.h>
#include <signal.h>
#include <stdio.h>

#define CHECK(call)                                                  \
    do                                                               \
    {                                                                \
        status = (call);                                             \
        if (status != AE_OK)                                         \
        {                                                            \
            fprintf(stderr, "%s: %s\n", #call, ae_strerror(status)); \
            goto cleanup;                                            \
        }                                                            \
    } while (0)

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
    ae_node ape_in, ape_out, fsc_in, fsc_out, capture, gain, tx, rx, player, playback, playback_gain;
    const float weights[] = {1, 1};
    const ae_map mono = {1, 2, weights}, stereo = {2, 2, NULL};
    ae_dev_config dev = {0};
    dev.flags = AE_RECOVERSOFT;

    CHECK(ae_create(17900, 10, &audio));
    if (!ae_diag_port(audio))
    {
        fprintf(stderr, "Control port unavailable\n");
        status = AE_IOFAILED;
        goto cleanup;
    }
    CHECK(ae_configure_network(audio, 19000, argv[1], NULL));
    dev.name = "hw:APE,0";
    CHECK(ae_create_idev(audio, &dev, &ape_in));
    CHECK(ae_create_odev(audio, &dev, &ape_out));
    dev.name = "hw:FSCBT1104QI,0";
    CHECK(ae_create_odev(audio, &dev, &fsc_out));
    dev.primary_map = &mono;
    CHECK(ae_create_idev(audio, &dev, &fsc_in));

    CHECK(ae_create_mixer(audio, 48000, 2, 2, &capture));
    CHECK(ae_create_matrix(audio, 48000, stereo, 0.5f, &gain));
    CHECK(ae_create_onet(audio, 66, 48000, 2, AE_PCM, &tx));
    CHECK(ae_connect(audio, ape_in, capture));
    CHECK(ae_connect(audio, fsc_in, ae_port(capture, 1)));
    CHECK(ae_connect(audio, capture, gain));
    CHECK(ae_connect(audio, gain, tx));

    CHECK(ae_create_inet(audio, 88, 48000, 2, &rx));
    CHECK(ae_create_player(audio, 48000, 2, &player));
    CHECK(ae_create_mixer(audio, 48000, 2, 2, &playback));
    CHECK(ae_create_matrix(audio, 48000, stereo, 1.0f, &playback_gain));
    CHECK(ae_connect(audio, rx, playback));
    CHECK(ae_connect(audio, player, ae_port(playback, 1)));
    CHECK(ae_connect(audio, playback, playback_gain));
    CHECK(ae_connect(audio, playback_gain, ape_out));
    CHECK(ae_connect(audio, playback_gain, fsc_out));

    CHECK(ae_set_name(audio, ape_in, "APE.in"));
    CHECK(ae_set_name(audio, ape_out, "APE.out"));
    CHECK(ae_set_name(audio, fsc_in, "FSCBT1104QI.in"));
    CHECK(ae_set_name(audio, fsc_out, "FSCBT1104QI.out"));
    CHECK(ae_set_name(audio, player, "player"));
    CHECK(ae_set_name(audio, capture, "capture"));
    CHECK(ae_set_name(audio, gain, "tx_gain"));
    CHECK(ae_set_name(audio, playback, "playback"));
    CHECK(ae_set_name(audio, playback_gain, "playback_gain"));
    CHECK(ae_set_name(audio, rx, "rx"));
    CHECK(ae_set_name(audio, tx, "tx"));
    CHECK(ae_start(audio));
    puts("Board audio running, UDP 19000, receive token 88, control 127.0.0.1:17900");
    if (sigwait(&signals, &received) != 0)
        status = AE_FAILED;

cleanup:
    ae_destroy(audio);
    return status != AE_OK;
}
