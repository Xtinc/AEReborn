#include "device_service.h"
#include "backend/backend.h"
#include "core/audio_message.h"
#include "core/platform.h"
#include "graph_service.h"
#include "plugins/endpoint.h"
#if defined(AEREBORN_HAS_ALSA)
#include "backend/alsa_backend.h"
#elif AEREBORN_OS_WINDOWS
#include "backend/wasapi_backend.h"
#endif
#include <algorithm>
#include <cassert>
#include <new>
#include <type_traits>
#include <utility>

using namespace aereborn;

namespace
{

constexpr auto recovery_flags = DevFlags::RECOVERSOFT | DevFlags::RECOVERHARD;
constexpr auto managed_flags = recovery_flags | DevFlags::HOTPLUG;
constexpr std::chrono::seconds retry_interval{1};
constexpr std::chrono::minutes reopen_interval{30};
constexpr auto no_deadline = CommandQueue::Clock::time_point::max();

std::unique_ptr<ActiveBackend> make_driver(const std::string &name, DevFlags flags)
{
#if defined(AEREBORN_HAS_ALSA) || AEREBORN_OS_WINDOWS
    const auto fail_on_timeout = (flags & (DevFlags::RECOVERSOFT | DevFlags::HOTPLUG)) == DevFlags::NONE;
#if defined(AEREBORN_HAS_ALSA)
    return std::make_unique<AlsaBackend>(name, !has_flag(flags, DevFlags::MEMCPY), fail_on_timeout);
#else
    return std::make_unique<WasapiBackend>(name, fail_on_timeout);
#endif
#else
    (void)name;
    (void)flags;
    throw Error(RetCode::IOFAILED);
#endif
}

bool valid_device_map(const ChannelMap &map, std::size_t channels, bool capture) noexcept
{
    if (map.empty())
        return true;
    const auto inputs = map.input_channels();
    const auto outputs = map.output_channels();
    return (capture ? outputs : inputs) == channels && map.coefficients().size() == inputs * outputs;
}

bool matches_name(const std::string &name, const std::string &id) noexcept
{
#if defined(AEREBORN_HAS_ALSA)
    if (name.compare(0, 7, "plughw:") == 0 && id.compare(0, 3, "hw:") == 0)
        return name.compare(7, std::string::npos, id, 3, std::string::npos) == 0;
#endif
    return name == id;
}

bool matches_fixed_device(const std::string &name, const std::string &id, bool capture)
{
    if (matches_name(name, id))
        return true;
#if AEREBORN_OS_WINDOWS
    return WasapiBackend::resolve_device_id(name, capture) == id;
#else
    (void)capture;
    return false;
#endif
}

void resolve_live_device_name(const ActiveBackend &driver, std::string &name)
{
#if AEREBORN_OS_WINDOWS
    auto id = static_cast<const WasapiBackend &>(driver).endpoint_id();
    if (!id.empty())
        name = std::move(id);
#else
    (void)driver;
    (void)name;
#endif
}

std::chrono::milliseconds device_io_period(DevConfig &config, std::chrono::milliseconds period, bool hotplug)
{
    constexpr std::chrono::milliseconds floor{10};
#if defined(AEREBORN_HAS_ALSA)
    if (!hotplug)
    {
        config.name = AlsaBackend::normalize_device_name(std::move(config.name));
        if (period < floor && (config.name == "default" || AlsaBackend::needs_usb_period_floor(config.name)))
            return floor;
    }
#else
    (void)config;
#endif
    return AEREBORN_OS_WINDOWS || hotplug ? std::max(period, floor) : period;
}

} // namespace

std::vector<DeviceInfo> aereborn::enumerate_devices()
{
#if defined(AEREBORN_HAS_ALSA)
    return AlsaBackend::enumerate_devices();
#elif AEREBORN_OS_WINDOWS
    return WasapiBackend::enumerate_devices();
#else
    throw Error(RetCode::IOFAILED, "Hardware audio enumeration is unavailable in this build");
#endif
}

struct DeviceService::DeviceBinding final : NodeBinding
{
    using Clock = CommandQueue::Clock;
    enum class Status { Stopped, Online, Waiting, Failed };

