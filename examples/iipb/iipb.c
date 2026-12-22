#define _POSIX_C_SOURCE 200809L
#include "algorithm.h"
#include <pthread.h>
#include <signal.h>
#include <stdio.h>

#define USB_PCM "hw:Class,0"
#define VIRTUAL_PCM "hw:Default,0"
#define APE_PCM "hw:APE,0"
#define VIRTUAL_CHANNELS 4

/* Report the failing operation once. Callers only propagate its status. */
#define AE_CALL(call, report)                                            \
    do                                                                   \
    {                                                                    \
        status = (call);                                                 \
        if (status != AE_OK)                                             \
        {                                                                \
            if (report)                                                  \
                fprintf(stderr, "%s: %s\n", #call, ae_strerror(status)); \
            goto cleanup;                                                \
        }                                                                \
    } while (0)

#define AE_CHECK(call) AE_CALL(call, true)
#define AE_TRY(call) AE_CALL(call, false)

/* One input channel per output, numbered from 1. Zero leaves the output silent. */
static ae_status route(ae_center *audio, const char *name, ae_node from, ae_node to,
                       size_t outputs, const unsigned *channels)
{
    ae_node matrix;
    ae_spec spec;
    ae_status status;
    AE_CHECK(ae_output_spec(audio, from, &spec));
    {
        float weights[spec.channels * outputs];
        for (size_t row = 0; row < outputs; ++row)
            for (size_t col = 0; col < spec.channels; ++col)
                weights[row * spec.channels + col] = channels[row] == col + 1;

        const ae_map map = {spec.channels, outputs, weights};
        AE_CHECK(ae_create_matrix(audio, spec.rate, &map, 1.0f, &matrix));
    }
    AE_CHECK(ae_set_name(audio, matrix, name));
    AE_CHECK(ae_connect(audio, from, matrix));
    AE_CHECK(ae_connect(audio, matrix, to));

cleanup:
    return status;
}

static ae_status build_graph(ae_center *audio, struct algorithm *algo)
{
    ae_status status;
    ae_node usb, virtual_in, virtual_out, ape_out, inputs, dsp, playback, delay;
    const ae_dev_config mic = {
        .name = USB_PCM, .rate = SAMPLE_RATE_HZ, .channels = USB_CHANNELS,
        .flags = AE_RECOVERSOFT, .format = AE_S16LE
    };
    const ae_dev_config card = {
        .name = VIRTUAL_PCM, .rate = SAMPLE_RATE_HZ, .channels = VIRTUAL_CHANNELS,
        .flags = AE_RECOVERSOFT | AE_MEMCPY, .format = AE_S32LE
    };
    const ae_dev_config ape = {.name = APE_PCM, .flags = AE_RECOVERSOFT};
    AE_CHECK(ae_create_idev(audio, &mic, &usb));
    AE_CHECK(ae_create_idev(audio, &card, &virtual_in));
    AE_CHECK(ae_create_odev(audio, &card, &virtual_out));
    AE_CHECK(ae_create_odev(audio, &ape, &ape_out));

    /* Virtual capture 1-2 drives the speakers. Only 3-4 go to the DSP. */
    const unsigned speakers[] = {1, 2};
    AE_TRY(route(audio, "speakers", virtual_in, ape_out, 2, speakers));

    const unsigned microphones[DSP_INPUT_CHANNELS] = {1, 2, 3, 4, 5, 6, 0, 0};
    const unsigned reference[DSP_INPUT_CHANNELS]   = {0, 0, 0, 0, 0, 0, 3, 4};
    AE_CHECK(ae_create_mixer(audio, SAMPLE_RATE_HZ, DSP_INPUT_CHANNELS, 2, &inputs));
    AE_TRY(route(audio, "microphones", usb, ae_port(inputs, 0), DSP_INPUT_CHANNELS, microphones));
    AE_TRY(route(audio, "reference", virtual_in, ae_port(inputs, 1), DSP_INPUT_CHANNELS, reference));
    AE_CHECK(algorithm_create(audio, algo, &dsp));
    AE_CHECK(ae_connect(audio, inputs, dsp));

    /* Record both sides of the DSP. Only the output recording runs at 44.1 kHz. */
    ae_node input_wav, convert, output_wav;
    const ae_spec input_spec = {SAMPLE_RATE_HZ, DSP_INPUT_CHANNELS, AE_S16LE};
    const ae_spec output_spec = {44100, DSP_OUTPUT_CHANNELS, AE_S16LE};
    AE_CHECK(ae_create_owav(audio, "iipb_input.wav", input_spec, 0, &input_wav));
    AE_CHECK(ae_connect(audio, inputs, input_wav));
    AE_CHECK(ae_create_convert(audio, SAMPLE_RATE_HZ, output_spec.rate, output_spec.channels, &convert));
    AE_CHECK(ae_connect(audio, dsp, convert));
    AE_CHECK(ae_create_owav(audio, "iipb_output.wav", output_spec, 0, &output_wav));
    AE_CHECK(ae_connect(audio, convert, output_wav));

    /* Delay the USB bypass by one DSP period to match UserDSP on the other pair. */
    const unsigned mono[VIRTUAL_CHANNELS]   = {1, 1, 0, 0};
    const unsigned bypass[VIRTUAL_CHANNELS] = {0, 0, 5, 6};
    AE_CHECK(ae_create_mixer(audio, SAMPLE_RATE_HZ, VIRTUAL_CHANNELS, 2, &playback));
    AE_CHECK(ae_create_delay(audio, DSP_PERIOD_MS, &delay));
    AE_TRY(route(audio, "mono", dsp, ae_port(playback, 0), VIRTUAL_CHANNELS, mono));
    AE_TRY(route(audio, "bypass", usb, delay, VIRTUAL_CHANNELS, bypass));
    AE_CHECK(ae_connect(audio, delay, ae_port(playback, 1)));
    AE_CHECK(ae_connect(audio, playback, virtual_out));

    AE_CHECK(ae_set_name(audio, usb, "Class.in"));
    AE_CHECK(ae_set_name(audio, virtual_in, "Default.in"));
    AE_CHECK(ae_set_name(audio, virtual_out, "Default.out"));
    AE_CHECK(ae_set_name(audio, ape_out, "APE.out"));
    AE_CHECK(ae_set_name(audio, inputs, "inputs"));
    AE_CHECK(ae_set_name(audio, input_wav, "input.wav"));
    AE_CHECK(ae_set_name(audio, convert, "output.convert"));
    AE_CHECK(ae_set_name(audio, output_wav, "output.wav"));
    AE_CHECK(ae_set_name(audio, delay, "bypass.delay"));
    AE_CHECK(ae_set_name(audio, playback, "playback"));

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
    AE_CHECK(ae_create(NULL, 0, ENGINE_PERIOD_MS, &audio));
    AE_TRY(build_graph(audio, &algo));
    AE_CHECK(ae_start(audio));
    printf("IIPB running, DSP %s, control 127.0.0.1:%u\n", DSP_NAME, (unsigned)ae_diag_port(audio));
    if (sigwait(&signals, &received) != 0)
        status = AE_FAILED;

cleanup:
    ae_destroy(audio);
    algorithm_close(&algo);
    return status != AE_OK;
}
