#ifndef AEREBORN_BACKEND_ALSA_BACKEND_H
#define AEREBORN_BACKEND_ALSA_BACKEND_H

#include "backend.h"

#ifdef AEREBORN_HAS_ALSA
#include <poll.h>
#include <string>
#include <vector>

struct _snd_pcm;
struct _snd_pcm_hw_params;

namespace aereborn
{

struct DeviceInfo;

/// @brief External-clock Linux ALSA backend supporting both Capture and Playback.
/// @note An empty card name or "default" selects the ALSA default PCM. PCM names such as hw: or plug:
///       are passed through. A bare card name is expanded to hw:CARD=<card>,DEV=<device>.
/// @note Prefers MMAP_INTERLEAVED when use_mmap is true and falls back to RW_INTERLEAVED.
class AlsaBackend final : public ActiveBackend
{
  public:
    /// @copydoc Backend::type_name
    const char *type_name() const noexcept override
    {
        return bound() ? (is_capture() ? "AlsaCapture" : "AlsaPlayback") : "AlsaBackend";
    }

    /// @brief Create an ALSA backend whose direction is selected when it binds.
    /// @param device Resolved PCM name, including "default".
    /// @param use_mmap Select MMAP_INTERLEAVED when true or RW_INTERLEAVED otherwise.
    /// @param fail_on_timeout Stop the worker when PCM I/O times out.
    explicit AlsaBackend(std::string device, bool use_mmap, bool fail_on_timeout = true);
    ~AlsaBackend() override
    {
        unbind();
    }

    /// @brief Expand bare ALSA card names to PCM device zero.
    static std::string normalize_device_name(std::string card);

    /// @brief Use the conservative I/O period for USB cards or when the bus cannot be identified.
    static bool needs_usb_period_floor(const std::string &pcm_name);

    static std::vector<DeviceInfo> enumerate_devices();

    struct PcmDirections
    {
        bool capture = false;
        bool playback = false;
    };

    /// @brief Query PCM device zero through the control interface without opening a stream.
    /// @param pcm_name The hardware event name in hw:CARD=<card>,DEV=0 form.
    /// @param requested Directions to query.
    static PcmDirections probe_directions(const std::string &pcm_name, PcmDirections requested = {true, true}) noexcept;

  private:
    int io_thread_priority() const noexcept override
    {
        return is_usb_ ? AUDIO_THREAD_PRIO_BG_IO : AUDIO_THREAD_PRIO_RT_IO;
    }
    Result<PortSpec> on_open(bool capture, PortSpec requested, std::chrono::microseconds period) override;
    RetCode on_start() noexcept override;
    void on_stop() noexcept override;
    void on_cancel() noexcept override;
    void on_close() noexcept override;

    Result<std::size_t> on_read(OBBlock output) noexcept override;
    Result<std::size_t> on_wait_writable() noexcept override;
    RetCode on_write(IBBlock input) noexcept override;

    Result<PortSpec> configure_pcm(_snd_pcm *pcm, PortSpec requested,
                                   std::chrono::microseconds duration, std::size_t &buffer_frames) noexcept;
    Result<PortSpec> configure_format(_snd_pcm *pcm, _snd_pcm_hw_params *hw, PortSpec requested,
                                      std::chrono::microseconds duration, std::size_t &buffer_frames) noexcept;
    RetCode prepare_stream() noexcept;
    RetCode wait_ready() noexcept;
    RetCode recover(int error) noexcept;

    std::string device_;
    const bool use_mmap_;
    bool is_usb_ = false;
    _snd_pcm *pcm_ = nullptr;
    std::vector<pollfd> poll_;
};

} // namespace aereborn

#endif
#endif
