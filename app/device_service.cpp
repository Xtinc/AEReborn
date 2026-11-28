#include "device_service.h"
#include "device_monitor.h"
#include "diag/inspect.h"
#include "graph_service.h"
#include "plugins/endpoint.h"
#if defined(AEREBORN_HAS_ALSA)
#include "backend/alsa_backend.h"
#elif WINDOWS_OS_ENVIRONMENT
#include "backend/wasapi_backend.h"
#endif
#include <algorithm>
#include <cassert>
#include <new>
#include <type_traits>
#include <utility>

namespace aereborn
{
namespace
{

constexpr auto recovery_flags = DevFlags::RECOVERSOFT | DevFlags::RECOVERHARD;
constexpr auto managed_flags = recovery_flags | DevFlags::HOTPLUG;
constexpr auto health_interval = std::chrono::seconds(1);
constexpr auto reset_interval = std::chrono::minutes(30);

bool device_unavailable(RetCode code) noexcept
{
    return code == RetCode::DEVLOST || code == RetCode::IOFAILED;
}

DevConfig normalize_config(DevConfig config, DevFlags flags)
{
#if defined(AEREBORN_HAS_ALSA)
    if (!config.name.empty() || !has_flag(flags, DevFlags::HOTPLUG))
        config.name = AlsaBackend::normalize_device_name(std::move(config.name), config.device);
#else
    (void)flags;
#endif
    return config;
}

bool matches_name(const std::string &name, const std::string &id) noexcept
{
#if defined(AEREBORN_HAS_ALSA)
    if (name.compare(0, 7, "plughw:") == 0 && id.compare(0, 3, "hw:") == 0)
        return name.compare(7, std::string::npos, id, 3, std::string::npos) == 0;
#endif
    return name == id;
}

} // namespace

struct DeviceService::DeviceBinding final : NodeBinding
{
    using Clock = CommandQueue::Clock;
    enum class Status { Stopped, Online, Waiting, Failed };

    DeviceBinding(DeviceService &service, const DevConfig &config, DevFlags flags)
        : service_(service), config_(normalize_config(config, flags)), flags_(flags),
          device_(config_.name), target_device_(hotplug() ? config_.name : std::string{})
    {
    }

    void attach(NodeId id) noexcept { id_ = id; }

    void bind(Capture &node)
    {
        capture_ = &node;
        bind_initial();
    }

    void bind(Playback &node)
    {
        playback_ = &node;
        bind_initial();
    }

    const Backend *backend() const noexcept override { return driver_.get(); }

    bool hotplug() const noexcept { return has_flag(flags_, DevFlags::HOTPLUG); }
    bool recovers() const noexcept { return (flags_ & recovery_flags) != DevFlags::NONE; }
    bool managed() const noexcept { return (flags_ & managed_flags) != DevFlags::NONE; }
    bool is_capture() const noexcept { return capture_ != nullptr; }
    bool online() const noexcept { return status_ == Status::Online; }
    bool uses_default() const noexcept { return config_.name.empty() || config_.name == "default"; }

    DeviceStatus device_status() const noexcept
    {
        auto status = status_;
        auto error = last_error_;
        if (online() && !driver_->running())
        {
            error = worker_error();
            status = failure_status(error);
        }
        constexpr const char *names[] = {"stopped", "online", "waiting", "failed"};
        return {names[static_cast<unsigned>(status)], error, device_.c_str()};
    }

    void start() override
    {
        if (hotplug() && target_device_.empty())
            status_ = Status::Waiting;
        else
            start_driver(hotplug() ? target_device_ : config_.name);
        if (needs_poll())
            service_.ensure_poll();
        started_ = online();
    }

    void publish_start() noexcept
    {
        if (started_)
        {
            started_ = false;
            notify(true);
        }
    }

    void stop() noexcept override
    {
        status_ = Status::Stopped;
        started_ = false;
        if (driver_)
        {
            driver_->stop();
            const auto error = driver_->last_error();
            if (!error)
                last_error_ = error;
            if (!error || hotplug() || uses_default())
                driver_.reset();
        }
    }

