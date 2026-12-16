#include "device_service.h"
#include "backend/backend.h"
#include "core/platform.h"
#if AEREBORN_OS_WINDOWS
#include "backend/wasapi_backend.h"
#endif
#include "graph_service.h"
#include "plugins/endpoint.h"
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

DevFlags device_mode(const DevConfig &config)
{
    constexpr auto known_flags = managed_flags | DevFlags::MEMCPY;
    if ((config.flags & known_flags) != config.flags)
        throw Error(RetCode::EPARAM, "DevConfig.flags contains unknown bits");

    const auto mode = config.flags & managed_flags;
    switch (mode)
    {
    case DevFlags::HOTPLUG:
        if (!config.name.empty())
            throw Error(RetCode::EPARAM, "DevConfig.name must be empty when HOTPLUG is set");
        break;
    case DevFlags::NONE:
    case DevFlags::RECOVERSOFT:
    case DevFlags::RECOVERHARD:
        if (config.name.find('\0') != std::string::npos)
            throw Error(RetCode::EPARAM, "DevConfig.name contains NUL");
        break;
    default:
        throw Error(RetCode::EPARAM, "RECOVERSOFT, RECOVERHARD, and HOTPLUG are mutually exclusive");
    }
    return mode;
}

std::size_t device_channels(const DevConfig &config, bool capture)
{
    const auto graph_side = [capture](const DeviceMap &map) {
        return capture ? map.outputs : map.inputs;
    };
    const auto hardware_side = [capture](const DeviceMap &map) {
        return capture ? map.inputs : map.outputs;
    };

    const auto &primary = config.primary_map;
    auto channels = config.channels;
    if (!channels)
        channels = primary.empty() ? 2 : graph_side(primary);
    else if (!primary.empty() && graph_side(primary) != channels)
        throw Error(RetCode::EPARAM, "DevConfig.primary_map has invalid dimensions for the graph channel count");

    const auto &secondary = config.secondary_map;
    if (!secondary.empty())
    {
        if (graph_side(secondary) != channels)
            throw Error(RetCode::EPARAM, "DevConfig.secondary_map has invalid dimensions for the graph channel count");
        if (hardware_side(secondary) == (primary.empty() ? channels : hardware_side(primary)))
            throw Error(RetCode::EPARAM, "DevConfig.secondary_map must request a different hardware channel count");
    }
    return channels;
}

} // namespace

struct DeviceService::DeviceBinding final : NodeBinding
{
    using Clock = CommandQueue::Clock;
    enum class Status { Stopped, Online, Waiting, Failed };

    DeviceBinding(DeviceService &service, DevConfig config)
        : service_(service), config_(std::move(config)), device_(config_.name)
    {
    }

    void bind(NodeId id, Node &node) override
    {
        id_ = id;
        endpoint_ = &static_cast<Endpoint &>(node);
        bind_initial();
        service_.bindings_.push_back(this);
        if (hotplug())
            service_.hotplug_[is_capture()].binding = this;
    }

    const Backend *backend() const noexcept override { return driver_.get(); }

