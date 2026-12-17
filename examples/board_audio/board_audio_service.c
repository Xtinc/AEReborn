#define _POSIX_C_SOURCE 200809L
#include "board_audio_graph.h"
#include <pthread.h>
#include <signal.h>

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
    ae_node ape_in, ape_out, fsc_in, fsc_out;
    const float weights[] = {1, 1};
    const ae_map mono = {1, 2, weights};
    ae_dev_config dev = {0};
    dev.flags = AE_RECOVERSOFT;

    AE_CHECK(ae_create(argv[1], BA_DEFAULT_CONTROL_PORT, 0, &audio));
    AE_CHECK(ae_configure_network(audio, BA_DEFAULT_SERVICE_UDP_PORT, argv[1], NULL));
    dev.name = "hw:APE,0";
    AE_CHECK(ae_create_idev(audio, &dev, &ape_in));
    AE_CHECK(ae_create_odev(audio, &dev, &ape_out));
    dev.name = "hw:FSCBT1104QI,0";
    AE_CHECK(ae_create_odev(audio, &dev, &fsc_out));
    dev.primary_map = &mono;
    AE_CHECK(ae_create_idev(audio, &dev, &fsc_in));

    AE_TRY(start_board_graph(audio, ape_in, ape_out, fsc_in, fsc_out));
    printf("Board audio running, UDP %u, receive token %u, control %s:%u\n",
           BA_DEFAULT_SERVICE_UDP_PORT, BA_RX_TOKEN, argv[1], BA_DEFAULT_CONTROL_PORT);
    if (sigwait(&signals, &received) != 0)
        status = AE_FAILED;

cleanup:
    ae_destroy(audio);
    return status != AE_OK;
}
