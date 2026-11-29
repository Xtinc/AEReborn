#ifndef AEREBORN_AUDIO_INTERFACE_H
#define AEREBORN_AUDIO_INTERFACE_H

#include "audio_types.h"
#include <chrono>
#include <cstddef>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

namespace aereborn
{

class CommandQueue;
class GraphService;
class DeviceService;
class PlayerService;

/// @brief Hardware endpoint options. RECOVERSOFT, RECOVERHARD, and HOTPLUG are mutually exclusive.
enum class DevFlags : std::uint32_t
{
    NONE        = 0,       ///< No options enabled.
    RECOVERSOFT = 1u << 0, ///< Wait for unavailable devices and retry I/O failures. Keep running on timeouts.
    RECOVERHARD = 1u << 1, ///< Also recover on timeouts and reopen periodically.
    MEMCPY      = 1u << 2, ///< Force ALSA RW_INTERLEAVED. Accepted and ignored on Windows.
    HOTPLUG     = 1u << 3  ///< Dynamic USB audio slot. The most recently inserted compatible device takes over.
};

constexpr DevFlags operator|(DevFlags lhs, DevFlags rhs) noexcept
{
    return static_cast<DevFlags>(static_cast<std::uint32_t>(lhs) | static_cast<std::uint32_t>(rhs));
}

constexpr DevFlags operator&(DevFlags lhs, DevFlags rhs) noexcept
{
    return static_cast<DevFlags>(static_cast<std::uint32_t>(lhs) & static_cast<std::uint32_t>(rhs));
}

/// @brief Test whether every bit in flag is set.
constexpr bool has_flag(DevFlags flags, DevFlags flag) noexcept
{
    return (flags & flag) == flag;
}

/// @brief Graph-side configuration for a hardware audio endpoint.
/// @note Empty name or "default" selects the system default. ALSA passes names containing ':' through
///       and expands a bare card name to hw:CARD=<name>,DEV=<device>. WASAPI accepts an endpoint ID
///       or a UTF-8 friendly name and ignores device.
/// @note With HOTPLUG, an empty name waits for a USB arrival. A nonempty name selects a previously
///       known device. "default" is invalid for a USB slot.
/// @note The backend negotiates sample format and rate. The opened stream must accept exactly channels.
///       ALSA hw: applies that constraint to the hardware. ALSA PCM plugins can convert below the stream.
struct DevConfig
{
    std::string name;                            ///< Platform device selector.
    unsigned int device = 0;                     ///< ALSA PCM device number when expanding a bare card name.
    BandWidth bandwidth = BandWidth::Full;        ///< Graph-side sample rate.
    BlockPeriod period = BlockPeriod::INR_10MS; ///< Device batch and queue budget in milliseconds.
    std::size_t channels = 2;                     ///< Number of channels required from the opened stream.
};

/// @brief Notify hardware endpoint status changes on AudioCenter's control thread.
/// @param node Logical hardware endpoint handle.
/// @param device Active, configured, or last device name. USB arrivals supply the ALSA hardware
///               name or the UTF-8 WASAPI endpoint ID. Never null and borrowed only for this call.
/// @param online Whether the hardware is open and running.
/// @param error OK when online, or the reason for going offline.
/// @param user_data Caller pointer passed to set_device_callback().
/// @note Return promptly without throwing or calling AudioCenter control methods.
using DeviceNotifyCallback = void (*)(NodeId node, const char *device, bool online, RetCode error, void *user_data);

/// @brief Build a weighted channel map for AudioCenter::create_matrix().
/// @note Indices are zero-based and follow the direction from input to output.
///       Invalid dimensions, indices, or coefficients throw Error. Failed edits preserve the map.
class ChannelMap
{
  public:
    /// @brief Construct a silent map with the given input and output channel counts.
    /// @param input_channels Number of input channels.
    /// @param output_channels Number of output channels.
    explicit ChannelMap(std::size_t input_channels, std::size_t output_channels);

