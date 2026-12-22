#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "aereborn.h"
#ifdef AEREBORN_CTL_H
#error The engine header must not depend on the control client.
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); exit(1); \
} } while (0)

static void wait_ms(unsigned ms)
{
#ifdef _WIN32
    Sleep(ms);
#else
    const struct timespec duration = {0, (long)ms * 1000000};
    nanosleep(&duration, NULL);
#endif
}

static const ae_spec mono = {48000, 1, AE_S16LE};
static const ae_spec stereo = {48000, 2, AE_S16LE};

static void defaults_and_auto_ports(void)
{
    ae_center *audio;
    ae_node source, mixer, matrix, gain, sink, wav, nlms;
    ae_spec spec = {0};
    CHECK(ae_create(NULL, 0, 0, &audio) == AE_OK && ae_diag_port(audio));
    CHECK(ae_create_ipush(audio, spec, &source) == AE_OK);
    CHECK(ae_create_opull(audio, spec, &sink) == AE_OK);
    const char *path = "aereborn-c-api-defaults.wav";
    FILE *file = fopen(path, "wbx");
    CHECK(file && fclose(file) == 0);
    CHECK(ae_create_owav(audio, path, spec, 0, &wav) == AE_OK);
    CHECK(ae_create_mixer(audio, 0, 0, 0, &mixer) == AE_OK);
    CHECK(ae_create_matrix(audio, 0, NULL, 1, &matrix) == AE_OK);
    CHECK(ae_create_gain(audio, 0, 0, 0.5f, &gain) == AE_OK);
    CHECK(ae_create_nlms(audio, 0, 0, 0, &nlms) == AE_OK);
    CHECK(ae_output_spec(audio, source, &spec) == AE_OK);
    CHECK(spec.rate == 48000 && spec.channels == 2 && spec.format == AE_F32P);
    ae_node partial;
    CHECK(ae_create_ipush(audio, (ae_spec){0, 1, 0}, &partial) == AE_OK);
    CHECK(ae_output_spec(audio, partial, &spec) == AE_OK);
    CHECK(spec.rate == 48000 && spec.channels == 1 && spec.format == AE_F32P);
    CHECK(ae_create_ipush(audio, (ae_spec){16000, 0, AE_F32LE}, &partial) == AE_OK);
    CHECK(ae_output_spec(audio, partial, &spec) == AE_OK);
    CHECK(spec.rate == 16000 && spec.channels == 2 && spec.format == AE_F32P);
    CHECK(ae_port_auto(0) == 0);
    CHECK(ae_port_auto(ae_port(mixer, 3)) == ae_port_auto(mixer));
    CHECK(ae_port(mixer, AE_PORT_AUTO) == (mixer | 0xFFFFULL));
    CHECK(ae_connect(audio, source, ae_port(mixer, AE_PORT_AUTO)) == AE_EPORT);
    CHECK(ae_connect(audio, source, ae_port_auto(source)) == AE_EPORT);
    CHECK(ae_connect(audio, ae_port_auto(source), mixer) == AE_EPORT);
    for (size_t i = 0; i < 8; ++i)
    {
        CHECK(ae_connect(audio, source, ae_port_auto(mixer)) == AE_OK);
        CHECK(ae_connect(audio, source, ae_port(mixer, i)) == AE_DUPLICATE);
    }
    CHECK(ae_connect(audio, source, ae_port_auto(mixer)) == AE_INPUTBUSY);
    CHECK(ae_disconnect(audio, ae_port(mixer, 3)) == AE_OK);
    CHECK(ae_connect(audio, source, ae_port_auto(mixer)) == AE_OK);
    CHECK(ae_connect(audio, source, ae_port(mixer, 3)) == AE_DUPLICATE);
    CHECK(ae_connect(audio, mixer, matrix) == AE_OK);
    CHECK(ae_connect(audio, matrix, gain) == AE_OK);
    CHECK(ae_set_gain(audio, gain, 1) == AE_OK);
    CHECK(ae_connect(audio, gain, sink) == AE_OK);
    CHECK(ae_connect(audio, gain, wav) == AE_OK);
    CHECK(ae_connect(audio, gain, nlms) == AE_OK);
    ae_destroy(audio);
    CHECK(remove(path) == 0);
}

