/**
 * @file aereborn.h
 * @brief C11 interface to the AEReborn audio engine.
 * Link with aereborn. Input endpoints (i) feed the graph and output endpoints (o) consume it.
 * @note Create a center with ae_create(), create and connect nodes, then call ae_start().
 * Use ae_commit() for routing changes while running. Finish with ae_destroy(), including on
 * setup failure. Call ae_stop() only to keep the graph for later use.
 * @note Control operations serialize on a control thread and may block. Finish all external calls
 * before destroying a center.
 * @note Strings are NUL-terminated and borrowed for the call unless stated otherwise. Functions
 * returning ae_status write output parameters only on success.
 */
#ifndef AEREBORN_H
#define AEREBORN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef AE_API
#  if defined(_WIN32)
#    if defined(AEREBORN_BUILDING_SHARED)
#      define AE_API __declspec(dllexport)
#    elif defined(AEREBORN_STATIC)
#      define AE_API
#    else
#      define AE_API __declspec(dllimport)
#    endif
#  elif defined(__GNUC__) && defined(AEREBORN_BUILDING_SHARED)
#    define AE_API __attribute__((visibility("default")))
#  else
#    define AE_API
#  endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/** @name Status and audio types
 *  @{ */

/// @brief Signed result code. Compare with AE_OK before using outputs.
typedef int32_t ae_status;

/// @brief Result codes shared by the engine and the control client.
enum
{
    AE_OK = 0,                ///< Operation succeeded.
    AE_TIMEOUT = -1,          ///< I/O timed out.
    AE_CANCELLED = -2,        ///< I/O was cancelled.
    AE_EOS = -3,              ///< End of a finite stream.
    AE_DEVLOST = -4,          ///< Audio device became unavailable.
    AE_CYCLE = -5,            ///< Connection would create a graph cycle.
    AE_DUPLICATE = -6,        ///< Name, connection or destination already exists.
    AE_TOOLARGE = -7,         ///< Requested capacity exceeds a supported limit.
    AE_INVFMT = -8,           ///< Formats or port layouts are incompatible.
    AE_IOFAILED = -9,         ///< I/O operation failed.
    AE_ECONN = -10,           ///< Connection or destination does not exist.
    AE_ENODE = -11,           ///< Node is absent or has been removed.
    AE_INPUTBUSY = -12,       ///< Input already has a source.
    AE_BUSY = -13,            ///< Resource or execution context is busy.
    AE_ESTATE = -14,          ///< Object is not ready for this operation.
    AE_ETYPE = -15,           ///< Unexpected node type.
    AE_EPORT = -16,           ///< Invalid port index for this operation.
    AE_EPARAM = -17,          ///< Invalid argument.
    AE_FAILED = -18           ///< Unclassified failure.
};

/**
 * @brief Describe a status code.
 * @param status Status code to describe.
 * @return A static message valid for the lifetime of the library. Do not free it.
 */
AE_API const char *ae_strerror(ae_status status);

/// @brief Sample formats. Interleaved PCM uses little-endian byte order.
enum
{
    AE_F32P,                  ///< Planar float32 graph audio. Also selects automatic ALSA format negotiation.
    AE_S16LE,                 ///< Interleaved signed 16-bit PCM.
    AE_S24_3LE,               ///< Interleaved signed 24-bit PCM packed into three bytes.
    AE_S24LE,                 ///< Interleaved signed 24-bit PCM in four bytes.
    AE_S32LE,                 ///< Interleaved signed 32-bit PCM.
    AE_F32LE                  ///< Interleaved float32 PCM.
};

/**
 * @brief Audio stream or graph port specification.
 * For push, pull, callbacks and WAV recording, zero fields independently select
 * 48000 Hz, two channels and AE_S16LE. Graph outputs still report AE_F32P for planar float.
 * Supported rates in Hz are 8000, 11025, 16000, 22050, 24000, 32000, 44100 and 48000.
 */
typedef struct ae_spec
{
    uint32_t rate;                ///< Sample rate in Hz.
    size_t channels;              ///< Samples per frame.
    uint32_t format;              ///< Sample format, e.g. AE_S16LE.
} ae_spec;

/// @brief Node or port handle. A node selects port 0. Zero is invalid.
typedef uint64_t ae_node;

/// @brief Opaque owner of an audio graph, its nodes and services.
typedef struct ae_center ae_center;

/** @} */

/** @name Graph lifecycle and routing
 *  @{ */

/**
 * @brief Create a stopped audio graph with a TCP diagnostic service.
 * @note The service is mandatory. Failure to bind or listen returns AE_IOFAILED.
 * @warning Control traffic is unauthenticated and unencrypted. Use only on trusted networks.
 * @param diag_ip Local IPv4 address. NULL or empty selects 127.0.0.1. Use 0.0.0.0 for all interfaces.
 * @param diag_port TCP port, or zero to request a free port.
 * @param period_ms Processing period in milliseconds (5, 10 or 20). Zero selects 10.
 * @param[out] out New center. Release with ae_destroy().
 * @return AE_OK on success, AE_EPARAM for an invalid address, period or output pointer, or another error.
 */
AE_API ae_status ae_create(const char *diag_ip, uint16_t diag_port, uint32_t period_ms, ae_center **out);

/**
 * @brief Stop the graph and release all resources and node handles.
 * @note All external calls on this center must have returned.
 * @param audio Center to destroy, or NULL.
 */
AE_API void ae_destroy(ae_center *audio);

/**
 * @brief Query the bound TCP diagnostic port.
 * @param audio Audio center returned by ae_create().
 * @return The TCP port, or zero only if audio is NULL.
 */
AE_API uint16_t ae_diag_port(const ae_center *audio);

/**
 * @brief Commit pending edits, activate endpoints and start the audio clock.
 * @note Endpoint or clock startup failure leaves the previous plan and pending edits intact.
 * @note Unavailable fixed devices can start offline. Use ae_set_device_callback() to observe their
 * status.
 * @param audio Audio center returned by ae_create().
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_start(ae_center *audio);

/**
 * @brief Synchronously stop the clock and endpoints without deleting nodes.
 * @note Call ae_start() to restart the graph.
 * @param audio Center to stop, or NULL.
 */
AE_API void ae_stop(ae_center *audio);

/**
 * @brief Publish pending graph edits. While running, switch plans at a block boundary.
 * @note A failed commit keeps the previous plan and its bindings. Pending edits can be retried.
 * A successful commit finishes unbinding removed endpoints even when the clock is stopped.
 * @param audio Audio center returned by ae_create().
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_commit(ae_center *audio);

/**
 * @brief Assign or clear a unique node name without committing the graph.
 * @param audio Audio center returned by ae_create().
 * @param node Node handle with port index zero.
 * @param name Case-sensitive UTF-8 name of up to 4091 bytes without control or bidi override
 *     characters. NULL or empty clears the name, except for DSP nodes (AE_EPARAM).
 * @return AE_OK on success, AE_DUPLICATE for a name conflict, AE_TOOLARGE for an oversized name,
 * or a validation error.
 */
AE_API ae_status ae_set_name(ae_center *audio, ae_node node, const char *name);

/**
 * @brief Look up a draft node by its case-sensitive name.
 * @param audio Audio center returned by ae_create().
 * @param name Exact nonempty UTF-8 node name.
 * @param[out] out Matching node handle at port zero.
 * @return AE_OK on success, AE_ENODE if absent, AE_EPARAM for an invalid name or pointer, or
 * AE_TOOLARGE for an oversized name.
 */
AE_API ae_status ae_find_node(const ae_center *audio, const char *name, ae_node *out);

/// @brief Select the first free destination input in ae_connect(). Reserved for this operation.
#define AE_PORT_AUTO ((size_t)0xFFFEu)

/**
 * @brief Select a port without checking the node layout.
 * @param node Node or port handle. Any previous port selection is replaced.
 * @param index Zero-based port index, e.g. 1 for the second mixer input.
 * @return A handle for the selected port, zero for an invalid node base, or a handle with invalid
 * port 65535 for any index at or above AE_PORT_AUTO.
 */
static inline ae_node ae_port(ae_node node, size_t index)
{
    const ae_node base = node & ~0xFFFFULL;
    if (!base)
        return 0;
    return base | (index < AE_PORT_AUTO ? (uint64_t)index : 0xFFFFULL);
}

/// @brief Select the first free destination input for ae_connect().
static inline ae_node ae_port_auto(ae_node node)
{
    const ae_node base = node & ~0xFFFFULL;
    return base ? base | (uint64_t)AE_PORT_AUTO : 0;
}

/**
 * @brief Query the graph-side specification of an output port.
 * @param audio Audio center returned by ae_create().
 * @param output Source output selected with ae_port().
 * @param[out] out Graph-side sample rate, channels and format.
 * @return AE_OK on success, AE_ESTATE before the port specification is known, or another graph error.
 */
AE_API ae_status ae_output_spec(const ae_center *audio, ae_node output, ae_spec *out);

/**
 * @brief Stage a connection between ports of the same rate, channel count and format.
 * @param audio Audio center returned by ae_create().
 * @param from Source output port.
 * @param to Destination input port or ae_port_auto(node). A node with no inputs returns AE_EPORT.
 * Automatic selection returns AE_INPUTBUSY if all inputs are occupied.
 * @return AE_OK on success, AE_INVFMT for incompatible ports, AE_INPUTBUSY for an occupied input,
 * AE_ESTATE if neither port has a specification, or AE_TOOLARGE if the delay history exceeds 64 MiB.
 */
AE_API ae_status ae_connect(ae_center *audio, ae_node from, ae_node to);

/**
 * @brief Stage removal of the connection at a destination input.
 * @param audio Audio center returned by ae_create().
 * @param input Destination input port.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_disconnect(ae_center *audio, ae_node input);

/**
 * @brief Remove a node and its connections from the draft, deferring unbind until publication.
 * @note Draft lookups and controls stop accepting the handle immediately. Active PCM transfers
 * and callbacks can continue until the removal is committed. Keep callback data alive until
 * ae_commit() or ae_start() succeeds or the center is destroyed. Stopping alone does not commit.
 * Commit before reusing exclusive devices, network tokens or WAV output paths.
 * @param audio Audio center returned by ae_create().
 * @param node Node handle with port index zero.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_remove(ae_center *audio, ae_node node);

/**
 * @brief Stage a pause or resume for the next commit.
 * @param audio Audio center returned by ae_create().
 * @param node Node handle with port index zero.
 * @param paused True to pause the node, false to resume it.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_set_paused(ae_center *audio, ae_node node, bool paused);

/** @} */

/** @name Mixing, routing and conversion
 *  @{ */

/**
 * @brief Channel mapping copied at node creation.
 * Each output row contains one coefficient per input. The coefficient at row o and column i is
 * weights[o * inputs + i].
 */
typedef struct ae_map
{
    size_t inputs;                ///< Number of input channels.
    size_t outputs;               ///< Number of output channels.
    const float *weights;         ///< Row-major coefficients, or NULL for a square identity map.
} ae_map;

/**
 * @brief Create a mixer with one output and multiple input ports.
 * @param audio Audio center returned by ae_create().
 * @param rate Sample rate in Hz, or zero for 48000.
 * @param channels Number of channels per frame, or zero for stereo.
 * @param inputs Number of inputs from 1 to 64, or zero for 8.
 * @param[out] out Handle of the new node, owned by the center.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_create_mixer(ae_center *audio, uint32_t rate, size_t channels, size_t inputs, ae_node *out);

/**
 * @brief Create a weighted channel map followed by linear gain.
 * @param audio Audio center returned by ae_create().
 * @param rate Sample rate in Hz, or zero for 48000.
 * @param map Channel weights and dimensions, or NULL for stereo identity.
 * @param gain Finite linear gain, with 1.0f for unity.
 * @param[out] out Handle of the new node, owned by the center.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_create_matrix(ae_center *audio, uint32_t rate, const ae_map *map, float gain, ae_node *out);

/**
 * @brief Apply gain without changing the channel layout. Adjust it later with ae_set_gain().
 * @param audio Audio center returned by ae_create().
 * @param rate Sample rate in Hz, or zero for 48000.
 * @param channels Number of channels per frame, or zero for stereo.
 * @param gain Finite linear gain, with 1.0f for unity.
 * @param[out] out Handle of the new node, owned by the center.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_create_gain(ae_center *audio, uint32_t rate, size_t channels, float gain, ae_node *out);

/**
 * @brief Delay all channels by a fixed duration, starting with silence.
 * The first successful ae_connect() on either side fixes both ports to the peer's F32P specification.
 * Disconnecting does not change the specification.
 * @param audio Audio center returned by ae_create().
 * @param delay_ms Delay in milliseconds, rounded up to whole frames. Zero passes audio through.
 * @param[out] out Handle of the new node, owned by the center.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_create_delay(ae_center *audio, uint32_t delay_ms, ae_node *out);

/**
 * @brief Create a sample rate converter that preserves the channel count.
 * @param audio Audio center returned by ae_create().
 * @param from_rate Input rate in Hz, or zero for 48000.
 * @param to_rate Output rate in Hz, or zero for 48000.
 * @param channels Number of channels per frame, or zero for stereo.
 * @param[out] out Handle of the new node, owned by the center.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_create_convert(ae_center *audio, uint32_t from_rate, uint32_t to_rate,
                                   size_t channels, ae_node *out);

/**
 * @brief Create an adaptive NLMS filter with a separate filter per channel.
 * @note Connect the primary signal to input 0 and the reference to input 1. Output 0 supplies the
 * residual.
 * @param audio Audio center returned by ae_create().
 * @param rate Sample rate in Hz, or zero for 48000.
 * @param channels Number of channels per frame, or zero for stereo.
 * @param filter_length Number of FIR taps per channel, from 1 to 4096, or zero for 64.
 * @param[out] out Handle of the new node, owned by the center.
 * @return AE_OK on success, AE_TOOLARGE if rate * channels * max(64, filter_length) exceeds 48000
 * * 4096 or the tap limit is exceeded, or a validation error.
 */
AE_API ae_status ae_create_nlms(ae_center *audio, uint32_t rate, size_t channels,
                                size_t filter_length, ae_node *out);

/**
 * @brief Process one DSP period on a dedicated worker, with interleaved PCM on both sides.
 * @param input Read-only samples, silent when the graph input is inactive.
 * @param output Zero-initialized destination for the same frame count.
 * @param frames Frames per channel, possibly varying by one at fractional periods.
 * @param user Context passed to ae_create_dsp().
 * @note Buffers are valid only during this call. Return promptly. Do not call engine control or
 * destruction functions. A callback runs in the host process and must not fault or abort.
 */
typedef void (*ae_dsp_callback)(const void *input, void *output, size_t frames, void *user);

/**
 * @brief Create a single-input, single-output asynchronous DSP node with F32P graph ports.
 * @note The graph never waits for the callback. Latency is one DSP period rounded up to whole frames.
 * The worker has one engine tick to finish each batch. A missed deadline silences the entire
 * output batch. Late results are discarded and a busy worker skips new batches.
 * A C++ exception stops this worker until the node restarts. Stop and removal join the worker.
 * @param audio Audio center returned by ae_create().
 * @param name Required nonempty name, unique in this center. See ae_set_name() for naming rules.
 * @param rate Shared sample rate in Hz, or zero for 48000.
 * @param input_channels Input channels, or zero for stereo.
 * @param output_channels Output channels, or zero for stereo.
 * @param format Interleaved PCM format on both sides of the callback, or zero for AE_S16LE.
 * @param period_multiplier Engine ticks per DSP period. Use 1 for every tick. Zero is invalid.
 * @param callback Non-NULL callback invoked serially on this node's worker.
 * @param user Keep valid until removal is committed or the center is destroyed.
 * @param[out] out Handle of the new node, owned by the center.
 * @return AE_OK on success or a negative status on failure.
 */
AE_API ae_status ae_create_dsp(ae_center *audio, const char *name, uint32_t rate, size_t input_channels,
                               size_t output_channels, uint32_t format, uint32_t period_multiplier,
                               ae_dsp_callback callback, void *user, ae_node *out);

/**
 * @brief Update the matrix gain target without a graph commit.
 * @param audio Audio center returned by ae_create().
 * @param matrix Matrix node handle.
 * @param gain Finite linear gain, with 1.0f for unity.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_set_gain(ae_center *audio, ae_node matrix, float gain);

/**
 * @brief Update the input mute state without a graph commit.
 * @param audio Audio center returned by ae_create().
 * @param input Selected input port.
 * @param muted True to silence this port, false to restore audio.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_set_imute(ae_center *audio, ae_node input, bool muted);

/**
 * @brief Update the output mute state without a graph commit.
 * @param audio Audio center returned by ae_create().
 * @param output Selected output port.
 * @param muted True to silence this port, false to restore audio.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_set_omute(ae_center *audio, ae_node output, bool muted);

/**
 * @brief Change the priority of one mixer input.
 * @param audio Audio center returned by ae_create().
 * @param mixer_input Mixer input selected with ae_port().
 * @param high True for high priority, false for normal priority.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_set_high_priority(ae_center *audio, ae_node mixer_input, bool high);

/** @} */

/** @name Hardware devices
 *  @{ */

/// @brief Device flags. Choose at most one of AE_RECOVERSOFT, AE_RECOVERHARD and AE_HOTPLUG.
enum
{
    AE_RECOVERSOFT = 1u << 0, ///< Retry unavailable devices and I/O failures.
    AE_RECOVERHARD = 1u << 1, ///< Also recover on timeouts and reopen periodically.
    AE_MEMCPY = 1u << 2,      ///< Use ALSA read/write instead of mmap. Ignored on Windows.
    AE_HOTPLUG = 1u << 3      ///< Follow compatible USB arrivals. Requires an empty device name.
};

/**
 * @brief Hardware endpoint settings. Zero initialization selects the default device at 48000 Hz in
 * stereo.
 * Capture maps hardware to graph. Playback maps graph to hardware. An unset primary map uses the
 * graph channel count without remapping.
 * ALSA accepts a PCM selector or bare card name. WASAPI accepts a UTF-8 endpoint ID or friendly
 * name.
 * Automatic ALSA format negotiation tries AE_S16LE, AE_S24LE, AE_S24_3LE, AE_S32LE and AE_F32LE in
 * order. WASAPI uses its shared-mode mix format.
 */
typedef struct ae_dev_config
{
    const char *name;             ///< Device selector. NULL, empty or "default" selects the system default.
    uint32_t rate;                ///< Graph sample rate in Hz. Zero selects 48000.
    size_t channels;              ///< Graph channels. Zero uses the primary map or stereo.
    uint32_t flags;               ///< Bitwise combination of device flags.
    const ae_map *primary_map;    ///< Preferred map, or NULL for pass-through.
    const ae_map *secondary_map;  ///< Optional fallback with a different hardware channel count.
    uint32_t format;              ///< Exact ALSA PCM format, or AE_F32P (zero) for automatic selection.
} ae_dev_config;

/**
 * @brief Create a hardware capture endpoint with a planar float graph output.
 * @note An unavailable fixed device can start offline. Offline capture supplies silence. Each
 * center permits one USB slot per direction.
 * @param audio Audio center returned by ae_create().
 * @param config Device settings copied during creation, or NULL for defaults.
 * @param[out] out Handle of the new node, owned by the center.
 * @return AE_OK on creation, AE_EPARAM for invalid settings, AE_BUSY for a duplicate hotplug slot,
 * AE_IOFAILED if the required backend is unavailable, or another error.
 */
AE_API ae_status ae_create_idev(ae_center *audio, const ae_dev_config *config, ae_node *out);

/**
 * @brief Create a hardware playback endpoint with a planar float graph input.
 * @note An unavailable fixed device can start offline. Offline playback discards audio. Each
 * center permits one USB slot per direction.
 * @param audio Audio center returned by ae_create().
 * @param config Device settings copied during creation, or NULL for defaults.
 * @param[out] out Handle of the new node, owned by the center.
 * @return AE_OK on creation, AE_EPARAM for invalid settings, AE_BUSY for a duplicate hotplug slot,
 * AE_IOFAILED if the required backend is unavailable, or another error.
 */
AE_API ae_status ae_create_odev(ae_center *audio, const ae_dev_config *config, ae_node *out);

/**
 * @brief Receive a hardware device during synchronous enumeration.
 * @param name Borrowed selector accepted by ae_dev_config. Copy it before returning to retain it.
 * @param description Borrowed display name, possibly empty.
 * @param capture True if capture is available.
 * @param playback True if playback is available.
 * @param user Application context forwarded to the callback.
 */
typedef void (*ae_device_visitor)(const char *name, const char *description,
                                  bool capture, bool playback, void *user);

/**
 * @brief List hardware devices synchronously without opening streams.
 * @param visit Non-NULL visitor called once per device.
 * @param user Application context forwarded to the callback.
 * @return AE_OK even for an empty list, AE_EPARAM for a NULL visitor, or an error such as
 * AE_IOFAILED when enumeration is unavailable.
 */
AE_API ae_status ae_enumerate_devices(ae_device_visitor visit, void *user);

/**
 * @brief Observe a hardware status change on the center control thread.
 * @note Return promptly. Do not call control functions or throw across this callback.
 * @param node Hardware endpoint handle.
 * @param name Active, configured or last device name. Valid only during the call.
 * @param online True if open and running.
 * @param error AE_OK when online, otherwise the reason for being offline.
 * @param user Application context forwarded to the callback.
 */
typedef void (*ae_device_callback)(ae_node node, const char *name, bool online, ae_status error, void *user);

/**
 * @brief Register, replace or clear the device notification callback.
 * @note Successful starts, reconnections, switches and failures are reported. Planned stops do not
 * emit offline events.
 * @param audio Audio center returned by ae_create().
 * @param callback Callback function, or NULL to clear it.
 * @param user Context kept valid until successful replacement, clearing or center destruction.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_set_device_callback(ae_center *audio, ae_device_callback callback, void *user);

/** @} */

/** @name Application PCM streams
 *  @{ */

/**
 * @brief Create a PCM source fed by ae_push() with a planar float graph output.
 * @param audio Audio center returned by ae_create().
 * @param spec Interleaved PCM format on the application side.
 * @param[out] out Handle of the new node, owned by the center.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_create_ipush(ae_center *audio, ae_spec spec, ae_node *out);

/**
 * @brief Create a PCM sink read by ae_pull() with a planar float graph input.
 * @note Stopping or committing a pause discards buffered frames.
 * @param audio Audio center returned by ae_create().
 * @param spec Interleaved PCM format on the application side.
 * @param[out] out Handle of the new node, owned by the center.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_create_opull(ae_center *audio, ae_spec spec, ae_node *out);

/**
 * @brief Offer interleaved PCM without waiting for queue space.
 * @note Transfers serialize per node with other transfers and lifecycle changes.
 * @param audio Audio center returned by ae_create().
 * @param node Source created with ae_create_ipush().
 * @param data Borrowed input buffer in the declared PCM format. May be NULL for zero frames.
 * @param frames Frames to offer, including all channels per frame.
 * @return Frames accepted. A full queue, inactive endpoint or invalid argument returns zero.
 * Resume a short write at the returned frame offset.
 */
AE_API size_t ae_push(ae_center *audio, ae_node node, const void *data, size_t frames);

/**
 * @brief Read interleaved PCM without waiting for audio.
 * @note Transfers serialize per node with other transfers and lifecycle changes.
 * @param audio Audio center returned by ae_create().
 * @param node Sink created with ae_create_opull().
 * @param[out] data Writable buffer in the declared PCM format. May be NULL for zero frames.
 * @param frames Buffer capacity in frames, including all channels per frame.
 * @return Frames copied. An empty queue, inactive endpoint or invalid argument returns zero. The
 * unwritten suffix is unchanged.
 */
AE_API size_t ae_pull(ae_center *audio, ae_node node, void *data, size_t frames);

/**
 * @brief Fill one PCM batch on the source worker.
 * @note The buffer is valid only during this call. Do not call control functions or throw across
 * the callback.
 * @param[out] output Zeroed, writable interleaved PCM buffer.
 * @param frames Frame count in this batch, including all channels per frame.
 * @param spec Interleaved PCM format on the application side.
 * @param user Application context forwarded to the callback.
 */
typedef void (*ae_icallback)(void *output, size_t frames, ae_spec spec, void *user);

/**
 * @brief Consume one PCM batch on the sink worker.
 * @note The buffer is valid only during this call. Do not call control functions or throw across
 * the callback.
 * @param input Read-only interleaved PCM buffer.
 * @param frames Frame count in this batch, including all channels per frame.
 * @param spec Interleaved PCM format on the application side.
 * @param user Application context forwarded to the callback.
 */
typedef void (*ae_ocallback)(const void *input, size_t frames, ae_spec spec, void *user);

/**
 * @brief Create a worker-driven PCM source with a planar float graph port.
 * @param audio Audio center returned by ae_create().
 * @param spec Interleaved PCM format on the application side.
 * @param callback Non-NULL worker callback.
 * @param user Keep valid until the removal is committed or the center is destroyed.
 * @param batch Frames per callback, or zero for the largest block at the engine period.
 * @param[out] out Handle of the new node, owned by the center.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_create_icallback(ae_center *audio, ae_spec spec, ae_icallback callback, void *user,
                                     size_t batch, ae_node *out);

/**
 * @brief Create a worker-driven PCM sink with a planar float graph port.
 * @note Stop and committed pause drain buffered audio. The final batch may be shorter.
 * @param audio Audio center returned by ae_create().
 * @param spec Interleaved PCM format on the application side.
 * @param callback Non-NULL worker callback.
 * @param user Keep valid until the removal is committed or the center is destroyed.
 * @param batch Frames per callback, or zero for the largest block at the engine period.
 * @param[out] out Handle of the new node, owned by the center.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_create_ocallback(ae_center *audio, ae_spec spec, ae_ocallback callback, void *user,
                                     size_t batch, ae_node *out);

/** @} */

/** @name WAV files and players
 *  @{ */

/**
 * @brief Probe a WAV and create a source at its sample rate and channel count.
 * @note Restart resumes at the next frame. Recreate the node to rewind.
 * @param audio Audio center returned by ae_create().
 * @param path Path to a readable WAV file.
 * @param repeat Extra passes, zero for one play or negative for an infinite loop.
 * @param[out] out Handle of the new node, owned by the center.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_create_iwav(ae_center *audio, const char *path, int repeat, ae_node *out);

/**
 * @brief Create a WAV recorder and open its output file.
 * @note Stop drains buffered audio. Removal or destruction finalizes the file.
 * @param audio Audio center returned by ae_create().
 * @param path Target file or base path for numbered segments.
 * @param spec Output rate, channels and format (AE_S16LE, AE_S24_3LE, AE_S32LE or AE_F32LE).
 * @param segment_seconds Zero overwrites one file. Positive values create numbered segments of
 *     this duration and skip existing files.
 * @param[out] out Handle of the new node, owned by the center.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_create_owav(ae_center *audio, const char *path, ae_spec spec,
                                uint32_t segment_seconds, ae_node *out);

/**
 * @brief Create a WAV player with normal output 0 and high-priority output 1.
 * @note Route the desired outputs before starting. Set downstream mixer input priority separately.
 * @param audio Audio center returned by ae_create().
 * @param rate Sample rate in Hz, or zero for 48000.
 * @param channels Number of channels per frame, or zero for stereo.
 * @param[out] out Handle of the new node, owned by the center.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_create_player(ae_center *audio, uint32_t rate, size_t channels, ae_node *out);

/**
 * @brief Schedule a WAV voice on a running player.
 * @note Mono audio is copied to every output channel. Later read errors are recorded in the diagnostic journal.
 * @param audio Audio center returned by ae_create().
 * @param player Player node handle.
 * @param path Readable WAV path on the audio service host.
 * @param repeat Extra passes, zero for one play or negative for an infinite loop.
 * @param high True to route to output 1, false for output 0.
 * @param gain Finite nonnegative linear gain. Use 1.0f for unity.
 * @return AE_OK when accepted, AE_ESTATE outside the running plan, AE_BUSY for an active path or
 * full player, or a file, format or control error.
 */
AE_API ae_status ae_play(ae_center *audio, ae_node player, const char *path, int repeat, bool high, float gain);

/**
 * @brief Stop one path or all voices on a player.
 * @param audio Audio center returned by ae_create().
 * @param player Player node handle.
 * @param path Original playback path, or NULL or empty to stop all voices.
 * @return AE_OK even for an idle path, or a control error.
 */
AE_API ae_status ae_stop_play(ae_center *audio, ae_node player, const char *path);

/** @} */

/** @name Network audio
 *  @{ */

/// @brief Network sender codecs.
enum
{
    AE_PCM,                   ///< Uncompressed PCM.
    AE_OPUS                   ///< Opus, when enabled at build time.
};

/// @brief One UDP audio destination. The address is borrowed only during the call.
typedef struct ae_net_destination
{
    const char *ip;               ///< Destination unicast IPv4 address in dotted decimal.
    uint16_t port;                ///< Nonzero destination UDP port.
    uint8_t token;                ///< Receive token at the destination.
} ae_net_destination;

/**
 * @brief Bind the UDP service before creating network endpoints.
 * @note The same address with port zero or the bound port reuses the binding.
 * The session IP is required even if ae_create() used the default diagnostic address.
 * @param audio Audio center returned by ae_create().
 * @param session_ip Unicast IPv4 address carried in outgoing packets to identify the sender
 * behind NAT. The receiver combines it with the UDP peer IP and send token.
 * @param port Local UDP port. Zero requests a free port.
 * @param[out] bound_port Actual bound port, or NULL to omit it.
 * @return AE_OK on success, AE_EPARAM for an invalid address, AE_IOFAILED on bind failure, AE_BUSY
 * for a conflicting configuration, or another error.
 */
AE_API ae_status ae_configure_network(ae_center *audio, const char *session_ip, uint16_t port, uint16_t *bound_port);

/**
 * @brief Create a network sender with one planar float input.
 * @param audio Audio center returned by ae_create().
 * @param send_token Sender token unique among senders in this center.
 * @param rate Sample rate in Hz, or zero for 48000.
 * @param channels One for mono, two or zero for stereo.
 * @param codec AE_PCM or AE_OPUS. Opus accepts 8000, 16000, 24000 or 48000 Hz.
 * @param[out] out Handle of the new node, owned by the center.
 * @return AE_OK on success, AE_ESTATE before network setup, AE_BUSY for a token conflict,
 * AE_INVFMT for an unavailable or incompatible codec, or another error.
 */
AE_API ae_status ae_create_onet(ae_center *audio, uint8_t send_token, uint32_t rate,
                                size_t channels, uint8_t codec, ae_node *out);

/**
 * @brief Create a receiver with normal output 0 and high-priority output 1.
 * @note For ducking, connect output 1 to a high-priority mixer input.
 * @param audio Audio center returned by ae_create().
 * @param recv_token Receiver token unique among receivers in this center.
 * @param rate Sample rate in Hz, or zero for 48000.
 * @param channels One for mono, two or zero for stereo.
 * @param[out] out Handle of the new node, owned by the center.
 * @return AE_OK on success, AE_ESTATE before network setup, AE_BUSY for a token conflict, or
 * another error.
 */
AE_API ae_status ae_create_inet(ae_center *audio, uint8_t recv_token, uint32_t rate, size_t channels, ae_node *out);

/**
 * @brief Add a UDP destination identified by IP, port and receive token.
 * @param audio Audio center returned by ae_create().
 * @param sender Network sender handle.
 * @param dest Destination address, UDP port and receive token.
 * @return AE_OK on success, AE_DUPLICATE for an existing destination, or a control error.
 */
AE_API ae_status ae_add_net_destination(ae_center *audio, ae_node sender, ae_net_destination dest);

/**
 * @brief Remove one exact UDP destination.
 * @param audio Audio center returned by ae_create().
 * @param sender Network sender handle.
 * @param dest Destination address, UDP port and receive token.
 * @return AE_OK on success, AE_ECONN if absent, or a control error.
 */
AE_API ae_status ae_remove_net_destination(ae_center *audio, ae_node sender, ae_net_destination dest);

/**
 * @brief End outgoing streams and clear all destinations.
 * @param audio Audio center returned by ae_create().
 * @param sender Network sender handle.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_clear_net_destinations(ae_center *audio, ae_node sender);

/**
 * @brief Change the priority flag on outgoing packets.
 * @param audio Audio center returned by ae_create().
 * @param sender Network sender handle.
 * @param high True for high priority, false for normal priority.
 * @return AE_OK on success, or a negative ae_status on failure.
 */
AE_API ae_status ae_set_net_priority(ae_center *audio, ae_node sender, bool high);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* AEREBORN_H */
