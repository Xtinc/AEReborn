/**
 * @file board_audio_sdk.h
 * @brief Simplified C11 SDK for communicating with and controlling board_audio_service.
 *
 * The SDK runs in a user process on the same board as board_audio_service. Internally it owns:
 * - A loopback control client connected to board_audio_service (default 127.0.0.1:17900).
 * - A local AEReborn audio engine with predefined network tokens:
 *   - Write path: ba_push() -> local NetTx -> board_audio_service rx (default 127.0.0.1:19000).
 *   - Read path: board_audio_service tx -> local NetRx -> on_capture callback.
 *
 * @note Finish all active calls on a client before calling ba_destroy().
 */
#ifndef BOARD_AUDIO_SDK_H
#define BOARD_AUDIO_SDK_H

#include "aereborn.h"

#ifndef BA_API
#  if defined(_WIN32)
#    if defined(BOARD_AUDIO_SDK_BUILDING_SHARED)
#      define BA_API __declspec(dllexport)
#    elif defined(BOARD_AUDIO_SDK_SHARED)
#      define BA_API __declspec(dllimport)
#    else
#      define BA_API
#    endif
#  elif defined(__GNUC__) && defined(BOARD_AUDIO_SDK_BUILDING_SHARED)
#    define BA_API __attribute__((visibility("default")))
#  else
#    define BA_API
#  endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/// @brief Default loopback TCP control port of board_audio_service.
#define BA_DEFAULT_CONTROL_PORT 17900u

/// @brief Default UDP audio port of board_audio_service.
#define BA_DEFAULT_SERVICE_UDP_PORT 19000u

/// @brief Opaque board audio SDK client handle.
typedef struct ba_client ba_client;

/**
 * @brief Callback invoked on the SDK worker thread when board audio arrives.
 * @note Do not call ba_destroy() or blocking control APIs from inside this callback.
 */
typedef ae_ocallback ba_capture_callback;

/**
 * @brief SDK client configuration. Zero initialization selects all defaults.
 *
 * Defaults:
 * - control_port: 17900
 * - service_udp_port: 19000
 * - local_udp_port: 0 (OS assigns a free UDP port)
 * - capture_spec / playback_spec: 48000 Hz, 2 channels, AE_S16LE (1 or 2 channels supported)
 * - on_capture: NULL (capture disabled; push, file playback, mute and gain remain available)
 */
typedef struct ba_config
{
    uint16_t control_port;          ///< Loopback control port of board_audio_service. Zero uses 17900.
    uint16_t service_udp_port;      ///< UDP audio port of board_audio_service. Zero uses 19000.
    uint16_t local_udp_port;        ///< Local UDP port for this SDK client. Zero selects a free port.
    ae_spec capture_spec;           ///< PCM format delivered to on_capture. Zero fields use defaults.
    ae_spec playback_spec;          ///< PCM format accepted by ba_push(). Zero fields use defaults.
    ba_capture_callback on_capture; ///< Capture callback (required for ba_start_capture()).
    void *on_capture_user;          ///< User context forwarded to on_capture.
    size_t callback_frames;         ///< Frames per on_capture batch. Zero selects the 10 ms engine block.
} ba_config;

/// @brief Mute targets on board_audio_service.
typedef enum ba_mute_target
{
    BA_MUTE_CAPTURE = 0, ///< Mute all captured audio sent by the board (tx input).
    BA_MUTE_PLAYBACK,    ///< Mute all board playback output (playback_gain output).
    BA_MUTE_NET_RX,      ///< Mute network/pushed audio entering board playback (rx output).
    BA_MUTE_PLAYER,      ///< Mute local WAV file playback (player output).
    BA_MUTE_APE_IN,      ///< Mute hw:APE,0 capture input.
    BA_MUTE_FSC_IN,      ///< Mute hw:FSCBT1104QI,0 capture input.
    BA_MUTE_APE_OUT,     ///< Mute hw:APE,0 playback output.
    BA_MUTE_FSC_OUT      ///< Mute hw:FSCBT1104QI,0 playback output.
} ba_mute_target;

