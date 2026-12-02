#include "device_monitor.h"
#include "core/audio_message.h"
#include "core/command_queue.h"
#include <algorithm>
#include <cstdint>
#include <memory>
#include <utility>

#if AEREBORN_OS_LINUX
#include <unistd.h>
#include <cerrno>
#if defined(AEREBORN_HAS_UDEV)
#include "backend/alsa_backend.h"
#include <libudev.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <list>
#include <map>
#endif
#elif AEREBORN_OS_WINDOWS
#include "backend/wasapi_backend.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <initguid.h>
#include <devicetopology.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <propidl.h>
#include <propsys.h>
#include <atomic>
#include <cwchar>
#include <future>
#endif

namespace aereborn
{

bool DeviceMonitor::start(CommandQueue &commands, EventSink sink)
{
    auto receiver = std::make_shared<EventSink>(std::move(sink));
    if (!subscribe([&commands, owner = std::weak_ptr<EventSink>(receiver)](RawDeviceEvent event) {
            commands.post([owner, event = std::move(event)]() mutable noexcept {
                if (const auto sink = owner.lock())
                {
                    AUDIO_INFO_PRINT("action=%u dir=%u usb=%d device_id=\"%s\"",
                                     static_cast<unsigned>(event.action), static_cast<unsigned>(event.direction),
                                     event.is_usb, event.device_id.c_str());
                    (*sink)(std::move(event));
                }
            });
        }))
    {
        AUDIO_ERROR_PRINT("device monitor subscription unavailable");
        return false;
    }
    sink_ = std::move(receiver);
    AUDIO_INFO_PRINT("device monitor started");
    return true;
}

DeviceMonitor::~DeviceMonitor()
{
    stop_subscription();
    if (sink_)
        AUDIO_INFO_PRINT("device monitor stopped");
}

#if AEREBORN_OS_LINUX
#if defined(AEREBORN_HAS_UDEV)
namespace
{

template <class T, T *(*Release)(T *)> struct UdevDeleter
{
    void operator()(T *value) const noexcept { Release(value); }
};

template <class T, T *(*Release)(T *)>
using UdevPtr = std::unique_ptr<T, UdevDeleter<T, Release>>;

long card_number(udev_device *device) noexcept
{
    const auto *name = udev_device_get_sysname(device);
    if (!name || std::strncmp(name, "card", 4) != 0 || name[4] < '0' || name[4] > '9')
        return -1;
    char *end;
    const auto number = std::strtol(name + 4, &end, 10);
    return *end ? -1 : number;
}

using CardIds = std::map<std::string, std::string>;

std::string card_id(udev_device *device)
{
    const auto *card = udev_device_get_sysattr_value(device, "id");
    return card && *card ? std::string("hw:CARD=") + card + ",DEV=0" : std::string{};
}

bool is_usb_audio(udev_device *device) noexcept
{
    return udev_device_get_parent_with_subsystem_devtype(device, "usb", "usb_device") != nullptr;
}

const std::string *remember_card(CardIds &cards, udev_device *device, const char *path)
{
    auto id = card_id(device);
    if (id.empty())
        return nullptr;
    auto &cached = cards[path];
    cached = std::move(id);
    return &cached;
}

template <class Visit> void visit_cards(udev *context, Visit visit)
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
        if (device)
        {
            const auto number = card_number(device.get());
            if (number >= 0)
                visit(device.get(), number);
        }
    }
}

template <class Sink> void receive_card(udev_monitor *monitor, CardIds &cards, const Sink &sink)
{
    UdevPtr<udev_device, udev_device_unref> device(udev_monitor_receive_device(monitor));
    if (!device || card_number(device.get()) < 0)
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
            sink({update, RawDeviceDirection::Any, *id, is_usb_audio(device.get())});
    }
}

