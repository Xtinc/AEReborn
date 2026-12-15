#include "wasapi_backend.h"
#include "backend/devices.h"
#include "win_com.h"
#include <initguid.h>
#include <propsys.h>
#include <functiondiscoverykeys_devpkey.h>
#include <utility>

using namespace aereborn;

bool aereborn::read_friendly_name(IMMDevice &device, PropertyValue &friendly) noexcept
{
    IPropertyStore *properties_ptr = nullptr;
    if (FAILED(device.OpenPropertyStore(STGM_READ, &properties_ptr)))
        return false;
    const ComPtr<IPropertyStore> properties(properties_ptr);
    return SUCCEEDED(properties->GetValue(PKEY_Device_FriendlyName, &friendly.value)) &&
           friendly.value.vt == VT_LPWSTR && friendly.value.pwszVal;
}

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

std::vector<DeviceInfo> aereborn::enumerate_devices()
{
    const ComApartment com(COINIT_APARTMENTTHREADED);
    if (!com.ready(true))
        throw Error(RetCode::IOFAILED, "Could not initialize COM for WASAPI enumeration");

    const auto enumerator = make_enumerator();
    if (!enumerator)
        throw Error(RetCode::IOFAILED, "Could not create the WASAPI device enumerator");

    std::vector<DeviceInfo> devices;
    for (const auto flow : {eCapture, eRender})
    {
        const auto enumeration = visit_active_endpoints(*enumerator, flow, [&](const ComPtr<IMMDevice> &device) {
            LPWSTR raw_id = nullptr;
            if (FAILED(device->GetId(&raw_id)))
                return true;
            const ComBuffer<wchar_t> id(raw_id);
            auto name = WasapiBackend::utf8_id(id.get());
            if (name.empty())
                return true;

            PropertyValue friendly;
            auto description = read_friendly_name(*device, friendly)
                                   ? WasapiBackend::utf8_id(friendly.value.pwszVal) : std::string{};
            devices.push_back({std::move(name), std::move(description), flow == eCapture, flow == eRender});
            return true;
        });
        if (FAILED(enumeration.result))
            throw Error(RetCode::IOFAILED, enumeration.operation);
    }
    return devices;
}