    DeviceBinding(DeviceService &service, DevConfig config)
        : service_(service), config_(std::move(config)), device_(config_.name)
    {
    }

    void set_node_id(NodeId id) noexcept { id_ = id; }

    void bind(Node &node) override
    {
        capture_ = dynamic_cast<Capture *>(&node);
        if (!capture_)
        {
            assert(dynamic_cast<Playback *>(&node));
            playback_ = &static_cast<Playback &>(node);
        }
        bind_initial();
    }

    const Backend *backend() const noexcept override { return driver_.get(); }

    bool hotplug() const noexcept { return has_flag(config_.flags, DevFlags::HOTPLUG); }
    bool recovers() const noexcept { return (config_.flags & recovery_flags) != DevFlags::NONE; }
    bool managed() const noexcept { return (config_.flags & managed_flags) != DevFlags::NONE; }
    bool is_capture() const noexcept { return capture_ != nullptr; }
    bool online() const noexcept { return status_ == Status::Online; }
    bool waiting_to_retry() const noexcept { return status_ == Status::Waiting && recovers(); }
    bool uses_default() const noexcept { return config_.name.empty() || config_.name == "default"; }
    Clock::time_point reset_deadline() const noexcept { return online() ? reset_at_ : no_deadline; }

    void inspect(DiagWriter &out) const override
    {
        auto status = status_;
        auto error = last_error_;
        if (online() && !driver_->running())
        {
            error = worker_error();
            status = failure_status(error);
        }
        constexpr const char *names[] = {"stopped", "online", "waiting", "failed"};
        out.begin_object("device_status");
        out.field_string("state", names[static_cast<unsigned>(status)]);
        out.field_string("error", ret_code_name(error.code()));
        if (!device_.empty())
            out.field_string("device", device_.c_str());
        out.end_object();
        if (!config_.name.empty())
            out.field_string("name", config_.name.c_str());
    }

    void start() override
    {
        if (hotplug())
            start_hotplug();
        else
            start_driver(config_.name);
        service_.schedule();
    }

    void on_started() noexcept override
    {
        const auto started_online = online();
        if (started_online || !hotplug())
            notify(started_online);
    }

    void stop() noexcept override
    {
        status_ = Status::Stopped;
        if (driver_)
        {
            driver_->stop();
            const auto error = driver_->last_error();
            if (!error)
                last_error_ = error;
            if (!error || hotplug() || uses_default())
                driver_.reset();
        }
        service_.schedule();
    }

    void unbind() noexcept override
    {
        const bool scheduled = reset_deadline() != no_deadline || waiting_to_retry();
        driver_.reset();
        capture_ = nullptr;
        playback_ = nullptr;
        status_ = Status::Stopped;
        if (scheduled)
            service_.schedule();
    }

    void service(Clock::time_point now, bool retry_due) noexcept
    {
        if (online())
        {
            if (!driver_->running())
                go_offline(worker_error());
            else if (now >= reset_at_)
            {
                driver_.reset();
                if (!start_driver(config_.name))
                    notify(false);
                return;
            }
        }
        if (retry_due && waiting_to_retry())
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
        return !uses_default() && matches_fixed_device(config_.name, id, is_capture());
    }

    bool fixed_arrival(const RawDeviceEvent &event, bool check_claim)
    {
        const auto waiting = waiting_to_retry();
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
            retry(AEREBORN_OS_WINDOWS ? event.device_id : config_.name);
        // The fixed endpoint keeps its claim even when reopening fails.
        return true;
    }

    void removed(const std::string &id) noexcept
    {
        if (hotplug() && target_device_ == id)
            target_device_.clear();
        if (holds(id))
            go_offline(RetCode::DEVLOST);
    }

    bool wants_usb(const RawDeviceEvent &event) const noexcept
    {
        if (event.action == RawDeviceAction::Changed)
            return status_ == Status::Waiting;
        if (status_ == Status::Stopped)
            return target_device_ != event.device_id;
        return !online() || device_ != event.device_id || !driver_->running();
    }

