#ifndef AEREBORN_BACKEND_WIN_COM_H
#define AEREBORN_BACKEND_WIN_COM_H

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmdeviceapi.h>
#include <objbase.h>
#include <propidl.h>
#include <memory>

namespace aereborn
{

class ComApartment
{
  public:
    explicit ComApartment(DWORD mode) noexcept : result(CoInitializeEx(nullptr, mode)) {}
    ~ComApartment()
    {
        if (owns_initialization_ && SUCCEEDED(result))
            CoUninitialize();
    }

    ComApartment(const ComApartment &) = delete;
    ComApartment &operator=(const ComApartment &) = delete;

    bool ready(bool allow_changed_mode = false) const noexcept
    {
        return SUCCEEDED(result) || (allow_changed_mode && result == RPC_E_CHANGED_MODE);
    }

    void release() noexcept { owns_initialization_ = false; }

    const HRESULT result;

  private:
    bool owns_initialization_ = true;
};

struct ReleaseInterface
{
    void operator()(IUnknown *value) const noexcept { value->Release(); }
};

template <class T> using ComPtr = std::unique_ptr<T, ReleaseInterface>;

struct FreeComBuffer
{
    void operator()(void *value) const noexcept { CoTaskMemFree(value); }
};

template <class T> using ComBuffer = std::unique_ptr<T, FreeComBuffer>;

struct PropertyValue
{
    PropertyValue() = default;
    ~PropertyValue() { PropVariantClear(&value); }

    PropertyValue(const PropertyValue &) = delete;
    PropertyValue &operator=(const PropertyValue &) = delete;

    PROPVARIANT value{};
};

bool read_friendly_name(IMMDevice &device, PropertyValue &friendly) noexcept;

inline ComPtr<IMMDeviceEnumerator> make_enumerator(HRESULT *result = nullptr) noexcept
{
    IMMDeviceEnumerator *enumerator = nullptr;
    const auto rc = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (result)
        *result = rc;
    return SUCCEEDED(rc) ? ComPtr<IMMDeviceEnumerator>(enumerator) : ComPtr<IMMDeviceEnumerator>{};
}

struct EndpointEnumerationResult
{
    HRESULT result;
    const char *operation;
};

/// @brief Visit the active endpoints in one direction. Return false from the visitor to stop early.
template <class Visit>
EndpointEnumerationResult visit_active_endpoints(IMMDeviceEnumerator &enumerator, EDataFlow flow, Visit visit)
{
    IMMDeviceCollection *raw_collection = nullptr;
    auto result = enumerator.EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &raw_collection);
    if (FAILED(result))
        return {result, "EnumAudioEndpoints"};
    const ComPtr<IMMDeviceCollection> collection(raw_collection);
    UINT count = 0;
    result = collection->GetCount(&count);
    if (FAILED(result))
        return {result, "IMMDeviceCollection::GetCount"};

    for (UINT i = 0; i < count; ++i)
    {
        IMMDevice *raw = nullptr;
        if (SUCCEEDED(collection->Item(i, &raw)) && !visit(ComPtr<IMMDevice>(raw)))
            break;
    }
    return {S_OK, nullptr};
}

} // namespace aereborn

#endif // AEREBORN_BACKEND_WIN_COM_H
