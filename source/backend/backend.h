#ifndef AEREBORN_BACKEND_BACKEND_H
#define AEREBORN_BACKEND_BACKEND_H

#include "aereborn.h"
#include "core/sinc_resampler.h"
#include "core/audio_types.h"
#include "plugins/endpoint.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace aereborn
{

struct OpenConfig
{
    PortSpec spec;
    std::size_t max_frames = 0; // Use the endpoint limit when the driver has no separate batch size.
};

Result<std::size_t> frames_in_period(BandWidth rate, std::chrono::microseconds period) noexcept;

/// @brief Owns endpoint occupation and the PCM workspace for external I/O.
/// @pre Unbind or destroy the backend before removing its endpoint or destroying Engine.
/// @note Serialize diagnostic queries with backend lifecycle calls and destruction.
class Backend
{
  public:
    virtual ~Backend();
    Backend(const Backend &) = delete;
    Backend &operator=(const Backend &) = delete;

    /// @brief Return a static diagnostic name for the backend and its bound direction, when known.
    virtual const char *type_name() const noexcept { return "Backend"; }

    /// @brief Emit backend-specific fields on the control thread.
    /// @note May run concurrently with I/O. Balance all nested objects and arrays before returning.
    virtual void inspect(DiagWriter & /*out*/) const {}

    /// @brief Report whether the endpoint and all working buffers are ready.
    bool bound() const noexcept { return device_spec_.channels != 0; }
    virtual bool running() const noexcept = 0;
    virtual const char *state_name() const noexcept { return running() ? "Running" : "Stopped"; }
    virtual bool is_active() const noexcept { return false; }
    virtual bool is_async() const noexcept { return false; }
    virtual float drift_ppm() const noexcept { return 0.0f; }
    /// @brief Return the runtime I/O status. Passive calls report errors directly.
    virtual RetCode last_error() const noexcept { return {}; }
    /// @brief Return the negotiated PCM specification, or an empty specification when unbound.
    PortSpec device_spec() const noexcept { return device_spec_; }
    /// @brief Return the device batch limit, or zero when unbound.
    std::size_t device_max_frames() const noexcept { return device_max_frames_; }

    /// @brief Borrow the bound graph endpoint, or return null when unbound.
    /// @note Use until unbind or destruction, subject to the endpoint lifetime contract.
    const Node *endpoint_node() const noexcept;

    /// @brief Return the endpoint layout, or an empty specification when no endpoint is claimed.
    PortSpec logical_spec() const noexcept;

    /// @brief Report whether the binding uses FIR resampling.
    bool uses_resampler() const noexcept { return resampler_.needs_fir(); }
    /// @brief Report whether the binding applies a non-identity channel map.
    bool uses_channel_map() const noexcept { return !channel_map_.empty(); }

  protected:
    Backend() = default;

    bool is_capture() const noexcept { return endpoint_ && endpoint_->is_capture(); }

    bool steady() const noexcept { return endpoint_->steady(); }
    std::size_t available() const noexcept { return endpoint_->available(); }
    std::size_t target_frames() const noexcept { return endpoint_->target_frames(); }
    std::size_t capture_free_frames() const noexcept { return endpoint_->capacity() - endpoint_->available(); }

  private:
    friend class PassiveBackend;
    friend class ActiveBackend;

    void claim(Endpoint &endpoint);
    // The adapter has validated the device rate, channels, and batch size.
    void prepare(PortSpec device, std::size_t frames, double max_rate_offset,
                 View<const float> coefficients = {});
    // Publish only after the adapter has prepared all of its resources.
    void complete_binding(PortSpec device, std::size_t frames) noexcept
    {
        device_max_frames_ = frames;
        device_spec_ = device;
    }

    void release() noexcept;

    void open_queue(bool prefill) noexcept { endpoint_->open(prefill); }
    void close_queue() noexcept;
    void close_playback_graph() noexcept { endpoint_->gate_.close(); }

    std::chrono::microseconds endpoint_period() const noexcept { return endpoint_->io_period(); }
    Result<std::size_t> endpoint_batch_limit(BandWidth rate) const noexcept;

    std::size_t logical_frames() const noexcept { return logical_frames_; }
    std::size_t tail_frames() const noexcept { return resampler_.tail_frames(); }

    void decode_to_capture(IBBlock input, double scale) noexcept;
    void flush_capture_tail(std::size_t frames) noexcept;

    std::size_t required_input(std::size_t frames, double scale = 1.0) const noexcept
    {
        return resampler_.required_input(frames, scale);
    }
    OFBlock logical_block(std::size_t frames) noexcept { return logical_planar_.block(frames); }
    std::size_t read_playback(OFBlock output) noexcept;
    OBBlock encode_from_playback(IFBlock input, OBBlock output, double scale) noexcept;

    static void validate_channels(std::size_t requested_channels, std::size_t device_channels);

    void emit_capture(IFBlock input, double scale) noexcept;

    Endpoint *endpoint_ = nullptr;
    PortSpec device_spec_;
    std::size_t device_max_frames_ = 0;
    std::size_t logical_frames_ = 0;
    SincResampler resampler_;
    Buffer device_planar_;
    Buffer logical_planar_;
    Buffer raw_planar_;
    std::vector<float> channel_map_;
};

/// @brief Caller-driven I/O without its own worker thread.
/// @note Serialize all calls, including queries and destruction, on the calling side.
class PassiveBackend : public Backend
{
  public:
    void start();
    void stop() noexcept;
    void unbind() noexcept;
    bool running() const noexcept final { return running_; }

  protected:
    ~PassiveBackend() override { unbind(); }

    PassiveBackend(PortSpec spec, const char *invalid_spec);
    void bind_pcm(Endpoint &endpoint);
    void validate_block(IBBlock block) const;

    using Backend::decode_to_capture;
    using Backend::encode_from_playback;
    using Backend::logical_block;
    using Backend::logical_frames;
    using Backend::read_playback;
    using Backend::required_input;
    const PortSpec spec_;

  private:
    bool running_ = false;
};

/// @brief Pumps PCM on a worker thread between an endpoint and a device, file, or callback.
/// @note Serialize binding, lifecycle calls, and destruction on the control side.
///       Query binding state and device specifications on that side.
/// @note Derived destructors must call unbind() before destroying resources used by I/O hooks.
class ActiveBackend : public Backend
{
  public:
    /// @brief I/O worker lifecycle state.
    enum class State { Stopped, Running, Stopping };

    /// @brief Open the driver and bind to a prepared endpoint.
    /// @param coefficients Hardware-to-graph for capture, graph-to-hardware for playback. Empty selects passthrough.
    /// @throws Error If the endpoint is unprepared, occupied, or negotiation fails.
    void bind(Endpoint &endpoint, View<const float> coefficients = {});

    /// @brief Launch the I/O worker, wait for on_start(), and bring the endpoint online.
    /// @throws Error If unbound, already running, or on_start() reports an error.
    /// @note Thread creation exceptions propagate and leave the backend bound for retry.
    void start();
    /// @brief Stop I/O, take the endpoint offline, and reset DSP/drift state.
    /// @note Sync playback closes graph writes and drains queued frames and the FIR tail before stopping.
    /// @note Keeps the endpoint bound and prepared buffers intact for fast restart.
    void stop() noexcept;
    /// @brief Stop I/O, release resources via on_close(), reset workspace, and detach the endpoint.
    void unbind() noexcept;

    /// @brief Report whether I/O is running, draining, or stopping.
    bool running() const noexcept final;
    const char *state_name() const noexcept final;
    bool is_active() const noexcept final { return true; }
    RetCode last_error() const noexcept final { return last_error_.load(std::memory_order_acquire); }

    /// @brief Read the current I/O worker state.
    State state() const noexcept { return worker_state_.load(std::memory_order_acquire); }
    /// @brief Whether this backend drains queued audio during stop.
    bool drains_on_stop() const noexcept { return !async_ && !is_capture(); }

    /// @brief Install a signal invoked by the I/O thread after it exits on its own.
    /// @pre The worker has not started or has been joined. Keep context alive until it is joined.
    /// @note The signal runs after publishing Stopped and must not throw or wait for the control thread.
    void set_exit_signal(void (*signal)(void *), void *context) noexcept;

    /// @brief Report whether the worker follows an independent device clock with ASRC.
    bool is_async() const noexcept final { return async_; }

    /// @brief Read the latest ASRC correction in ppm. Zero before correction or while offline.
    float drift_ppm() const noexcept final;

  protected:
    /// @param async True for independent hardware clocks, false for graph-clocked I/O.
    /// @param fail_on_timeout Stop an asynchronous worker when PCM I/O times out.
    explicit ActiveBackend(bool async, bool fail_on_timeout = true) noexcept
        : async_(async), fail_on_timeout_(fail_on_timeout) {}

    /// @brief Return the scheduling priority for the asynchronous I/O worker.
    virtual int io_thread_priority() const noexcept { return AUDIO_THREAD_PRIO_RT_IO; }

    /// @brief Publish an I/O failure for last_error().
    /// @pre Call from the worker or during control-side cleanup after it joins.
    void record_io_error(RetCode error) noexcept;

    /// @brief Return the rounded-up time left for the current async I/O batch, or zero at its deadline.
    /// @pre Call from an async I/O hook on the worker thread.
    int remaining_io_ms() const noexcept;

    /// @brief Open the device or file and return its negotiated interleaved PCM specification.
    /// @param requested Stream channel count and preferred sample rate.
    /// @note Runs on the control thread. Setup exceptions propagate after on_close() rolls back the open.
    virtual Result<OpenConfig> on_open(bool capture, PortSpec requested, std::chrono::microseconds target_period) = 0;

    /// @brief Finish opening the device after all binding buffers are allocated.
    virtual RetCode on_bind_ready(PortSpec) noexcept { return {}; }

    /// @brief Start the stream and acquire thread-affine resources on the I/O worker.
    /// @note Synchronized with start(); on failure, roll back before returning the error.
    virtual RetCode on_start() noexcept { return {}; }

    /// @brief Stop the stream and release worker resources after a successful on_start().
    virtual void on_stop() noexcept {}

    /// @brief Wake blocked I/O hooks promptly so they return RetCode::CANCELLED. Idempotent and non-blocking.
    /// @note Called only from control-side stop() while bound; must remain safe until on_close().
    virtual void on_cancel() noexcept {}

    /// @brief Release handles acquired in on_open() on the control thread after the worker has joined.
    /// @note Also called after a failed on_open(). Handle partial setup and unopened resources.
    virtual void on_close() noexcept {}

    /// @brief Read one batch of interleaved PCM frames (capture backends override this).
    virtual Result<std::size_t> on_read(OBBlock output) noexcept;

    /// @brief Wait until writable and return next batch size in [1, device_max_frames()].
    virtual Result<std::size_t> on_wait_writable() noexcept { return device_max_frames(); }

    /// @brief Write one batch of interleaved PCM frames (playback backends override this).
    virtual RetCode on_write(IBBlock input) noexcept;

    /// @brief Write a silent batch. The block provides scratch space for backends that need PCM bytes.
    virtual RetCode on_write_silence(OBBlock scratch) noexcept;

  private:
    std::chrono::milliseconds io_timeout() const noexcept;
    void wait_backpressure() noexcept;

    OBBlock device_block(std::size_t frames) noexcept;
    RetCode transfer_capture(std::size_t &device_frames) noexcept;
    Result<std::size_t> next_playback_batch() noexcept;
    RetCode emit_playback(IFBlock input, std::size_t device_frames, double scale) noexcept;
    RetCode transfer_playback_async(std::size_t &device_frames) noexcept;

    void run() noexcept;
    RetCode run_async() noexcept;
    RetCode run_sync_capture() noexcept;
    RetCode run_sync_playback() noexcept;
    RetCode drain_capture(bool has_input) noexcept;
    RetCode drain_playback(bool has_input) noexcept;

    const bool async_;
    const bool fail_on_timeout_;
    std::vector<std::uint8_t> device_bytes_;
    AsrcController asrc_;
    std::mutex wait_mutex_;
    std::condition_variable wait_cv_;
    std::chrono::steady_clock::time_point io_deadline_;
    std::thread worker_;
    std::atomic<State> worker_state_{State::Stopped};
    std::atomic<RetCode> last_error_{RetCode{}};
    void (*exit_signal_)(void *) = nullptr;
    void *exit_context_ = nullptr;
};

// Hardware may reopen long after the caller's ae_map has expired.
struct DeviceMap
{
    DeviceMap() noexcept = default;
    explicit DeviceMap(ae_map map);
    bool empty() const noexcept { return weights.empty(); }

    std::vector<float> weights;
    std::size_t inputs = 0;
    std::size_t outputs = 0;
};

/// @brief Hardware endpoint options. RECOVERSOFT, RECOVERHARD, and HOTPLUG are mutually exclusive.
enum class DevFlags : std::uint32_t
{
    NONE        = 0,              ///< No automatic retries. Default ALSA access is MMAP_INTERLEAVED.
    RECOVERSOFT = AE_RECOVERSOFT, ///< Wait for unavailable devices and retry I/O failures. Keep running on timeouts.
    RECOVERHARD = AE_RECOVERHARD, ///< Also recover on timeouts and reopen periodically.
    MEMCPY      = AE_MEMCPY,      ///< Force ALSA RW_INTERLEAVED. Accepted and ignored on Windows.
    HOTPLUG     = AE_HOTPLUG      ///< Dynamic USB audio slot. While running, the latest compatible arrival takes over.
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
    DeviceMap primary_map{};                 ///< Preferred stream channel map.
    DeviceMap secondary_map{};               ///< Alternate stream channel map with a distinct hardware channel count.
    SampleFormat format = SampleFormat::F32P; ///< Hardware PCM format on ALSA, or F32P to negotiate automatically.
};

struct DriverFailure
{
    const char *operation = nullptr;
    std::int32_t code = 0;
};

std::unique_ptr<ActiveBackend> make_driver(const std::string &name, const DevConfig &config);
DriverFailure driver_failure(const ActiveBackend &driver) noexcept;
bool format_driver_failure(DriverFailure failure, char *buffer, std::size_t size) noexcept;
bool matches_name(const std::string &name, const std::string &id) noexcept;
bool matches_fixed_device(const std::string &name, const std::string &id, bool capture);
void resolve_live_device_name(const ActiveBackend &driver, std::string &name);
std::chrono::milliseconds device_io_period(DevConfig &config, std::chrono::milliseconds period, bool hotplug);
const std::string &reopen_name(const std::string &configured, const std::string &arrived) noexcept;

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

} // namespace aereborn

#endif
