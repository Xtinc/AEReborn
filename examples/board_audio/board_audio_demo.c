#define _POSIX_C_SOURCE 200809L
#include "board_audio_sdk.h"

#include <math.h>
#include <stdio.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

static void sleep_ms(int ms)
{
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec delay = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&delay, NULL);
#endif
}

/* Default PCM: 48 kHz, stereo, interleaved S16LE. */
static FILE *capture;

static void on_audio(const void *data, size_t frames, ba_spec spec, void *user)
{
    (void)user;
    fwrite(data, sizeof(int16_t) * spec.channels, frames, capture);
}

/* At 48 kHz, this 10 ms stereo block contains exactly five cycles. */
static bool send_tone(ba_client *client)
{
    int16_t pcm[480 * 2];
    for (int i = 0; i < 480; ++i)
        pcm[2 * i] = pcm[2 * i + 1] = (int16_t)(6000 * sin(2 * 3.141592653589793 * i / 96));

    for (int block = 0; block < 100; ++block)
    {
        if (ba_push(client, pcm, 480) != 480)
            return false;
        sleep_ms(10);
    }
    return true;
}

#define CHECK(call)                                                 \
    do                                                              \
    {                                                               \
        ba_status status = (call);                                  \
        if (status != BA_OK)                                        \
        {                                                           \
            fprintf(stderr, "%s: %s\n", #call, ba_strerror(status)); \
            goto cleanup;                                           \
        }                                                           \
    } while (0)

int main(int argc, char **argv)
{
    if (argc != 4)
    {
        fprintf(stderr, "Usage: %s <board_ipv4> <client_ipv4> <board.wav>\n", argv[0]);
        return 1;
    }

    const char *wav = argv[3];
    capture = fopen("capture.pcm", "wb");
    if (!capture)
    {
        perror("capture.pcm");
        return 1;
    }

    ba_config config = {0};
    config.service_ip = argv[1];
    config.local_ip = argv[2];
    config.on_capture = on_audio;

    ba_client *client = NULL;
    bool playing = false;
    int result = 1;

    CHECK(ba_create(&config, &client));
    if (!ba_connected(client))
    {
        fprintf(stderr, "Board disconnected\n");
        goto cleanup;
    }

    puts("1. Record to capture.pcm and lower capture/playback gains");
    CHECK(ba_start_capture(client));
    CHECK(ba_set_capture_gain(client, 0.25f));
    CHECK(ba_set_playback_gain(client, 0.5f));

    puts("2. Send one second of 500 Hz stereo PCM");
    if (!send_tone(client))
    {
        fprintf(stderr, "Incomplete PCM write\n");
        goto cleanup;
    }

    puts("3. Loop the WAV on the board");
    CHECK(ba_play_file(client, wav, -1, 1.0f));
    playing = true;
    sleep_ms(1000);

    puts("4. Mute and unmute each endpoint in turn");
    const char *names[] = {"APE input", "FSC input", "APE output", "FSC output"};
    for (int i = BA_APE_IN; i <= BA_FSC_OUT; ++i)
    {
        ba_endpoint endpoint = (ba_endpoint)i;
        printf("   %s muted for 500 ms\n", names[i]);
        CHECK(ba_set_mute(client, endpoint, true));
        sleep_ms(500);
        CHECK(ba_set_mute(client, endpoint, false));
        sleep_ms(500);
    }

    puts("5. Stop the WAV and capture");
    CHECK(ba_stop_file(client, wav));
    playing = false;
    CHECK(ba_stop_capture(client));
    result = 0;

cleanup:
    if (playing && ba_stop_file(client, wav) != BA_OK)
        result = 1;
    if (client)
    {
        /* Restore the board's startup gains, including on failure. */
        if (ba_set_capture_gain(client, 0.5f) != BA_OK)
            result = 1;
        if (ba_set_playback_gain(client, 1.0f) != BA_OK)
            result = 1;
    }
    /* Wait for the last callback before closing the file. */
    ba_destroy(client);
    int write_error = ferror(capture);
    if (fclose(capture) != 0 || write_error)
    {
        fprintf(stderr, "Failed to write capture.pcm\n");
        return 1;
    }
    return result;
}