    /// @brief Route every input to the corresponding output at unity gain.
    static ChannelMap identity(std::size_t channels);
    /// @brief Pick inputs in output order. An input may appear more than once.
    /// @param input_channels Number of input channels.
    /// @param sources Input index for each output channel.
    static ChannelMap select(std::size_t input_channels, const std::vector<std::size_t> &sources);
    /// @copydoc select(std::size_t, const std::vector<std::size_t>&)
    static ChannelMap select(std::size_t input_channels, std::initializer_list<std::size_t> sources);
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
    /// @copydoc dense(std::size_t, std::size_t, const std::vector<float>&)
    static ChannelMap dense(std::size_t input_channels, std::size_t output_channels,
                            std::initializer_list<float> coefficients);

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
    /// @copydoc mix(const std::vector<std::size_t>&, std::size_t, float)
    ChannelMap &mix(std::initializer_list<std::size_t> from, std::size_t to, float gain = 1.0f);
    /// @brief Multiply the weights feeding one output by factor.
    /// @param to Output channel index.
    /// @param factor Finite linear multiplier.
    /// @return This map.
    ChannelMap &scale_output(std::size_t to, float factor);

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
    ChannelMap(std::size_t inputs, std::size_t outputs, const float *coefficients, std::size_t count);
    static ChannelMap select(std::size_t input_channels, const std::size_t *sources, std::size_t count);
    ChannelMap &mix(const std::size_t *from, std::size_t count, std::size_t to, float gain);
    float *output_row(std::size_t to);

    std::vector<float> coefficients_;
    std::size_t input_channels_;
    std::size_t output_channels_;
};

/// @brief Configure and run an audio graph.
/// @note Control calls serialize on a control thread and may block. They report validation
///       and operation failures through Error. Allocation and thread creation exceptions propagate.
class AudioCenter
{
  public:
    /// @brief Construct a graph with the given software clock period.
    /// @param period Duration of one engine tick.
    /// @throws Error RetCode::EPARAM if the period is unsupported.
    explicit AudioCenter(BlockPeriod period = BlockPeriod::INR_10MS);

    /// @brief Unbind all endpoints, finalize recordings, and stop the software clock.
    /// @pre All external calls on this instance have returned.
    ~AudioCenter() noexcept;

    AudioCenter(const AudioCenter &) = delete;
    AudioCenter &operator=(const AudioCenter &) = delete;

    /// @brief Create a hardware capture endpoint with an F32P graph output.
    /// @param config Device selection and graph sample rate, channel count, and device I/O budget.
    /// @param flags Optional recovery and access mode flags.
    /// @return A valid node handle.
    /// @note With recovery enabled, a device that fails with DEVLOST or IOFAILED can start offline.
    ///       The endpoint supplies silence while offline and retries while in the running plan.
    /// @note At most one HOTPLUG capture slot per center. A duplicate throws Error with code BUSY. An empty slot
    ///       waits for USB events. A saved name is opened at creation and can wait on DEVLOST or IOFAILED.
    ///       If the system device subscription is unavailable, creation throws Error with code IOFAILED.
    ///       Invalid flag combinations and HOTPLUG with "default" throw Error with code EPARAM.
    NodeId create_idev(const DevConfig &config = {}, DevFlags flags = DevFlags::NONE);

    /// @brief Create a hardware playback endpoint with an F32P graph input.
    /// @param config Device selection and graph sample rate, channel count, and device I/O budget.
    /// @param flags Optional recovery and access mode flags.
    /// @return A valid node handle.
    /// @note With recovery enabled, a device that fails with DEVLOST or IOFAILED can start offline.
    ///       The endpoint discards input while offline and retries while in the running plan.
    /// @note At most one HOTPLUG playback slot per center. Device selection follows create_idev().
    NodeId create_odev(const DevConfig &config = {}, DevFlags flags = DevFlags::NONE);

