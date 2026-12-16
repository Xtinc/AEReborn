#define _POSIX_C_SOURCE 200809L
#include "board_audio_sdk.h"
#include "aereborn.h"

#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(cond)                                                                  \
    do                                                                               \
    {                                                                                \
        if (!(cond))                                                                 \
        {                                                                            \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
            exit(1);                                                                 \
        }                                                                            \
    } while (0)

static void sleep_ms(long ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

/* Mock of examples/board_audio_service.c with identical node names & topology using ipush/opull. */
typedef struct mock_board
{
    ae_center *audio;
    uint16_t diag_port;
    uint16_t udp_port;
    ae_node ape_in;
    ae_node ape_out;
    ae_node fsc_in;
    ae_node fsc_out;
    ae_node tx;
    ae_node rx;
} mock_board;

static void mock_board_start(mock_board *b)
{
    memset(b, 0, sizeof(*b));
    CHECK(ae_create(0, 10, &b->audio) == AE_OK);
    b->diag_port = ae_diag_port(b->audio);
    CHECK(b->diag_port != 0);
    CHECK(ae_configure_network(b->audio, 0, "127.0.0.1", &b->udp_port) == AE_OK);
    CHECK(b->udp_port != 0);

    const ae_spec stereo_pcm = {48000, 2, AE_S16LE};
    const ae_spec mono_pcm = {48000, 1, AE_S16LE};
    const float mono_to_stereo_w[] = {1.0f, 1.0f};
    const ae_map mono_to_stereo = {1, 2, mono_to_stereo_w};
    const ae_map stereo = {2, 2, NULL};

    ae_node fsc_map = 0, capture = 0, tx_gain = 0, player = 0, playback = 0, playback_gain = 0;

    CHECK(ae_create_ipush(b->audio, stereo_pcm, &b->ape_in) == AE_OK);
    CHECK(ae_create_opull(b->audio, stereo_pcm, &b->ape_out) == AE_OK);
    CHECK(ae_create_ipush(b->audio, mono_pcm, &b->fsc_in) == AE_OK);
    CHECK(ae_create_matrix(b->audio, 48000, mono_to_stereo, 1.0f, &fsc_map) == AE_OK);
    CHECK(ae_create_opull(b->audio, stereo_pcm, &b->fsc_out) == AE_OK);

    CHECK(ae_create_mixer(b->audio, 48000, 2, 2, &capture) == AE_OK);
    CHECK(ae_create_matrix(b->audio, 48000, stereo, 0.5f, &tx_gain) == AE_OK);
    CHECK(ae_create_onet(b->audio, 66, 48000, 2, AE_PCM, &b->tx) == AE_OK);
    CHECK(ae_connect(b->audio, b->ape_in, capture) == AE_OK);
    CHECK(ae_connect(b->audio, b->fsc_in, fsc_map) == AE_OK);
    CHECK(ae_connect(b->audio, fsc_map, ae_port(capture, 1)) == AE_OK);
    CHECK(ae_connect(b->audio, capture, tx_gain) == AE_OK);
    CHECK(ae_connect(b->audio, tx_gain, b->tx) == AE_OK);

    CHECK(ae_create_inet(b->audio, 88, 48000, 2, &b->rx) == AE_OK);
    CHECK(ae_create_player(b->audio, 48000, 2, &player) == AE_OK);
    CHECK(ae_create_mixer(b->audio, 48000, 2, 2, &playback) == AE_OK);
    CHECK(ae_create_matrix(b->audio, 48000, stereo, 1.0f, &playback_gain) == AE_OK);
    CHECK(ae_connect(b->audio, b->rx, playback) == AE_OK);
    CHECK(ae_connect(b->audio, player, ae_port(playback, 1)) == AE_OK);
    CHECK(ae_connect(b->audio, playback, playback_gain) == AE_OK);
    CHECK(ae_connect(b->audio, playback_gain, b->ape_out) == AE_OK);
    CHECK(ae_connect(b->audio, playback_gain, b->fsc_out) == AE_OK);

    CHECK(ae_set_name(b->audio, b->ape_in, "APE.in") == AE_OK);
    CHECK(ae_set_name(b->audio, b->ape_out, "APE.out") == AE_OK);
    CHECK(ae_set_name(b->audio, b->fsc_in, "FSCBT1104QI.in") == AE_OK);
    CHECK(ae_set_name(b->audio, b->fsc_out, "FSCBT1104QI.out") == AE_OK);
    CHECK(ae_set_name(b->audio, player, "player") == AE_OK);
    CHECK(ae_set_name(b->audio, capture, "capture") == AE_OK);
    CHECK(ae_set_name(b->audio, tx_gain, "tx_gain") == AE_OK);
    CHECK(ae_set_name(b->audio, playback, "playback") == AE_OK);
    CHECK(ae_set_name(b->audio, playback_gain, "playback_gain") == AE_OK);
    CHECK(ae_set_name(b->audio, b->rx, "rx") == AE_OK);
    CHECK(ae_set_name(b->audio, b->tx, "tx") == AE_OK);

    CHECK(ae_start(b->audio) == AE_OK);
}

static void mock_board_stop(mock_board *b)
{
    ae_destroy(b->audio);
    b->audio = NULL;
}

static void fill_sine_s16(int16_t *buf, size_t frames, size_t channels, uint32_t rate,
                          double freq, double amp, double *phase)
{
    const double step = 2.0 * 3.14159265358979323846 * freq / (double)rate;
    for (size_t i = 0; i < frames; ++i)
    {
        const int16_t s = (int16_t)(amp * sin(*phase));
        for (size_t ch = 0; ch < channels; ++ch)
            buf[i * channels + ch] = s;
        *phase += step;
    }
}

static double peak_s16(const int16_t *buf, size_t samples)
{
    double peak = 0.0;
    for (size_t i = 0; i < samples; ++i)
    {
        const double v = fabs((double)buf[i]);
        if (v > peak)
            peak = v;
    }
    return peak;
}

typedef struct cb_state
{
    atomic_size_t frames;
    atomic_int peak;
    atomic_bool record_peak;
    atomic_uint rate;
    atomic_size_t channels;
    atomic_uint format;
} cb_state;

static void capture_cb(const void *input, size_t frames, ae_spec spec, void *user)
{
    cb_state *st = (cb_state *)user;
    atomic_store(&st->rate, spec.rate);
    atomic_store(&st->channels, spec.channels);
    atomic_store(&st->format, spec.format);
    atomic_fetch_add(&st->frames, frames);

    if (!atomic_load(&st->record_peak))
        return;

    const int16_t *samples = (const int16_t *)input;
    const int p = (int)peak_s16(samples, frames * spec.channels);
    int cur = atomic_load(&st->peak);
    while (p > cur && !atomic_compare_exchange_weak(&st->peak, &cur, p))
    {
    }
}

static double measure_capture_peak(mock_board *b, cb_state *cb, int blocks, bool feed_ape, bool feed_fsc)
{
    int16_t ape_buf[480 * 2];
    int16_t fsc_buf[480];
    double ape_phase = 0.0, fsc_phase = 0.0;

    atomic_store(&cb->record_peak, false);
    atomic_store(&cb->peak, 0);

    for (int i = 0; i < blocks; ++i)
    {
        if (i == blocks / 2)
        {
            atomic_store(&cb->peak, 0);
            atomic_store(&cb->record_peak, true);
        }
        if (feed_ape)
        {
            fill_sine_s16(ape_buf, 480, 2, 48000, 440.0, 16000.0, &ape_phase);
            (void)ae_push(b->audio, b->ape_in, ape_buf, 480);
        }
        if (feed_fsc)
        {
            fill_sine_s16(fsc_buf, 480, 1, 48000, 660.0, 16000.0, &fsc_phase);
            (void)ae_push(b->audio, b->fsc_in, fsc_buf, 480);
        }
        sleep_ms(10);
    }

    atomic_store(&cb->record_peak, false);
    return (double)atomic_load(&cb->peak);
}

static void measure_playback_peaks(mock_board *b, ba_client *client, int blocks, bool push_audio,
                                   uint32_t push_rate, size_t push_channels,
                                   double *ape_peak_out, double *fsc_peak_out)
{
    const size_t push_frames = push_rate / 100u; /* 10 ms */
    int16_t tx_buf[480 * 2];
    int16_t ape_buf[480 * 2];
    int16_t fsc_buf[480 * 2];
    double phase = 0.0;
    double ape_peak = 0.0, fsc_peak = 0.0;

    for (int i = 0; i < blocks; ++i)
    {
        if (push_audio)
        {
            fill_sine_s16(tx_buf, push_frames, push_channels, push_rate, 500.0, 16000.0, &phase);
            (void)ba_push(client, tx_buf, push_frames);
        }
        const size_t ape_got = ae_pull(b->audio, b->ape_out, ape_buf, 480);
        const size_t fsc_got = ae_pull(b->audio, b->fsc_out, fsc_buf, 480);
        if (i >= blocks / 2)
        {
            if (ape_got > 0)
            {
                const double p = peak_s16(ape_buf, ape_got * 2);
                if (p > ape_peak)
                    ape_peak = p;
            }
            if (fsc_got > 0)
            {
                const double p = peak_s16(fsc_buf, fsc_got * 2);
                if (p > fsc_peak)
                    fsc_peak = p;
            }
        }
        sleep_ms(10);
    }

    if (ape_peak_out)
        *ape_peak_out = ape_peak;
    if (fsc_peak_out)
        *fsc_peak_out = fsc_peak;
}

int main(int argc, char **argv)
{
    const char *wav_path = argc > 1 ? argv[1] : NULL;

    /* 1. Argument validation checks. */
    CHECK(ba_create(NULL, NULL) == AE_EPARAM);
    CHECK(!ba_connected(NULL));
    CHECK(ba_start_capture(NULL) == AE_EPARAM);
    CHECK(ba_stop_capture(NULL) == AE_EPARAM);
    CHECK(ba_push(NULL, NULL, 0) == 0);
    CHECK(ba_play_file(NULL, "a.wav", 0, 1.0f) == AE_EPARAM);
    CHECK(ba_stop_file(NULL, NULL) == AE_EPARAM);
    CHECK(ba_set_mute(NULL, BA_MUTE_CAPTURE, true) == AE_EPARAM);
    CHECK(ba_set_gain(NULL, BA_GAIN_CAPTURE, 1.0f) == AE_EPARAM);
    CHECK(ba_strerror(AE_OK) != NULL);

    mock_board board;
    mock_board_start(&board);

    /* 2. Push/control-only client (no on_capture callback). */
    ba_config push_only_cfg = {0};
    push_only_cfg.control_port = board.diag_port;
    push_only_cfg.service_udp_port = board.udp_port;

    ba_client *client = NULL;
    CHECK(ba_create(&push_only_cfg, &client) == AE_OK && client != NULL);
    CHECK(ba_connected(client));
    CHECK(ba_start_capture(client) == AE_ESTATE);
    double ape_peak = 0.0, fsc_peak = 0.0;
    measure_playback_peaks(&board, client, 45, true, 48000, 2, &ape_peak, &fsc_peak);
    CHECK(ape_peak > 8000.0 && fsc_peak > 8000.0);
    ba_destroy(client);
    client = NULL;

    /* 3. Full client with callback capture (default 48 kHz stereo S16LE). */
    cb_state cb = {0};
    ba_config cfg = {0};
    cfg.control_port = board.diag_port;
    cfg.service_udp_port = board.udp_port;
    cfg.on_capture = capture_cb;
    cfg.on_capture_user = &cb;

    CHECK(ba_create(&cfg, &client) == AE_OK && client != NULL);
    CHECK(ba_connected(client));
    CHECK(ba_set_mute(client, (ba_mute_target)99, true) == AE_EPARAM);
    CHECK(ba_set_gain(client, (ba_gain_target)99, 1.0f) == AE_EPARAM);
    CHECK(ba_play_file(client, NULL, 0, 1.0f) == AE_EPARAM);
    CHECK(ba_play_file(client, "", 0, 1.0f) == AE_EPARAM);

    /* Start capture (verify idempotency). */
    CHECK(ba_start_capture(client) == AE_OK);
    CHECK(ba_start_capture(client) == AE_OK);

    /* Capture audio arrives at default gain 0.5 (~8000 peak from 16000 input). */
    const double cap_half = measure_capture_peak(&board, &cb, 45, true, false);
    CHECK(atomic_load(&cb.rate) == 48000);
    CHECK(atomic_load(&cb.channels) == 2);
    CHECK(atomic_load(&cb.format) == AE_S16LE);
    CHECK(cap_half > 3000.0 && cap_half < 11000.0);

    /* Increase capture gain to 1.0 -> amplitude doubles. */
    CHECK(ba_set_gain(client, BA_GAIN_CAPTURE, 1.0f) == AE_OK);
    const double cap_unity = measure_capture_peak(&board, &cb, 35, true, false);
    CHECK(cap_unity > cap_half * 1.4);

    /* Mute capture -> silence; unmute -> audio returns. */
    CHECK(ba_set_mute(client, BA_MUTE_CAPTURE, true) == AE_OK);
    const double cap_muted = measure_capture_peak(&board, &cb, 35, true, false);
    CHECK(cap_muted < 50.0);
    CHECK(ba_set_mute(client, BA_MUTE_CAPTURE, false) == AE_OK);
    const double cap_restored = measure_capture_peak(&board, &cb, 35, true, false);
    CHECK(cap_restored > 8000.0);

    /* Per-device input mutes. */
    CHECK(ba_set_mute(client, BA_MUTE_APE_IN, true) == AE_OK);
    CHECK(measure_capture_peak(&board, &cb, 30, true, false) < 50.0);
    CHECK(measure_capture_peak(&board, &cb, 30, false, true) > 8000.0);
    CHECK(ba_set_mute(client, BA_MUTE_FSC_IN, true) == AE_OK);
    CHECK(measure_capture_peak(&board, &cb, 30, false, true) < 50.0);
    CHECK(ba_set_mute(client, BA_MUTE_APE_IN, false) == AE_OK);
    CHECK(ba_set_mute(client, BA_MUTE_FSC_IN, false) == AE_OK);

    /* Stop capture (verify idempotency). */
    CHECK(ba_stop_capture(client) == AE_OK);
    CHECK(ba_stop_capture(client) == AE_OK);
    CHECK(measure_capture_peak(&board, &cb, 30, true, false) < 50.0);

    /* 4. Push path controls: gain, playback mute, per-speaker mutes, net rx mute. */
    measure_playback_peaks(&board, client, 45, true, 48000, 2, &ape_peak, &fsc_peak);
    CHECK(ape_peak > 8000.0 && fsc_peak > 8000.0);

    CHECK(ba_set_gain(client, BA_GAIN_PLAYBACK, 0.25f) == AE_OK);
    double ape_low = 0.0, fsc_low = 0.0;
    measure_playback_peaks(&board, client, 35, true, 48000, 2, &ape_low, &fsc_low);
    CHECK(ape_low > 1500.0 && ape_low < ape_peak * 0.5);
    CHECK(fsc_low > 1500.0 && fsc_low < fsc_peak * 0.5);
    CHECK(ba_set_gain(client, BA_GAIN_PLAYBACK, 1.0f) == AE_OK);

    CHECK(ba_set_mute(client, BA_MUTE_PLAYBACK, true) == AE_OK);
    measure_playback_peaks(&board, client, 35, true, 48000, 2, &ape_peak, &fsc_peak);
    CHECK(ape_peak < 50.0 && fsc_peak < 50.0);
    CHECK(ba_set_mute(client, BA_MUTE_PLAYBACK, false) == AE_OK);

    CHECK(ba_set_mute(client, BA_MUTE_APE_OUT, true) == AE_OK);
    measure_playback_peaks(&board, client, 30, true, 48000, 2, &ape_peak, &fsc_peak);
    CHECK(ape_peak < 50.0 && fsc_peak > 8000.0);
    CHECK(ba_set_mute(client, BA_MUTE_APE_OUT, false) == AE_OK);

    CHECK(ba_set_mute(client, BA_MUTE_FSC_OUT, true) == AE_OK);
    measure_playback_peaks(&board, client, 30, true, 48000, 2, &ape_peak, &fsc_peak);
    CHECK(ape_peak > 8000.0 && fsc_peak < 50.0);
    CHECK(ba_set_mute(client, BA_MUTE_FSC_OUT, false) == AE_OK);

    CHECK(ba_set_mute(client, BA_MUTE_NET_RX, true) == AE_OK);
    measure_playback_peaks(&board, client, 30, true, 48000, 2, &ape_peak, &fsc_peak);
    CHECK(ape_peak < 50.0 && fsc_peak < 50.0);

    /* 5. Local WAV file playback on board (with BA_MUTE_NET_RX still muted). */
    if (wav_path && wav_path[0] != '\0')
    {
        CHECK(ba_play_file(client, wav_path, -1, 1.0f) == AE_OK);
        measure_playback_peaks(&board, client, 45, false, 48000, 2, &ape_peak, &fsc_peak);
        CHECK(ape_peak > 500.0 && fsc_peak > 500.0);

        CHECK(ba_set_mute(client, BA_MUTE_PLAYER, true) == AE_OK);
        measure_playback_peaks(&board, client, 30, false, 48000, 2, &ape_peak, &fsc_peak);
        CHECK(ape_peak < 50.0 && fsc_peak < 50.0);

        CHECK(ba_set_mute(client, BA_MUTE_PLAYER, false) == AE_OK);
        CHECK(ba_stop_file(client, NULL) == AE_OK);
        measure_playback_peaks(&board, client, 30, false, 48000, 2, &ape_peak, &fsc_peak);
        CHECK(ape_peak < 50.0 && fsc_peak < 50.0);
    }
    CHECK(ba_set_mute(client, BA_MUTE_NET_RX, false) == AE_OK);

    /* Verify ba_destroy() cleans up an active capture route. */
    CHECK(ba_start_capture(client) == AE_OK);
    ba_destroy(client);
    client = NULL;

    /* 6. Custom 16 kHz mono PCM format for both callback capture and push playback. */
    cb_state cb16 = {0};
    ba_config cfg16 = {0};
    cfg16.control_port = board.diag_port;
    cfg16.service_udp_port = board.udp_port;
    cfg16.capture_spec.rate = 16000;
    cfg16.capture_spec.channels = 1;
    cfg16.playback_spec.rate = 16000;
    cfg16.playback_spec.channels = 1;
    cfg16.on_capture = capture_cb;
    cfg16.on_capture_user = &cb16;

    CHECK(ba_create(&cfg16, &client) == AE_OK && client != NULL);
    CHECK(ba_start_capture(client) == AE_OK);
    CHECK(measure_capture_peak(&board, &cb16, 45, true, false) > 6000.0);
    CHECK(atomic_load(&cb16.frames) > 0);
    CHECK(atomic_load(&cb16.rate) == 16000);
    CHECK(atomic_load(&cb16.channels) == 1);
    CHECK(atomic_load(&cb16.format) == AE_S16LE);

    measure_playback_peaks(&board, client, 45, true, 16000, 1, &ape_peak, &fsc_peak);
    CHECK(ape_peak > 6000.0 && fsc_peak > 6000.0);

    ba_destroy(client);
    mock_board_stop(&board);

    /* 7. Creating client when service is offline returns error cleanly. */
    CHECK(ba_create(&cfg, &client) == AE_IOFAILED);

    puts("board_audio_sdk_test: ALL PASSED");
    return 0;
}
