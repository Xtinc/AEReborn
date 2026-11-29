#include "device_monitor.h"
#include "core/audio_message.h"
#include "core/command_queue.h"
#include <cstdint>
#include <memory>
#include <utility>

#if LINUX_OS_ENVIRONMENT
#include <unistd.h>
#include <cerrno>
#if defined(AEREBORN_HAS_UDEV)
#include "backend/alsa_backend.h"
#include <libudev.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <algorithm>
#include <cstring>
#include <map>
#endif
#elif WINDOWS_OS_ENVIRONMENT
#include "backend/wasapi_backend.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <initguid.h>
#include <cfgmgr32.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <propidl.h>
#include <propsys.h>
#include <atomic>
#include <cwchar>
#include <future>
#include <mutex>
#endif

namespace aereborn
{

struct DeviceMonitor::Events
{
    Events(CommandQueue &commands, EventSink sink) : commands(commands), sink(std::move(sink)) {}

    ~Events()
    {
#if defined(AEREBORN_HAS_UDEV)
        for (const auto &entry : pending)
            commands.cancel(entry.second.timer);
#endif
    }

    void receive(RawDeviceEvent event) noexcept
    {
#if WINDOWS_OS_ENVIRONMENT
        if (event.action == RawDeviceAction::Added && !classify_added(event))
            return;
#elif defined(AEREBORN_HAS_UDEV)
        if (event.action == RawDeviceAction::Added || event.action == RawDeviceAction::Changed)
        {
            debounce(std::move(event));
            return;
        }
        if (event.action == RawDeviceAction::Removed)
        {
            const auto entry = pending.find(event.device_id);
            if (entry != pending.end())
            {
                commands.cancel(entry->second.timer);
                pending.erase(entry);
            }
        }
#endif
        deliver(std::move(event));
    }

    void deliver(RawDeviceEvent &&event) noexcept
    {
        AUDIO_INFO_PRINT("action=%u dir=%u usb=%d device_id=\"%s\"", static_cast<unsigned>(event.action),
                         static_cast<unsigned>(event.direction), event.is_usb, event.device_id.c_str());
        sink(std::move(event));
    }

    CommandQueue &commands;
    EventSink sink;

#if WINDOWS_OS_ENVIRONMENT
    static bool classify_added(RawDeviceEvent &event) noexcept;
#elif defined(AEREBORN_HAS_UDEV)
    struct Arrival
    {
        CommandQueue::TimerId timer = 0;
        RawDeviceAction action;
    };

    void debounce(RawDeviceEvent event) noexcept
    try
    {
        const auto entry = pending.emplace(event.device_id, Arrival{0, event.action}).first;
        if (entry->second.action == RawDeviceAction::Added)
            event.action = RawDeviceAction::Added;
        const auto action = event.action;
        auto rollback = make_scope_exit([&]() noexcept {
            if (!entry->second.timer)
                pending.erase(entry);
        });
        // These timers and their cancellation run on the same control thread.
        const auto timer = commands.post_after(
            std::chrono::milliseconds(200), [this, event = std::move(event)]() mutable noexcept {
                arrive(std::move(event));
            });
        if (timer)
        {
            commands.cancel(entry->second.timer);
            entry->second = {timer, action};
            rollback.dismiss();
        }
    }
    catch (...)
    {
        // Keep a previous debounce timer if its replacement could not be scheduled.
    }

    void arrive(RawDeviceEvent event) noexcept
    {
        pending.erase(event.device_id);
        const auto directions = AlsaBackend::probe_directions(event.device_id);
        if (!directions.capture && !directions.playback)
            return;
        if (!directions.capture)
            event.direction = RawDeviceDirection::Playback;
        else if (!directions.playback)
            event.direction = RawDeviceDirection::Capture;
        deliver(std::move(event));
    }