    void select_usb(const std::string &id)
    {
        if (status_ == Status::Stopped)
        {
            target_device_ = id;
            return;
        }

        const auto was_online = online();
        driver_.reset();
        if (start_driver(id))
            notify(true);
        else if (was_online)
        {
            if (device_ != id)
                last_error_ = try_start_usb(device_);
            if (!last_error_)
                notify(false);
        }
    }

  private:
    bool strict() const noexcept { return has_flag(config_.flags, DevFlags::RECOVERHARD); }

    void bind_initial()
    {
        if (hotplug())
            return;
        try
        {
            open_driver(config_.name, /*start=*/false);
        }
        catch (const Error &error)
        {
            if (error.code() == RetCode::EPARAM)
                throw;
            last_error_ = error.code();
            AUDIO_INFO_PRINT("device=\"%s\" initially offline: %s", config_.name.c_str(), error.what());
        }
    }

    void start_hotplug()
    {
        last_error_ = {};
        if (!target_device_.empty() && try_start_usb(target_device_))
            return;
        const auto tried = std::exchange(target_device_, std::string{});
        for (const auto &candidate : DeviceMonitor::enumerate_usb(is_capture()))
            if (candidate != tried && try_start_usb(candidate))
                return;
        status_ = Status::Waiting;
    }

    RetCode try_start_usb(const std::string &id)
    {
        if (service_.claimed_by_fixed(id, is_capture()))
            return RetCode::BUSY;
        return start_driver(id);
    }

    void open_driver(std::string name, bool start)
    {
        auto driver = make_driver(name, config_.flags);
        driver->set_exit_signal([](void *context) noexcept { static_cast<CommandQueue *>(context)->wake(); },
                                &service_.commands_);
        const auto bind = [&](const ChannelMap &map) {
            const auto &weights = map.coefficients();
            const View<const float> coefficients(weights.data(), weights.size());
            if (capture_)
                driver->bind(*capture_, coefficients);
            else
                driver->bind(*playback_, coefficients);
        };

        try
        {
            bind(config_.primary_map);
        }
        catch (const Error &error)
        {
            if (error.code() != RetCode::INVFMT || config_.secondary_map.empty())
                throw;

            bind(config_.secondary_map);
        }
        resolve_live_device_name(*driver, name);
        if (start)
            driver->start();
        if (hotplug() && target_device_ != name)
            target_device_ = name;
        device_ = std::move(name);
        driver_ = std::move(driver);
    }

    RetCode start_driver(const std::string &name) noexcept
    {
        RetCode error;
        try
        {
            if (driver_)
                driver_->start();
            else
                open_driver(name, /*start=*/true);
            if (strict())
                reset_at_ = Clock::now() + reopen_interval;
            last_error_ = {};
            status_ = Status::Online;
            return {};
        }
        catch (const Error &failure)
        {
            error = failure.code();
        }
        catch (const std::bad_alloc &)
        {
            error = RetCode::TOOLARGE;
        }
        catch (...)
        {
            error = RetCode::FAILED;
        }
        set_offline(error, failure_status(error));
        return error;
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
        const auto unavailable = error == RetCode::DEVLOST || error == RetCode::IOFAILED;
        const auto recoverable = unavailable || (strict() && error == RetCode::TIMEOUT);
        return hotplug() || (recovers() && recoverable) ? Status::Waiting : Status::Failed;
    }

    void set_offline(RetCode error, Status status) noexcept
    {
        driver_.reset();
        last_error_ = error;
        status_ = status;
    }

    void go_offline(RetCode error) noexcept
    {
        const auto was_online = online();
        set_offline(error, was_online ? failure_status(error) : status_);
        if (was_online)
            notify(false);
    }

    void notify(bool online) const noexcept
    {
        const auto node = static_cast<unsigned long long>(id_.node());
        if (online)
            AUDIO_INFO_PRINT("node=%llu online device=\"%s\"", node, device_.c_str());
        else
            AUDIO_ERROR_PRINT("node=%llu offline device=\"%s\" err=%s", node, device_.c_str(), last_error_.what());
        if (service_.notify_cb_)
            service_.notify_cb_(id_, device_.c_str(), online, last_error_, service_.notify_user_data_);
    }

