#include "device_monitor.h"
#include "core/audio_message.h"
#include "core/command_queue.h"
#include "core/platform.h"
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
        AUDIO_ERROR_PRINT("device monitor subscription unavailable");
        return false;
    }
    AUDIO_INFO_PRINT("device monitor started");
    return true;
}

void DeviceMonitor::dispatch(RawDeviceEvent event)
{
    commands_->post([owner = std::weak_ptr<EventSink>(sink_), event = std::move(event)]() noexcept {
        if (const auto sink = owner.lock())
        {
            AUDIO_INFO_PRINT("action=%u dir=%u usb=%d device_id=\"%s\"",
                             static_cast<unsigned>(event.action), static_cast<unsigned>(event.direction),
                             event.is_usb, event.device_id.c_str());
            (*sink)(event);
        }
    });
}

void DeviceMonitor::log_stopped() const noexcept
{
    if (sink_)
        AUDIO_INFO_PRINT("device monitor stopped");
}

#if !AEREBORN_OS_LINUX && !AEREBORN_OS_WINDOWS
struct DeviceMonitor::Subscription {};

DeviceMonitor::DeviceMonitor() = default;
DeviceMonitor::~DeviceMonitor() = default;

std::vector<std::string> DeviceMonitor::enumerate_usb(bool) { return {}; }
bool DeviceMonitor::subscribe() { return false; }
#endif