void listen_for_cards(udev *context, udev_monitor *monitor, int monitor_fd, int wake_fd,
                      const DeviceMonitor::EventSink &sink) noexcept
{
    CardIds cards;
    try
    {
        visit_cards(context, [&](udev_device *device, long) {
            if (const auto *path = udev_device_get_devpath(device))
                remember_card(cards, device, path);
        });
    }
    catch (...)
    {
        // Keep listening if some existing cards could not be cached.
    }

    using Clock = std::chrono::steady_clock;
    constexpr std::chrono::milliseconds debounce_delay{200};
    struct Arrival
    {
        RawDeviceEvent event;
        Clock::time_point due;
    };
    // All arrivals use the same delay, so the front is always the next deadline.
    std::list<Arrival> pending;
    const auto on_card = [&](RawDeviceEvent event) {
        const auto entry = std::find_if(pending.begin(), pending.end(), [&](const Arrival &arrival) {
            return arrival.event.device_id == event.device_id;
        });
        if (event.action == RawDeviceAction::Removed)
        {
            if (entry != pending.end())
                pending.erase(entry);
            sink(std::move(event));
            return;
        }
        const auto due = Clock::now() + debounce_delay;
        if (entry == pending.end())
            pending.push_back({std::move(event), due});
        else
        {
            if (entry->event.action == RawDeviceAction::Added)
                event.action = RawDeviceAction::Added;
            *entry = {std::move(event), due};
            pending.splice(pending.end(), pending, entry);
        }
    };

    pollfd fds[] = {{wake_fd, POLLIN, 0}, {monitor_fd, POLLIN, 0}};
    for (;;)
    {
        int timeout = -1;
        if (!pending.empty())
        {
            const auto remaining = pending.front().due - Clock::now();
            const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(remaining);
            timeout = remaining <= Clock::duration::zero() ? 0 : static_cast<int>(millis.count()) + 1;
        }
        if (::poll(fds, 2, timeout) < 0)
        {
            if (errno == EINTR)
                continue;
            break;
        }
        if (fds[0].revents || (fds[1].revents & (POLLHUP | POLLNVAL)))
            break;
        try
        {
            if (fds[1].revents & (POLLIN | POLLERR))
                receive_card(monitor, cards, on_card);
            if (!pending.empty() && pending.front().due <= Clock::now())
            {
                auto event = std::move(pending.front().event);
                pending.pop_front();
                const auto directions = AlsaBackend::probe_directions(event.device_id);
                if (!directions.capture && !directions.playback)
                    continue;
                if (directions.capture != directions.playback)
                    event.direction = directions.capture ? RawDeviceDirection::Capture : RawDeviceDirection::Playback;
                sink(std::move(event));
            }
        }
        catch (...)
        {
            // An event may be dropped if its data or command cannot be allocated.
        }
    }
}

} // namespace

std::vector<std::string> DeviceMonitor::enumerate_usb(bool capture)
{
    const UdevPtr<udev, udev_unref> context(udev_new());
    if (!context)
        return {};

    std::vector<std::pair<long, std::string>> cards;
    visit_cards(context.get(), [&](udev_device *device, long number) {
        if (!is_usb_audio(device))
            return;
        auto id = card_id(device);
        if (id.empty())
            return;
        const auto directions = AlsaBackend::probe_directions(id, {capture, !capture});
        if (capture ? directions.capture : directions.playback)
            cards.emplace_back(number, std::move(id));
    });
    std::sort(cards.rbegin(), cards.rend());

    std::vector<std::string> ids;
    ids.reserve(cards.size());
    for (auto &card : cards)
        ids.push_back(std::move(card.second));
    return ids;
}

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
    wake_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake_fd_ < 0)
        return false;

    worker_ = std::thread([subscription = std::move(subscription), sink = std::move(sink),
                           monitor_fd, wake_fd = wake_fd_]() mutable {
        listen_for_cards(subscription.context.get(), subscription.monitor.get(), monitor_fd, wake_fd, sink);
    });
    return true;
}
#else
std::vector<std::string> DeviceMonitor::enumerate_usb(bool) { return {}; }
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

#elif AEREBORN_OS_WINDOWS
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
using ComString = std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)>;

struct PropertyValue
{
    PROPVARIANT value{};
    ~PropertyValue() { PropVariantClear(&value); }
};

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

