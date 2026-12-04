#ifndef AEREBORN_AUDIO_PLUGINS_H
#define AEREBORN_AUDIO_PLUGINS_H

#include "audio_center.h"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace aereborn
{

/// @brief IPv4 unicast destination for a network sender.
struct NetDestination
{
    std::string ip;
    std::uint16_t port = 0;
    std::uint8_t recv_token = 0;
};

/// @brief Remote sender selector. An empty IPv4 string matches any address in that field.
struct NetSourceId
{
    std::string session_ip;      ///< Header IPv4 in dotted decimal.
    std::string gateway_ip;      ///< UDP peer IPv4 in dotted decimal.
    std::uint8_t send_token = 0; ///< Exact sender token.
};

/// @brief Bind the network service to a UDP port and set its unicast IPv4 session address.
/// @param listen_port Local UDP port, or zero to let the system choose a port.
/// @param session_ip IPv4 address written to outgoing packet headers.
/// @return The bound UDP port.
/// @note With the same session address, passing zero or the bound port reuses the existing binding.
/// @throws Error RetCode::EPARAM for an invalid, unspecified, multicast, or broadcast IPv4.
/// @throws Error RetCode::IOFAILED if the UDP port cannot be bound.
/// @throws Error RetCode::BUSY if already configured and given a different nonzero port or session address.
std::uint16_t configure_network(AudioCenter &center, std::uint16_t listen_port, const std::string &session_ip);

/// @brief Create a PCM sender with one mono or stereo F32P input.
/// @throws Error RetCode::ESTATE if the network service has yet to be configured.
/// @throws Error RetCode::BUSY if the send token is in use in this center.
NodeId create_onet(AudioCenter &center, std::uint8_t send_token,
                   BandWidth bandwidth = BandWidth::Full, std::size_t channels = 2);

/// @brief Add a UDP destination identified by its IPv4 address, port, and receive token.
void add_net_destination(AudioCenter &center, NodeId sender, const NetDestination &dest);

/// @brief Remove the given destination. Pass an empty IP, zero port and zero receive token to remove all.
/// @throws Error RetCode::EPARAM if the IP is empty and the port or receive token is nonzero.
void remove_net_destination(AudioCenter &center, NodeId sender, const NetDestination &dest = {});

/// @brief Create a PCM receiver with mono or stereo F32P outputs for normal (0) and high (1) priority.
/// @note For ducking, connect output 1 to a mixer input marked high priority.
/// @throws Error RetCode::ESTATE if the network service has yet to be configured.
/// @throws Error RetCode::BUSY if the receive token is in use in this center.
NodeId create_inet(AudioCenter &center, std::uint8_t recv_token,
                   BandWidth bandwidth = BandWidth::Full, std::size_t channels = 2);

/// @brief Add or remove a remote source mute rule. Any matching rule keeps a source muted.
/// @throws Error RetCode::EPARAM if either nonempty address is not a valid IPv4 address.
void set_muted(AudioCenter &center, NodeId receiver, const NetSourceId &source, bool muted);

/// @brief Hardware endpoint options. RECOVERSOFT, RECOVERHARD, and HOTPLUG are mutually exclusive.
enum class DevFlags : std::uint32_t
{
    NONE        = 0,       ///< No automatic retries. Default ALSA access is MMAP_INTERLEAVED.
    RECOVERSOFT = 1u << 0, ///< Wait for unavailable devices and retry I/O failures. Keep running on timeouts.
    RECOVERHARD = 1u << 1, ///< Also recover on timeouts and reopen periodically.
    MEMCPY      = 1u << 2, ///< Force ALSA RW_INTERLEAVED. Accepted and ignored on Windows.
    HOTPLUG     = 1u << 3  ///< Dynamic USB audio slot. While running, the latest compatible arrival takes over.
};

/// @brief Combine hardware endpoint flags.
constexpr DevFlags operator|(DevFlags lhs, DevFlags rhs) noexcept
{
    return static_cast<DevFlags>(static_cast<std::uint32_t>(lhs) | static_cast<std::uint32_t>(rhs));
}

/// @brief Select the hardware endpoint flags common to both arguments.
constexpr DevFlags operator&(DevFlags lhs, DevFlags rhs) noexcept
{
    return static_cast<DevFlags>(static_cast<std::uint32_t>(lhs) & static_cast<std::uint32_t>(rhs));
}

/// @brief Test whether every bit in flag is set.
constexpr bool has_flag(DevFlags flags, DevFlags flag) noexcept
{
    return (flags & flag) == flag;
}

/// @brief Build a weighted channel map for a matrix node or hardware stream.
/// @note Indices are zero-based and follow the direction from input to output.
///       Invalid dimensions, indices, or coefficients throw Error. Failed edits preserve the map.
class ChannelMap
{
  public:
    /// @brief Construct an unset map for hardware endpoint configuration.
    ChannelMap() noexcept = default;

    /// @brief Report whether this map represents an unset configuration.
    bool empty() const noexcept { return input_channels_ == 0; }

    /// @brief Construct a silent map with the given input and output channel counts.
    /// @param input_channels Number of input channels.
    /// @param output_channels Number of output channels.
    explicit ChannelMap(std::size_t input_channels, std::size_t output_channels);

    /// @brief Copy the dimensions and coefficients.
    ChannelMap(const ChannelMap &) = default;
    /// @brief Move the coefficients with their dimensions.
    ChannelMap(ChannelMap &&) = default;
    /// @brief Copy the map, preserving the destination if allocation fails.
    ChannelMap &operator=(const ChannelMap &other);
    /// @brief Replace this map with the moved coefficients and dimensions.
    ChannelMap &operator=(ChannelMap &&) = default;

    /// @brief Route every input to the corresponding output at unity gain.
    static ChannelMap identity(std::size_t channels);
    /// @brief Pick inputs in output order. An input may appear more than once.
    /// @param input_channels Number of input channels.
    /// @param sources Input index for each output channel.
    static ChannelMap select(std::size_t input_channels, const std::vector<std::size_t> &sources);
    /// @brief Route a consecutive range of inputs to the outputs.
    /// @param input_channels Number of input channels.
    /// @param first First input index in the range.
    /// @param count Number of output channels to select.
    static ChannelMap slice(std::size_t input_channels, std::size_t first, std::size_t count);
    /// @brief Average the input channels into a single output.
    static ChannelMap to_mono(std::size_t input_channels);
    /// @brief Copy one input channel to every output.
    static ChannelMap from_mono(std::size_t output_channels);
    /// @brief Copy row-major coefficients, one row of input weights per output.
    /// @param input_channels Number of columns.
    /// @param output_channels Number of rows.
    /// @param coefficients Finite coefficients in output-major order, borrowed for the duration of the call.
    static ChannelMap dense(std::size_t input_channels, std::size_t output_channels,
                            const std::vector<float> &coefficients);

    /// @brief Set the weight from one input to one output.
    /// @param from Input channel index.
    /// @param to Output channel index.
    /// @param weight Finite linear coefficient. Zero disconnects the route.
    /// @return This map.
    ChannelMap &route(std::size_t from, std::size_t to, float weight = 1.0f);
    /// @brief Replace an output's weights with gain divided equally among distinct inputs.
    /// @param from Nonempty list of distinct input channel indices.
    /// @param to Output channel index.
    /// @param gain Finite total linear gain.
    /// @return This map.
    ChannelMap &mix(const std::vector<std::size_t> &from, std::size_t to, float gain = 1.0f);

    /// @brief Return the input channel count.
    std::size_t input_channels() const noexcept { return input_channels_; }
    /// @brief Return the output channel count.
    std::size_t output_channels() const noexcept { return output_channels_; }
    /// @brief Return a routing weight, or zero for an out-of-range index or a moved-from map.
    /// @param from Input channel index.
    /// @param to Output channel index.
    float weight(std::size_t from, std::size_t to) const noexcept;
    /// @brief Borrow row-major coefficients until the map is edited, moved, or destroyed.
    const std::vector<float> &coefficients() const noexcept { return coefficients_; }

  private:
    float *output_row(std::size_t to);

    std::vector<float> coefficients_;
    std::size_t input_channels_ = 0;
    std::size_t output_channels_ = 0;
};

/// @brief Graph-side configuration for a hardware audio endpoint.
/// @note Empty name or "default" selects the system default. ALSA passes names containing ':' through
///       and expands a bare card name to hw:CARD=<name>,DEV=0. WASAPI accepts an endpoint ID or a UTF-8 friendly name.
/// @note With HOTPLUG, name must be empty. The slot selects a compatible USB endpoint in its
///       direction, avoiding matching fixed device selections in the same center.
///       Linux USB slots use PCM device number 0.
/// @note Capture maps hardware to graph and playback maps graph to hardware. An unset primary map
///       requests a stream with the graph channel count and passes it through. An incompatible primary
///       stream falls back to the secondary map if it requests a different channel count.
/// @note When channels is zero, the graph channel count comes from the primary map if set, or defaults to two.
/// @note ALSA hw: applies the stream channel count to the hardware. ALSA PCM plugins can convert below
///       the stream. WASAPI uses the shared-mode mix format.
struct DevConfig
{
    std::string name;                       ///< Platform device selector.
    BandWidth bandwidth = BandWidth::Full;  ///< Graph-side sample rate.
    std::size_t channels = 0;               ///< Graph-side channel count, or zero to select it automatically.
    DevFlags flags = DevFlags::NONE;        ///< Recovery and ALSA access mode flags.
    ChannelMap primary_map{};               ///< Preferred stream channel map.
    ChannelMap secondary_map{};             ///< Alternate stream channel map with a distinct hardware channel count.
};

/// @brief A hardware PCM device or an active WASAPI endpoint.
struct DeviceInfo
{
    std::string name;        ///< Device selector accepted by DevConfig::name.
    std::string description; ///< Human-readable device name, when available.
    bool capture = false;    ///< The device exposes a capture endpoint.
    bool playback = false;   ///< The device exposes a playback endpoint.
};

/// @brief List local hardware audio devices and their directions without opening audio streams.
/// @return The current ALSA hardware PCM devices or active WASAPI endpoints. An empty list means none were found.
/// @throws Error RetCode::IOFAILED if hardware enumeration is unavailable or cannot be initialized.
std::vector<DeviceInfo> enumerate_devices();

/// @brief Notify hardware endpoint status changes on AudioCenter's control thread.
/// @param node Logical hardware endpoint handle.
/// @param device Active, configured, or last device name. USB arrivals supply the ALSA hardware
///               name or the UTF-8 WASAPI endpoint ID. Never null and borrowed only for this call.
/// @param online Whether the hardware is open and running.
/// @param error OK when online, or the reason the device is offline.
/// @param user_data Caller pointer passed to set_device_callback().
/// @note Return promptly without throwing or calling AudioCenter control methods or plugin control functions.
using DeviceNotifyCallback = void (*)(NodeId node, const char *device, bool online, RetCode error, void *user_data);


/// @brief Create a hardware capture endpoint with an F32P graph output.
/// @param center Host that owns the graph.
/// @param config Device selection, graph audio layout, and device options.
/// @return A valid node handle.
/// @note An unavailable fixed device can be created and started offline, even with DevFlags::NONE.
///       Offline capture supplies inactive silence. Recovery flags enable automatic retries for
///       unavailable devices or I/O failures while in the running plan. Restarting retries an offline device.
/// @throws Error RetCode::EPARAM for invalid configuration or device selection, or RetCode::IOFAILED
///               if hardware audio is unavailable in this build.
/// @note At most one HOTPLUG capture slot per center. A duplicate throws Error with code BUSY.
///       Creation subscribes to device events without opening a stream. When the slot starts, it
///       tries its remembered USB target, then scans for a compatible present USB device. It waits
///       for events if no candidate starts. An unavailable subscription throws Error with code IOFAILED.
///       Invalid flag combinations and HOTPLUG with a nonempty name throw Error with code EPARAM.
NodeId create_idev(AudioCenter &center, const DevConfig &config = {});

/// @brief Create a hardware playback endpoint with an F32P graph input.
/// @param center Host that owns the graph.
/// @param config Device selection, graph audio layout, and device options.
/// @return A valid node handle.
/// @note An unavailable fixed device can be created and started offline, even with DevFlags::NONE.
///       Offline playback discards input. Retry and configuration rules follow create_idev().
/// @note At most one HOTPLUG playback slot per center. Device selection follows create_idev().
NodeId create_odev(AudioCenter &center, const DevConfig &config = {});

/// @brief Register, replace, or clear the hardware device status callback.
/// @param center Host that owns the graph.
/// @param callback Function invoked on the control thread, or nullptr to clear it.
/// @param user_data Caller context borrowed until the callback is replaced or cleared, or this AudioCenter is destroyed.
/// @note Reports successful starts, reconnects, switches, and runtime device failures.
///       A fixed device that enters the running plan offline reports its failure after start() or commit().
///       A HOTPLUG slot waiting at startup emits no status notification until it opens a device.
///       Planned stops, pauses, removals, and destruction emit no offline notification.
///       On success the previous callback and user_data are no longer used.
void set_device_callback(AudioCenter &center, DeviceNotifyCallback callback, void *user_data = nullptr);


/// @brief Probe an existing WAV file and create a source for its sample rate and channels.
/// @param center Host that owns the graph.
/// @param path Path to a readable WAV file.
/// @param repeat Zero plays once, a positive value adds passes, and a negative value loops.
/// @return A valid node handle.
/// @throws Error RetCode::EPARAM if the path contains NUL.
/// @note Restarting resumes at the next frame to read. Recreate the node to rewind.
NodeId create_iwav(AudioCenter &center, const std::string &path, int repeat = 0);

/// @brief Create a WAV output and open its file, overwriting an existing single-file target.
/// @param center Host that owns the graph.
/// @param path Target file path, used as the base name for numbered segments.
/// @param spec WAV sample rate, channels, and one of S16LE, S24_3LE, S32LE, or F32LE.
/// @param segment_duration Zero selects one file. Positive values select numbered segments of this audio duration
///                         and skip existing files.
/// @return A valid node handle.
/// @throws Error RetCode::EPARAM if the path contains NUL.
/// @note Stop drains buffered audio. Removal and destruction finalize the open file.
NodeId create_owav(AudioCenter &center, const std::string &path, PortSpec spec = {BandWidth::Full, 2, SampleFormat::S16LE},
                   std::chrono::seconds segment_duration = std::chrono::seconds(0));

/// @brief Exchange interleaved PCM with an AudioCenter callback endpoint.
/// @param input Read-only PCM from the graph. Null for a source callback.
/// @param output Writable PCM feeding the graph. Null for a sink callback.
/// @param frames Number of frames in the batch. A sink's final drain batch may be shorter.
/// @param spec Fixed PCM specification declared at creation.
/// @param user_data Opaque caller pointer supplied at creation.
/// @note Each endpoint calls its callback on a dedicated backend worker thread.
/// @note The PCM buffers are valid only for the duration of the callback.
/// @note Return without throwing or calling AudioCenter control methods.
using AudioCallback = void (*)(const void *input, void *output, std::size_t frames, PortSpec spec, void *user_data);

/// @brief Create a callback source with an F32P graph output at spec's sample rate and channel count.
/// @param center Host that owns the graph.
/// @param spec Fixed interleaved PCM specification (S16LE, S24_3LE, S24LE, S32LE, or F32LE).
/// @param callback Non-null function that fills a zero-initialized output buffer on a worker thread.
/// @param user_data Caller pointer that must stay valid while the endpoint can call the callback.
/// @param frames Exact batch size, or zero to use the largest block at the engine period.
/// @return A valid node handle.
NodeId create_icallback(AudioCenter &center, PortSpec spec, AudioCallback callback, void *user_data = nullptr,
                        std::size_t frames = 0);

/// @brief Create a callback sink with an F32P graph input at spec's sample rate and channel count.
/// @param center Host that owns the graph.
/// @param spec Fixed interleaved PCM specification (S16LE, S24_3LE, S24LE, S32LE, or F32LE).
/// @param callback Non-null function that receives read-only input on a worker thread.
/// @param user_data Caller pointer that must stay valid while the endpoint can call the callback.
/// @param frames Exact batch size, or zero to use the largest block at the engine period.
/// @return A valid node handle.
/// @note Stop and committed pause drain buffered audio before returning. The last batch may be shorter.
NodeId create_ocallback(AudioCenter &center, PortSpec spec, AudioCallback callback, void *user_data = nullptr,
                        std::size_t frames = 0);

/// @brief Create a caller-driven PCM source with an F32P graph output.
/// @param center Host that owns the graph.
/// @param spec Fixed sample rate, channel count, and interleaved PCM format (S16LE, S24_3LE, S24LE, S32LE, or F32LE).
/// @return A valid node handle.
NodeId create_ipush(AudioCenter &center, PortSpec spec = {BandWidth::Full, 2, SampleFormat::S16LE});

/// @brief Create a caller-driven PCM sink with an F32P graph input.
/// @param center Host that owns the graph.
/// @param spec Fixed sample rate, channel count, and one of create_ipush()'s interleaved PCM formats.
/// @return A valid node handle.
/// @note Stop and committed pause discard buffered frames.
NodeId create_opull(AudioCenter &center, PortSpec spec = {BandWidth::Full, 2, SampleFormat::S16LE});

/// @brief Offer interleaved PCM to a push source without waiting for queue space.
/// @param center Host that owns the graph.
/// @param node Handle from create_ipush(), with port index zero.
/// @param data Borrowed PCM in the declared format, valid for this call. May be null for zero frames.
/// @param frames Number of input frames to offer.
/// @return Frames accepted. Resume a short write at this frame offset.
/// @note Intended for application threads. Calls serialize per node with each other and lifecycle changes.
///       Handle lookup and transfer run on the calling thread.
/// @note Returns zero when no transfer is possible, including a full queue, an inactive
///       endpoint, or an invalid handle, buffer, or frame count.
std::size_t push(AudioCenter &center, NodeId node, const void *data, std::size_t frames) noexcept;

/// @brief Read available interleaved PCM from a pull sink without waiting for audio.
/// @param center Host that owns the graph.
/// @param node Handle from create_opull(), with port index zero.
/// @param data Borrowed writable PCM in the declared format, valid for this call. May be null for zero frames.
/// @param frames Maximum number of output frames to read.
/// @return Frames written. The unwritten suffix is left intact.
/// @note Uses the same serialization and validation as push(). Returns zero when no audio can be read.
std::size_t pull(AudioCenter &center, NodeId node, void *data, std::size_t frames) noexcept;


/// @brief Create an independent F32P WAV player with normal (port 0) and high-priority (port 1) outputs.
/// @param center Host that owns the graph.
/// @param bandwidth Graph-side sample rate of both outputs.
/// @param channels Channel count of both outputs.
/// @return A node handle. Route either or both outputs before starting playback.
NodeId create_player(AudioCenter &center, BandWidth bandwidth = BandWidth::Full, std::size_t channels = 2);

/// @brief Schedule a WAV voice in the running graph without committing draft changes.
/// @param center Host that owns the graph.
/// @param player Player node handle.
/// @param path Readable WAV file. Mono files are copied to every output channel.
/// @param repeat Zero plays once, positive values add passes, and negative values loop indefinitely.
/// @param high_priority True routes to port 1, false to port 0. Configure downstream Mixer priority separately.
/// @param gain Finite nonnegative linear gain for this voice.
/// @throws Error RetCode::ESTATE if the player is outside the running plan.
/// @throws Error RetCode::IOFAILED or RetCode::INVFMT for an unreadable or incompatible WAV.
/// @throws Error RetCode::BUSY when the path is already playing on this player or all voices are occupied.
/// @throws Error RetCode::EPARAM for invalid gain, an empty path or a path containing NUL.
void play(AudioCenter &center, NodeId player, const std::string &path,
          int repeat = 0, bool high_priority = false, float gain = 1.0f);

/// @brief Stop a file or all voices on the selected player.
/// @param center Host that owns the graph.
/// @param player Player node handle.
/// @param path Path originally passed to play(), or empty to stop all voices. An idle path has no effect.
void stop_play(AudioCenter &center, NodeId player, const std::string &path = {});

/// @brief Create an F32P mixer with 1 to 64 inputs.
/// @param center Host that owns the graph.
/// @param bandwidth Shared input and output sample rate.
/// @param channels Channel count per port.
/// @param inputs Number of input ports.
/// @return Handle of the mixer node, also its output port.
NodeId create_mixer(AudioCenter &center, BandWidth bandwidth = BandWidth::Full,
                    std::size_t channels = 2, std::size_t inputs = 8);
/// @brief Create a node by copying a channel map and applying the given linear gain.
/// @param center Host that owns the graph.
/// @param bandwidth Shared sample rate of the input and output.
/// @param map Channel weights, borrowed until the call returns.
/// @param gain Finite linear gain applied to the mapped output.
/// @return A valid node handle.
/// @note Use ChannelMap::identity(channels) for a gain-only node.
NodeId create_matrix(AudioCenter &center, BandWidth bandwidth, const ChannelMap &map, float gain = 1.0f);

/// @brief Create an F32P sample rate converter.
/// @param center Host that owns the graph.
/// @param from Input sample rate.
/// @param to Output sample rate.
/// @param channels Shared channel count of both ports.
/// @return A valid node handle.
/// @note Use create_matrix() to change the channel count.
NodeId create_convert(AudioCenter &center, BandWidth from, BandWidth to, std::size_t channels = 2);

/// @brief Create an F32P sine wave generator with fixed rate and channel count.
/// @throws Error RetCode::EPARAM for invalid ports or a nonfinite or negative frequency or gain.
NodeId create_tone(AudioCenter &center, BandWidth bandwidth = BandWidth::Full,
                   std::size_t channels = 2, float frequency = 440.0f, float gain = 0.25f);

/// @brief Set the frequency of a Tone node in Hz without resetting its phase.
/// @throws Error RetCode::EPARAM for a nonfinite or negative frequency.
void set_frequency(AudioCenter &center, NodeId tone, float frequency);

/// @brief Level and anomaly metrics from one Meter reading.
struct MeterStats
{
    bool active = false;
    float peak = 0.0f;
    float rms = 0.0f;
    float peak_hold = 0.0f;
    std::uint64_t clip_samples = 0;
    std::uint64_t nonfinite_samples = 0;
};

/// @brief Create an F32P level and anomaly probe that can be a branch or the only sink.
NodeId create_meter(AudioCenter &center, BandWidth bandwidth = BandWidth::Full,
                    std::size_t channels = 2);

/// @brief Read the latest consistent metrics from a Meter node.
MeterStats meter_stats(AudioCenter &center, NodeId meter);

/// @brief Clear the Meter's peak hold and anomaly counts without stopping the graph.
void reset_meter(AudioCenter &center, NodeId meter);

/// @brief Set a Matrix or Tone node's linear gain target.
/// @param center Host that owns the graph.
/// @param node Matrix or Tone handle with port index zero.
/// @param gain Finite linear gain target. Tone also requires a nonnegative gain.
void set_gain(AudioCenter &center, NodeId node, float gain);
/// @brief Set a mixer's mute flag for the given input port.
/// @param center Host that owns the graph.
/// @param mixer_port Handle selecting the mixer input.
/// @param muted True to mute the input.
void set_muted(AudioCenter &center, NodeId mixer_port, bool muted);
/// @brief Set high priority on a mixer input or a network sender.
/// @param center Host that owns the graph.
/// @param node_or_port Mixer input or network sender with port index zero.
/// @param high True to give the input or outgoing audio high priority.
void set_high_priority(AudioCenter &center, NodeId node_or_port, bool high);

} // namespace aereborn

#endif // AEREBORN_AUDIO_PLUGINS_H
