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

namespace aereborn
{
namespace
{

constexpr auto recovery_flags = DevFlags::RECOVERSOFT | DevFlags::RECOVERHARD;
constexpr auto managed_flags = recovery_flags | DevFlags::HOTPLUG;
constexpr std::chrono::seconds retry_interval{1};
constexpr std::chrono::minutes reopen_interval{30};
constexpr auto no_deadline = CommandQueue::Clock::time_point::max();
constexpr std::chrono::milliseconds min_device_io_period{5};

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

bool device_unavailable(RetCode code) noexcept
{
    return code == RetCode::DEVLOST || code == RetCode::IOFAILED;
}

bool valid_device_map(const ChannelMap &map, std::size_t channels, bool capture) noexcept
{
    if (map.empty())
        return true;
    const auto inputs = map.input_channels();
    const auto outputs = map.output_channels();
    return (capture ? outputs : inputs) == channels && map.coefficients().size() == inputs * outputs;
}

DevConfig normalize_config(DevConfig config)
{
#if defined(AEREBORN_HAS_ALSA)
    if (!has_flag(config.flags, DevFlags::HOTPLUG))
        config.name = AlsaBackend::normalize_device_name(std::move(config.name));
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

    DeviceBinding(DeviceService &service, const DevConfig &config)
        : service_(service), config_(normalize_config(config)), device_(config_.name)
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
        if (online())
            notify(true);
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
        if (uses_default())
            return false;
        if (matches_name(config_.name, id))
            return true;
#if AEREBORN_OS_WINDOWS
        return WasapiBackend::resolve_device_id(config_.name, is_capture()) == id;
#else
        return false;
#endif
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
        {
#if AEREBORN_OS_WINDOWS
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
            if (!recovers() || !device_unavailable(error.code()))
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
#if AEREBORN_OS_WINDOWS
        if (const auto *wasapi = dynamic_cast<const WasapiBackend *>(driver.get()))
        {
            auto id = wasapi->endpoint_id();
            if (!id.empty())
                name = std::move(id);
        }
#endif
        if (start)
            driver->start();
        if (hotplug() && target_device_ != name)
            target_device_ = name;
        device_ = std::move(name);
        driver_ = std::move(driver);
    }

    RetCode start_driver(const std::string &name)
    {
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
        }
        catch (const Error &error)
        {
            fail_start(name, error.code(), error.what());
        }
        catch (const std::bad_alloc &)
        {
            constexpr RetCode error = RetCode::TOOLARGE;
            fail_start(name, error, error.what());
        }
        catch (...)
        {
            constexpr RetCode error = RetCode::FAILED;
            fail_start(name, error, error.what());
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

    // Called from a start_driver() catch handler so unmanaged devices rethrow the original exception.
    void fail_start(const std::string &name, RetCode error, const char *message)
    {
        driver_.reset();
        last_error_ = error;
        status_ = failure_status(error);
        if (!managed())
        {
            AUDIO_ERROR_PRINT("device=\"%s\" start failed: %s", name.c_str(), message);
            throw;
        }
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
        if (online)
        {
            const auto logical = driver_->logical_spec();
            const auto device = driver_->device_spec();
            AUDIO_INFO_PRINT("node=%llu online device=\"%s\" type=%s logical=%uHz/%zuch dev=%uHz/%zuch/fmt=%u "
                             "max_frames=%zu async=%d fir=%d map=%d",
                             static_cast<unsigned long long>(id_.node()), device_.c_str(), driver_->type_name(),
                             static_cast<unsigned>(logical.bandwidth), logical.channels,
                             static_cast<unsigned>(device.bandwidth), device.channels,
                             static_cast<unsigned>(device.format), driver_->device_max_frames(),
                             driver_->is_async(), driver_->uses_resampler(), driver_->uses_channel_map());
        }
        else
            AUDIO_ERROR_PRINT("node=%llu offline device=\"%s\" err=%s",
                              static_cast<unsigned long long>(id_.node()), device_.c_str(), last_error_.what());
        service_.notify(id_, device_, online, last_error_);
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
    if ((hotplug ? !config.name.empty() : config.name.find('\0') != std::string::npos) ||
        (flags & known_flags) != flags ||
        (mode != DevFlags::NONE && mode != DevFlags::RECOVERSOFT && mode != DevFlags::RECOVERHARD && !hotplug))
        throw Error(RetCode::EPARAM);

    constexpr auto capture = std::is_same<Endpoint, Capture>::value;
    const auto &primary = config.primary_map;
    const auto &secondary = config.secondary_map;
    const auto mapped_channels = capture ? primary.output_channels() : primary.input_channels();
    const auto graph_channels = config.channels ? config.channels : mapped_channels;
    const auto hardware_channels = [capture](const ChannelMap &map) {
        return capture ? map.input_channels() : map.output_channels();
    };
    const auto primary_channels = primary.empty() ? graph_channels : hardware_channels(primary);
    if (!valid_device_map(primary, graph_channels, capture) ||
        !valid_device_map(secondary, graph_channels, capture) ||
        (!secondary.empty() && hardware_channels(secondary) == primary_channels))
        throw Error(RetCode::EPARAM);

    const auto io_period = std::max(graph_.block_duration(), min_device_io_period);
    auto endpoint = std::make_unique<Endpoint>(config.bandwidth, graph_channels, io_period);
    if (hotplug)
    {
        bool occupied = false;
        for_each_device([&](NodeId, const DeviceBinding &device) {
            occupied = occupied || (device.hotplug() && device.is_capture() == capture);
        });
        if (occupied)
            throw Error(RetCode::BUSY);
    }

#if !defined(AEREBORN_HAS_ALSA) && !AEREBORN_OS_WINDOWS
    throw Error(RetCode::IOFAILED);
#else
    if (mode != DevFlags::NONE)
        ensure_monitor();
    if (hotplug && !monitor_)
        throw Error(RetCode::IOFAILED, "USB hotplug requires a device event subscription");

    auto binding = std::make_shared<DeviceBinding>(*this, config);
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

void DeviceService::notify(NodeId node, const std::string &name, bool online, RetCode error) const noexcept
{
    if (notify_cb_)
        notify_cb_(node, name.c_str(), online, error, notify_user_data_);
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

} // namespace aereborn