    void unbind() noexcept override
    {
        if (id_)
        {
            service_.devices_.erase(id_);
            id_ = {};
        }
        driver_.reset();
    }

    bool needs_poll() const noexcept
    {
        if (online())
            return managed() || service_.notify_cb_;
        return status_ == Status::Waiting && recovers();
    }

    void poll(Clock::time_point now) noexcept
    {
        if (online() && needs_poll())
        {
            if (!driver_->running())
                go_offline(worker_error());
            else if (strict() && now >= reset_at_)
            {
                driver_.reset();
                if (!start_driver(config_.name))
                    notify(false);
                return;
            }
        }
        if (status_ == Status::Waiting && recovers())
            retry(config_.name);
    }

    bool holds(const std::string &id) const noexcept
    {
        return driver_ && matches_name(device_, id);
    }

    bool selects(const std::string &id) const
    {
        if (holds(id))
            return true;
        if (uses_default())
            return false;
        if (matches_name(config_.name, id))
            return true;
#if WINDOWS_OS_ENVIRONMENT
        return WasapiBackend::resolve_device_id(config_.name, is_capture()) == id;
#else
        return false;
#endif
    }

    bool fixed_arrival(const RawDeviceEvent &event, bool check_claim)
    {
        const auto waiting = status_ == Status::Waiting && recovers();
        if (event.action == RawDeviceAction::DefaultChanged)
        {
            if (waiting && uses_default())
                retry(config_.name);
            return false;
        }

        const auto reconnect = waiting && !uses_default();
        if ((!reconnect && !check_claim) || !selects(event.device_id))
            return false;
        if (reconnect)
        {
#if WINDOWS_OS_ENVIRONMENT
            retry(event.device_id);
#else
            retry(config_.name);
#endif
        }
        // The fixed endpoint keeps its claim even when reopening fails.
        return true;
    }

    void removed(const std::string &id) noexcept
    {
        const auto bound = holds(id);
        if (hotplug() && (bound || matches_name(target_device_, id)))
            target_device_.clear();
        if (bound)
            go_offline(RetCode::DEVLOST);
    }

    bool wants_usb(const RawDeviceEvent &event) const noexcept
    {
        if (event.action == RawDeviceAction::Changed)
            return status_ == Status::Waiting;
        if (status_ == Status::Stopped)
            return target_device_ != event.device_id;
        return !online() || !matches_name(device_, event.device_id) || !driver_->running();
    }

    void select_usb(const std::string &id)
    {
        if (status_ == Status::Stopped)
        {
            target_device_ = id;
            driver_.reset();
            return;
        }

        service_.ensure_poll();
        const auto was_online = online();
        driver_.reset();
        if (start_driver(id, /*check_claim=*/false))
            notify(true);
        else if (was_online && (matches_name(device_, id) || !start_driver(device_)))
            notify(false);
    }

  private:
    bool strict() const noexcept { return has_flag(flags_, DevFlags::RECOVERHARD); }

    void bind_initial()
    {
        if (hotplug() && (config_.name.empty() || service_.claimed_by_fixed(config_.name, is_capture())))
            return;
        try
        {
            open_driver(config_.name, /*start=*/false);
        }
        catch (const Error &error)
        {
            if (!managed() || !device_unavailable(error.code()))
                throw;
            last_error_ = error.code();
        }
    }

    void open_driver(std::string name, bool start)
    {
#if defined(AEREBORN_HAS_ALSA) || WINDOWS_OS_ENVIRONMENT
        const auto fail_on_timeout = (flags_ & (DevFlags::RECOVERSOFT | DevFlags::HOTPLUG)) == DevFlags::NONE;
#if defined(AEREBORN_HAS_ALSA)
        auto driver = std::make_unique<AlsaBackend>(name, config_.device, !has_flag(flags_, DevFlags::MEMCPY),
                                                    fail_on_timeout);
#else
        auto driver = std::make_unique<WasapiBackend>(name, fail_on_timeout);
#endif
        if (capture_)
            driver->bind(*capture_);
        else
            driver->bind(*playback_);
#if WINDOWS_OS_ENVIRONMENT
        auto id = driver->endpoint_id();
        if (!id.empty())
            name = std::move(id);
#endif
        if (start)
            driver->start();
        if (hotplug() && target_device_ != name)
            target_device_ = name;
        device_ = std::move(name);
        driver_ = std::move(driver);
#else
        (void)name;
        (void)start;
        throw Error(RetCode::IOFAILED);
#endif
    }

