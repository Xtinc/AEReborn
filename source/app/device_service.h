#ifndef AEREBORN_APP_DEVICE_SERVICE_H
#define AEREBORN_APP_DEVICE_SERVICE_H

#include "aereborn.h"
#include "core/command_queue.h"
#include "device_monitor.h"
#include <memory>
#include <vector>

namespace aereborn
{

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
    DeviceMap primary_map{};                 ///< Preferred stream channel map.
    DeviceMap secondary_map{};               ///< Alternate stream channel map with a distinct hardware channel count.
    SampleFormat format = SampleFormat::F32P; ///< Hardware PCM format on ALSA, or F32P to negotiate automatically.
};

class GraphService;

/// @brief Manage hardware binding recovery and hotplug on the graph's control thread.
/// @note In the command queue's stop hook, shut down the service and destroy the graph before the service.
class DeviceService
{
  public:
    explicit DeviceService(CommandQueue &commands);
    ~DeviceService();

    NodeId create_idev(GraphService &graph, DevConfig &&config);
    NodeId create_odev(GraphService &graph, DevConfig &&config);

    void set_callback(ae_device_callback callback, void *user_data);

    /// @brief Disable notifications and stop device event delivery.
    /// @pre The command queue is executing its stop hook.
    void shutdown() noexcept;

  private:
    struct DeviceBinding;
    template <class Endpoint> NodeId create_device(GraphService &graph, DevConfig &&config);

    void ensure_monitor();
    void route_event(const RawDeviceEvent &event) noexcept;
    bool claimed_by_fixed(const std::string &name, bool capture) const;
    void schedule() noexcept;
    void service_devices() noexcept;

    CommandQueue &commands_;
    std::vector<DeviceBinding *> bindings_;
    struct HotplugSlot
    {
        DeviceBinding *binding = nullptr;
        std::string target;
    };
    HotplugSlot hotplug_[2]; // playback, capture
    std::unique_ptr<DeviceMonitor> monitor_;
    bool monitor_attempted_ = false;
    ae_device_callback notify_cb_ = nullptr;
    void *notify_user_data_ = nullptr;
    CommandQueue::Clock::time_point retry_at_ = CommandQueue::Clock::time_point::max();
};

} // namespace aereborn

#endif // AEREBORN_APP_DEVICE_SERVICE_H