    std::map<std::string, Arrival> pending;
#endif
};

bool DeviceMonitor::start(CommandQueue &commands, EventSink sink)
{
    auto events = std::make_shared<Events>(commands, std::move(sink));
    if (!subscribe([&commands, owner = std::weak_ptr<Events>(events)](RawDeviceEvent event) {
            commands.post([owner, event = std::move(event)]() mutable noexcept {
                if (const auto events = owner.lock())
                    events->receive(std::move(event));
            });
        }))
    {
        AUDIO_ERROR_PRINT("device monitor subscription unavailable");
        return false;
    }
    events_ = std::move(events);
    AUDIO_INFO_PRINT("device monitor started");
    return true;
}

DeviceMonitor::~DeviceMonitor()
{
    stop_subscription();
    if (events_)
        AUDIO_INFO_PRINT("device monitor stopped");
}

#if LINUX_OS_ENVIRONMENT
#if defined(AEREBORN_HAS_UDEV)
namespace
{

template <class T, T *(*Release)(T *)> struct UdevDeleter
{
    void operator()(T *value) const noexcept { Release(value); }
};

template <class T, T *(*Release)(T *)>
using UdevPtr = std::unique_ptr<T, UdevDeleter<T, Release>>;

bool is_sound_card(udev_device *device) noexcept
{
    const auto *name = udev_device_get_sysname(device);
    if (!name || std::strncmp(name, "card", 4) != 0)
        return false;
    const auto *number = name + 4;
    return *number && std::all_of(number, number + std::strlen(number), [](char ch) {
        return ch >= '0' && ch <= '9';
    });
}

using CardIds = std::map<std::string, std::string>;

const std::string *remember_card(CardIds &cards, udev_device *device, const char *path)
{
    const auto *card = udev_device_get_sysattr_value(device, "id");
    if (!card || !*card)
        return nullptr;
    auto id = std::string("hw:CARD=") + card + ",DEV=0";
    auto &cached = cards[path];
    cached = std::move(id);
    return &cached;
}

void seed_cards(udev *context, CardIds &cards)
{
    UdevPtr<udev_enumerate, udev_enumerate_unref> list(udev_enumerate_new(context));
    if (!list || udev_enumerate_add_match_subsystem(list.get(), "sound") < 0 ||
        udev_enumerate_scan_devices(list.get()) < 0)
        return;

    udev_list_entry *entry;
    udev_list_entry_foreach(entry, udev_enumerate_get_list_entry(list.get()))
    {
        UdevPtr<udev_device, udev_device_unref> device(
            udev_device_new_from_syspath(context, udev_list_entry_get_name(entry)));
        if (device && is_sound_card(device.get()))
            if (const auto *path = udev_device_get_devpath(device.get()))
                remember_card(cards, device.get(), path);
    }
}

void receive_card(udev_monitor *monitor, CardIds &cards, const DeviceMonitor::EventSink &sink)
{
    UdevPtr<udev_device, udev_device_unref> device(udev_monitor_receive_device(monitor));
    if (!device || !is_sound_card(device.get()))
        return;
    const auto *action = udev_device_get_action(device.get());
    const auto *path = udev_device_get_devpath(device.get());
    if (!action || !path)
        return;

    if (std::strcmp(action, "remove") == 0)
    {
        const auto card = cards.find(path);
        if (card == cards.end())
            return;
        auto id = std::move(card->second);
        cards.erase(card);
        sink({RawDeviceAction::Removed, RawDeviceDirection::Any, std::move(id)});
    }
    else
    {
        const auto added = std::strcmp(action, "add") == 0;
        if (!added && std::strcmp(action, "change") != 0)
            return;
        const auto update = added || cards.find(path) == cards.end() ? RawDeviceAction::Added : RawDeviceAction::Changed;
        if (const auto *id = remember_card(cards, device.get(), path))
        {
            const auto usb = udev_device_get_parent_with_subsystem_devtype(device.get(), "usb", "usb_device");
            sink({update, RawDeviceDirection::Any, *id, usb != nullptr});
        }
    }
}

void listen_for_cards(udev_monitor *monitor, CardIds &cards, int monitor_fd, int wake_fd,
                      const DeviceMonitor::EventSink &sink) noexcept
{
    pollfd fds[] = {{wake_fd, POLLIN, 0}, {monitor_fd, POLLIN, 0}};
    for (;;)
    {
        if (::poll(fds, 2, -1) < 0)
        {
            if (errno == EINTR)
                continue;
            break;
        }
        if (fds[0].revents || (fds[1].revents & (POLLHUP | POLLNVAL)))
            break;
        try
        {
            receive_card(monitor, cards, sink);
        }
        catch (...)
        {
            // An event may be dropped if its data or command cannot be allocated.
        }
    }
}

} // namespace

bool DeviceMonitor::subscribe(EventSink sink)
{
    // The monitor borrows its context. Keep both alive on the listener thread.
    struct Subscription
    {
        UdevPtr<udev, udev_unref> context{udev_new()};
        UdevPtr<udev_monitor, udev_monitor_unref> monitor;
    } subscription;
    if (!subscription.context)
        return false;
    auto &monitor = subscription.monitor;
    monitor.reset(udev_monitor_new_from_netlink(subscription.context.get(), "udev"));
    if (!monitor || udev_monitor_filter_add_match_subsystem_devtype(monitor.get(), "sound", nullptr) < 0 ||
        udev_monitor_enable_receiving(monitor.get()) < 0)
        return false;

    const auto monitor_fd = udev_monitor_get_fd(monitor.get());
    if (monitor_fd < 0)
        return false;
    CardIds cards;
    seed_cards(subscription.context.get(), cards);
    wake_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake_fd_ < 0)
        return false;

