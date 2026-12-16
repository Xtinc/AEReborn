#include "intercom.h"

int main(int argc, char **argv)
{
    const int local = argc == 3 ? parse_port(argv[2]) : -1;
    if (local < 0)
    {
        fprintf(stderr, "Usage: %s <local_ip> <local_port>\n", argv[0]);
        return 1;
    }

    ae_center *audio = NULL;
    ae_status status;
    ae_node rx, speaker;
    uint16_t port = (uint16_t)local;
    AE_CHECK(open_intercom(&audio, argv[1], &port));
    AE_CHECK(ae_create_inet(audio, 88, 0, 0, &rx));
    AE_CHECK(ae_create_odev(audio, NULL, &speaker));
    AE_CHECK(ae_connect(audio, rx, speaker));
    AE_CHECK(ae_start(audio));
    printf("Listening on %s:%u (token=88). Press Enter to stop.\n", argv[1], (unsigned)port);
    getchar();

cleanup:
    ae_destroy(audio);
    return status != AE_OK;
}