    /// @brief Register, replace, or clear the hardware device status callback.
    /// @param callback Function invoked on the control thread, or nullptr to clear it.
    /// @param user_data Caller context borrowed until the callback is replaced or cleared, or this AudioCenter is destroyed.
    /// @note Reports successful starts, reconnects, and switches, and runtime device failures.
    ///       Planned stops, pauses, removals, and destruction emit no offline notification.
    ///       On success the previous callback and user_data are no longer used.
    void set_device_callback(DeviceNotifyCallback callback, void *user_data = nullptr);

    /// @brief Probe an existing WAV file and create a source for its sample rate and channels.
    /// @param path Path to a readable WAV file.
    /// @param repeat Zero plays once, a positive value adds passes, and a negative value loops.
    /// @return A valid node handle.
    /// @note Restarting resumes at the next frame to read. Recreate the node to rewind.
    NodeId create_iwav(const std::string &path, int repeat = 0);

    /// @brief Create an F32P WAV player with normal (port 0) and high-priority (port 1) outputs.
    /// @param bandwidth Graph-side sample rate of both outputs.
    /// @param channels Channel count of both outputs and of WAV files played on this node.
    /// @param voices Maximum concurrent WAV files on this player, in [1, 64].
    /// @param io_period Ring sizing budget, at least one frame at bandwidth.
    /// @return A node handle. Use connect() to route either or both outputs before starting playback.
    /// @throws Error RetCode::EPARAM for an invalid spec, zero voices or a sub-frame I/O period.
    /// @throws Error RetCode::TOOLARGE if the voice count or ring capacity exceeds its limit.
    NodeId create_player(BandWidth bandwidth = BandWidth::Full, std::size_t channels = 2, std::size_t voices = 6,
                         std::chrono::microseconds io_period = std::chrono::milliseconds(10));

    /// @brief Schedule a WAV voice in the running graph without committing draft changes.
    /// @param player Handle from create_player(), with port index zero.
    /// @param path Readable WAV file with the same channel count as the player.
    /// @param repeat Zero plays once, positive values add passes, and negative values loop indefinitely.
    /// @param high_priority True routes to port 1, false to port 0. Configure downstream Mixer priority separately.
    /// @param gain Finite linear gain. A negative value follows the gain set by set_player_gain().
    /// @throws Error RetCode::EPORT, RetCode::ENODE or RetCode::ETYPE for an invalid player handle.
    /// @throws Error RetCode::ESTATE unless the player is in the running plan.
    /// @throws Error RetCode::IOFAILED or RetCode::INVFMT for an unreadable or incompatible WAV.
    /// @throws Error RetCode::BUSY when the path is already playing on this player or all voices are occupied.
    /// @throws Error RetCode::EPARAM for nonfinite gain, an empty path or a path containing NUL.
    void play(NodeId player, const std::string &path, int repeat = 0, bool high_priority = false, float gain = -1.0f);

    /// @brief Stop playback of a file on one player.
    /// @param player Handle from create_player(), with port index zero.
    /// @param path Path originally passed to play(). An idle path has no effect.
    /// @throws Error RetCode::EPORT, RetCode::ENODE or RetCode::ETYPE for an invalid player handle.
    void stop_play(NodeId player, const std::string &path);
    /// @brief Stop all voices on a player.
    /// @param player Handle from create_player(), with port index zero.
    /// @throws Error RetCode::EPORT, RetCode::ENODE or RetCode::ETYPE for an invalid player handle.
    void stop_play(NodeId player);
    /// @brief Stop playback of a file across all players.
    /// @param path Path originally passed to play(). An idle path has no effect.
    void stop_play(const std::string &path);

    /// @brief Set the global linear gain (initially 1) for voices that inherit it.
    /// @param gain Finite nonnegative linear gain.
    /// @note Playing voices ramp to the target over the next slice prepared by the reader.
    /// @throws Error RetCode::EPARAM for negative or nonfinite gain.
    void set_player_gain(float gain);