bool is_usb_audio(IMMDeviceEnumerator &enumerator, IMMDevice &endpoint)
{
    IDeviceTopology *raw_topology = nullptr;
    if (FAILED(endpoint.Activate(__uuidof(IDeviceTopology), CLSCTX_ALL, nullptr,
                                 reinterpret_cast<void **>(&raw_topology))))
        return false;
    const Interface<IDeviceTopology> topology(raw_topology);
    IConnector *raw_connector = nullptr;
    if (FAILED(topology->GetConnector(0, &raw_connector)))
        return false;
    const Interface<IConnector> connector(raw_connector);

    LPWSTR raw_id = nullptr;
    if (FAILED(connector->GetDeviceIdConnectedTo(&raw_id)))
        return false;
    const ComString adapter_id(raw_id, CoTaskMemFree);
    IMMDevice *raw_adapter = nullptr;
    if (!adapter_id || FAILED(enumerator.GetDevice(adapter_id.get(), &raw_adapter)))
        return false;
    const Interface<IMMDevice> adapter(raw_adapter);

    IPropertyStore *store = nullptr;
    if (FAILED(adapter->OpenPropertyStore(STGM_READ, &store)))
        return false;
    const Interface<IPropertyStore> properties(store);
    PropertyValue instance;
    if (FAILED(properties->GetValue(PKEY_Device_InstanceId, &instance.value)) ||
        instance.value.vt != VT_LPWSTR || !instance.value.pwszVal)
        return false;

    // Match the adapter's PnP instance ID, which starts with USB\VID_xxxx&PID_yyyy for USB audio.
    const auto *id = instance.value.pwszVal;
    return std::wcslen(id) >= 21 && std::wcsncmp(id, L"USB\\VID_", 8) == 0 &&
           std::wcsncmp(id + 12, L"&PID_", 5) == 0;
}

std::string endpoint_id(IMMDevice &device)
{
    LPWSTR raw = nullptr;
    if (FAILED(device.GetId(&raw)))
        return {};
    const ComString id(raw, CoTaskMemFree);
    return WasapiBackend::utf8_id(id.get());
}

class NotificationClient final : public IMMNotificationClient
{
  public:
    struct Notification
    {
        RawDeviceAction action;
        RawDeviceDirection direction;
        std::wstring id;
        Notification *next = nullptr;
    };

    NotificationClient() : ready_(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {}

    ~NotificationClient()
    {
        discard(pending_.load(std::memory_order_acquire));
        if (ready_)
            CloseHandle(ready_);
    }

    HANDLE ready_event() const noexcept { return ready_; }

    Notification *take_pending() noexcept
    {
        // Reverse the published list to process notifications in arrival order.
        auto *pending = pending_.exchange(nullptr, std::memory_order_acquire);
        Notification *ordered = nullptr;
        while (pending)
        {
            auto *next = pending->next;
            pending->next = ordered;
            ordered = std::exchange(pending, next);
        }
        return ordered;
    }

    static void discard(Notification *pending) noexcept
    {
        while (pending)
        {
            auto *next = pending->next;
            delete pending;
            pending = next;
        }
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
        if (!id || !*id)
            return S_OK;
        try
        {
            // COM callbacks publish IDs without waiting for the worker's device queries.
            auto *notification = new Notification{action, direction, id};
            auto *head = pending_.load(std::memory_order_relaxed);
            do
            {
                notification->next = head;
            } while (!pending_.compare_exchange_weak(head, notification, std::memory_order_release,
                                                      std::memory_order_relaxed));
            SetEvent(ready_);
        }
        catch (...)
        {
            return E_OUTOFMEMORY;
        }
        return S_OK;
    }

    const HANDLE ready_;
    std::atomic<Notification *> pending_{nullptr};
    std::atomic<ULONG> refs_{1};
};

bool classify_added(IMMDeviceEnumerator &enumerator, const wchar_t *id, RawDeviceEvent &event)
{
    IMMDevice *raw = nullptr;
    if (FAILED(enumerator.GetDevice(id, &raw)))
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
    event.is_usb = is_usb_audio(enumerator, *device);
    return true;
}

void listen_for_endpoints(NotificationClient &client, IMMDeviceEnumerator &enumerator, HANDLE stop,
                          const DeviceMonitor::EventSink &sink) noexcept
{
    const HANDLE events[] = {stop, client.ready_event()};
    while (WaitForMultipleObjects(2, events, FALSE, INFINITE) == WAIT_OBJECT_0 + 1)
    {
        auto *next = client.take_pending();
        while (next)
        {
            if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0)
            {
                NotificationClient::discard(next);
                return;
            }
            const std::unique_ptr<NotificationClient::Notification> notification(next);
            next = notification->next;
            try
            {
                const auto *id = notification->id.c_str();
                RawDeviceEvent event{notification->action, notification->direction, WasapiBackend::utf8_id(id)};
                if (!event.device_id.empty() &&
                    (event.action != RawDeviceAction::Added || classify_added(enumerator, id, event)))
                    sink(std::move(event));
            }
            catch (...)
            {
                // An event may be dropped if its data or command cannot be allocated.
            }
        }
    }
}

} // namespace

