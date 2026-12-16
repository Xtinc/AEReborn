#define _POSIX_C_SOURCE 200809L
#include "board_audio_sdk.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define CHECK(call)                                                  \
    do                                                               \
    {                                                                \
        status = (call);                                             \
        if (status != AE_OK)                                         \
        {                                                            \
            fprintf(stderr, "%s: %s\n", #call, ba_strerror(status)); \
            goto cleanup;                                            \
        }                                                            \
    } while (0)

static void sleep_ms(long ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static void on_audio(const void *data, size_t frames, ae_spec spec, void *user)
{
    (void)data;
    (void)spec;
    atomic_size_t *total_frames = (atomic_size_t *)user;
    atomic_fetch_add(total_frames, frames);
}

int main(int argc, char **argv)
{
    const char *wav_path = argc > 1 ? argv[1] : NULL;
    ba_client *client = NULL;
    ae_status status = AE_OK;
    atomic_size_t captured_frames = 0;

    /* Zero-init selects defaults: 127.0.0.1:17900, UDP 19000, 48 kHz stereo S16LE. */
    ba_config cfg = {0};
    cfg.on_capture = on_audio;
    cfg.on_capture_user = &captured_frames;

    CHECK(ba_create(&cfg, &client));
    CHECK(ba_set_gain(client, BA_GAIN_CAPTURE, 0.5f));
    CHECK(ba_set_gain(client, BA_GAIN_PLAYBACK, 0.8f));
    CHECK(ba_start_capture(client));

    if (wav_path)
        CHECK(ba_play_file(client, wav_path, 0, 1.0f));

    /* Push 1 second of 440 Hz stereo tone to board playback while callback receives capture. */
    int16_t tx_buf[480 * 2];
    double phase = 0.0;
    const double phase_step = 2.0 * 3.14159265358979323846 * 440.0 / 48000.0;

    for (int block = 0; block < 100; ++block)
    {
        for (size_t i = 0; i < 480; ++i)
        {
            const int16_t sample = (int16_t)(6000.0 * sin(phase));
            tx_buf[i * 2] = sample;
            tx_buf[i * 2 + 1] = sample;
            phase += phase_step;
        }
        (void)ba_push(client, tx_buf, 480);
        sleep_ms(10);
    }

    printf("Demo finished: received %zu frames via callback.\n", atomic_load(&captured_frames));
    CHECK(ba_set_mute(client, BA_MUTE_CAPTURE, false));
    if (wav_path)
        CHECK(ba_stop_file(client, NULL));
    CHECK(ba_stop_capture(client));

cleanup:
    ba_destroy(client);
    return status != AE_OK;
}