    RetCode start_driver(const std::string &name, bool check_claim = true)
    {
        try
        {
            if (check_claim && hotplug() && service_.claimed_by_fixed(name, is_capture()))
                throw Error(RetCode::BUSY);
            if (driver_)
                driver_->start();
            else
                open_driver(name, /*start=*/true);
            if (strict())
                reset_at_ = Clock::now() + reset_interval;
            last_error_ = {};
            status_ = Status::Online;
        }
        catch (const Error &error)
        {
            fail(error.code());
            if (!managed())
                throw;
        }
        catch (const std::bad_alloc &)
        {
            fail(RetCode::TOOLARGE);
            if (!managed())
                throw;
        }
        catch (...)
        {
            fail(RetCode::FAILED);
            if (!managed())
                throw;
        }
        return last_error_;
    }

    void retry(const std::string &name) noexcept
    {
        if (start_driver(name))
            notify(true);
    }

    RetCode worker_error() const noexcept
    {
        const auto error = driver_->last_error();
        return error ? RetCode::IOFAILED : error.code();
    }

    Status failure_status(RetCode error) const noexcept
    {
        return hotplug() || (recovers() && (device_unavailable(error) || (strict() && error == RetCode::TIMEOUT)))
                   ? Status::Waiting : Status::Failed;
    }

    void fail(RetCode error) noexcept
    {
        driver_.reset();
        last_error_ = error;
        status_ = failure_status(error);
    }

    void go_offline(RetCode error) noexcept
    {
        driver_.reset();
        last_error_ = error;
        if (online())
        {
            status_ = failure_status(error);
            notify(false);
        }
    }

    void notify(bool online) const noexcept
    {
        service_.notify(id_, device_, online, last_error_);
    }

