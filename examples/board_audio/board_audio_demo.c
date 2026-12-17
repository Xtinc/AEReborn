#define _POSIX_C_SOURCE 200809L
#include "board_audio_sdk.h"

#include "../example.h"
#include "board_audio_samples.h"

static void on_audio(const void *data, size_t frames, ae_spec spec, void *user)
{
    (void)data;
    (void)spec;
    *(size_t *)user += frames;
}

int main(int argc, char **argv)
{
    if (argc > 4)
    {
        fprintf(stderr, "Usage: %s [<service_ipv4> <local_ipv4>] [board.wav]\n", argv[0]);
        return 1;
    }
    const char *wav_path = argc == 2 || argc == 4 ? argv[argc - 1] : NULL;
    ba_client *client = NULL;
    ae_status status = AE_OK;
    size_t captured_frames = 0;

    /* Zero-init selects defaults: 127.0.0.1:17900, UDP 19000, 48 kHz stereo S16LE. */
    ba_config cfg = {0};
    if (argc >= 3)
    {
        cfg.service_ip = argv[1];
        cfg.local_ip = argv[2];
    }
    cfg.on_capture = on_audio;
    cfg.on_capture_user = &captured_frames;

    AE_CHECK(ba_create(&cfg, &client));
    AE_CHECK(ba_set_capture_gain(client, 0.5f));
    AE_CHECK(ba_set_playback_gain(client, 0.8f));
    AE_CHECK(ba_set_mute(client, BA_APE_IN, false));
    AE_CHECK(ba_set_mute(client, BA_FSC_IN, false));
    AE_CHECK(ba_set_mute(client, BA_APE_OUT, false));
    AE_CHECK(ba_set_mute(client, BA_FSC_OUT, false));
    AE_CHECK(ba_start_capture(client));

    if (wav_path)
        AE_CHECK(ba_play_file(client, wav_path, 0, 1.0f));

    /* Push 1 second of 440 Hz stereo tone to board playback while callback receives capture. */
    int16_t tx_buf[480 * 2];
    double phase = 0.0;
    for (int block = 0; block < 100; ++block)
    {
        fill_sine_s16(tx_buf, 480, 2, 48000, 440.0, 6000.0, &phase);
        (void)ba_push(client, tx_buf, 480);
        sleep_ms(10);
    }

    if (wav_path)
        AE_CHECK(ba_stop_file(client, NULL));
    AE_CHECK(ba_stop_capture(client));

cleanup:
    ba_destroy(client);
    if (status == AE_OK)
        printf("Demo finished: received %zu frames via callback.\n", captured_frames);
    return status != AE_OK;
}
