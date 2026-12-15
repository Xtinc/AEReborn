#ifndef AEREBORN_CPP_H
#define AEREBORN_CPP_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

// AEReborn C++14 API. Link against aereborn::aereborn.
// Endpoints prefixed with i feed the graph. Endpoints prefixed with o consume it.
namespace aereborn
{

// Status, audio format and node handles

/// @brief Non-throwing status code shared across engine boundaries and public APIs.
/// @note Stores a single 32-bit code without allocating.
class RetCode
{
  public:
    /// @brief Status values shared with backend workers and control callers.
    /// @note BUSY and IOFAILED avoid collisions with platform errno macros.
    enum Code : std::int32_t
    {
        FAILED = -18, ///< Generic unclassified failure
        EPARAM,       ///< Invalid argument
        EPORT,        ///< Port index out of range or nonzero port passed to node-level call
        ETYPE,        ///< Node has a different type
        ESTATE,       ///< Object is not prepared, committed, or in a valid state
        BUSY,         ///< Resource busy or control call from engine clock thread
        INPUTBUSY,    ///< Destination input port already has a source
        ENODE,        ///< Node does not belong to this engine or was removed
        ECONN,        ///< Connection does not exist
        IOFAILED,     ///< Device open, file, or underlying I/O failure
        INVFMT,       ///< Formats or port layouts do not match
        TOOLARGE,     ///< Requested capacity, frame count, or port count exceeds limit
        DUPLICATE,    ///< Name, connection or destination already exists
        CYCLE,        ///< Connection would create a feedback cycle
        DEVLOST,      ///< Audio device is no longer available
        EOS,          ///< Finite stream reached end of stream
        CANCELLED,    ///< Blocking I/O operation was cancelled
        TIMEOUT,      ///< Async I/O operation timed out

        OK = 0        ///< Success
    };

    constexpr RetCode(Code code = OK) noexcept : code_(code) {}

    /// @brief Check whether the operation returned OK.
    constexpr explicit operator bool() const noexcept { return code_ == OK; }
    /// @brief Return the stored status code.
    constexpr Code code() const noexcept { return code_; }

    friend constexpr bool operator==(RetCode lhs, RetCode rhs) noexcept { return lhs.code_ == rhs.code_; }
    friend constexpr bool operator!=(RetCode lhs, RetCode rhs) noexcept { return lhs.code_ != rhs.code_; }

    /// @brief Borrow a static message describing the status.
    constexpr const char *what() const noexcept
    {
        switch (code_)
        {
        case OK:         return "Success";
        case FAILED:     return "Operation failed";
        case EPARAM:     return "Invalid argument";
        case EPORT:      return "Port index is out of range";
        case ETYPE:      return "Node has a different type";
        case ESTATE:     return "Object is not prepared, committed, or bound";
        case BUSY:       return "The current execution context or state prevents this operation";
        case INPUTBUSY:  return "Input already has a source (use a mixer for multiple sources)";
        case ENODE:      return "Node does not belong to this engine or was removed";
        case ECONN:      return "Connection does not exist";
        case IOFAILED:   return "I/O operation failed";
        case INVFMT:     return "Formats or port layouts do not match";
        case TOOLARGE:   return "Requested capacity exceeds the supported size";
        case DUPLICATE:  return "Name, connection or destination already exists";
        case CYCLE:      return "Connection would create a feedback cycle";
        case DEVLOST:    return "Audio device is no longer available";
        case EOS:        return "End of stream";
        case CANCELLED:  return "I/O operation was cancelled";
        case TIMEOUT:    return "I/O operation timed out";
        }
        return "Unknown error code";
    }

  private:
    Code code_;
};

static_assert(sizeof(RetCode) == 4, "RetCode must remain a 4-byte value");

/// @brief Exception for AEReborn control-side validation and operation failures.
class Error : public std::runtime_error
{
  public:
    /// @brief Construct an error with the default message for the given code.
    explicit Error(RetCode code) : std::runtime_error(code.what()), code_(code) {}
    /// @brief Construct an error with a caller-supplied message copied into the exception.
    Error(RetCode code, const char *detail) : std::runtime_error(detail), code_(code) {}
    /// @copydoc Error(RetCode, const char *)
    Error(RetCode code, const std::string &detail) : std::runtime_error(detail), code_(code) {}

    /// @brief Return the failure code.
    RetCode::Code code() const noexcept { return code_.code(); }

