#ifndef AEREBORN_APP_AUDIO_CENTER_H
#define AEREBORN_APP_AUDIO_CENTER_H

#include "device_service.h"
#include "graph_service.h"
#include "player_service.h"
#include "net/net_protocol.h"
#include <memory>

namespace aereborn
{

class DiagService;
class NetService;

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

    // Graph and device bindings are created and released on the command worker.
    // Only caller-driven PCM transfers may look up a binding off that thread.
    mutable CommandQueue commands;
    PlayerService player;
    std::unique_ptr<DeviceService> devices;
    std::unique_ptr<GraphService> graph;

    /// @brief Bind the network service to a UDP port and set its unicast IPv4 session address.
    /// @param listen_port Local UDP port, or zero to let the system choose a port.
    /// @param session_ip IPv4 address written to outgoing packet headers.
    /// @return The bound UDP port.
    /// @note With the same session address, passing zero or the bound port reuses the existing binding.
    /// @throws Error RetCode::EPARAM for an invalid, unspecified, multicast, or broadcast IPv4.
    /// @throws Error RetCode::IOFAILED if the UDP port cannot be bound.
    /// @throws Error RetCode::BUSY if already configured and given a different nonzero port or session address.
    std::uint16_t configure_network(std::uint16_t listen_port, const std::string &session_ip);

    // These operations run on the command worker.
    std::string dump_json();
    NetService &net();

    template <class Fn> RetCode status(Fn &&fn)
    {
        return commands.sync([&]() -> RetCode {
            try
            {
                fn();
                return RetCode::OK;
            }
            catch (const Error &error)
            {
                return error.code();
            }
        });
    }

  private:
    std::unique_ptr<NetService> network_;
    std::unique_ptr<DiagService> diag_;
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
/// @note Use a square map with null weights for a gain-only node.
NodeId create_matrix(AudioCenter &center, BandWidth bandwidth, ae_map map, float gain = 1.0f);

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

/// @brief Create a hardware capture endpoint with an F32P graph output.
/// @note An unavailable fixed device can be created and started offline, even with DevFlags::NONE.
///       Offline capture supplies inactive silence. Recovery flags enable automatic retries for
///       unavailable devices or I/O failures while in the running plan. Restarting retries an offline device.
/// @note Each center supports one HOTPLUG slot per direction. The slot subscribes on creation,
///       tries the last USB target at start, then scans for compatible devices or waits for an arrival.
/// @throws Error RetCode::EPARAM for invalid configuration, RetCode::BUSY for a duplicate HOTPLUG slot,
///               or RetCode::IOFAILED if hardware audio or device events are unavailable.
NodeId create_idev(AudioCenter &center, DevConfig config = {});

/// @brief Create a hardware playback endpoint with an F32P graph input.
/// @note Offline playback discards input. Device selection and retry rules follow create_idev().
NodeId create_odev(AudioCenter &center, DevConfig config = {});

/// @brief Register, replace, or clear the hardware device status callback.
/// @param callback Function invoked on the control thread, or nullptr to clear it.
/// @param user_data Caller context borrowed until the callback is replaced or cleared, or this AudioCenter is destroyed.
/// @note Reports successful starts, reconnects, switches, and runtime device failures.
///       A fixed device that enters the running plan offline reports its failure after start() or commit().
///       A HOTPLUG slot waiting at startup emits no status notification until it opens a device.
///       Planned stops, pauses, removals, and destruction emit no offline notification.
///       On success the previous callback and user_data are no longer used.
void set_device_callback(AudioCenter &center, ae_device_callback callback, void *user_data = nullptr);

// Application PCM

inline ae_spec describe(PortSpec spec)
{
    return {uint32_t(spec.bandwidth), spec.channels, uint32_t(spec.format)};
}

/// @brief Create a callback source with an F32P graph output at spec's sample rate and channel count.
/// @param spec Interleaved PCM specification. The graph uses its rate and channel count.
/// @param callback Non-null worker callback.
/// @param user_data Borrowed until the endpoint is removed or the center is destroyed.
/// @param frames Batch size, or zero for the largest block at the engine period.
NodeId create_icallback(AudioCenter &center, PortSpec spec, ae_icallback callback, void *user_data = nullptr,
                        std::size_t frames = 0);

/// @brief Create a callback sink with an F32P graph input at spec's sample rate and channel count.
/// @note The arguments follow create_icallback().
/// @note Stop and committed pause drain buffered audio before returning. The last batch may be shorter.
NodeId create_ocallback(AudioCenter &center, PortSpec spec, ae_ocallback callback, void *user_data = nullptr,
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

#endif // AEREBORN_APP_AUDIO_CENTER_H