static void graph_test(void)
{
    ae_center *audio = NULL;
    ae_node source, mixer, matrix, delay, sink, other = 0;
    ae_spec spec;
    float weights[] = {0.0f, 1.0f};
    const ae_map right = {2, 1, weights};
    unsigned char input[1920 * 4] = {0};
    unsigned char output[480 * 2];
    bool heard = false;

    CHECK(ae_create(NULL, 0, 3, &audio) == AE_EPARAM && !audio);
    CHECK(ae_create(NULL, 0, 0, NULL) == AE_EPARAM);
    CHECK(ae_diag_port(NULL) == 0);
    CHECK(ae_start(NULL) == AE_EPARAM);
    CHECK(strcmp(ae_strerror(AE_EPARAM), "Invalid argument") == 0);
    CHECK(ae_create(NULL, 0, 0, &audio) == AE_OK);
    CHECK(ae_create_ipush(audio, stereo, &source) == AE_OK);
    CHECK(ae_create_mixer(audio, 48000, 2, 2, &mixer) == AE_OK);
    CHECK(ae_create_matrix(audio, 0, &right, 1.0f, &matrix) == AE_OK);
    weights[1] = 0.0f; /* The matrix must own its weights. */
    CHECK(ae_create_opull(audio, mono, &sink) == AE_OK);
    CHECK(ae_create_opull(audio, mono, NULL) == AE_EPARAM);
    CHECK(ae_create_ipush(audio, (ae_spec){48000, 2, UINT32_MAX}, &other) == AE_EPARAM && !other);
    CHECK(ae_create_delay(audio, 10, &delay) == AE_OK);
    CHECK(ae_create_delay(audio, UINT32_MAX, &other) == AE_OK);
    CHECK(ae_connect(audio, delay, other) == AE_ESTATE);
    CHECK(ae_connect(audio, source, other) == AE_TOOLARGE);
    CHECK(ae_output_spec(audio, other, &spec) == AE_ESTATE);
    CHECK(ae_remove(audio, other) == AE_OK);
    CHECK(ae_create_convert(audio, 48000, 44100, 1, &other) == AE_OK);
    CHECK(ae_output_spec(audio, other, &spec) == AE_OK && spec.rate == 44100);
    CHECK(ae_output_spec(audio, delay, &spec) == AE_ESTATE);
    CHECK(ae_connect(audio, other, delay) == AE_OK);
    CHECK(ae_output_spec(audio, delay, &spec) == AE_OK && spec.rate == 44100 &&
          spec.channels == 1 && spec.format == AE_F32P);
    CHECK(ae_connect(audio, delay, sink) == AE_INVFMT);
    CHECK(ae_remove(audio, delay) == AE_OK);
    CHECK(ae_remove(audio, other) == AE_OK);
    CHECK(ae_output_spec(audio, other, &spec) == AE_ENODE && spec.rate == 44100);
    CHECK(ae_output_spec(audio, matrix, &spec) == AE_OK);
    CHECK(spec.rate == 48000 && spec.channels == 1 && spec.format == AE_F32P);
    CHECK(ae_port(0, 1) == 0 && ae_port(ae_port(mixer, 1), 0) == mixer);
    CHECK(ae_connect(audio, source, sink) == AE_INVFMT);
    CHECK(ae_connect(audio, source, ae_port(mixer, SIZE_MAX)) == AE_EPORT);
    CHECK(ae_connect(audio, source, ae_port(mixer, 1)) == AE_OK);
    CHECK(ae_connect(audio, mixer, matrix) == AE_OK);
    CHECK(ae_create_delay(audio, 10, &delay) == AE_OK);
    CHECK(ae_connect(audio, delay, sink) == AE_OK);
    CHECK(ae_connect(audio, source, delay) == AE_INVFMT);
    CHECK(ae_connect(audio, matrix, delay) == AE_OK);
    CHECK(ae_set_imute(audio, ae_port(mixer, 2), true) == AE_EPORT);
    CHECK(ae_set_omute(audio, sink, true) == AE_EPORT);
    CHECK(ae_set_imute(audio, source, true) == AE_EPORT);
    CHECK(ae_set_gain(audio, mixer, 1.0f) == AE_ETYPE);
    CHECK(ae_set_high_priority(audio, ae_port(mixer, 1), true) == AE_OK);
    CHECK(ae_set_imute(audio, mixer, true) == AE_OK);
    CHECK(ae_set_omute(audio, source, true) == AE_OK);
    CHECK(ae_set_omute(audio, source, false) == AE_OK);
    CHECK(ae_push(audio, source, input, 1) == 0);
    CHECK(ae_start(audio) == AE_OK);
    CHECK(ae_set_gain(audio, matrix, 1.0f) == AE_OK);
    for (size_t i = 3; i < sizeof input; i += 4)
        input[i] = 32;
    for (int i = 0; i < 200 && !heard; ++i)
    {
        CHECK(ae_push(audio, source, input, 1920) <= 1920);
        wait_ms(5);
        const size_t frames = ae_pull(audio, sink, output, 480);
        CHECK(frames <= 480);
        for (size_t j = 0; j < frames; ++j)
            if (output[2 * j] == 0 && output[2 * j + 1] == 32)
                heard = true;
    }
    CHECK(heard);
    CHECK(ae_set_paused(audio, source, true) == AE_OK);
    CHECK(ae_commit(audio) == AE_OK);
    CHECK(ae_push(audio, source, input, 1) == 0);
    CHECK(ae_disconnect(audio, sink) == AE_OK);
    ae_stop(audio);
    CHECK(ae_pull(audio, sink, output, 1) == 0);
    ae_destroy(audio);
    ae_destroy(NULL);
}

