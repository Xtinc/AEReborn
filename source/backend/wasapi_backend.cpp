#include "wasapi_backend.h"
#include "audio_plugins.h"
#include "core/audio_message.h"

#if !AEREBORN_OS_WINDOWS
#error "WASAPI requires a Windows Vista or later SDK target (_WIN32_WINNT >= 0x0600)"
#endif

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <initguid.h>
#include "win_com.h"
#include <audioclient.h>
#include <propsys.h>
#include <functiondiscoverykeys_devpkey.h>
#include <algorithm>
#include <cassert>
#include <cstring>
#include <cwchar>
#include <limits>
#include <memory>
#include <utility>

using namespace aereborn;

namespace
{

struct CloseEvent
{
    void operator()(void *event) const noexcept { CloseHandle(event); }
};

RetCode record_failure(WasapiBackend::Failure &failure, const char *operation, HRESULT error) noexcept
{
    failure = {operation, static_cast<std::int32_t>(error)};
    if (error == AUDCLNT_E_WRONG_ENDPOINT_TYPE || error == E_INVALIDARG ||
        error == HRESULT_FROM_WIN32(ERROR_NO_UNICODE_TRANSLATION))
        return RetCode::EPARAM;
    if (error == AUDCLNT_E_UNSUPPORTED_FORMAT)
        return RetCode::INVFMT;
    if (error == AUDCLNT_E_DEVICE_INVALIDATED || error == HRESULT_FROM_WIN32(ERROR_NOT_FOUND))
        return RetCode::DEVLOST;
    if (error == E_OUTOFMEMORY)
        return RetCode::TOOLARGE;
    return RetCode::IOFAILED;
}

Result<std::wstring> device_name(const std::string &name, WasapiBackend::Failure &failure)
{
    if (name.empty() || name == "default")
        return std::wstring{};
    if (name.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return RetCode::TOOLARGE;
    const auto bytes = static_cast<int>(name.size());
    const auto size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(), bytes, nullptr, 0);
    if (!size)
        return record_failure(failure, "MultiByteToWideChar", HRESULT_FROM_WIN32(GetLastError()));
    std::wstring wide(static_cast<std::size_t>(size), L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(), bytes, &wide[0], size))
        return record_failure(failure, "MultiByteToWideChar", HRESULT_FROM_WIN32(GetLastError()));
    return wide;
}

Result<ComPtr<IMMDeviceEnumerator>> open_enumerator(WasapiBackend::Failure &failure) noexcept
{
    HRESULT rc;
    auto enumerator = make_enumerator(&rc);
    if (FAILED(rc))
        return record_failure(failure, "CoCreateInstance(MMDeviceEnumerator)", rc);
    return enumerator;
}

bool read_friendly_name(IMMDevice &device, PropertyValue &friendly) noexcept
{
    IPropertyStore *properties_ptr = nullptr;
    if (FAILED(device.OpenPropertyStore(STGM_READ, &properties_ptr)))
        return false;
    const ComPtr<IPropertyStore> properties(properties_ptr);
    return SUCCEEDED(properties->GetValue(PKEY_Device_FriendlyName, &friendly.value)) &&
           friendly.value.vt == VT_LPWSTR && friendly.value.pwszVal;
}

Result<ComPtr<IMMDevice>> find_friendly_name(IMMDeviceEnumerator &enumerator, const std::wstring &name,
                                                EDataFlow direction, WasapiBackend::Failure &failure)
{
    ComPtr<IMMDevice> match;
    bool exact = false;
    bool ambiguous = false;
    const auto enumeration = visit_active_endpoints(enumerator, direction, [&](ComPtr<IMMDevice> device) {
        PropertyValue friendly;
        if (!read_friendly_name(*device, friendly))
            return true;

        const auto *value = friendly.value.pwszVal;
        const auto exact_name = name == value;
        if (!exact_name && (exact || !std::wcsstr(value, name.c_str())))
            return true;

        if (match && exact_name == exact)
        {
            ambiguous = true;
            return !exact;
        }
        match = std::move(device);
        exact = exact_name;
        ambiguous = false;
        return true;
    });
    if (FAILED(enumeration.result))
        return record_failure(failure, enumeration.operation, enumeration.result);
    if (ambiguous)
        return record_failure(failure, "Ambiguous WASAPI friendly name", E_INVALIDARG);
    if (match)
        return match;
    return record_failure(failure, "WASAPI friendly name", HRESULT_FROM_WIN32(ERROR_NOT_FOUND));
}