std::vector<std::string> DeviceMonitor::enumerate_usb(bool capture)
{
    const ComApartment apartment(COINIT_APARTMENTTHREADED);
    if (FAILED(apartment.result) && apartment.result != RPC_E_CHANGED_MODE)
        return {};

    const auto enumerator = make_enumerator();
    const auto flow = capture ? eCapture : eRender;
    IMMDeviceCollection *raw = nullptr;
    if (!enumerator || FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &raw)))
        return {};
    const Interface<IMMDeviceCollection> devices(raw);
    UINT count = 0;
    if (FAILED(devices->GetCount(&count)))
        return {};

    std::vector<std::string> ids;
    for (UINT i = 0; i < count; ++i)
    {
        IMMDevice *raw_device = nullptr;
        if (FAILED(devices->Item(i, &raw_device)))
            continue;
        const Interface<IMMDevice> device(raw_device);
        if (!is_usb_audio(*enumerator, *device))
            continue;
        auto id = endpoint_id(*device);
        if (!id.empty())
            ids.push_back(std::move(id));
    }
    IMMDevice *raw_default = nullptr;
    if (!ids.empty() && SUCCEEDED(enumerator->GetDefaultAudioEndpoint(flow, eConsole, &raw_default)))
    {
        const Interface<IMMDevice> device(raw_default);
        const auto preferred = std::find(ids.begin(), ids.end(), endpoint_id(*device));
        if (preferred != ids.end())
            std::rotate(ids.begin(), preferred, preferred + 1);
    }
    return ids;
}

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
    Interface<NotificationClient> client(new NotificationClient);
    if (!client->ready_event())
        return false;
    std::promise<bool> ready;
    auto result = ready.get_future();

    wake_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!wake_event_)
        return false;
    worker_ = std::thread([client = std::move(client), sink = std::move(sink), ready = std::move(ready),
                           wake_event = wake_event_]() mutable {
        const ComApartment apartment(COINIT_MULTITHREADED);
        const auto enumerator = SUCCEEDED(apartment.result) ? make_enumerator() : Interface<IMMDeviceEnumerator>{};
        if (!enumerator || FAILED(enumerator->RegisterEndpointNotificationCallback(client.get())))
        {
            ready.set_value(false);
            return;
        }

        // Keep the client alive until it is unregistered on this COM thread.
        ready.set_value(true);
        listen_for_endpoints(*client, *enumerator, wake_event, sink);
        enumerator->UnregisterEndpointNotificationCallback(client.get());
    });
    if (result.get())
        return true;
    worker_.join();
    CloseHandle(wake_event_);
    wake_event_ = nullptr;
    return false;
}

#else

std::vector<std::string> DeviceMonitor::enumerate_usb(bool) { return {}; }
bool DeviceMonitor::subscribe(EventSink) { return false; }
void DeviceMonitor::stop_subscription() noexcept {}

#endif

} // namespace aereborn
