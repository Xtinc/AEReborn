#include "device_monitor.h"
#include <algorithm>
#include <thread>
#include <utility>
#include <cstdint>
#include "backend/wasapi_backend.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <initguid.h>
#include "backend/win_com.h"
#include <devicetopology.h>
#include <functiondiscoverykeys_devpkey.h>
#include <propsys.h>
#include <atomic>
#include <cwchar>
#include <future>

using namespace aereborn;

namespace
{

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
    const ComPtr<IDeviceTopology> topology(raw_topology);
    IConnector *raw_connector = nullptr;
    if (FAILED(topology->GetConnector(0, &raw_connector)))
        return false;
    const ComPtr<IConnector> connector(raw_connector);

    LPWSTR raw_id = nullptr;
    if (FAILED(connector->GetDeviceIdConnectedTo(&raw_id)))
        return false;
    const ComBuffer<wchar_t> adapter_id(raw_id);
    IMMDevice *raw_adapter = nullptr;
    if (!adapter_id || FAILED(enumerator.GetDevice(adapter_id.get(), &raw_adapter)))
        return false;
    const ComPtr<IMMDevice> adapter(raw_adapter);

    IPropertyStore *store = nullptr;
    if (FAILED(adapter->OpenPropertyStore(STGM_READ, &store)))
        return false;
    const ComPtr<IPropertyStore> properties(store);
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
    const ComBuffer<wchar_t> id(raw);
    return WasapiBackend::utf8_id(id.get());
}

bool classify_added(IMMDeviceEnumerator &enumerator, const wchar_t *id, RawDeviceEvent &event)
{
    IMMDevice *raw = nullptr;
    if (FAILED(enumerator.GetDevice(id, &raw)))
        return false;
    const ComPtr<IMMDevice> device(raw);
    DWORD state = 0;
    if (FAILED(device->GetState(&state)) || state != DEVICE_STATE_ACTIVE)
        return false;

    IMMEndpoint *endpoint_ptr = nullptr;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&endpoint_ptr))))
        return false;
    const ComPtr<IMMEndpoint> endpoint(endpoint_ptr);
    EDataFlow direction;
    if (FAILED(endpoint->GetDataFlow(&direction)))
        return false;
    event.direction = direction_of(direction);
    if (event.direction == RawDeviceDirection::Any)
        return false;
    event.is_usb = is_usb_audio(enumerator, *device);
    return true;
}

} // namespace

class DeviceMonitor::NotificationClient final : public IMMNotificationClient
{
  public:
    NotificationClient() noexcept
        : queue_(CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1))
    {
    }

    ~NotificationClient()
    {
        if (!queue_)
            return;
        ULONG_PTR payload;
        while (dequeue(0, payload))
            delete reinterpret_cast<Notification *>(payload);
        CloseHandle(queue_);
    }

    bool valid() const noexcept { return queue_ != nullptr; }

    void stop() noexcept
    {
        stopping_.store(true);
        PostQueuedCompletionStatus(queue_, 0, 0, nullptr);
    }

    void listen(IMMDeviceEnumerator &enumerator, DeviceMonitor &monitor) noexcept;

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
    struct Notification
    {
        RawDeviceAction action;
        RawDeviceDirection direction;
        std::wstring id;
    };

    bool dequeue(DWORD timeout, ULONG_PTR &payload) noexcept
    {
        DWORD bytes;
        OVERLAPPED *overlapped;
        return GetQueuedCompletionStatus(queue_, &bytes, &payload, &overlapped, timeout) != FALSE;
    }

    HRESULT emit(LPCWSTR id, RawDeviceAction action, RawDeviceDirection direction = RawDeviceDirection::Any) noexcept
    {
        if (!id || !*id || stopping_.load())
            return S_OK;
        try
        {
            // IMMNotificationClient callbacks must not wait on a synchronization object.
            auto *notification = new Notification{action, direction, id};
            const auto payload = reinterpret_cast<ULONG_PTR>(notification);
            if (PostQueuedCompletionStatus(queue_, 0, payload, nullptr))
                return S_OK; // The receiver owns the notification as soon as it is queued.
            const auto error = GetLastError();
            delete notification;
            return HRESULT_FROM_WIN32(error);
        }
        catch (...)
        {
            return E_OUTOFMEMORY;
        }
    }

    const HANDLE queue_;
    std::atomic<bool> stopping_{false};
    std::atomic<ULONG> refs_{1};
};