    DeviceService &service_;
    const DevConfig config_;
    std::string device_;        // Current or last successfully opened device. Starts with the configured name.
    std::string target_device_; // Candidate for the next HOTPLUG start.
    NodeId id_;
    Capture *capture_ = nullptr;
    Playback *playback_ = nullptr;
    std::unique_ptr<ActiveBackend> driver_;
    RetCode last_error_;
    Status status_ = Status::Stopped;
    Clock::time_point reset_at_ = no_deadline;
};

DeviceService::DeviceService(CommandQueue &commands, GraphService &graph)
    : commands_(commands), graph_(graph)
{
    commands_.set_wake_handler([](void *owner) noexcept { static_cast<DeviceService *>(owner)->service_devices(); }, this);
}

DeviceService::~DeviceService()
{
    assert(!monitor_);
    commands_.set_wake_handler(nullptr, nullptr);
}

void DeviceService::ensure_monitor()
{
    if (monitor_attempted_)
        return;
#if defined(AEREBORN_HAS_UDEV) || AEREBORN_OS_WINDOWS
    auto monitor = std::make_unique<DeviceMonitor>();
    if (monitor->start(commands_, [this](const RawDeviceEvent &event) noexcept { route_event(event); }))
        monitor_ = std::move(monitor);
#endif
    monitor_attempted_ = true;
}

template <class Endpoint> NodeId DeviceService::create_device(const DevConfig &config)
{
    assert(commands_.on_thread());
    const auto flags = config.flags;
    constexpr auto known_flags = managed_flags | DevFlags::MEMCPY;
    const auto mode = flags & managed_flags;
    const auto hotplug = mode == DevFlags::HOTPLUG;
    if (hotplug)
    {
        if (!config.name.empty())
            throw Error(RetCode::EPARAM, "DevConfig.name must be empty when HOTPLUG is set");
    }
    else if (config.name.find('\0') != std::string::npos)
        throw Error(RetCode::EPARAM, "DevConfig.name contains NUL");
    if ((flags & known_flags) != flags)
        throw Error(RetCode::EPARAM, "DevConfig.flags contains unknown bits");
    if (mode != DevFlags::NONE && mode != DevFlags::RECOVERSOFT && mode != DevFlags::RECOVERHARD && !hotplug)
        throw Error(RetCode::EPARAM, "RECOVERSOFT, RECOVERHARD, and HOTPLUG are mutually exclusive");

    constexpr auto capture = std::is_same<Endpoint, Capture>::value;
    const auto &primary = config.primary_map;
    const auto &secondary = config.secondary_map;
    auto graph_channels = config.channels;
    if (graph_channels == 0)
        graph_channels = primary.empty() ? 2 : (capture ? primary.output_channels() : primary.input_channels());
    const auto hardware_channels = [capture](const ChannelMap &map) {
        return capture ? map.input_channels() : map.output_channels();
    };
    const auto primary_channels = primary.empty() ? graph_channels : hardware_channels(primary);
    if (!valid_device_map(primary, graph_channels, capture))
        throw Error(RetCode::EPARAM, "DevConfig.primary_map has invalid dimensions for the graph channel count");
    if (!valid_device_map(secondary, graph_channels, capture))
        throw Error(RetCode::EPARAM, "DevConfig.secondary_map has invalid dimensions for the graph channel count");
    if (!secondary.empty() && hardware_channels(secondary) == primary_channels)
        throw Error(RetCode::EPARAM, "DevConfig.secondary_map must request a different hardware channel count");

    auto device_config = config;
    const auto io_period = device_io_period(device_config, graph_.block_duration(), hotplug);
    auto endpoint = std::make_unique<Endpoint>(config.bandwidth, graph_channels, io_period);
    if (hotplug)
    {
        bool occupied = false;
        for_each_device([&](NodeId, const DeviceBinding &device) {
            occupied = occupied || (device.hotplug() && device.is_capture() == capture);
        });
        if (occupied)
            throw Error(RetCode::BUSY, capture ? "A HOTPLUG capture endpoint already exists"
                                              : "A HOTPLUG playback endpoint already exists");
    }

#if !defined(AEREBORN_HAS_ALSA) && !AEREBORN_OS_WINDOWS
    throw Error(RetCode::IOFAILED, "Hardware audio is unavailable in this build");
#else
    if (mode != DevFlags::NONE)
        ensure_monitor();
    if (hotplug && !monitor_)
        throw Error(RetCode::IOFAILED, "USB hotplug requires a device event subscription");

    auto binding = std::make_shared<DeviceBinding>(*this, std::move(device_config));
    const auto id = graph_.add_endpoint(std::move(endpoint), binding);
    binding->set_node_id(id);
    return id;
#endif
}