static void supply(void *data, size_t frames, ae_spec spec, void *user)
{
    CHECK(spec.rate == 48000 && spec.channels == 1 && spec.format == AE_S16LE && frames == 240);
    memset(data, 10, frames * 2);
    ++*(unsigned *)user;
}

static void consume(const void *data, size_t frames, ae_spec spec, void *user)
{
    CHECK(spec.rate == 48000 && spec.channels == 1 && spec.format == AE_S16LE && frames <= 480);
    if (memchr(data, 10, frames * 2))
        ++*(unsigned *)user;
}

static void callback_test(void)
{
    ae_center *audio;
    ae_node input, output;
    unsigned read = 0, written = 0;
    CHECK(ae_create(NULL, 0, 10, &audio) == AE_OK);
    CHECK(ae_create_icallback(audio, mono, NULL, NULL, 0, &input) == AE_EPARAM);
    CHECK(ae_create_icallback(audio, (ae_spec){0, 1, 0}, supply, &read, 240, &input) == AE_OK);
    CHECK(ae_create_ocallback(audio, (ae_spec){0, 1, 0}, consume, &written, 0, &output) == AE_OK);
    CHECK(ae_connect(audio, input, output) == AE_OK);
    CHECK(ae_start(audio) == AE_OK);
    wait_ms(200);
    ae_stop(audio);
    CHECK(read && written);
    CHECK(ae_remove(audio, input) == AE_OK);
    CHECK(ae_commit(audio) == AE_OK);
    ae_destroy(audio);
}

static void file_test(const char *path)
{
    ae_center *audio;
    ae_node player, sink, wav, found;
    ae_spec spec;
    CHECK(ae_create(NULL, 0, 5, &audio) == AE_OK);
    CHECK(ae_create_iwav(audio, NULL, 0, &wav) == AE_EPARAM);
    CHECK(ae_create_owav(audio, NULL, stereo, 0, &wav) == AE_EPARAM);
    CHECK(ae_create_iwav(audio, path, 0, &wav) == AE_OK);
    CHECK(ae_set_name(audio, wav, "intro") == AE_OK);
    CHECK(ae_find_node(audio, "intro", &found) == AE_OK && found == wav);
    CHECK(ae_set_name(audio, wav, NULL) == AE_OK);
    CHECK(ae_find_node(audio, "intro", &found) == AE_ENODE);
    CHECK(ae_output_spec(audio, wav, &spec) == AE_OK && spec.rate == 48000 && spec.channels == 2);
    CHECK(ae_create_player(audio, 0, 0, &player) == AE_OK);
    CHECK(ae_create_opull(audio, stereo, &sink) == AE_OK);
    CHECK(ae_connect(audio, ae_port(player, 1), sink) == AE_OK);
    CHECK(ae_play(audio, player, path, 0, true, 1) == AE_ESTATE);
    CHECK(ae_start(audio) == AE_OK);
    CHECK(ae_play(audio, player, NULL, 0, true, 1) == AE_EPARAM);
    CHECK(ae_play(audio, player, path, -1, true, 0.5f) == AE_OK);
    CHECK(ae_stop_play(audio, player, NULL) == AE_OK);
    ae_destroy(audio);
}

static void device_event(ae_node node, const char *name, bool online, ae_status status, void *user)
{
    CHECK(node && name && !online && status != AE_OK);
    ++*(int *)user;
}