void DeviceMonitor::NotificationClient::listen(IMMDeviceEnumerator &enumerator, DeviceMonitor &monitor) noexcept
{
    // Check stopping_ periodically in case posting the stop packet fails.
    constexpr DWORD stop_check_ms = 1000;
    for (;;)
    {
        ULONG_PTR payload;
        if (!dequeue(stop_check_ms, payload))
        {
            if (GetLastError() == WAIT_TIMEOUT && !stopping_.load())
                continue;
            return;
        }
        const std::unique_ptr<Notification> notification(reinterpret_cast<Notification *>(payload));
        if (!notification || stopping_.load())
            return;
        try
        {
            const auto *id = notification->id.c_str();
            RawDeviceEvent event{notification->action, notification->direction, WasapiBackend::utf8_id(id)};
            if (!event.device_id.empty() &&
                (event.action != RawDeviceAction::Added || classify_added(enumerator, id, event)))
                monitor.dispatch(std::move(event));
        }
        catch (...)
        {
            // An event may be dropped if its data or command cannot be allocated.
        }
    }
}

std::vector<std::string> DeviceMonitor::enumerate_usb(bool capture)
{
    const ComApartment apartment(COINIT_APARTMENTTHREADED);
    if (!apartment.ready(true))
        return {};

    const auto enumerator = make_enumerator();
    if (!enumerator)
        return {};

    const auto flow = capture ? eCapture : eRender;
    std::vector<std::string> ids;
    visit_active_endpoints(*enumerator, flow, [&](const ComPtr<IMMDevice> &device) {
        if (!is_usb_audio(*enumerator, *device))
            return true;
        auto id = endpoint_id(*device);
        if (!id.empty())
            ids.push_back(std::move(id));
        return true;
    });
    IMMDevice *raw_default = nullptr;
    if (!ids.empty() && SUCCEEDED(enumerator->GetDefaultAudioEndpoint(flow, eConsole, &raw_default)))
    {
        const ComPtr<IMMDevice> device(raw_default);
        const auto preferred = std::find(ids.begin(), ids.end(), endpoint_id(*device));
        if (preferred != ids.end())
            std::rotate(ids.begin(), preferred, preferred + 1);
    }
    return ids;
}

struct DeviceMonitor::Subscription
{
    ~Subscription()
    {
        if (worker.joinable())
        {
            client->stop();
            worker.join();
        }
    }

    ComPtr<NotificationClient> client{new NotificationClient};
    std::thread worker;
};

DeviceMonitor::DeviceMonitor() = default;

DeviceMonitor::~DeviceMonitor()
{
    subscription_.reset();
    log_stopped();
}

bool DeviceMonitor::subscribe()
{
    auto subscription = std::make_unique<Subscription>();
    auto *client = subscription->client.get();
    if (!client->valid())
        return false;
    std::promise<bool> ready;
    auto result = ready.get_future();

    subscription->worker = std::thread([this, client, ready = std::move(ready)]() mutable {
        const ComApartment apartment(COINIT_MULTITHREADED);
        const auto enumerator = apartment.ready() ? make_enumerator() : ComPtr<IMMDeviceEnumerator>{};
        const bool subscribed = enumerator && SUCCEEDED(enumerator->RegisterEndpointNotificationCallback(client));
        ready.set_value(subscribed);
        if (subscribed)
        {
            client->listen(*enumerator, *this);
            enumerator->UnregisterEndpointNotificationCallback(client);
        }
    });
    if (!result.get())
        return false;
    subscription_ = std::move(subscription);
    return true;
}