Result<ComPtr<IMMDevice>> resolve_device(const std::string &selection,
                                            EDataFlow direction, WasapiBackend::Failure &failure)
{
    const auto name = device_name(selection, failure);
    if (!name)
        return name.ret_code();
    const auto enumerator = open_enumerator(failure);
    if (!enumerator)
        return enumerator.ret_code();

    const auto &wide = name.value();
    auto &devices = *enumerator.value();
    IMMDevice *device_ptr = nullptr;
    const auto use_default = wide.empty();
    auto rc = use_default ? devices.GetDefaultAudioEndpoint(direction, eConsole, &device_ptr)
                          : devices.GetDevice(wide.c_str(), &device_ptr);
    if (FAILED(rc))
    {
        // GetDevice can reject a friendly name as an invalid endpoint ID.
        if (!use_default && (rc == E_INVALIDARG || rc == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)))
            return find_friendly_name(devices, wide, direction, failure);
        return record_failure(failure, use_default ? "GetDefaultAudioEndpoint" : "GetDevice", rc);
    }

    ComPtr<IMMDevice> device(device_ptr);
    if (use_default)
        return device;
    IMMEndpoint *endpoint_ptr = nullptr;
    rc = device->QueryInterface(IID_PPV_ARGS(&endpoint_ptr));
    if (FAILED(rc))
        return record_failure(failure, "QueryInterface(IMMEndpoint)", rc);
    const ComPtr<IMMEndpoint> endpoint(endpoint_ptr);
    EDataFlow flow;
    rc = endpoint->GetDataFlow(&flow);
    if (FAILED(rc))
        return record_failure(failure, "IMMEndpoint::GetDataFlow", rc);
    if (flow != direction)
        return record_failure(failure, "WASAPI endpoint direction", AUDCLNT_E_WRONG_ENDPOINT_TYPE);
    return device;
}

Result<ComBuffer<wchar_t>> get_endpoint_id(IMMDevice &device, WasapiBackend::Failure &failure) noexcept
{
    LPWSTR id = nullptr;
    const auto rc = device.GetId(&id);
    if (FAILED(rc))
        return record_failure(failure, "IMMDevice::GetId", rc);
    return ComBuffer<wchar_t>(id);
}

Result<ComPtr<IAudioClient>> activate(IMMDevice &device, WasapiBackend::Failure &failure) noexcept
{
    DWORD state = 0;
    auto rc = device.GetState(&state);
    if (FAILED(rc))
        return record_failure(failure, "IMMDevice::GetState", rc);
    if (state != DEVICE_STATE_ACTIVE)
        return record_failure(failure, "IMMDevice::GetState", AUDCLNT_E_DEVICE_INVALIDATED);

    IAudioClient *client_ptr = nullptr;
    rc = device.Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&client_ptr));
    if (FAILED(rc))
        return record_failure(failure, "IMMDevice::Activate(IAudioClient)", rc);
    return ComPtr<IAudioClient>(client_ptr);
}

SampleFormat sample_format(const WAVEFORMATEX &format) noexcept
{
    auto tag = format.wFormatTag;
    if (tag == WAVE_FORMAT_EXTENSIBLE)
    {
        if (format.cbSize < sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))
            return {};
        const auto &ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE &>(format);
        constexpr GUID pcm{1, 0, 0x0010, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};
        constexpr GUID floating{3, 0, 0x0010, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};
        if (IsEqualGUID(ext.SubFormat, pcm))
            tag = WAVE_FORMAT_PCM;
        else if (IsEqualGUID(ext.SubFormat, floating))
            tag = WAVE_FORMAT_IEEE_FLOAT;
        else
            return {};
    }
    if (tag == WAVE_FORMAT_IEEE_FLOAT && format.wBitsPerSample == 32)
        return SampleFormat::F32LE;
    if (tag == WAVE_FORMAT_PCM)
    {
        switch (format.wBitsPerSample)
        {
        case 16: return SampleFormat::S16LE;
        case 24: return SampleFormat::S24_3LE;
        case 32: return SampleFormat::S32LE;
        }
    }
    return {};
}

Result<UINT32> initialize(IAudioClient &client, const WAVEFORMATEX &format, WasapiBackend::Failure &failure) noexcept
{
    auto rc = client.Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                0, 0, &format, nullptr);
    if (FAILED(rc))
        return record_failure(failure, "IAudioClient::Initialize", rc);
    UINT32 capacity = 0;
    rc = client.GetBufferSize(&capacity);
    if (FAILED(rc))
        return record_failure(failure, "IAudioClient::GetBufferSize", rc);
    return capacity;
}

} // namespace