static void device_test(void)
{
    ae_center *audio;
    ae_node input, output, found;
    int events = 0;
    const ae_map identity = {2, 2, NULL};
    ae_dev_config device = {0};
    device.name = "aereborn_missing:offline";
    device.primary_map = &identity;
    device.flags = AE_RECOVERHARD | AE_RECOVERSOFT;

    CHECK(ae_create(NULL, 0, 0, &audio) == AE_OK);
    CHECK(ae_enumerate_devices(NULL, NULL) == AE_EPARAM);
    CHECK(ae_set_device_callback(audio, device_event, &events) == AE_OK);
    CHECK(ae_create_idev(audio, &device, &input) == AE_EPARAM);
    device.flags = AE_MEMCPY;
    device.format = 99;
    CHECK(ae_create_idev(audio, &device, &input) == AE_EPARAM);
    CHECK(ae_create_odev(audio, &device, &output) == AE_EPARAM);
    device.format = AE_S16LE;
    const ae_status result = ae_create_idev(audio, &device, &input);
    if (result == AE_IOFAILED)
        CHECK(ae_create_odev(audio, &device, &output) == AE_IOFAILED);
    else
    {
        CHECK(result == AE_OK);
        CHECK(ae_set_name(audio, input, "mic") == AE_OK);
        CHECK(ae_find_node(audio, "mic", &found) == AE_OK && found == input);
        CHECK(ae_create_odev(audio, &device, &output) == AE_OK);
        CHECK(ae_set_name(audio, output, "mic") == AE_DUPLICATE);
        CHECK(ae_set_name(audio, output, "speaker") == AE_OK);
        CHECK(ae_find_node(audio, "speaker", &found) == AE_OK && found == output);
        CHECK(ae_connect(audio, input, output) == AE_OK);
        CHECK(ae_start(audio) == AE_OK);
        ae_stop(audio);
        CHECK(events == 2);
        CHECK(ae_set_device_callback(audio, NULL, NULL) == AE_OK);
        CHECK(ae_start(audio) == AE_OK);
        ae_stop(audio);
        CHECK(events == 2);
    }
    ae_destroy(audio);
}

static void network_test(void)
{
    ae_center *audio;
    ae_node tx, rx;
    uint16_t port = 0;
    CHECK(ae_create(NULL, 0, 0, &audio) == AE_OK);
    CHECK(ae_create_inet(audio, 2, 0, 0, &rx) == AE_ESTATE);
    CHECK(ae_configure_network(audio, NULL, 0, &port) == AE_EPARAM && !port);
    CHECK(ae_configure_network(audio, "127.0.0.1", 0, &port) == AE_OK && port);
    CHECK(ae_configure_network(audio, "127.0.0.1", port, NULL) == AE_OK);
    CHECK(ae_create_inet(audio, 2, 0, 0, &rx) == AE_OK);
    CHECK(ae_create_onet(audio, 1, 0, 0, AE_PCM, &tx) == AE_OK);
    CHECK(ae_set_net_priority(audio, tx, true) == AE_OK);
    const ae_net_destination dest = {"127.0.0.1", port, 2};
    CHECK(ae_add_net_destination(audio, tx, dest) == AE_OK);
    CHECK(ae_remove_net_destination(audio, tx, dest) == AE_OK);
    CHECK(ae_clear_net_destinations(audio, tx) == AE_OK);
    CHECK(ae_set_omute(audio, ae_port(rx, 1), true) == AE_OK);
    CHECK(ae_remove(audio, rx) == AE_OK);
    CHECK(ae_remove(audio, rx) == AE_ENODE);
    CHECK(ae_create_inet(audio, 2, 0, 0, &rx) == AE_BUSY);
    CHECK(ae_start(audio) == AE_OK);
    CHECK(ae_create_inet(audio, 2, 0, 0, &rx) == AE_OK);
    CHECK(ae_remove(audio, tx) == AE_OK);
    CHECK(ae_set_net_priority(audio, tx, false) == AE_ENODE);
    ae_destroy(audio);
}

static void dsp_right(const void *input, void *output, size_t frames, void *user)
{
    const unsigned char *src = input;
    unsigned char *dst = output;
    CHECK(frames == 1440 && ae_commit(user) == AE_BUSY);
    for (size_t i = 0; i < frames; ++i)
    {
        CHECK(dst[2 * i] == 0 && dst[2 * i + 1] == 0);
        memcpy(dst + 2 * i, src + 4 * i + 2, 2);
    }
}