    bool hotplug() const noexcept { return has_flag(config_.flags, DevFlags::HOTPLUG); }
    bool recovers() const noexcept { return (config_.flags & recovery_flags) != DevFlags::NONE; }
    bool managed() const noexcept { return (config_.flags & managed_flags) != DevFlags::NONE; }
    bool is_capture() const noexcept { return endpoint_->is_capture(); }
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
        const auto started_online = online();
        if (started_online || !hotplug())
            notify(started_online);
    }

    void stop() noexcept override
    {
        stop_driver(/*keep_fixed=*/true);
        status_ = Status::Stopped;
        service_.schedule();
    }

    void unbind() noexcept override
    {
        if (!endpoint_)
            return;
        const bool scheduled = reset_deadline() != no_deadline || waiting_to_retry();
        stop_driver();
        auto &bindings = service_.bindings_;
        const auto entry = std::find(bindings.begin(), bindings.end(), this);
        if (entry != bindings.end())
        {
            bindings.erase(entry);
            if (hotplug())
            {
                const auto capture = is_capture();
                service_.hotplug_[capture] = {};
            }
        }
        endpoint_ = nullptr;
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
                service_.journal_.record(JournalLevel::Info, "device", id_, {}, "periodic reopen %s", device_.c_str());
                stop_driver();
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
        if (uses_default())
            return holds(id);
        return matches_name(device_, id) || matches_fixed_device(config_.name, id, is_capture());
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
            retry(reopen_name(config_.name, event.device_id));
        // The fixed endpoint keeps its claim even when reopening fails.
        return true;
    }

    void removed(const std::string &id) noexcept
    {
        if (hotplug() && service_.hotplug_[is_capture()].target == id)
            service_.hotplug_[is_capture()].target.clear();
        if (holds(id))
            go_offline(RetCode::DEVLOST);
    }

    bool wants_usb(const RawDeviceEvent &event) const noexcept
    {
        if (event.action == RawDeviceAction::Changed)
            return status_ == Status::Waiting;
        if (status_ == Status::Stopped)
            return service_.hotplug_[is_capture()].target != event.device_id;
        return !online() || device_ != event.device_id || !driver_->running();
    }

    void select_usb(const std::string &id)
    {
        if (status_ == Status::Stopped)
        {
            service_.hotplug_[is_capture()].target = id;
            return;
        }

        const auto was_online = online();
        stop_driver();
        if (start_driver(id))
            notify(true);
        else if (was_online)
        {
            if (device_ != id)
            {
                service_.journal_.record(JournalLevel::Warn, "device", id_, last_error_,
                                         "usb open failed %s, fallback to %s", id.c_str(), device_.c_str());
                last_error_ = try_start_usb(device_);
            }
            if (!last_error_)
                notify(false);
        }
        else
            usb_open_failed(id, last_error_);
    }

  private:
    friend class DeviceService;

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
            service_.journal_.record(JournalLevel::Warn, "device", id_, last_error_, "initially offline %s: %s",
                                     config_.name.c_str(), error.what());
        }
    }

    void start_hotplug()
    {
        last_error_ = {};
        const auto attempt = [&](const std::string &candidate) {
            const auto result = try_start_usb(candidate);
            if (!result && result != RetCode::BUSY)
                usb_open_failed(candidate, result);
            return static_cast<bool>(result);
        };
        auto &target = service_.hotplug_[is_capture()].target;
        if (!target.empty() && attempt(target))
            return;
        const auto tried = std::exchange(target, std::string{});
        for (const auto &candidate : DeviceMonitor::enumerate_usb(is_capture()))
            if (candidate != tried && attempt(candidate))
                return;
        status_ = Status::Waiting;
    }

    void usb_busy(const std::string &id) const noexcept
    {
        service_.journal_.record(JournalLevel::Warn, "device", id_, RetCode::BUSY,
                                 "usb skipped (claimed by fixed) %s", id.c_str());
    }

    void usb_open_failed(const std::string &id, RetCode error) const noexcept
    {
        service_.journal_.record(JournalLevel::Warn, "device", id_, error, "usb open failed %s", id.c_str());
    }

    RetCode try_start_usb(const std::string &id)
    {
        if (service_.claimed_by_fixed(id, is_capture()))
        {
            usb_busy(id);
            return RetCode::BUSY;
        }
        return start_driver(id);
    }

    void open_driver(std::string name, bool start)
    {
        auto driver = make_driver(name, config_);
#if AEREBORN_OS_WINDOWS
        // Failed opens never reach driver_. Preserve their native detail for the next notification.
        const auto capture_failure = make_scope_exit([&]() noexcept {
            if (driver)
                failure_ = static_cast<WasapiBackend &>(*driver).last_failure();
        });
#endif
        driver->set_exit_signal([](void *context) noexcept { static_cast<CommandQueue *>(context)->wake(); },
                                &service_.commands_);
        const auto bind = [&](const DeviceMap &map) {
            const auto &weights = map.weights;
            const View<const float> coefficients(weights.data(), weights.size());
            driver->bind(*endpoint_, coefficients);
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
        if (hotplug())
        {
            auto &target = service_.hotplug_[is_capture()].target;
            if (target != name)
                target = name;
        }
        device_ = std::move(name);
        driver_ = std::move(driver);
    }

    RetCode start_driver(const std::string &name) noexcept
    {
#if AEREBORN_OS_WINDOWS
        failure_ = {};
#endif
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

    void stop_driver(bool keep_fixed = false) noexcept
    {
        if (!driver_)
            return;
        driver_->stop();
        const auto error = driver_->last_error();
#if AEREBORN_OS_WINDOWS
        failure_ = static_cast<WasapiBackend &>(*driver_).last_failure();
#endif
        // A stop or switch can beat the worker's queued failure notification.
        if (!error && online())
        {
            last_error_ = error;
            record_offline();
        }
        if (!keep_fixed || !error || hotplug() || uses_default())
            driver_.reset();
    }

    void set_offline(RetCode error, Status status) noexcept
    {
        status_ = status;
        last_error_ = error;
        stop_driver();
    }

    void go_offline(RetCode error) noexcept
    {
        const auto was_online = online();
        set_offline(error, was_online ? failure_status(error) : status_);
        if (was_online)
            notify(false);
    }

    void record_offline() const noexcept
    {
#if AEREBORN_OS_WINDOWS
        if (failure_.operation)
        {
            service_.journal_.record(JournalLevel::Error, "device", id_, last_error_,
                                     "offline op=%s hresult=0x%08lX device=%s", failure_.operation,
                                     static_cast<unsigned long>(failure_.hresult), device_.c_str());
            return;
        }
#endif
        service_.journal_.record(JournalLevel::Error, "device", id_, last_error_, "offline device=%s err=%s",
                                 device_.c_str(), last_error_.what());
    }

    void notify(bool online) const noexcept
    {
        if (online)
            service_.journal_.record(JournalLevel::Info, "device", id_, {}, "online device=%s", device_.c_str());
        else
            record_offline();
        if (service_.notify_cb_)
            service_.notify_cb_(id_.raw, device_.c_str(), online, last_error_.code(), service_.notify_user_data_);
    }

    DeviceService &service_;
    const DevConfig config_;
    std::string device_;        // Current or last successfully opened device. Starts with the configured name.
    NodeId id_;
    Endpoint *endpoint_ = nullptr;
    std::unique_ptr<ActiveBackend> driver_;
    RetCode last_error_;
#if AEREBORN_OS_WINDOWS
    WasapiBackend::Failure failure_;
#endif
    Status status_ = Status::Stopped;
    Clock::time_point reset_at_ = no_deadline;
};

DeviceService::DeviceService(CommandQueue &commands, DiagJournal &journal)
    : journal_(journal), commands_(commands)
{
    commands_.set_wake_handler([](void *owner) noexcept { static_cast<DeviceService *>(owner)->service_devices(); }, this);
}

DeviceService::~DeviceService()
{
    assert(!monitor_ && bindings_.empty());
    commands_.set_wake_handler(nullptr, nullptr);
}

void DeviceService::ensure_monitor()
{
    if (monitor_attempted_)
        return;
    auto monitor = std::make_unique<DeviceMonitor>();
    if (monitor->start(commands_, [this](const RawDeviceEvent &event) noexcept { route_event(event); }))
        monitor_ = std::move(monitor);
    else
        journal_.record(JournalLevel::Warn, "device", {}, RetCode::IOFAILED, "monitor subscription unavailable");
    monitor_attempted_ = true;
}

template <class Endpoint>
NodeId DeviceService::create_device(GraphService &graph, DevConfig &&config)
{
    assert(commands_.on_thread());
    constexpr auto capture = std::is_same<Endpoint, Capture>::value;
    const auto mode = device_mode(config);
    if (!sample_bytes(config.format))
        throw Error(RetCode::EPARAM, "DevConfig.format is unsupported");
    const auto graph_channels = device_channels(config, capture);
    const bool hotplug = mode == DevFlags::HOTPLUG;
    const auto io_period = device_io_period(config, graph.block_duration(), hotplug);
    auto endpoint = std::make_unique<Endpoint>(config.bandwidth, graph_channels, io_period);
    if (hotplug && hotplug_[capture].binding)
        throw Error(RetCode::BUSY, capture ? "A HOTPLUG capture endpoint already exists"
                                          : "A HOTPLUG playback endpoint already exists");

    if (mode != DevFlags::NONE)
        ensure_monitor();
    if (hotplug && !monitor_)
        throw Error(RetCode::IOFAILED, "USB hotplug requires a device event subscription");

    auto binding = std::make_unique<DeviceBinding>(*this, std::move(config));
    return graph.add_endpoint(std::move(endpoint), std::move(binding));
}

NodeId DeviceService::create_idev(GraphService &graph, DevConfig &&config)
{
    return create_device<Capture>(graph, std::move(config));
}

NodeId DeviceService::create_odev(GraphService &graph, DevConfig &&config)
{
    return create_device<Playback>(graph, std::move(config));
}

bool DeviceService::claimed_by_fixed(const std::string &name, bool capture) const
{
    return std::any_of(bindings_.begin(), bindings_.end(), [&](const DeviceBinding *device) {
        return !device->hotplug() && device->is_capture() == capture && device->selects(name);
    });
}

void DeviceService::route_event(const RawDeviceEvent &event) noexcept
{
    assert(commands_.on_thread() && !event.device_id.empty());
    constexpr const char *actions[] = {"added", "changed", "removed", "default"};
    constexpr const char *directions[] = {"any", "capture", "playback"};
    journal_.record(JournalLevel::Info, "device", {}, {}, "%s %s dir=%s id=%s", event.is_usb ? "usb" : "fixed",
                    actions[static_cast<unsigned>(event.action)], directions[static_cast<unsigned>(event.direction)],
                    event.device_id.c_str());
    auto reschedule = make_scope_exit([this]() noexcept { schedule(); });
    const auto matches_direction = [&](const DeviceBinding &device) {
        return event.direction == RawDeviceDirection::Any ||
               event.direction == (device.is_capture() ? RawDeviceDirection::Capture : RawDeviceDirection::Playback);
    };

    if (event.action == RawDeviceAction::Removed)
    {
        // The worker reports failures for fixed streams without recovery.
        for (auto *device : bindings_)
            if (device->managed() && matches_direction(*device))
                device->removed(event.device_id);
        return;
    }

    DeviceBinding *candidates[2]{};
    if (event.is_usb)
        for (const auto &slot : hotplug_)
        {
            auto *device = slot.binding;
            if (device && matches_direction(*device) && device->wants_usb(event))
                candidates[device->is_capture()] = device;
        }

    for (auto *device : bindings_)
    {
        if (device->hotplug() || !matches_direction(*device))
            continue;
        auto &candidate = candidates[device->is_capture()];
        try
        {
            if (device->fixed_arrival(event, candidate != nullptr) && candidate)
            {
                candidate->usb_busy(event.device_id);
                candidate = nullptr;
            }
        }
        catch (...)
        {
            // Skip USB activation when a fixed device's selection cannot be checked.
            candidate = nullptr;
        }
    }

    if (candidates[0] && candidates[1] && candidates[1]->id_ < candidates[0]->id_)
        std::swap(candidates[0], candidates[1]);
    for (auto *device : candidates)
        if (device)
        {
            try
            {
                device->select_usb(event.device_id);
            }
            catch (...)
            {
                // Leave the current stream in place if preparation or scheduling fails.
            }
        }
}

void DeviceService::set_callback(ae_device_callback callback, void *user_data)
{
    assert(commands_.on_thread());
    notify_cb_ = callback;
    notify_user_data_ = callback ? user_data : nullptr;
}

void DeviceService::schedule() noexcept
{
    auto next = no_deadline;
    bool waiting = false;
    for (const auto *device : bindings_)
    {
        next = std::min(next, device->reset_deadline());
        waiting = waiting || device->waiting_to_retry();
    }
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
    for (auto *device : bindings_)
        device->service(now, retry_due);
    schedule();
}

void DeviceService::shutdown() noexcept
{
    notify_cb_ = nullptr;
    notify_user_data_ = nullptr;
    monitor_.reset();
}