std::string WasapiBackend::utf8_id(const wchar_t *id)
{
    if (!id)
        return {};
    const auto size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, id, -1, nullptr, 0, nullptr, nullptr);
    if (size <= 1)
        return {};
    std::string result(static_cast<std::size_t>(size), '\0');
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, id, -1, &result[0], size, nullptr, nullptr))
        return {};
    result.pop_back();
    return result;
}

std::string WasapiBackend::endpoint_id() const
{
    return utf8_id(device_id_.c_str());
}

std::string WasapiBackend::resolve_device_id(const std::string &name, bool capture)
{
    const ComApartment com(COINIT_APARTMENTTHREADED);
    if (FAILED(com.result) && com.result != RPC_E_CHANGED_MODE)
        return {};
    Failure failure;
    const auto device = resolve_device(name, capture ? eCapture : eRender, failure);
    if (!device)
        return {};
    const auto id = get_endpoint_id(*device.value(), failure);
    return id ? utf8_id(id.value().get()) : std::string{};
}

std::vector<DeviceInfo> WasapiBackend::enumerate_devices()
{
    const ComApartment com(COINIT_APARTMENTTHREADED);
    if (FAILED(com.result) && com.result != RPC_E_CHANGED_MODE)
        throw Error(RetCode::IOFAILED, "Could not initialize COM for WASAPI enumeration");

    Failure failure;
    const auto enumerator = open_enumerator(failure);
    if (!enumerator)
        throw Error(RetCode::IOFAILED, "Could not create the WASAPI device enumerator");

    std::vector<DeviceInfo> devices;
    for (const auto flow : {eCapture, eRender})
    {
        const auto enumeration = visit_active_endpoints(*enumerator.value(), flow, [&](const ComPtr<IMMDevice> &device) {
            const auto id = get_endpoint_id(*device, failure);
            auto name = id ? utf8_id(id.value().get()) : std::string{};
            if (name.empty())
                return true;

            PropertyValue friendly;
            auto description = read_friendly_name(*device, friendly) ? utf8_id(friendly.value.pwszVal) : std::string{};
            devices.push_back({std::move(name), std::move(description), flow == eCapture, flow == eRender});
            return true;
        });
        if (FAILED(enumeration.result))
            throw Error(RetCode::IOFAILED, enumeration.operation);
    }
    return devices;
}

Result<PortSpec> WasapiBackend::on_open(bool capture, PortSpec requested, std::chrono::microseconds period)
{
    failure_ = {};
    ComApartment com(COINIT_APARTMENTTHREADED);
    if (FAILED(com.result) && com.result != RPC_E_CHANGED_MODE)
        return record_failure(failure_, "CoInitializeEx", com.result);

    const auto device = resolve_device(device_, capture ? eCapture : eRender, failure_);
    if (!device)
        return device.ret_code();
    const auto id = get_endpoint_id(*device.value(), failure_);
    if (!id)
        return id.ret_code();

    const auto probe = activate(*device.value(), failure_);
    if (!probe)
        return probe.ret_code();
    WAVEFORMATEX *format_ptr = nullptr;
    const auto rc = probe.value()->GetMixFormat(&format_ptr);
    if (FAILED(rc))
        return record_failure(failure_, "IAudioClient::GetMixFormat", rc);
    const ComBuffer<WAVEFORMATEX> format(format_ptr);
    const PortSpec spec{static_cast<BandWidth>(format->nSamplesPerSec), format->nChannels, sample_format(*format)};
    if (!valid_pcm_spec(spec) || requested.channels != spec.channels ||
        format->nBlockAlign != spec.channels * sample_bytes(spec.format) ||
        sizeof(*format) + format->cbSize > format_.size())
        return RetCode::INVFMT;
    const auto budget = frames_in_period(spec.bandwidth, period);
    if (!budget)
        return budget.ret_code();

    const auto initialized = initialize(*probe.value(), *format, failure_);
    if (!initialized)
        return initialized.ret_code();
    const auto capacity = initialized.value();
    std::vector<std::uint8_t> packet;
    if (capture)
    {
        if (capacity > packet.max_size() / format->nBlockAlign)
            return RetCode::TOOLARGE;
        packet.resize(static_cast<std::size_t>(capacity) * format->nBlockAlign);
    }

    std::unique_ptr<void, CloseEvent> ready(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!ready)
        return record_failure(failure_, "CreateEventW(ready)", HRESULT_FROM_WIN32(GetLastError()));
    std::unique_ptr<void, CloseEvent> cancelled(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!cancelled)
        return record_failure(failure_, "CreateEventW(cancelled)", HRESULT_FROM_WIN32(GetLastError()));

    static_assert(sizeof(WAVEFORMATEXTENSIBLE) == 40, "Unexpected WAVEFORMATEXTENSIBLE layout");
    format_.fill(0);
    std::memcpy(format_.data(), format.get(), sizeof(*format) + format->cbSize);
    device_id_.assign(id.value().get());
    packet_ = std::move(packet);
    ready_ = ready.release();
    cancelled_ = cancelled.release();
    set_device_max_frames(std::min<std::size_t>(budget.value(), capacity));
    return spec;
}

