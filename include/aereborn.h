#ifndef AEREBORN_H
#define AEREBORN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* AEReborn C11 API. Link against aereborn::aereborn.
 * Endpoints prefixed with i feed the graph. Endpoints prefixed with o consume it.
 * Control calls may block. Check status against AE_OK before using results.
 * Output parameters are written only on success.
 * Strings are NUL-terminated and borrowed for the call, unless noted otherwise. */

#ifdef __cplusplus
extern "C" {
#endif

/* Status, audio format and node handles */

typedef int32_t ae_status;
enum
{
    AE_OK = 0,
    AE_TIMEOUT = -1,
    AE_CANCELLED = -2,
    AE_EOS = -3,
    AE_DEVLOST = -4,
    AE_CYCLE = -5,
    AE_DUPLICATE = -6,
    AE_TOOLARGE = -7,
    AE_INVFMT = -8,
    AE_IOFAILED = -9,
    AE_ECONN = -10,
    AE_ENODE = -11,
    AE_INPUTBUSY = -12,
    AE_BUSY = -13,
    AE_ESTATE = -14,
    AE_ETYPE = -15,
    AE_EPORT = -16,
    AE_EPARAM = -17,
    AE_FAILED = -18
};

/* Return a static message with program lifetime. */
const char *ae_strerror(ae_status status);

/* F32P is planar float32 for graph ports. The other formats are interleaved
 * little-endian PCM. S24_3LE packs each sample into 3 bytes. S24LE uses 4. */
enum { AE_F32P, AE_S16LE, AE_S24_3LE, AE_S24LE, AE_S32LE, AE_F32LE };

typedef struct ae_spec
{
    uint32_t rate;     /* Hz. Supported: 8000, 11025, 16000, 22050, 24000, 32000, 44100, 48000. */
    size_t channels;   /* Samples per frame. */
    uint32_t format;   /* One of the AE_* sample formats above. */
} ae_spec;

typedef uint64_t ae_node; /* A node handle also selects its port 0. Zero is invalid. */

/* Graph and lifecycle */

typedef struct ae_center ae_center;

/* Bind the local loopback control/diagnostics server on 127.0.0.1:diag_port
 * (0 lets the system choose a free port). Pass 0 for period_ms for the default
 * 10 ms period, or select 5, 10 or 20 ms. The center owns its nodes. */
ae_status ae_create(uint16_t diag_port, uint32_t period_ms, ae_center **out);

/* Finish all external calls on audio before destroying it. Also stops the graph.
 * Passing NULL is safe. */
void ae_destroy(ae_center *audio);

/* Return the bound loopback diagnostics port, or 0 if unavailable or disabled
 * (e.g. via AEREBORN_DIAG=0). Passing NULL returns 0. */
uint16_t ae_diag_port(const ae_center *audio);

/* Start publishes pending edits. Commit publishes edits while running.
 * Stop is synchronous. The center and its nodes can be started again. */
ae_status ae_start(ae_center *audio);
void ae_stop(ae_center *audio);
ae_status ae_commit(ae_center *audio);

/* Devices use config->name and WAV endpoints use the filename including its extension.
 * Other factories take a unique name before out (NULL or "" for anonymous).
 * Names are case-sensitive UTF-8, up to 4091 bytes without control or bidi override characters.
 * Lookup returns AE_ENODE for missing names, AE_EPARAM for NULL, empty or invalid names,
 * and AE_DUPLICATE for ambiguous names. Use the original ID in that case. */
ae_status ae_find_node(const ae_center *audio, const char *name, ae_node *out);

/* Select a zero-based port, e.g. ae_port(mixer, 1). */
static inline ae_node ae_port(ae_node node, size_t index)
{
    const ae_node base = node & ~0xFFFFULL;
    if (!base)
        return 0;
    return base | (index < 0xFFFFu ? (uint64_t)index : 0xFFFFULL);
}

ae_status ae_output_spec(const ae_center *audio, ae_node output, ae_spec *out);

/* Edit the draft. Connect requires matching port specifications. Disconnect
 * takes the input. Remove and pause take port 0. Removing an endpoint also
 * unbinds it immediately. */
ae_status ae_connect(ae_center *audio, ae_node from, ae_node to);
ae_status ae_disconnect(ae_center *audio, ae_node input);
ae_status ae_remove(ae_center *audio, ae_node node);
ae_status ae_set_paused(ae_center *audio, ae_node node, bool paused);

/* Mixing, routing and conversion */

/* Weights are copied at creation, one row of input weights per output.
 * NULL weights select identity when inputs == outputs, e.g. {2, 2, NULL}. */
typedef struct ae_map
{
    size_t inputs;
    size_t outputs;
    const float *weights;
} ae_map;

/* A mixer has 1 to 64 inputs and one output. Use ae_port to select an input. */
ae_status ae_create_mixer(ae_center *audio, uint32_t rate, size_t channels, size_t inputs,
                          const char *name, ae_node *out);
ae_status ae_create_matrix(ae_center *audio, uint32_t rate, ae_map map, float gain, const char *name, ae_node *out);
ae_status ae_create_convert(ae_center *audio, uint32_t from_rate, uint32_t to_rate,
                            size_t channels, const char *name, ae_node *out);
/* An NLMS adaptive filter has input port 0 (primary signal) and input port 1
 * (reference signal), and outputs the cleaned residual on port 0.
 * filter_length is 1..4096 taps per channel. The processing limit is
 * rate * channels * max(64, filter_length) <= 48000 * 4096 (AE_TOOLARGE). */
ae_status ae_create_nlms(ae_center *audio, uint32_t rate, size_t channels,
                         size_t filter_length, const char *name, ae_node *out);

ae_status ae_set_gain(ae_center *audio, ae_node matrix, float gain);
ae_status ae_set_imute(ae_center *audio, ae_node input, bool muted);
ae_status ae_set_omute(ae_center *audio, ae_node output, bool muted);
ae_status ae_set_high_priority(ae_center *audio, ae_node mixer_input, bool high);

/* Hardware devices */

/* Choose at most one recovery mode: RECOVERSOFT, RECOVERHARD or HOTPLUG. */
enum
{
    AE_RECOVERSOFT = 1u << 0, /* Retry unavailable devices and I/O failures. */
    AE_RECOVERHARD = 1u << 1, /* Also recover on timeouts and reopen periodically. */
    AE_MEMCPY = 1u << 2,      /* Force read/write access on ALSA. */
    AE_HOTPLUG = 1u << 3      /* Follow USB arrivals. Requires an empty name. */
};

/* NULL config or {0} selects the default device at 48000 Hz, stereo.
 * Zero channels uses the primary map's graph side, or stereo if unset.
 * Capture maps hardware to graph. Playback maps graph to hardware. */
typedef struct ae_dev_config
{
    const char *name;
    uint32_t rate;
    size_t channels;
    uint32_t flags;
    const ae_map *primary_map;
    const ae_map *secondary_map;
} ae_dev_config;

ae_status ae_create_idev(ae_center *audio, const ae_dev_config *config, ae_node *out);
ae_status ae_create_odev(ae_center *audio, const ae_dev_config *config, ae_node *out);

/* Enumeration calls the visitor synchronously. Copy any strings you want to keep. */
typedef void (*ae_device_visitor)(const char *name, const char *description,
                                  bool capture, bool playback, void *user);
ae_status ae_enumerate_devices(ae_device_visitor visit, void *user);

/* Notifications run on the control thread. Return promptly without calling
 * control functions. Pass NULL to clear. Keep user valid until replacement,
 * clearing or destruction. Device names are callback-local. */
typedef void (*ae_device_callback)(ae_node node, const char *name, bool online, ae_status error, void *user);
ae_status ae_set_device_callback(ae_center *audio, ae_device_callback callback, void *user);

/* Application PCM */

/* These endpoints take an interleaved PCM specification. */
ae_status ae_create_ipush(ae_center *audio, ae_spec spec, const char *name, ae_node *out);
ae_status ae_create_opull(ae_center *audio, ae_spec spec, const char *name, ae_node *out);

/* Return the frames transferred without waiting for audio or queue space.
 * A short transfer, including zero, is valid. Each frame includes all channels. */
size_t ae_push(ae_center *audio, ae_node node, const void *data, size_t frames);
size_t ae_pull(ae_center *audio, ae_node node, void *data, size_t frames);

/* PCM callbacks run on worker threads. A batch of 0 selects the largest block
 * at the engine period. The input endpoint receives a zeroed buffer to fill.
 * Buffers are borrowed for the call. Keep user valid until removal or
 * destruction. Return without calling control functions. */
typedef void (*ae_icallback)(void *output, size_t frames, ae_spec spec, void *user);
typedef void (*ae_ocallback)(const void *input, size_t frames, ae_spec spec, void *user);
ae_status ae_create_icallback(ae_center *audio, ae_spec spec, ae_icallback callback, void *user,
                              size_t batch, const char *name, ae_node *out);
ae_status ae_create_ocallback(ae_center *audio, ae_spec spec, ae_ocallback callback, void *user,
                              size_t batch, const char *name, ae_node *out);

/* WAV files and players */

/* Repeat counts extra passes, 0 plays once and negative loops forever.
 * Zero segment_seconds overwrites one file. Positive values create numbered
 * segments. WAV output supports S16LE, S24_3LE, S32LE and F32LE. */
ae_status ae_create_iwav(ae_center *audio, const char *path, int repeat, ae_node *out);
ae_status ae_create_owav(ae_center *audio, const char *path, ae_spec spec,
                         uint32_t segment_seconds, ae_node *out);

/* Route player output 0 (normal) or 1 (high) before starting. Play after
 * start. A gain of 1 is unity. A NULL or empty stop path stops all voices. */
ae_status ae_create_player(ae_center *audio, uint32_t rate, size_t channels, const char *name, ae_node *out);
ae_status ae_play(ae_center *audio, ae_node player, const char *path, int repeat, bool high, float gain);
ae_status ae_stop_play(ae_center *audio, ae_node player, const char *path);

/* Network audio */

enum { AE_PCM, AE_OPUS };

/* Configure IPv4 before creating network endpoints. Port 0 selects a free
 * port. Pass NULL for bound_port if the caller does not need the selected port. */
ae_status ae_configure_network(ae_center *audio, uint16_t port, const char *session_ip, uint16_t *bound_port);
ae_status ae_create_onet(ae_center *audio, uint8_t send_token, uint32_t rate,
                         size_t channels, uint8_t codec, const char *name, ae_node *out);
/* A receiver has output 0 for normal and output 1 for high priority. */
ae_status ae_create_inet(ae_center *audio, uint8_t recv_token, uint32_t rate, size_t channels,
                         const char *name, ae_node *out);

ae_status ae_add_net_destination(ae_center *audio, ae_node sender, const char *ip, uint16_t port, uint8_t recv_token);
ae_status ae_remove_net_destination(ae_center *audio, ae_node sender, const char *ip, uint16_t port, uint8_t recv_token);
ae_status ae_clear_net_destinations(ae_center *audio, ae_node sender);
ae_status ae_set_net_priority(ae_center *audio, ae_node sender, bool high);

/* NULL or empty addresses are wildcards. The sender token is always exact. */
ae_status ae_set_net_muted(ae_center *audio, ae_node receiver, const char *session_ip,
                           const char *gateway_ip, uint8_t send_token, bool muted);

#ifdef __cplusplus
}
#endif

#endif /* AEREBORN_H */