    /// @brief Create a WAV output and open its file without overwriting an existing file.
    /// @param path Target file path, used as the base name for numbered segments.
    /// @param spec WAV sample rate, channels, and one of S16LE, S24_3LE, S32LE, or F32LE.
    /// @param segment_duration Zero selects one file. Positive values select numbered segments of this audio duration.
    /// @return A valid node handle.
    /// @throws Error RetCode::BUSY if the target single file already exists.
    /// @note Stop drains buffered audio. Removal and destruction finalize the open file.
    NodeId create_owav(const std::string &path, PortSpec spec = {BandWidth::Full, 2, SampleFormat::S16LE},
                       std::chrono::seconds segment_duration = std::chrono::seconds(0));

    /// @brief Create a callback source with an F32P graph output at spec's sample rate and channel count.
    /// @param spec Fixed interleaved PCM specification (S16LE, S24_3LE, S24LE, S32LE, or F32LE).
    /// @param callback Non-null function that fills a zero-initialized output buffer on a worker thread.
    /// @param user_data Caller pointer that must stay valid while the endpoint can call the callback.
    /// @param io_period Duration used to size batches and the queue. The batch frame count rounds down.
    /// @return A valid node handle.
    NodeId create_icallback(PortSpec spec, AudioCallback callback, void *user_data = nullptr,
                            std::chrono::microseconds io_period = std::chrono::milliseconds(10));

    /// @brief Create a callback sink with an F32P graph input at spec's sample rate and channel count.
    /// @param spec Fixed interleaved PCM specification (S16LE, S24_3LE, S24LE, S32LE, or F32LE).
    /// @param callback Non-null function that receives read-only input on a worker thread.
    /// @param user_data Caller pointer that must stay valid while the endpoint can call the callback.
    /// @param io_period Duration used to size batches and the queue. The batch frame count rounds down.
    /// @return A valid node handle.
    /// @note Stop and committed pause drain buffered audio before returning. The last batch may be shorter.
    NodeId create_ocallback(PortSpec spec, AudioCallback callback, void *user_data = nullptr,
                            std::chrono::microseconds io_period = std::chrono::milliseconds(10));

    /// @brief Create a caller-driven PCM source with an F32P graph output.
    /// @param spec Fixed sample rate, channel count, and interleaved PCM format (S16LE, S24_3LE, S24LE, S32LE, or F32LE).
    /// @param io_period Burst duration budget used to size the queue.
    /// @return A valid node handle.
    NodeId create_ipush(PortSpec spec, std::chrono::microseconds io_period = std::chrono::milliseconds(10));

    /// @brief Create a caller-driven PCM sink with an F32P graph input.
    /// @param spec Fixed sample rate, channel count, and one of create_ipush()'s interleaved PCM formats.
    /// @param io_period Burst duration budget used to size the queue.
    /// @return A valid node handle.
    /// @note Stop and committed pause discard buffered frames.
    NodeId create_opull(PortSpec spec, std::chrono::microseconds io_period = std::chrono::milliseconds(10));

    /// @brief Offer interleaved PCM to a push source without waiting for queue space.
    /// @param node Handle from create_ipush(), with port index zero.
    /// @param data Borrowed PCM in the declared format, valid for this call. May be null for zero frames.
    /// @param frames Number of input frames to offer.
    /// @return Frames accepted. Resume a short write at this frame offset.
    /// @note Intended for application threads. Calls serialize per node with each other and lifecycle changes.
    ///       Handle lookup and transfer run on the calling thread.
    /// @note Returns zero when no transfer is possible, including a full queue, an inactive
    ///       endpoint, or an invalid handle, buffer, or frame count.
    std::size_t push(NodeId node, const void *data, std::size_t frames) noexcept;

    /// @brief Read available interleaved PCM from a pull sink without waiting for audio.
    /// @param node Handle from create_opull(), with port index zero.
    /// @param data Borrowed writable PCM in the declared format, valid for this call. May be null for zero frames.
    /// @param frames Maximum number of output frames to read.
    /// @return Frames written. The unwritten suffix is left intact.
    /// @note Uses the same serialization and validation as push(). Returns zero when no audio can be read.
    std::size_t pull(NodeId node, void *data, std::size_t frames) noexcept;

