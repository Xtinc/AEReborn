#include "intercom.h"

int main(int argc, char **argv)
{
    const int local = argc == 6 ? parse_port(argv[2]) : -1;
    const int dest = argc == 6 ? parse_port(argv[4]) : -1;
    if (local < 0 || dest <= 0)
    {
        fprintf(stderr, "Usage: %s <local_ip> <local_port> <dest_ip> <dest_port> <wav_path>\n", argv[0]);
        return 1;
    }

    ae_center *audio = NULL;
    ae_status status;
    ae_node wav, tx;
    ae_spec spec;
    uint16_t port = (uint16_t)local;
    AE_CHECK(open_intercom(&audio, argv[1], &port));
    AE_CHECK(ae_create_iwav(audio, argv[5], -1, &wav));
    AE_CHECK(ae_output_spec(audio, wav, &spec));
    ae_node source = wav;
    if (spec.rate != 48000)
    {
        AE_CHECK(ae_create_convert(audio, spec.rate, 48000, spec.channels, &source));
        AE_CHECK(ae_connect(audio, wav, source));
    }
    const ae_status opus = ae_create_onet(audio, 66, 0, spec.channels, AE_OPUS, &tx);
    if (opus == AE_INVFMT)
        AE_CHECK(ae_create_onet(audio, 66, 0, spec.channels, AE_PCM, &tx));
    else
        AE_CHECK(opus);
    const ae_net_destination target = {argv[3], (uint16_t)dest, 88};
    AE_CHECK(ae_add_net_destination(audio, tx, target));
    AE_CHECK(ae_connect(audio, source, tx));
    AE_CHECK(ae_start(audio));
    printf("Sending %s to %s:%d (token=88). Press Enter to stop.\n", argv[5], argv[3], dest);
    getchar();

cleanup:
    ae_destroy(audio);
    return status != AE_OK;
}