  private:
    RetCode code_;
};

/// @brief Supported sample rates in Hz.
enum class BandWidth : std::uint32_t
{
    Unknown       = 0,
    Narrow        = 8000,
    QuarterCD     = 11025,
    Wide          = 16000,
    HalfCD        = 22050,
    SemiSuperWide = 24000,
    SuperWideband = 32000,
    CDQuality     = 44100,
    Full          = 48000
};

/// @brief Supported durations of one engine tick, in milliseconds.
enum class BlockPeriod : std::uint32_t
{
    INR_05MS = 5,
    INR_10MS = 10,
    INR_20MS = 20
};

/// @brief Sample storage format, including channel layout and byte order.
/// @note F32P stores native planar float32. All other formats store interleaved little-endian PCM.
enum class SampleFormat : std::uint32_t
{
    F32P = 0, ///< Native planar float32
    S16LE,    ///< Signed 16-bit interleaved little-endian PCM
    S24_3LE,  ///< Signed 24-bit PCM packed into 3 bytes per sample
    S24LE,    ///< Signed 24-bit PCM stored in a 4-byte slot per sample
    S32LE,    ///< Signed 32-bit interleaved little-endian PCM
    F32LE     ///< 32-bit IEEE float interleaved little-endian PCM
};

/// @brief Fixed bandwidth, channel count, and format declared by a port or PCM boundary.
/// @note Connections require all three fields to match. Each frame contains one sample per channel.
struct PortSpec
{
    constexpr PortSpec() noexcept = default;

    /// @brief Describe a fixed audio port layout.
    /// @param bandwidth Sample rate in Hz.
    /// @param channels Samples per frame, one per channel.
    /// @param format Sample layout and encoding.
    constexpr PortSpec(BandWidth bandwidth, std::size_t channels, SampleFormat format) noexcept
        : bandwidth(bandwidth), channels(channels), format(format)
    {
    }

    constexpr bool operator==(const PortSpec &other) const noexcept
    {
        return bandwidth == other.bandwidth && channels == other.channels && format == other.format;
    }
    constexpr bool operator!=(const PortSpec &other) const noexcept { return !(*this == other); }

    /// @brief Check whether bandwidth, channels, and format are valid.
    bool valid() const noexcept;

    BandWidth bandwidth = BandWidth::Unknown; ///< Sample rate.
    std::size_t channels = 0;                 ///< Channel count, or zero for an empty specification.
    SampleFormat format{};                  ///< Sample storage format.
};

/// @brief Unified 64-bit node and port handle.
/// @note High 48 bits identify the node (0 = empty/invalid). Low 16 bits select the zero-based port
///       (default 0; 0xFFFF is reserved as an out-of-range sentinel to prevent wraparound).
struct NodeId
{
    static constexpr std::uint64_t port_mask = 0xFFFFu;
    static constexpr std::uint64_t max_node = 0xFFFFFFFFFFFFull;
    static constexpr std::size_t invalid_port = static_cast<std::size_t>(port_mask); ///< Out-of-range port sentinel.

    std::uint64_t raw = 0;

    /// @brief Construct a handle from a 48-bit node identity and an optional port index.
    /// @return An empty handle if the node identity is zero or exceeds 48 bits. An out-of-range port selects invalid_port.
    static constexpr NodeId make(std::uint64_t node_id, std::size_t port_idx = 0) noexcept
    {
        if (node_id > max_node)
            return {};
        return NodeId{node_id << 16}[port_idx];
    }

    /// @brief Check whether the handle contains a nonzero node identity.
    constexpr explicit operator bool() const noexcept { return node() != 0; }
    /// @brief Return the node identity without the port index.
    constexpr std::uint64_t node() const noexcept { return raw >> 16; }
    /// @brief Return the zero-based port index or invalid_port.
    constexpr std::size_t port() const noexcept { return static_cast<std::size_t>(raw & port_mask); }
    /// @brief Return the handle for this node at port zero.
    constexpr NodeId base() const noexcept { return {raw & ~port_mask}; }

    /// @brief Select a port on this node.
    /// @return An empty handle for an empty node or a handle with invalid_port for an out-of-range index.
    constexpr NodeId operator[](std::size_t port_idx) const noexcept
    {
        if (!*this)
            return {};
        const auto port = port_idx < invalid_port ? static_cast<std::uint64_t>(port_idx) : port_mask;
        return {base().raw | port};
    }