/// @brief Gain targets on board_audio_service.
typedef enum ba_gain_target
{
    BA_GAIN_CAPTURE = 0, ///< Board capture gain before network transmit (tx_gain).
    BA_GAIN_PLAYBACK     ///< Board playback master gain (playback_gain).
} ba_gain_target;

/**
 * @brief Describe a status code returned by the SDK.
 * @param status Status code to describe.
 * @return Static human-readable message. Do not free.
 */
BA_API const char *ba_strerror(ae_status status);

/**
 * @brief Create and start an SDK client and connect to board_audio_service.
 *
 * After creation succeeds, ba_push() can be called immediately to send PCM audio to the board.
 * When on_capture is set, call ba_start_capture() to tell board_audio_service to stream captured
 * audio to this client.
 *
 * @param config Optional configuration, or NULL for all defaults (push & control only).
 * @param[out] out New SDK client handle. Release with ba_destroy().
 * @return AE_OK on success, or a negative ae_status on failure.
 */
BA_API ae_status ba_create(const ba_config *config, ba_client **out);

/**
 * @brief Stop capture routing (if active), shut down the local engine, and release resources.
 * @note All other calls on this client must have returned first.
 * @param client Client to destroy, or NULL.
 */
BA_API void ba_destroy(ba_client *client);

/**
 * @brief Query whether the loopback control connection to board_audio_service is currently up.
 * @param client SDK client handle, or NULL.
 * @return True if connected, false otherwise.
 */
BA_API bool ba_connected(const ba_client *client);

/**
 * @brief Ask board_audio_service to send its captured network audio to this client's on_capture callback.
 * @note Requires on_capture to be configured in ba_create(); otherwise returns AE_ESTATE.
 * @note Idempotent: calling again when already registered on the service succeeds with AE_OK.
 * @param client SDK client handle.
 * @return AE_OK on success, AE_ESTATE if no on_capture callback was set, or another negative ae_status.
 */
BA_API ae_status ba_start_capture(ba_client *client);

/**
 * @brief Ask board_audio_service to stop sending captured network audio to this SDK client.
 * @note Idempotent: calling when already stopped succeeds with AE_OK.
 * @param client SDK client handle.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
BA_API ae_status ba_stop_capture(ba_client *client);

/**
 * @brief Push interleaved PCM to be sent over network audio to board_audio_service playback.
 * @param client SDK client handle.
 * @param data Input PCM buffer in the configured playback_spec format.
 * @param frames Frames to offer (not multiplied by channels).
 * @return Frames accepted. Resume a short write at the returned frame offset.
 */
BA_API size_t ba_push(ba_client *client, const void *data, size_t frames);

/**
 * @brief Play a WAV file on board_audio_service's local player.
 * @param client SDK client handle.
 * @param path Readable WAV file path on the board.
 * @param repeat Extra passes: 0 plays once, >0 repeats N extra times, <0 loops forever.
 * @param gain Finite nonnegative linear gain (e.g. 1.0f for unity).
 * @return AE_OK when accepted, or a negative ae_status on failure.
 */
BA_API ae_status ba_play_file(ba_client *client, const char *path, int repeat, float gain);

/**
 * @brief Stop one WAV file or all WAV files playing on board_audio_service.
 * @param client SDK client handle.
 * @param path Original WAV path passed to ba_play_file(), or NULL/empty to stop all files.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
BA_API ae_status ba_stop_file(ba_client *client, const char *path);

/**
 * @brief Mute or unmute a target on board_audio_service.
 * @param client SDK client handle.
 * @param target Which path or device on the board to mute.
 * @param muted True to silence, false to restore audio.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
BA_API ae_status ba_set_mute(ba_client *client, ba_mute_target target, bool muted);

/**
 * @brief Set linear gain on board_audio_service.
 * @param client SDK client handle.
 * @param target Capture gain (tx_gain) or playback gain (playback_gain).
 * @param gain Finite linear gain (1.0f for unity, 0.5f for -6 dB, 0.0f for silence).
 * @return AE_OK on success, or a negative ae_status on failure.
 */
BA_API ae_status ba_set_gain(ba_client *client, ba_gain_target target, float gain);

#ifdef __cplusplus
}
#endif

#endif /* BOARD_AUDIO_SDK_H */