void WasapiBackend::on_close() noexcept
{
    if (!ready_)
        return;
    CloseHandle(cancelled_);
    CloseHandle(ready_);
    cancelled_ = ready_ = nullptr;
    device_id_.clear();
    std::vector<std::uint8_t>().swap(packet_);
}

RetCode WasapiBackend::on_start() noexcept
{
    failure_ = {};
    if (!ResetEvent(ready_) || !ResetEvent(cancelled_))
        return record_failure(failure_, "ResetEvent", HRESULT_FROM_WIN32(GetLastError()));
    const auto source = is_capture();
    ComApartment com(COINIT_MULTITHREADED);
    if (FAILED(com.result))
        return record_failure(failure_, "CoInitializeEx", com.result);
    const auto enumerator = open_enumerator(failure_);
    if (!enumerator)
        return enumerator.ret_code();
    IMMDevice *device_ptr = nullptr;
    auto rc = enumerator.value()->GetDevice(device_id_.c_str(), &device_ptr);
    if (FAILED(rc))
        return record_failure(failure_, "GetDevice", rc);
    const ComPtr<IMMDevice> device(device_ptr);
    auto activated = activate(*device, failure_);
    if (!activated)
        return activated.ret_code();
    auto client = std::move(activated).value();
    WAVEFORMATEXTENSIBLE format;
    std::memcpy(&format, format_.data(), sizeof(format));
    const auto initialized = initialize(*client, format.Format, failure_);
    if (!initialized)
        return initialized.ret_code();
    const auto capacity = initialized.value();
    if (source && capacity > packet_.size() / format.Format.nBlockAlign)
        return RetCode::TOOLARGE;
    rc = client->SetEventHandle(ready_);
    if (FAILED(rc))
        return record_failure(failure_, "IAudioClient::SetEventHandle", rc);

    IAudioCaptureClient *capture = nullptr;
    IAudioRenderClient *render = nullptr;
    rc = source ? client->GetService(IID_PPV_ARGS(&capture)) : client->GetService(IID_PPV_ARGS(&render));
    if (FAILED(rc))
        return record_failure(failure_, "IAudioClient::GetService", rc);
    ComPtr<IAudioCaptureClient> capture_service(capture);
    ComPtr<IAudioRenderClient> render_service(render);
    if (render_service)
    {
        // Prime the endpoint buffer before the audio engine starts consuming it.
        const auto primed = write(*render_service, capacity, {});
        if (!primed)
            return primed;
    }
    rc = client->Start();
    if (FAILED(rc))
        return record_failure(failure_, "IAudioClient::Start", rc);

    packet_offset_ = packet_size_ = 0;
    capacity_ = capacity;
    client_ = client.release();
    capture_ = capture_service.release();
    render_ = render_service.release();
    com.release();
    return {};
}

void WasapiBackend::on_stop() noexcept
{
    if (failure_.operation && state() == State::Running)
        AUDIO_ERROR_PRINT("op=%s hresult=0x%08lX", failure_.operation, static_cast<unsigned long>(failure_.hresult));
    client_->Stop();
    if (capture_)
        capture_->Release();
    else
        render_->Release();
    client_->Release();
    capture_ = nullptr;
    render_ = nullptr;
    client_ = nullptr;
    CoUninitialize();
}

void WasapiBackend::on_cancel() noexcept
{
    SetEvent(cancelled_);
}

