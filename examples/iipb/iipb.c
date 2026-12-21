#define _POSIX_C_SOURCE 200809L
#include "algorithm.h"
#include <pthread.h>
#include <signal.h>
#include <stdio.h>

#define USB_PCM "hw:Class,0"
#define VIRTUAL_PCM "hw:Default,0"
#define APE_PCM "hw:APE,0"
#define VIRTUAL_FORMAT AE_S16LE

#define AE_CHECK(call)                                           \
    do                                                           \
    {                                                            \
        status = (call);                                         \
        if (status != AE_OK)                                     \
        {                                                        \
            fprintf(stderr, "%s: %s\n", #call, ae_strerror(status)); \
            goto cleanup;                                        \
        }                                                        \
    } while (0)

static ae_status build_graph(ae_center *audio, struct algorithm *algo)
{
    ae_status status;
    ae_node usb, virtual_in, virtual_out, ape_out, reference, inputs, dsp;

    /* Virtual playback carries all eight channels. Capture only the reference pair. */
    ae_dev_config card = {
        .name = VIRTUAL_PCM, .rate = RATE, .channels = CHANNELS,
        .flags = AE_RECOVERSOFT | AE_MEMCPY, .format = VIRTUAL_FORMAT
    };
    AE_CHECK(ae_create_odev(audio, &card, &virtual_out));

    float capture_weights[REF_CHANNELS * CHANNELS] = {0};
    float ref_weights[CHANNELS * REF_CHANNELS] = {0};
    for (size_t ch = 0; ch < REF_CHANNELS; ++ch)
    {
        capture_weights[ch * CHANNELS + USB_CHANNELS + ch] = 1;
        ref_weights[(USB_CHANNELS + ch) * REF_CHANNELS + ch] = 1;
    }
    const ae_map capture_map = {CHANNELS, REF_CHANNELS, capture_weights};
    card.channels = REF_CHANNELS;
    card.primary_map = &capture_map;
    AE_CHECK(ae_create_idev(audio, &card, &virtual_in));

    /* Play the reference on APE independently of the DSP. */
    const ae_dev_config ape = {.name = APE_PCM, .flags = AE_RECOVERSOFT};
    AE_CHECK(ae_create_odev(audio, &ape, &ape_out));
    AE_CHECK(ae_connect(audio, virtual_in, ape_out));

    /* Pack USB and reference into disjoint channels of one DSP input. */
    float usb_weights[CHANNELS * USB_CHANNELS] = {0};
    for (size_t ch = 0; ch < USB_CHANNELS; ++ch)
        usb_weights[ch * USB_CHANNELS + ch] = 1;
    const ae_map usb_map = {USB_CHANNELS, CHANNELS, usb_weights};
    const ae_dev_config mic = {
        .name = USB_PCM, .rate = RATE, .flags = AE_RECOVERSOFT,
        .primary_map = &usb_map, .format = AE_S16LE
    };
    AE_CHECK(ae_create_idev(audio, &mic, &usb));

    const ae_map ref_map = {REF_CHANNELS, CHANNELS, ref_weights};
    AE_CHECK(ae_create_matrix(audio, RATE, &ref_map, 1.0f, &reference));
    AE_CHECK(ae_connect(audio, virtual_in, reference));

    AE_CHECK(ae_create_mixer(audio, RATE, CHANNELS, 2, &inputs));
    AE_CHECK(algorithm_create(audio, algo, &dsp));
    AE_CHECK(ae_connect(audio, usb, ae_port(inputs, 0)));
    AE_CHECK(ae_connect(audio, reference, ae_port(inputs, 1)));
    AE_CHECK(ae_connect(audio, inputs, dsp));
    AE_CHECK(ae_connect(audio, dsp, virtual_out));

    AE_CHECK(ae_set_name(audio, usb, "Class.in"));
    AE_CHECK(ae_set_name(audio, virtual_in, "Default.in"));
    AE_CHECK(ae_set_name(audio, virtual_out, "Default.out"));
    AE_CHECK(ae_set_name(audio, ape_out, "APE.out"));
    AE_CHECK(ae_set_name(audio, reference, "reference"));
    AE_CHECK(ae_set_name(audio, inputs, "inputs"));

cleanup:
    return status;
}

int main(void)
{
    /* Block before starting workers so the main thread handles shutdown. */
    sigset_t signals;
    int received;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    if (pthread_sigmask(SIG_BLOCK, &signals, NULL) != 0)
        return 1;

    ae_center *audio = NULL;
    struct algorithm algo = {0};
    ae_status status;
    AE_CHECK(ae_create(NULL, 0, PERIOD_MS, &audio));
    status = build_graph(audio, &algo);
    if (status != AE_OK)
        goto cleanup;
    AE_CHECK(ae_start(audio));
    printf("IIPB running, DSP %s, control 127.0.0.1:%u\n", DSP_NAME, (unsigned)ae_diag_port(audio));
    if (sigwait(&signals, &received) != 0)
        status = AE_FAILED;

cleanup:
    ae_destroy(audio);
    algorithm_close(&algo);
    return status != AE_OK;
}
