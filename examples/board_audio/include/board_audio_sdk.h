#ifndef BOARD_AUDIO_SDK_H
#define BOARD_AUDIO_SDK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#  if defined(BOARD_AUDIO_SDK_BUILDING_SHARED)
#    define BA_API __declspec(dllexport)
#  else
#    define BA_API __declspec(dllimport)
#  endif
#else
#  define BA_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ba_client ba_client;

/* Zero means success. Pass any negative return value to ba_strerror(). */
typedef int32_t ba_status;
enum { BA_OK = 0 };

enum { BA_S16LE = 1, BA_S24_3LE, BA_S24LE, BA_S32LE, BA_F32LE };

typedef struct ba_spec
{
    uint32_t rate;    /* Hz, default 48000 */
    size_t channels;  /* 1 or 2, default 2 */
    uint32_t format;  /* Interleaved PCM, default BA_S16LE */
} ba_spec;

/* Runs on a worker thread. The buffer is valid only during this call.
 * Keep user alive until ba_destroy returns. Do not destroy the client or
 * make blocking control calls from this callback. */
typedef void (*ba_capture_callback)(const void *data, size_t frames, ba_spec spec, void *user);

typedef struct ba_config
{
    ba_spec spec;
    ba_capture_callback on_capture; /* Required only for ba_start_capture. */
    void *on_capture_user;
    const char *service_ip;         /* Board IPv4, default 127.0.0.1 */
    uint16_t control_port;          /* TCP, default 17900 */
    uint16_t service_udp_port;      /* PCM playback, default 19000 */
    const char *local_ip;           /* Client IPv4 reachable from board, default 127.0.0.1 */
} ba_config;

typedef enum ba_endpoint
{
    BA_APE_IN, BA_FSC_IN, BA_APE_OUT, BA_FSC_OUT
} ba_endpoint;

BA_API const char *ba_strerror(ba_status status);
/* Pass NULL or a zero-initialized config for defaults. Writes out only on success. */
BA_API ba_status ba_create(const ba_config *config, ba_client **out);
/* Finish other API calls first. Stops capture and joins workers. NULL is allowed. */
BA_API void ba_destroy(ba_client *client);
BA_API bool ba_connected(const ba_client *client);

/* Start/stop forwarding board audio. Buffered callbacks may follow a stop. */
BA_API ba_status ba_start_capture(ba_client *client);
BA_API ba_status ba_stop_capture(ba_client *client);
/* Returns frames accepted. Retry the remainder starting at that frame offset. */
BA_API size_t ba_push(ba_client *client, const void *data, size_t frames);

/* WAV path is on the board. repeat counts extra passes, negative loops forever. */
BA_API ba_status ba_play_file(ba_client *client, const char *path, int repeat, float gain);
/* Pass the original path, or NULL to stop all files. */
BA_API ba_status ba_stop_file(ba_client *client, const char *path);

/* These settings affect the whole board. Gains are linear (1.0 = unity). */
BA_API ba_status ba_set_mute(ba_client *client, ba_endpoint endpoint, bool muted);
BA_API ba_status ba_set_capture_gain(ba_client *client, float gain);
BA_API ba_status ba_set_playback_gain(ba_client *client, float gain);

#ifdef __cplusplus
}
#endif
#endif
