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

inline ComPtr<IMMDeviceEnumerator> make_enumerator(HRESULT *result = nullptr) noexcept
{
    IMMDeviceEnumerator *enumerator = nullptr;
    const auto rc = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (result)
        *result = rc;
    return SUCCEEDED(rc) ? ComPtr<IMMDeviceEnumerator>(enumerator) : ComPtr<IMMDeviceEnumerator>{};
}

} // namespace aereborn

#endif // AEREBORN_BACKEND_WIN_COM_H