    DeviceService &service_;
    const DevConfig config_;
    const DevFlags flags_;
    std::string device_;        // Current or last successfully opened device. Starts with the configured name.
    std::string target_device_; // Candidate for the next HOTPLUG start.
    NodeId id_;
    Capture *capture_ = nullptr;
    Playback *playback_ = nullptr;
    std::unique_ptr<ActiveBackend> driver_;
    RetCode last_error_;
    Status status_ = Status::Stopped;
    bool started_ = false;
    Clock::time_point reset_at_;
};

DeviceService::DeviceService(CommandQueue &commands, GraphService &graph)
    : commands_(commands), graph_(graph)
{
}

DeviceService::~DeviceService()
{
    assert(devices_.empty() && !monitor_ && !poll_timer_ && pending_arrivals_.empty());
}

void DeviceService::ensure_monitor()
{
    if (monitor_attempted_)
        return;
#if defined(AEREBORN_HAS_UDEV) || WINDOWS_OS_ENVIRONMENT
    auto monitor = std::make_unique<DeviceMonitor>();
    if (monitor->start([this](RawDeviceEvent event) {
            commands_.post([this, event = std::move(event)]() mutable noexcept {
                receive_event(std::move(event));
            });
        }))
        monitor_ = std::move(monitor);
#endif
    monitor_attempted_ = true;
}

template <class Endpoint> NodeId DeviceService::create_device(const DevConfig &config, DevFlags flags)
{
    assert(commands_.on_thread());
    constexpr auto known_flags = managed_flags | DevFlags::MEMCPY;
    const auto mode = flags & managed_flags;
    const auto hotplug = mode == DevFlags::HOTPLUG;
    if (!is_block_period(config.period) || config.name.find('\0') != std::string::npos ||
        (flags & known_flags) != flags ||
        (mode != DevFlags::NONE && mode != DevFlags::RECOVERSOFT && mode != DevFlags::RECOVERHARD && !hotplug) ||
        (hotplug && config.name == "default"))
        throw Error(RetCode::EPARAM);

    const std::chrono::milliseconds period(static_cast<std::uint32_t>(config.period));
    auto endpoint = std::make_unique<Endpoint>(config.bandwidth, config.channels, period);
    constexpr auto capture = std::is_same<Endpoint, Capture>::value;
    if (hotplug && std::any_of(devices_.begin(), devices_.end(), [capture](const auto &entry) {
            return entry.second->hotplug() && entry.second->is_capture() == capture;
        }))
        throw Error(RetCode::BUSY);
#if !defined(AEREBORN_HAS_ALSA) && !WINDOWS_OS_ENVIRONMENT
    throw Error(RetCode::IOFAILED);
#endif

    if (mode != DevFlags::NONE)
        ensure_monitor();
    if (hotplug && !monitor_)
        throw Error(RetCode::IOFAILED, "USB hotplug requires a device event subscription");

    auto binding = std::make_shared<DeviceBinding>(*this, config, flags);
    auto *node = endpoint.get();
    auto *device = binding.get();
    const auto id = graph_.add_endpoint(std::move(endpoint), std::move(binding), [device, node] { device->bind(*node); });
    const auto cleanup = [&]() noexcept { graph_.remove(id); };
    ScopeExit<decltype(cleanup)> rollback(cleanup);
    devices_.emplace(id, device);
    device->attach(id);
    rollback.dismiss();
    return id;
}

NodeId DeviceService::create_idev(const DevConfig &config, DevFlags flags)
{
    return create_device<Capture>(config, flags);
}

NodeId DeviceService::create_odev(const DevConfig &config, DevFlags flags)
{
    return create_device<Playback>(config, flags);
}

void DeviceService::receive_event(RawDeviceEvent event) noexcept
{
    assert(commands_.on_thread());
    assert(!event.device_id.empty());
    if (devices_.empty())
        return;
#if WINDOWS_OS_ENVIRONMENT
    if (event.action == RawDeviceAction::Added && !DeviceMonitor::classify_added(event))
        return;
#elif defined(AEREBORN_HAS_UDEV)
    if (event.action == RawDeviceAction::Added || event.action == RawDeviceAction::Changed)
    {
        constexpr auto delay = std::chrono::milliseconds(200);
        try
        {
            auto pending = pending_arrivals_.lower_bound(event.device_id);
            if (pending == pending_arrivals_.end() || pending->first != event.device_id)
                pending = pending_arrivals_.emplace_hint(pending, event.device_id, PendingArrival{0, event.action});
            if (pending->second.action == RawDeviceAction::Added)
                event.action = RawDeviceAction::Added;
            const auto action = event.action;
            const auto cleanup = [&]() noexcept {
                if (!pending->second.timer)
                    pending_arrivals_.erase(pending);
            };
            ScopeExit<decltype(cleanup)> rollback(cleanup);
            const auto timer = commands_.post_after(delay, [this, event = std::move(event)]() mutable {
                pending_arrivals_.erase(event.device_id);
                const auto directions = AlsaBackend::probe_directions(event.device_id);
                if (!directions.capture && !directions.playback)
                    return;
                if (!directions.capture)
                    event.direction = RawDeviceDirection::Playback;
                else if (!directions.playback)
                    event.direction = RawDeviceDirection::Capture;
                route_event(event);
            });
            commands_.cancel(pending->second.timer);
            pending->second = {timer, action};
        }
        catch (...)
        {
            // Keep a previous debounce timer if scheduling its replacement failed.
        }
        return;
    }
    if (event.action == RawDeviceAction::Removed)
    {
        const auto pending = pending_arrivals_.find(event.device_id);
        if (pending != pending_arrivals_.end())
        {
            commands_.cancel(pending->second.timer);
            pending_arrivals_.erase(pending);
        }
    }
#endif
    route_event(event);
}

bool DeviceService::claimed_by_fixed(const std::string &name, bool capture) const
{
    return std::any_of(devices_.begin(), devices_.end(), [&](const auto &entry) {
        const auto &device = *entry.second;
        return !device.hotplug() && device.is_capture() == capture && device.selects(name);
    });
}

void DeviceService::route_event(const RawDeviceEvent &event) noexcept
{
    const auto matches_direction = [&](const DeviceBinding &device) {
        return event.direction == RawDeviceDirection::Any ||
               event.direction == (device.is_capture() ? RawDeviceDirection::Capture : RawDeviceDirection::Playback);
    };

    if (event.action == RawDeviceAction::Removed)
    {
        for (const auto &entry : devices_)
        {
            auto &device = *entry.second;
            // The health timer observes fixed streams without recovery when a callback is registered.
            if (device.managed() && matches_direction(device))
                device.removed(event.device_id);
        }
        return;
    }

    const auto end = devices_.end();
    auto capture_slot = end;
    auto playback_slot = end;
    if (event.is_usb)
        for (auto it = devices_.begin(); it != end; ++it)
        {
            const auto &device = *it->second;
            if (device.hotplug() && matches_direction(device) && device.wants_usb(event))
                (device.is_capture() ? capture_slot : playback_slot) = it;
        }

    for (const auto &entry : devices_)
    {
        auto &device = *entry.second;
        if (device.hotplug() || !matches_direction(device))
            continue;
        auto &slot = device.is_capture() ? capture_slot : playback_slot;
        try
        {
            if (device.fixed_arrival(event, slot != end))
                slot = end;
        }
        catch (...)
        {
            // Skip USB activation when a fixed device's selection cannot be checked.
            slot = end;
        }
    }

    if (capture_slot != end && playback_slot != end && playback_slot->first < capture_slot->first)
        std::swap(capture_slot, playback_slot);
    for (const auto slot : {capture_slot, playback_slot})
        if (slot != end)
        {
            try
            {
                slot->second->select_usb(event.device_id);
            }
            catch (...)
            {
                // Leave the current stream in place if preparation or scheduling fails.
            }
        }
}

void DeviceService::set_callback(DeviceNotifyCallback callback, void *user_data)
{
    assert(commands_.on_thread());
    if (callback && !poll_timer_ && std::any_of(devices_.begin(), devices_.end(), [](const auto &entry) {
            return entry.second->online();
        }))
        ensure_poll();
    notify_cb_ = callback;
    notify_user_data_ = callback ? user_data : nullptr;
}

void DeviceService::notify(NodeId node, const std::string &name, bool online, RetCode error) const noexcept
{
    if (notify_cb_)
        notify_cb_(node, name.c_str(), online, error, notify_user_data_);
}

void DeviceService::publish_starts() noexcept
{
    for (const auto &entry : devices_)
        entry.second->publish_start();
}

DeviceStatus DeviceService::status_of(NodeId node) const noexcept
{
    const auto device = devices_.find(node);
    return device == devices_.end() ? DeviceStatus{} : device->second->device_status();
}

void DeviceService::ensure_poll()
{
    if (!poll_timer_)
        poll_timer_ = commands_.post_every(health_interval, [this] { poll_devices(); });
}

void DeviceService::poll_devices() noexcept
{
    const auto now = CommandQueue::Clock::now();
    bool keep_polling = false;
    for (const auto &entry : devices_)
    {
        auto &device = *entry.second;
        device.poll(now);
        keep_polling = keep_polling || device.needs_poll();
    }
    if (!keep_polling)
    {
        commands_.cancel(poll_timer_);
        poll_timer_ = 0;
    }
}

void DeviceService::shutdown() noexcept
{
    notify_cb_ = nullptr;
    notify_user_data_ = nullptr;
    monitor_.reset();
    // CommandQueue has already discarded its timers before invoking the stop hook.
    pending_arrivals_.clear();
    poll_timer_ = 0;
}

} // namespace aereborn