    worker_ = std::thread([subscription = std::move(subscription), cards = std::move(cards), sink = std::move(sink),
                           monitor_fd, wake_fd = wake_fd_]() mutable {
        listen_for_cards(subscription.monitor.get(), cards, monitor_fd, wake_fd, sink);
    });
    return true;
}
#else
bool DeviceMonitor::subscribe(EventSink) { return false; }
#endif

void DeviceMonitor::stop_subscription() noexcept
{
    if (worker_.joinable())
    {
        const std::uint64_t wake = 1;
        while (::write(wake_fd_, &wake, sizeof(wake)) < 0 && errno == EINTR)
        {
        }
        worker_.join();
    }
    if (wake_fd_ >= 0)
        ::close(wake_fd_);
}

#elif WINDOWS_OS_ENVIRONMENT
namespace
{

struct ComApartment
{
    explicit ComApartment(DWORD mode) noexcept : result(CoInitializeEx(nullptr, mode)) {}
    ~ComApartment() { if (SUCCEEDED(result)) CoUninitialize(); }
    const HRESULT result;
};

struct ReleaseInterface
{
    void operator()(IUnknown *value) const noexcept { value->Release(); }
};

template <class T> using Interface = std::unique_ptr<T, ReleaseInterface>;

struct PropertyValue
{
    PROPVARIANT value{};
    ~PropertyValue() { PropVariantClear(&value); }
};

std::wstring utf16(const std::string &name)
{
    const auto size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.c_str(), -1, nullptr, 0);
    if (size <= 1)
        return {};
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.c_str(), -1, &result[0], size))
        return {};
    result.pop_back();
    return result;
}

Interface<IMMDeviceEnumerator> make_enumerator()
{
    IMMDeviceEnumerator *enumerator = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator))))
        return {};
    return Interface<IMMDeviceEnumerator>(enumerator);
}

RawDeviceDirection direction_of(EDataFlow flow) noexcept
{
    if (flow == eCapture)
        return RawDeviceDirection::Capture;
    if (flow == eRender)
        return RawDeviceDirection::Playback;
    return RawDeviceDirection::Any;
}