    constexpr bool operator==(NodeId other) const noexcept { return raw == other.raw; }
    constexpr bool operator!=(NodeId other) const noexcept { return raw != other.raw; }
    constexpr bool operator<(NodeId other) const noexcept { return raw < other.raw; }
};

static_assert(sizeof(NodeId) == 8, "NodeId must remain an 8-byte value");

// Graph and lifecycle

/// @brief Own an audio graph, its control thread, and its runtime lifecycle.
/// @note Control calls serialize on a control thread and may block. Graph operations and node
///       creation report validation and operation failures through Error. Runtime commands with
///       a RetCode result report those failures as statuses. Allocation and thread creation
///       exceptions propagate.
class AudioCenter
{
  public:
    /// @brief Construct a graph and bind its local loopback control/diagnostics server.
    /// @param diag_port Local loopback TCP port on 127.0.0.1. Pass 0 to let the system choose a free port.
    ///                  If startup fails (e.g. port already in use) or AEREBORN_DIAG=0 is set, an error is logged
    ///                  on startup failure, the server stays unavailable, and diag_port() returns 0.
    /// @param period Duration of one engine tick (5, 10, or 20 ms).
    /// @throws Error RetCode::EPARAM if the period is unsupported.
    explicit AudioCenter(std::uint16_t diag_port, BlockPeriod period = BlockPeriod::INR_10MS);

    /// @brief Stop the graph and release all its nodes and endpoints.
    /// @pre All external calls on this instance have returned.
    ~AudioCenter() noexcept;

    AudioCenter(const AudioCenter &) = delete;
    AudioCenter &operator=(const AudioCenter &) = delete;

    /// @brief Return the bound loopback TCP port of the diagnostics server, or zero if unavailable or disabled.
    std::uint16_t diag_port() const noexcept;

    /// @brief Assign or clear a unique case-sensitive UTF-8 name on a draft node (port 0).
    /// @note Does not modify draft commit state. Names allow up to 4091 UTF-8 bytes without control
    ///       or bidi override characters. Pass an empty string to make the node anonymous.
    /// @throws Error EPORT for nonzero port, ENODE if absent, EPARAM for invalid UTF-8/control chars,
    ///               TOOLARGE for names over 4091 bytes, or DUPLICATE if another node already uses the name.
    void set_name(NodeId node, const std::string &name);

    /// @brief Find a draft node by its exact, case-sensitive UTF-8 name.
    /// @throws Error EPARAM for empty or invalid names, TOOLARGE for long names, or ENODE if absent.
    NodeId find_node(const std::string &name) const;

    /// @brief Read the graph-side specification of an output port.
    /// @param port Handle selecting the source output port.
    PortSpec output_spec(NodeId port) const;

    /// @brief Stage a connection between ports with identical sample rate, channel count and sample format.
    /// @param from Source output port.
    /// @param to Destination input port.
    /// @throws Error RetCode::INVFMT if the port specifications differ.
    void connect(NodeId from, NodeId to);
    /// @brief Stage removal of the connection at the destination input.
    /// @param to Destination input port.
    /// @note After commit, unpaused outputs without a source receive silence while the graph runs.
    void disconnect(NodeId to);

    /// @brief Remove a node and its connections from the draft.
    /// @param node Handle with port index zero.
    /// @note Endpoint removal unbinds immediately, including when an old plan still contains it.
    void remove(NodeId node);

    /// @brief Publish the draft and reconcile backend starts and stops while running.
    /// @note Graph preparation failure retains the current plan. Unavailable fixed hardware endpoints
    ///       enter the new plan offline and the graph keeps running. If a backend throws during live
    ///       activation, the old plan keeps running and pending edits can be retried.
    void commit();

    /// @brief Commit pending edits, start the backends in the plan, and start the clock.
    /// @note Unavailable fixed hardware endpoints enter the running plan offline.
    void start();

    /// @brief Stop the backends and clock.
    /// @note Each endpoint follows its own drain and resource lifetime rules.
    void stop() noexcept;

    /// @brief Stage a node pause or resume for the next commit.
    /// @param node Handle with port index zero.
    /// @param paused True to pause, false to resume.
    void set_paused(NodeId node, bool paused);

  private:
    friend struct CenterAccess;

    struct State;
    std::unique_ptr<State> state_;
};

// Mixing, routing and conversion

/// @brief Build a weighted channel map for a matrix node or hardware stream.
/// @note Indices are zero-based and follow the direction from input to output.
///       Invalid dimensions, indices, or coefficients throw Error. Failed edits and copies preserve the map.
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