    /// @brief Create an F32P mixer with 1 to 64 inputs.
    /// @param bandwidth Shared input and output sample rate.
    /// @param channels Channel count per port.
    /// @param inputs Number of input ports.
    /// @return Handle of the mixer node, also its output port.
    NodeId create_mixer(BandWidth bandwidth, std::size_t channels, std::size_t inputs);
    /// @brief Create a node by copying a channel map and applying the given linear gain.
    /// @param bandwidth Shared sample rate of the input and output.
    /// @param map Channel weights, borrowed until the call returns.
    /// @param gain Finite linear gain applied to the mapped output.
    /// @return A valid node handle.
    /// @note Use ChannelMap::identity(channels) for a gain-only node.
    NodeId create_matrix(BandWidth bandwidth, const ChannelMap &map, float gain = 1.0f);

    /// @brief Create a sample rate and format converter.
    /// @param input Source port specification.
    /// @param output Destination port specification with the same channel count as input.
    /// @return A valid node handle.
    /// @note Use create_matrix() to change the channel count.
    NodeId create_convert(PortSpec input, PortSpec output);

    /// @brief Read the graph-side specification of an output port.
    /// @param port Handle selecting the source output port.
    PortSpec output_spec(NodeId port) const;

    /// @brief Stage a connection between ports with identical sample rate, channel count and sample format.
    /// @param from Source output port.
    /// @param to Destination input port.
    /// @throws Error RetCode::INVFMT if the port specifications differ.
    void connect(NodeId from, NodeId to);
    /// @brief Stage removal of the given connection.
    /// @param from Source output port.
    /// @param to Destination input port.
    void disconnect(NodeId from, NodeId to);
    /// @brief Stage removal of the connection at the destination input.
    /// @param to Destination input port.
    /// @note After commit, unpaused outputs without a source receive silence while the graph runs.
    void disconnect(NodeId to);
    /// @brief Remove a node and its connections from the draft.
    /// @param node Handle with port index zero.
    /// @note Endpoint removal unbinds immediately, including when an old plan still contains it.
    void remove(NodeId node);

    /// @brief Publish the draft and reconcile backend starts and stops while running.
    /// @note Graph preparation failure retains the current plan. If a backend fails to start
    ///       after publication, the new plan remains current and the graph stops. Hardware endpoints
    ///       with recovery enabled handle their start failures locally.
    void commit();
    /// @brief Commit pending edits, start the backends in the plan, and start the clock.
    void start();
    /// @brief Stop the backends and clock. WAV and callback outputs drain and pull sinks discard queued audio.
    /// @note Player voices close their WAV files. Fixed WAV endpoints retain their open files.
    void stop() noexcept;

    /// @brief Stage a node pause or resume for the next commit.
    /// @param node Handle with port index zero.
    /// @param paused True to pause, false to resume.
    void set_paused(NodeId node, bool paused);
    /// @brief Set a matrix's linear gain target.
    /// @param matrix Matrix handle with port index zero.
    /// @param gain Finite linear gain target.
    void set_gain(NodeId matrix, float gain);
    /// @brief Set a mixer's mute flag for the given input port.
    /// @param mixer_port Handle selecting the mixer input.
    /// @param muted True to mute the input.
    void set_muted(NodeId mixer_port, bool muted);
    /// @brief Set a mixer's high-priority flag for the given input port.
    /// @param mixer_port Handle selecting the mixer input.
    /// @param high True to give the input high priority.
    void set_high_priority(NodeId mixer_port, bool high);

    /// @brief Describe the configured graph as JSON with live backend metrics and committed execution order.
    std::string dump_json() const;

  private:
    std::unique_ptr<CommandQueue> commands_;
    std::unique_ptr<GraphService> graph_;
    std::unique_ptr<DeviceService> devices_;
    std::unique_ptr<PlayerService> players_;
};

} // namespace aereborn

#endif // AEREBORN_AUDIO_INTERFACE_H