bool is_usb_audio(IMMDevice &device)
{
    IPropertyStore *store = nullptr;
    if (FAILED(device.OpenPropertyStore(STGM_READ, &store)))
        return false;
    const Interface<IPropertyStore> properties(store);
    PropertyValue instance;
    if (FAILED(properties->GetValue(PKEY_Device_InstanceId, &instance.value)) ||
        instance.value.vt != VT_LPWSTR || !instance.value.pwszVal)
        return false;

    DEVINST node;
    if (CM_Locate_DevNodeW(&node, instance.value.pwszVal, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS)
        return false;
    for (unsigned depth = 0; depth < 32; ++depth)
    {
        wchar_t id[MAX_DEVICE_ID_LEN];
        if (CM_Get_Device_IDW(node, id, MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS)
            return false;
        if (_wcsnicmp(id, L"USB\\", 4) == 0)
            return true;
        // A USB Bluetooth adapter may be an ancestor of a Bluetooth audio endpoint.
        if (_wcsnicmp(id, L"BTH", 3) == 0 || _wcsnicmp(id, L"HDAUDIO\\", 8) == 0)
            return false;
        DEVINST parent;
        if (CM_Get_Parent(&parent, node, 0) != CR_SUCCESS)
            return false;
        node = parent;
    }
    return false;
}

class NotificationClient final : public IMMNotificationClient
{
  public:
    explicit NotificationClient(DeviceMonitor::EventSink sink) : sink_(std::move(sink)) {}

    void disable() noexcept
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        sink_ = {};
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) noexcept override
    {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (iid != __uuidof(IUnknown) && iid != __uuidof(IMMNotificationClient))
            return E_NOINTERFACE;
        *out = static_cast<IMMNotificationClient *>(this);
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const auto refs = --refs_;
        if (!refs)
            delete this;
        return refs;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR id) noexcept override
    {
        return emit(id, RawDeviceAction::Added);
    }

    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR id) noexcept override
    {
        return emit(id, RawDeviceAction::Removed);
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR id, DWORD state) noexcept override
    {
        if (state == DEVICE_STATE_ACTIVE)
            return OnDeviceAdded(id);
        if (state & (DEVICE_STATE_DISABLED | DEVICE_STATE_NOTPRESENT | DEVICE_STATE_UNPLUGGED))
            return OnDeviceRemoved(id);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR id) noexcept override
    {
        const auto direction = direction_of(flow);
        if (role == eConsole && direction != RawDeviceDirection::Any)
            return emit(id, RawDeviceAction::DefaultChanged, direction);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) noexcept override { return S_OK; }

  private:
    HRESULT emit(LPCWSTR id, RawDeviceAction action, RawDeviceDirection direction = RawDeviceDirection::Any) noexcept
    {
        try
        {
            auto name = WasapiBackend::utf8_id(id);
            if (!name.empty())
            {
                const std::lock_guard<std::mutex> lock(mutex_);
                if (sink_)
                    sink_({action, direction, std::move(name)});
            }
        }
        catch (...)
        {
            return E_OUTOFMEMORY;
        }
        return S_OK;
    }

    std::mutex mutex_;
    DeviceMonitor::EventSink sink_;
    std::atomic<ULONG> refs_{1};
};

} // namespace

void DeviceMonitor::stop_subscription() noexcept
{
    if (worker_.joinable())
    {
        SetEvent(wake_event_);
        worker_.join();
    }
    if (wake_event_)
        CloseHandle(wake_event_);
}

bool DeviceMonitor::subscribe(EventSink sink)
{
    wake_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!wake_event_)
        return false;

    Interface<NotificationClient> client(new NotificationClient(std::move(sink)));
    std::promise<bool> ready;
    auto result = ready.get_future();
    worker_ = std::thread([client = std::move(client), ready = std::move(ready), wake_event = wake_event_]() mutable {
        const ComApartment apartment(COINIT_MULTITHREADED);
        const auto enumerator = SUCCEEDED(apartment.result) ? make_enumerator() : Interface<IMMDeviceEnumerator>{};
        if (!enumerator || FAILED(enumerator->RegisterEndpointNotificationCallback(client.get())))
        {
            ready.set_value(false);
            return;
        }

        // Keep the client alive until it is unregistered on this COM thread.
        ready.set_value(true);
        WaitForSingleObject(wake_event, INFINITE);
        client->disable();
        enumerator->UnregisterEndpointNotificationCallback(client.get());
    });
    if (result.get())
        return true;
    worker_.join();
    CloseHandle(wake_event_);
    wake_event_ = nullptr;
    return false;
}

bool DeviceMonitor::Events::classify_added(RawDeviceEvent &event) noexcept
try
{
    const ComApartment apartment(COINIT_APARTMENTTHREADED);
    if (FAILED(apartment.result) && apartment.result != RPC_E_CHANGED_MODE)
        return false;
    const auto enumerator = make_enumerator();
    const auto id = utf16(event.device_id);
    IMMDevice *raw = nullptr;
    if (!enumerator || id.empty() || FAILED(enumerator->GetDevice(id.c_str(), &raw)))
        return false;
    const Interface<IMMDevice> device(raw);
    DWORD state = 0;
    if (FAILED(device->GetState(&state)) || state != DEVICE_STATE_ACTIVE)
        return false;

    IMMEndpoint *endpoint_ptr = nullptr;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&endpoint_ptr))))
        return false;
    const Interface<IMMEndpoint> endpoint(endpoint_ptr);
    EDataFlow direction;
    if (FAILED(endpoint->GetDataFlow(&direction)))
        return false;
    event.direction = direction_of(direction);
    if (event.direction == RawDeviceDirection::Any)
        return false;
    event.is_usb = is_usb_audio(*device);
    return true;
}
catch (...)
{
    return false;
}
#else

bool DeviceMonitor::subscribe(EventSink) { return false; }
void DeviceMonitor::stop_subscription() noexcept {}

#endif

} // namespace aereborn