    ChannelMap(const ChannelMap &) = default;
    ChannelMap(ChannelMap &&other) noexcept;
    ChannelMap &operator=(const ChannelMap &other);
    ChannelMap &operator=(ChannelMap &&other) noexcept;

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
    ChannelMap &route(std::size_t from, std::size_t to, float weight = 1.0f);
    /// @brief Replace an output's weights with gain divided equally among distinct inputs.
    /// @param from Nonempty list of distinct input channel indices.
    /// @param to Output channel index.
    /// @param gain Finite total linear gain.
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

/// @brief Create an F32P mixer with 1 to 64 inputs.
/// @param bandwidth Shared input and output sample rate.
/// @param channels Channel count per port.
/// @param inputs Number of input ports.
/// @return Handle of the mixer node, also its output port.
NodeId create_mixer(AudioCenter &center, BandWidth bandwidth = BandWidth::Full,
                    std::size_t channels = 2, std::size_t inputs = 8);

/// @brief Create a node by copying a channel map and applying the given linear gain.
/// @param gain Finite linear gain applied to the mapped output.
/// @note Use ChannelMap::identity(channels) for a gain-only node.
NodeId create_matrix(AudioCenter &center, BandWidth bandwidth, const ChannelMap &map, float gain = 1.0f);

/// @brief Create an F32P sample rate converter.
/// @note Use create_matrix() to change the channel count.
NodeId create_convert(AudioCenter &center, BandWidth from, BandWidth to, std::size_t channels = 2);

/// @brief Create a normalized LMS adaptive filter with primary (port 0) and reference (port 1) F32P inputs.
/// @param bandwidth Shared input and output sample rate.
/// @param channels Channel count per port (one independent filter per channel).
/// @param filter_length Number of FIR taps per channel, in [1, 4096].
/// @throws Error RetCode::TOOLARGE if the tap limit is exceeded or rate (Hz) * channels * max(64, filter_length)
///         exceeds 48000 * 4096 (at 48 kHz, up to 2048 taps per stereo channel).
/// @return Handle of the filter node, also its primary input (port 0) and residual output (port 0).
///         Connect the reference signal to node[1].
NodeId create_nlms(AudioCenter &center, BandWidth bandwidth = BandWidth::Full,
                   std::size_t channels = 2, std::size_t filter_length = 64);

/// @brief Set a Matrix node's linear gain target.
/// @param matrix Matrix handle with port index zero.
/// @param gain Finite linear gain target.
RetCode set_gain(AudioCenter &center, NodeId matrix, float gain);

/// @brief Mute or unmute a node's input port without modifying draft state.
/// @param input Handle selecting the node and zero-based input port.
/// @param muted True to silence the input port on subsequent blocks.
RetCode set_imute(AudioCenter &center, NodeId input, bool muted);

/// @brief Mute or unmute a node's output port without modifying draft state.
/// @param output Handle selecting the node and zero-based output port.
/// @param muted True to silence the output port on subsequent blocks.
RetCode set_omute(AudioCenter &center, NodeId output, bool muted);

/// @brief Set high priority on one mixer input.
RetCode set_high_priority(AudioCenter &center, NodeId mixer_port, bool high);

// Hardware devices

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
///       the stream. When format is F32P (default), ALSA negotiates interleaved PCM from S16LE upward
///       (S16LE, S24LE, S24_3LE, S32LE, F32LE); setting an interleaved PCM format requests that exact
///       ALSA format without fallback. WASAPI always uses the shared-mode mix format and ignores format.
struct DevConfig
{
    std::string name;                         ///< Platform device selector.
    BandWidth bandwidth = BandWidth::Full;    ///< Graph-side sample rate.
    std::size_t channels = 0;                 ///< Graph-side channel count, or zero to select it automatically.
    DevFlags flags = DevFlags::NONE;          ///< Recovery and ALSA access mode flags.
    ChannelMap primary_map{};                 ///< Preferred stream channel map.
    ChannelMap secondary_map{};               ///< Alternate stream channel map with a distinct hardware channel count.
    SampleFormat format = SampleFormat::F32P; ///< Hardware PCM format on ALSA, or F32P to negotiate automatically.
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
/// @note An unavailable fixed device can be created and started offline, even with DevFlags::NONE.
///       Offline capture supplies inactive silence. Recovery flags enable automatic retries for
///       unavailable devices or I/O failures while in the running plan. Restarting retries an offline device.
/// @note Each center supports one HOTPLUG slot per direction. The slot subscribes on creation,
///       tries the last USB target at start, then scans for compatible devices or waits for an arrival.
/// @throws Error RetCode::EPARAM for invalid configuration, RetCode::BUSY for a duplicate HOTPLUG slot,
///               or RetCode::IOFAILED if hardware audio or device events are unavailable.
NodeId create_idev(AudioCenter &center, const DevConfig &config = {});

/// @brief Create a hardware playback endpoint with an F32P graph input.
/// @note Offline playback discards input. Device selection and retry rules follow create_idev().
NodeId create_odev(AudioCenter &center, const DevConfig &config = {});

/// @brief Register, replace, or clear the hardware device status callback.
/// @param callback Function invoked on the control thread, or nullptr to clear it.
/// @param user_data Caller context borrowed until the callback is replaced or cleared, or this AudioCenter is destroyed.
/// @note Reports successful starts, reconnects, switches, and runtime device failures.
///       A fixed device that enters the running plan offline reports its failure after start() or commit().
///       A HOTPLUG slot waiting at startup emits no status notification until it opens a device.
///       Planned stops, pauses, removals, and destruction emit no offline notification.
///       On success the previous callback and user_data are no longer used.
void set_device_callback(AudioCenter &center, DeviceNotifyCallback callback, void *user_data = nullptr);

// Application PCM

/// @brief Fill a borrowed, zero-initialized interleaved buffer on the source worker.
/// @note Return without throwing or calling AudioCenter control methods.
using ICallback = void (*)(void *output, std::size_t frames, PortSpec spec, void *user_data);

/// @brief Consume a borrowed interleaved buffer on the sink worker.
/// @note Return without throwing or calling AudioCenter control methods.
using OCallback = void (*)(const void *input, std::size_t frames, PortSpec spec, void *user_data);

/// @brief Create a callback source with an F32P graph output at spec's sample rate and channel count.
/// @param spec Interleaved PCM specification. The graph uses its rate and channel count.
/// @param callback Non-null worker callback.
/// @param user_data Borrowed until the endpoint is removed or the center is destroyed.
/// @param frames Batch size, or zero for the largest block at the engine period.
NodeId create_icallback(AudioCenter &center, PortSpec spec, ICallback callback, void *user_data = nullptr,
                        std::size_t frames = 0);

/// @brief Create a callback sink with an F32P graph input at spec's sample rate and channel count.
/// @note The arguments follow create_icallback().
/// @note Stop and committed pause drain buffered audio before returning. The last batch may be shorter.
NodeId create_ocallback(AudioCenter &center, PortSpec spec, OCallback callback, void *user_data = nullptr,
                        std::size_t frames = 0);

/// @brief Create a caller-driven PCM source with an F32P graph output.
/// @param spec Interleaved PCM specification. The graph uses its rate and channel count.
NodeId create_ipush(AudioCenter &center, PortSpec spec = {BandWidth::Full, 2, SampleFormat::S16LE});

/// @brief Create a caller-driven PCM sink with an F32P graph input.
/// @note Stop and committed pause discard buffered frames.
NodeId create_opull(AudioCenter &center, PortSpec spec = {BandWidth::Full, 2, SampleFormat::S16LE});

/// @brief Offer interleaved PCM to a push source without waiting for queue space.
/// @param node Handle from create_ipush(), with port index zero.
/// @param data Borrowed PCM in the declared format, valid for this call. May be null for zero frames.
/// @param frames Number of input frames to offer.
/// @return Frames accepted. Resume a short write at this frame offset.
/// @note Calls run on the application thread and serialize per node with other transfers and lifecycle
///       changes. A full queue, inactive node, or invalid arguments yield zero.
std::size_t push(AudioCenter &center, NodeId node, const void *data, std::size_t frames) noexcept;

/// @brief Read available interleaved PCM from a pull sink without waiting for audio.
/// @param node Handle from create_opull(), with port index zero.
/// @param data Borrowed writable PCM in the declared format, valid for this call. May be null for zero frames.
/// @param frames Maximum number of output frames to read.
/// @return Frames written. The unwritten suffix is left intact.
/// @note Uses the same serialization and validation as push(). Returns zero when no audio can be read.
std::size_t pull(AudioCenter &center, NodeId node, void *data, std::size_t frames) noexcept;

// WAV files and players

/// @brief Probe an existing WAV file and create a source for its sample rate and channels.
/// @param repeat Zero plays once, a positive value adds passes, and a negative value loops.
/// @throws Error RetCode::EPARAM if the path contains NUL.
/// @note Restarting resumes at the next frame to read. Recreate the node to rewind.
NodeId create_iwav(AudioCenter &center, const std::string &path, int repeat = 0);

/// @brief Create a WAV output and open its file, overwriting an existing single-file target.
/// @param path Target file path, used as the base name for numbered segments.
/// @param spec WAV sample rate, channels, and one of S16LE, S24_3LE, S32LE, or F32LE.
/// @param segment_duration Zero selects one file. Positive values select numbered segments of this audio duration
///                         and skip existing files.
/// @throws Error RetCode::EPARAM if the path contains NUL.
/// @note Stop drains buffered audio. Removal and destruction finalize the open file.
NodeId create_owav(AudioCenter &center, const std::string &path, PortSpec spec = {BandWidth::Full, 2, SampleFormat::S16LE},
                   std::chrono::seconds segment_duration = std::chrono::seconds(0));

/// @brief Create an independent F32P WAV player with normal (port 0) and high-priority (port 1) outputs.
/// @note Connect either or both outputs before starting playback.
NodeId create_player(AudioCenter &center, BandWidth bandwidth = BandWidth::Full, std::size_t channels = 2);

/// @brief Schedule a WAV voice in the running graph without committing draft changes.
/// @param path Readable WAV file. Mono files are copied to every output channel.
/// @param repeat Zero plays once, positive values add passes, and negative values loop indefinitely.
/// @param high_priority True routes to port 1, false to port 0. Configure downstream Mixer priority separately.
/// @param gain Finite nonnegative linear gain for this voice.
/// @return OK when accepted, ESTATE outside the running plan, IOFAILED or INVFMT for an unreadable or
///         incompatible WAV, BUSY for an active path or full player, or a validation error.
/// @note Empty paths, paths containing NUL, and invalid gains return EPARAM. Later read failures are logged.
///       Allocation and thread creation exceptions propagate.
RetCode play(AudioCenter &center, NodeId player, const std::string &path,
             int repeat = 0, bool high_priority = false, float gain = 1.0f);

/// @brief Stop a file or all voices on the selected player.
/// @param path Path originally passed to play(), or empty to stop all voices. An idle path has no effect.
/// @return OK on success, including an idle path, or the handle or control error.
RetCode stop_play(AudioCenter &center, NodeId player, const std::string &path = {});

// Network audio

/// @brief Wire audio codec for a network sender.
enum class NetCodec : std::uint8_t { Pcm = 0, Opus = 1 };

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

/// @brief Create a PCM or Opus sender with one mono or stereo F32P input.
/// @throws Error RetCode::ESTATE if the network service has yet to be configured.
/// @throws Error RetCode::BUSY if the send token is in use in this center.
/// @throws Error RetCode::INVFMT if the codec is unavailable or does not support the sample rate.
NodeId create_onet(AudioCenter &center, std::uint8_t send_token,
                   BandWidth bandwidth = BandWidth::Full, std::size_t channels = 2,
                   NetCodec codec = NetCodec::Pcm);

/// @brief Add a UDP destination identified by its IPv4 address, port, and receive token.
RetCode add_net_destination(AudioCenter &center, NodeId sender, const NetDestination &dest);

/// @brief Remove exactly one destination. A missing target returns ECONN.
RetCode remove_net_destination(AudioCenter &center, NodeId sender, const NetDestination &dest);

/// @brief End all outgoing streams and remove all destinations.
RetCode clear_net_destinations(AudioCenter &center, NodeId sender);

/// @brief Mark outgoing packets as high priority.
RetCode set_net_priority(AudioCenter &center, NodeId sender, bool high);

/// @brief Create a network receiver with mono or stereo F32P outputs for normal (0) and high (1) priority.
/// @note For ducking, connect output 1 to a mixer input marked high priority.
/// @throws Error RetCode::ESTATE if the network service has yet to be configured.
/// @throws Error RetCode::BUSY if the receive token is in use in this center.
NodeId create_inet(AudioCenter &center, std::uint8_t recv_token,
                   BandWidth bandwidth = BandWidth::Full, std::size_t channels = 2);

/// @brief Add or remove a remote source mute rule. Any matching rule keeps a source muted.
/// @return OK on success, or EPARAM if either nonempty address is not a valid IPv4 address.
///         Other validation or operation errors are also returned.
RetCode set_net_muted(AudioCenter &center, NodeId receiver, const NetSourceId &source, bool muted);

} // namespace aereborn

#endif // AEREBORN_CPP_H
