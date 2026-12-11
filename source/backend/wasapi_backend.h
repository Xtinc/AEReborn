#ifndef AEREBORN_BACKEND_WASAPI_BACKEND_H
#define AEREBORN_BACKEND_WASAPI_BACKEND_H

#include "backend.h"
#include "core/platform.h"

#if AEREBORN_OS_WINDOWS
#include <array>
#include <cstdint>
#include <string>
#include <vector>

struct IAudioClient;
struct IAudioCaptureClient;
struct IAudioRenderClient;

namespace aereborn
{

struct DeviceInfo;

/// @brief Event-driven WASAPI backend for a Windows Vista or later SDK target.
class WasapiBackend final : public ActiveBackend
{
  public:
    /// @copydoc Backend::type_name
    const char *type_name() const noexcept override
    {
        return bound() ? (is_capture() ? "WasapiCapture" : "WasapiPlayback") : "WasapiBackend";
    }
    void inspect(DiagWriter &out) const override;

    /// @brief Native failure details. operation is null when no native failure was recorded.
    struct Failure
    {
        const char *operation = nullptr;
        std::int32_t hresult = 0;
    };

    /// @brief Construct a backend whose direction is selected when it binds.
    /// @param device UTF-8 endpoint ID or friendly name. Empty or "default" selects the system default.
    /// @param fail_on_timeout Stop the worker when PCM I/O times out.
    /// @pre The device name contains no embedded NUL bytes.
    explicit WasapiBackend(std::string device, bool fail_on_timeout = true);
    ~WasapiBackend() override { unbind(); }

    /// @brief Return the latest native failure since binding or starting, or an empty value while running.
    /// @note Call on the control thread, serialized with bind(), start(), stop(), and unbind().
    Failure last_failure() const noexcept { return running() ? Failure{} : failure_; }

    /// @brief Return the UTF-8 ID of the endpoint obtained during bind().
    /// @note Call on the control thread, serialized with bind() and unbind().
    std::string endpoint_id() const;

    /// @brief Resolve a configured name using the same rules as bind(), without opening an audio stream.
    /// @return The UTF-8 endpoint ID, or an empty string if the name cannot be resolved.
    static std::string resolve_device_id(const std::string &name, bool capture);

    static std::vector<DeviceInfo> enumerate_devices();

    /// @brief Convert a native WASAPI endpoint ID to UTF-8. Return empty for a missing or invalid ID.
    static std::string utf8_id(const wchar_t *id);

  private:
    Result<OpenConfig> on_open(bool capture, PortSpec requested, std::chrono::microseconds period) override;
    RetCode on_start() noexcept override;
    void on_stop() noexcept override;
    void on_cancel() noexcept override;
    void on_close() noexcept override;

    Result<std::size_t> on_read(OBBlock output) noexcept override;
    Result<std::size_t> on_wait_writable() noexcept override;
    RetCode on_write(IBBlock input) noexcept override;
    RetCode on_write_silence(OBBlock scratch) noexcept override;
    RetCode wait() noexcept;
    RetCode write(IAudioRenderClient &render, std::uint32_t frames, View<const std::uint8_t> bytes) noexcept;

    Failure failure_;
    std::string device_;
    std::wstring device_id_;
    std::array<std::uint8_t, 40> format_{};
    std::vector<std::uint8_t> packet_;
    std::size_t packet_offset_ = 0;
    std::size_t packet_size_ = 0;
    std::uint32_t capacity_ = 0;
    void *ready_ = nullptr;
    void *cancelled_ = nullptr;
    IAudioClient *client_ = nullptr;
    IAudioCaptureClient *capture_ = nullptr;
    IAudioRenderClient *render_ = nullptr;
};

} // namespace aereborn
#endif
#endif