NodeId DeviceService::create_idev(const DevConfig &config)
{
    return create_device<Capture>(config);
}

NodeId DeviceService::create_odev(const DevConfig &config)
{
    return create_device<Playback>(config);
}

template <class Fn> void DeviceService::for_each_device(Fn &&fn) const
{
    graph_.for_each_binding([&](NodeId id, NodeBinding &binding) {
        if (auto *device = dynamic_cast<DeviceBinding *>(&binding))
            fn(id, *device);
    });
}

bool DeviceService::claimed_by_fixed(const std::string &name, bool capture) const
{
    bool claimed = false;
    for_each_device([&](NodeId, const DeviceBinding &device) {
        claimed = claimed || (!device.hotplug() && device.is_capture() == capture && device.selects(name));
    });
    return claimed;
}

void DeviceService::route_event(const RawDeviceEvent &event) noexcept
{
    assert(commands_.on_thread() && !event.device_id.empty());
    auto reschedule = make_scope_exit([this]() noexcept { schedule(); });
    const auto matches_direction = [&](const DeviceBinding &device) {
        return event.direction == RawDeviceDirection::Any ||
               event.direction == (device.is_capture() ? RawDeviceDirection::Capture : RawDeviceDirection::Playback);
    };

    if (event.action == RawDeviceAction::Removed)
    {
        for_each_device([&](NodeId, DeviceBinding &device) {
            // The worker reports failures for fixed streams without recovery.
            if (device.managed() && matches_direction(device))
                device.removed(event.device_id);
        });
        return;
    }

    std::pair<NodeId, DeviceBinding *> capture_slot{}, playback_slot{};
    if (event.is_usb)
        for_each_device([&](NodeId id, DeviceBinding &device) {
            if (device.hotplug() && matches_direction(device) && device.wants_usb(event))
                (device.is_capture() ? capture_slot : playback_slot) = {id, &device};
        });

    for_each_device([&](NodeId, DeviceBinding &device) {
        if (device.hotplug() || !matches_direction(device))
            return;
        auto &slot = device.is_capture() ? capture_slot : playback_slot;
        try
        {
            if (device.fixed_arrival(event, slot.second != nullptr))
                slot.second = nullptr;
        }
        catch (...)
        {
            // Skip USB activation when a fixed device's selection cannot be checked.
            slot.second = nullptr;
        }
    });

    if (playback_slot.first < capture_slot.first)
        std::swap(capture_slot, playback_slot);
    for (const auto &slot : {capture_slot, playback_slot})
        if (slot.second)
        {
            try
            {
                slot.second->select_usb(event.device_id);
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
    notify_cb_ = callback;
    notify_user_data_ = callback ? user_data : nullptr;
}

void DeviceService::schedule() noexcept
{
    auto next = no_deadline;
    bool waiting = false;
    for_each_device([&](NodeId, const DeviceBinding &device) {
        next = std::min(next, device.reset_deadline());
        waiting = waiting || device.waiting_to_retry();
    });
    if (!waiting)
        retry_at_ = no_deadline;
    else if (retry_at_ == no_deadline)
        retry_at_ = CommandQueue::Clock::now() + retry_interval;
    commands_.wake_at(std::min(next, retry_at_));
}

void DeviceService::service_devices() noexcept
{
    const auto now = CommandQueue::Clock::now();
    const bool retry_due = now >= retry_at_;
    if (retry_due)
        retry_at_ = no_deadline;
    for_each_device([&](NodeId, DeviceBinding &device) { device.service(now, retry_due); });
    schedule();
}

void DeviceService::shutdown() noexcept
{
    notify_cb_ = nullptr;
    notify_user_data_ = nullptr;
    monitor_.reset();
}
