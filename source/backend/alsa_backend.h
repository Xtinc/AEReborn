#ifndef AEREBORN_BACKEND_ALSA_BACKEND_H
#define AEREBORN_BACKEND_ALSA_BACKEND_H

#include "backend.h"
#include "core/platform.h"

#if AEREBORN_OS_LINUX
#include <poll.h>
#include <string>
#include <vector>

struct _snd_pcm;

namespace aereborn
{

/// @brief External-clock Linux ALSA backend supporting both Capture and Playback.
/// @note An empty card name or "default" selects the ALSA default PCM. PCM names such as hw: or plug:
///       are passed through. A bare card name is expanded to hw:CARD=<card>,DEV=<device>.
/// @note Uses MMAP_INTERLEAVED when use_mmap is true and RW_INTERLEAVED otherwise, without fallback
///       (opening fails with RetCode::INVFMT if the requested access mode is unsupported).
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
    /// @param format Interleaved PCM format to require, or F32P to negotiate from S16LE upward.
    explicit AlsaBackend(std::string device, bool use_mmap, bool fail_on_timeout = true,
                         SampleFormat format = SampleFormat::F32P);
    ~AlsaBackend() override
    {
        unbind();
    }

    /// @brief Expand bare ALSA card names to PCM device zero.
    static std::string normalize_device_name(std::string card);

    /// @brief Use the conservative I/O period for USB cards or when the bus cannot be identified.
    static bool needs_usb_period_floor(const std::string &pcm_name);

    struct PcmDirections
    {
        bool capture = false;
        bool playback = false;
    };

    /// @brief Query PCM device zero through the control interface without opening a stream.
    /// @param pcm_name The hardware event name in hw:CARD=<card>,DEV=0 form.
    /// @param requested Directions to query.
    static PcmDirections probe_directions(const std::string &pcm_name, PcmDirections requested = {true, true}) noexcept;

    void inspect(DiagWriter &out) const override
    {
        out.field_uint("recoveries", recoveries_.load(std::memory_order_relaxed));
    }

  private:
    std::atomic<std::uint64_t> recoveries_{0};
    static bool is_usb_or_unknown_card(int card) noexcept;
    int io_thread_priority() const noexcept override
    {
        return is_usb_ ? AUDIO_THREAD_PRIO_BG_IO : AUDIO_THREAD_PRIO_RT_IO;
    }
    Result<OpenConfig> on_open(bool capture, PortSpec requested, std::chrono::microseconds period) override;
    RetCode on_start() noexcept override;
    void on_stop() noexcept override;
    void on_cancel() noexcept override;
    void on_close() noexcept override;

    Result<std::size_t> on_read(OBBlock output) noexcept override;
    Result<std::size_t> on_wait_writable() noexcept override;
    RetCode on_write(IBBlock input) noexcept override;

    RetCode prepare_stream() noexcept;
    RetCode wait_ready() noexcept;
    RetCode recover(int error) noexcept;

    std::string device_;
    const bool use_mmap_;
    const SampleFormat format_;
    bool is_usb_ = false;
    _snd_pcm *pcm_ = nullptr;
    std::vector<pollfd> poll_;
};

} // namespace aereborn

#endif
#endif