static void dsp_test(void)
{
    ae_center *audio;
    ae_node source, dsp = 0, sink;
    ae_spec spec;
    CHECK(ae_create(NULL, 0, 10, &audio) == AE_OK);
    CHECK(ae_create_dsp(audio, NULL, 0, 0, 1, 0, 3, dsp_right, audio, &dsp) == AE_EPARAM && !dsp);
    CHECK(ae_create_dsp(audio, "", 0, 0, 1, 0, 3, dsp_right, audio, &dsp) == AE_EPARAM && !dsp);
    CHECK(ae_create_dsp(audio, "bad\nname", 0, 0, 1, 0, 3, dsp_right, audio, &dsp) == AE_EPARAM && !dsp);
    CHECK(ae_create_dsp(audio, "aec", 0, 0, 1, 0, 3, NULL, NULL, &dsp) == AE_EPARAM && !dsp);
    CHECK(ae_create_dsp(audio, "aec", 0, 0, 1, UINT32_MAX, 3, dsp_right, audio, &dsp) == AE_EPARAM && !dsp);
    CHECK(ae_create_dsp(audio, "aec", 123, 0, 1, 0, 3, dsp_right, audio, &dsp) == AE_EPARAM && !dsp);
    CHECK(ae_create_dsp(audio, "aec", 0, 0, 1, 0, 0, dsp_right, audio, &dsp) == AE_EPARAM && !dsp);
    CHECK(ae_create_dsp(audio, "aec", 0, SIZE_MAX, 1, 0, 1, dsp_right, audio, &dsp) == AE_TOOLARGE && !dsp);
    CHECK(ae_create_dsp(audio, "aec", 0, 0, 1, 0, UINT32_MAX, dsp_right, audio, &dsp) == AE_TOOLARGE && !dsp);
    CHECK(ae_create_dsp(audio, "aec", 0, 0, 1, 0, 3, dsp_right, audio, &dsp) == AE_OK);
    ae_node other = 0;
    CHECK(ae_create_dsp(audio, "aec", 0, 0, 1, 0, 3, dsp_right, audio, &other) == AE_DUPLICATE && !other);
    CHECK(ae_set_name(audio, dsp, NULL) == AE_EPARAM);
    CHECK(ae_set_name(audio, dsp, "") == AE_EPARAM);
    CHECK(ae_find_node(audio, "aec", &other) == AE_OK && other == dsp);
    CHECK(ae_set_name(audio, dsp, "echo") == AE_OK);
    CHECK(ae_find_node(audio, "echo", &other) == AE_OK && other == dsp);
    CHECK(ae_output_spec(audio, dsp, &spec) == AE_OK && spec.rate == 48000 &&
          spec.channels == 1 && spec.format == AE_F32P);
    CHECK(ae_create_ipush(audio, stereo, &source) == AE_OK);
    CHECK(ae_create_opull(audio, mono, &sink) == AE_OK);
    CHECK(ae_connect(audio, source, dsp) == AE_OK);
    CHECK(ae_connect(audio, dsp, sink) == AE_OK);
    CHECK(ae_start(audio) == AE_OK);
    unsigned char input[480 * 4] = {0}, output[480 * 2];
    for (size_t i = 0; i < 480; ++i)
        input[4 * i + 3] = 32;
    bool heard = false;
    for (int i = 0; i < 200 && !heard; ++i)
    {
        ae_push(audio, source, input, 480);
        const size_t n = ae_pull(audio, sink, output, 480);
        for (size_t j = 0; j < n; ++j)
            heard |= output[2 * j + 1] == 32;
        wait_ms(2);
    }
    CHECK(heard);
    CHECK(ae_remove(audio, dsp) == AE_OK && ae_commit(audio) == AE_OK);
    ae_destroy(audio);
}

static void nlms_test(void)
{
    ae_center *audio = NULL;
    ae_node primary, reference, nlms, sink;
    ae_spec spec;
    CHECK(ae_create(NULL, 0, 10, &audio) == AE_OK);
    CHECK(ae_create_nlms(audio, 48000, 2, 2049, &nlms) == AE_TOOLARGE);
    CHECK(ae_create_nlms(audio, 48000, 1, 32, &nlms) == AE_OK);
    CHECK(ae_output_spec(audio, nlms, &spec) == AE_OK && spec.rate == 48000 && spec.channels == 1 &&
          spec.format == AE_F32P);
    CHECK(ae_create_ipush(audio, mono, &primary) == AE_OK);
    CHECK(ae_create_ipush(audio, mono, &reference) == AE_OK);
    CHECK(ae_create_opull(audio, mono, &sink) == AE_OK);
    CHECK(ae_connect(audio, primary, nlms) == AE_OK);
    CHECK(ae_connect(audio, reference, ae_port(nlms, 1)) == AE_OK);
    CHECK(ae_connect(audio, nlms, sink) == AE_OK);
    CHECK(ae_start(audio) == AE_OK);
    ae_stop(audio);
    ae_destroy(audio);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    defaults_and_auto_ports();
    graph_test();
    callback_test();
    file_test(argv[1]);
    device_test();
    network_test();
    dsp_test();
    nlms_test();
    return 0;
}
