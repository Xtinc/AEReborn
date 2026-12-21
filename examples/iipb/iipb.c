#define _POSIX_C_SOURCE 200809L
#include "algorithm.h"
#include <pthread.h>
#include <signal.h>
#include <stdio.h>

#define USB_PCM "hw:Class,0"
#define VIRTUAL_PCM "hw:Default,0"
#define APE_PCM "hw:APE,0"
#define VIRTUAL_FORMAT AE_S16LE

struct iipb
{
    ae_center *audio;
    ae_node virtual_out, ape_out;
    struct algorithm algo;
};

static void device_event(ae_node node, const char *name, bool online, ae_status error, void *user)
{
    const struct iipb *service = user;
    const bool playback = node == service->virtual_out || node == service->ape_out;
    const char *direction = playback ? "playback" : "capture";
    fprintf(stderr, "%s %s: %s\n", name, direction, online ? "online" : ae_strerror(error));
}

#define AE_CHECK(call)                                           \
    do                                                           \
    {                                                            \
        const ae_status result = (call);                         \
        if (result != AE_OK)                                     \
        {                                                        \
            fprintf(stderr, "%s: %s\n", #call, ae_strerror(result)); \
            return result;                                       \
        }                                                        \
    } while (0)

static ae_status start_iipb(struct iipb *service)
{
    AE_CHECK(ae_create(NULL, 0, PERIOD_MS, &service->audio));
    ae_center *audio = service->audio;
    ae_node usb, virtual_in, reference, inputs, dsp;

    /* Play the virtual capture directly on APE, independent of the algorithm. */
    const ae_dev_config card = {
        .name = VIRTUAL_PCM, .rate = RATE, .channels = VIRTUAL_CHANNELS,
        .flags = AE_RECOVERSOFT | AE_MEMCPY, .format = VIRTUAL_FORMAT
    };
    const ae_dev_config ape = {.name = APE_PCM, .flags = AE_RECOVERSOFT};
    AE_CHECK(ae_create_idev(audio, &card, &virtual_in));
    AE_CHECK(ae_create_odev(audio, &card, &service->virtual_out));
    AE_CHECK(ae_create_odev(audio, &ape, &service->ape_out));
    AE_CHECK(ae_connect(audio, virtual_in, service->ape_out));

    /* Pack USB and reference into disjoint channels of one DSP input. */
    float usb_weights[INPUT_CHANNELS * USB_CHANNELS] = {0};
    for (size_t ch = 0; ch < USB_CHANNELS; ++ch)
        usb_weights[ch * USB_CHANNELS + ch] = 1;
    const ae_map usb_map = {USB_CHANNELS, INPUT_CHANNELS, usb_weights};
    const ae_dev_config mic = {
        .name = USB_PCM, .rate = RATE, .flags = AE_RECOVERSOFT,
        .primary_map = &usb_map, .format = AE_S16LE
    };
    AE_CHECK(ae_create_idev(audio, &mic, &usb));

    float ref_weights[INPUT_CHANNELS * VIRTUAL_CHANNELS] = {0};
    for (size_t ch = 0; ch < VIRTUAL_CHANNELS; ++ch)
        ref_weights[(USB_CHANNELS + ch) * VIRTUAL_CHANNELS + ch] = 1;
    const ae_map ref_map = {VIRTUAL_CHANNELS, INPUT_CHANNELS, ref_weights};
    AE_CHECK(ae_create_matrix(audio, RATE, &ref_map, 1.0f, &reference));
    AE_CHECK(ae_connect(audio, virtual_in, reference));

    AE_CHECK(ae_create_mixer(audio, RATE, INPUT_CHANNELS, 2, &inputs));
    AE_CHECK(algorithm_create(audio, &service->algo, &dsp));
    AE_CHECK(ae_connect(audio, usb, ae_port(inputs, 0)));
    AE_CHECK(ae_connect(audio, reference, ae_port(inputs, 1)));
    AE_CHECK(ae_connect(audio, inputs, dsp));
    AE_CHECK(ae_connect(audio, dsp, service->virtual_out));

    AE_CHECK(ae_set_name(audio, usb, "Class.in"));
    AE_CHECK(ae_set_name(audio, virtual_in, "Default.in"));
    AE_CHECK(ae_set_name(audio, service->virtual_out, "Default.out"));
    AE_CHECK(ae_set_name(audio, service->ape_out, "APE.out"));
    AE_CHECK(ae_set_name(audio, reference, "reference"));
    AE_CHECK(ae_set_name(audio, inputs, "inputs"));
    AE_CHECK(ae_set_device_callback(audio, device_event, service));
    AE_CHECK(ae_start(audio));

    return AE_OK;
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

    struct iipb service = {0};
    int result = 1;
    if (start_iipb(&service) == AE_OK)
    {
        printf("IIPB running, DSP %s, control 127.0.0.1:%u\n", DSP_NAME, (unsigned)ae_diag_port(service.audio));
        result = sigwait(&signals, &received) != 0;
    }
    ae_destroy(service.audio);
    algorithm_close(&service.algo);
    return result;
}