RetCode WasapiBackend::wait() noexcept
{
    const HANDLE handles[] = {cancelled_, ready_};
    const auto timeout = remaining_io_ms();
    if (!timeout)
        return RetCode::TIMEOUT;
    switch (WaitForMultipleObjects(2, handles, FALSE, static_cast<DWORD>(timeout)))
    {
    case WAIT_OBJECT_0: return RetCode::CANCELLED;
    case WAIT_OBJECT_0 + 1: return {};
    case WAIT_TIMEOUT: return RetCode::TIMEOUT;
    case WAIT_FAILED:
        return record_failure(failure_, "WaitForMultipleObjects", HRESULT_FROM_WIN32(GetLastError()));
    default: return RetCode::IOFAILED;
    }
}

Result<std::size_t> WasapiBackend::on_read(OBBlock output) noexcept
{
    const auto width = output.spec().channels * sample_bytes(output.spec().format);
    const auto dest = output.byte_view();
    while (packet_offset_ == packet_size_)
    {
        BYTE *bytes = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        auto rc = capture_->GetBuffer(&bytes, &frames, &flags, nullptr, nullptr);
        if (FAILED(rc))
            return record_failure(failure_, "IAudioCaptureClient::GetBuffer", rc);
        if (!frames)
        {
            // No packet needs releasing when GetBuffer reports zero frames.
            const auto ready = wait();
            if (!ready)
                return ready;
            continue;
        }

        assert(frames <= capacity_);
        const auto received = std::min<std::size_t>(frames, output.frames());
        const auto copied = received * width;
        const auto remaining = (frames - received) * width;
        if (flags & AUDCLNT_BUFFERFLAGS_SILENT)
        {
            std::memset(dest.data(), 0, copied);
            if (remaining)
                std::memset(packet_.data(), 0, remaining);
        }
        else
        {
            std::memcpy(dest.data(), bytes, copied);
            if (remaining)
                std::memcpy(packet_.data(), bytes + copied, remaining);
        }
        rc = capture_->ReleaseBuffer(frames);
        if (FAILED(rc))
            return record_failure(failure_, "IAudioCaptureClient::ReleaseBuffer", rc);
        if (remaining)
        {
            packet_offset_ = 0;
            packet_size_ = remaining;
        }
        return received;
    }

    const auto size = std::min(dest.size(), packet_size_ - packet_offset_);
    std::memcpy(dest.data(), packet_.data() + packet_offset_, size);
    packet_offset_ += size;
    return size / width;
}

Result<std::size_t> WasapiBackend::on_wait_writable() noexcept
{
    for (;;)
    {
        UINT32 used = 0;
        const auto rc = client_->GetCurrentPadding(&used);
        if (FAILED(rc))
            return record_failure(failure_, "IAudioClient::GetCurrentPadding", rc);
        if (used < capacity_)
            return std::min<std::size_t>(capacity_ - used, device_max_frames());
        const auto ready = wait();
        if (!ready)
            return ready;
    }
}

RetCode WasapiBackend::on_write(IBBlock input) noexcept
{
    return write(*render_, static_cast<UINT32>(input.frames()), input.byte_view());
}

RetCode WasapiBackend::on_write_silence(OBBlock scratch) noexcept
{
    return write(*render_, static_cast<UINT32>(scratch.frames()), {});
}

RetCode WasapiBackend::write(IAudioRenderClient &render, std::uint32_t frames, View<const std::uint8_t> bytes) noexcept
{
    BYTE *dest = nullptr;
    auto rc = render.GetBuffer(frames, &dest);
    if (FAILED(rc))
        return record_failure(failure_, "IAudioRenderClient::GetBuffer", rc);
    const auto silent = bytes.empty();
    if (!silent)
        std::memcpy(dest, bytes.data(), bytes.size());
    rc = render.ReleaseBuffer(frames, silent ? AUDCLNT_BUFFERFLAGS_SILENT : 0);
    return FAILED(rc) ? record_failure(failure_, "IAudioRenderClient::ReleaseBuffer", rc) : RetCode{};
}

WasapiBackend::WasapiBackend(std::string device, bool fail_on_timeout)
    : ActiveBackend(true, fail_on_timeout), device_(std::move(device))
{
}

void WasapiBackend::inspect(DiagWriter &out) const
{
    const auto failure = last_failure();
    if (failure.operation)
    {
        out.field_string("operation", failure.operation);
        out.field_uint("hresult", static_cast<std::uint32_t>(failure.hresult));
    }
}
