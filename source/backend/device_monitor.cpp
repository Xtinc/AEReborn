#include "device_monitor.h"
#include "backend.h"
#include "core/command_queue.h"
#include "core/platform.h"
#if AEREBORN_OS_LINUX
#include "backend/alsa_backend.h"
#elif AEREBORN_OS_WINDOWS
#include "backend/wasapi_backend.h"
#endif
#include <algorithm>
#include <cstdio>
#include <memory>
#include <utility>

using namespace aereborn;

bool DeviceMonitor::start(CommandQueue &commands, EventSink sink)
{
    commands_ = &commands;
    sink_ = std::make_shared<EventSink>(std::move(sink));
    if (!subscribe())
    {
        sink_.reset();
        return false;
    }
    return true;
}

void DeviceMonitor::dispatch(RawDeviceEvent event)
{
    commands_->post([owner = std::weak_ptr<EventSink>(sink_), event = std::move(event)]() noexcept {
        if (const auto sink = owner.lock())
            (*sink)(event);
    });
}

namespace aereborn
{

std::unique_ptr<ActiveBackend> make_driver(const std::string &name, const DevConfig &config)
{
    const auto flags = config.flags;
    const auto fail_on_timeout = (flags & (DevFlags::RECOVERSOFT | DevFlags::HOTPLUG)) == DevFlags::NONE;
#if AEREBORN_OS_LINUX
    return std::make_unique<AlsaBackend>(name, !has_flag(flags, DevFlags::MEMCPY), fail_on_timeout, config.format);
#else
    return std::make_unique<WasapiBackend>(name, fail_on_timeout);
#endif
}

DriverFailure driver_failure(const ActiveBackend &driver) noexcept
{
#if AEREBORN_OS_WINDOWS
    const auto failure = static_cast<const WasapiBackend &>(driver).last_failure();
    return {failure.operation, failure.hresult};
#else
    (void)driver;
    return {};
#endif
}

bool format_driver_failure(DriverFailure failure, char *buffer, std::size_t size) noexcept
{
#if AEREBORN_OS_WINDOWS
    if (failure.operation && buffer && size)
    {
        std::snprintf(buffer, size, "op=%s hresult=0x%08lX", failure.operation,
                      static_cast<unsigned long>(failure.code));
        return true;
    }
#else
    (void)failure;
    (void)buffer;
    (void)size;
#endif
    return false;
}

bool matches_name(const std::string &name, const std::string &id) noexcept
{
#if AEREBORN_OS_LINUX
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
#if AEREBORN_OS_LINUX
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

const std::string &reopen_name(const std::string &configured, const std::string &arrived) noexcept
{
    return AEREBORN_OS_WINDOWS ? arrived : configured;
}

} // namespace aereborn
