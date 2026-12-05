#include "alsa_backend.h"
#include "audio_plugins.h"
#include "core/audio_message.h"

#include <alsa/asoundlib.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <utility>

using namespace aereborn;

namespace
{

RetCode alsa_error(int error) noexcept
{
    return error == -ENODEV || error == -ENXIO || error == -ENOENT ? RetCode::DEVLOST : RetCode::IOFAILED;
}

std::unique_ptr<snd_ctl_t, decltype(&snd_ctl_close)> open_control(const std::string &name) noexcept
{
    snd_ctl_t *handle = nullptr;
    if (snd_ctl_open(&handle, name.c_str(), SND_CTL_NONBLOCK) < 0)
        return {nullptr, snd_ctl_close};
    return {handle, snd_ctl_close};
}

auto open_pcm_control(const std::string &pcm_name)
{
    if (pcm_name.compare(0, 3, "hw:") != 0 && pcm_name.compare(0, 7, "plughw:") != 0)
        return open_control(pcm_name);

    const auto args = pcm_name.find(':') + 1;
    const auto named_card = pcm_name.find(",CARD=", args);
    const auto start = named_card == std::string::npos ? args : named_card + 1;
    return open_control("hw:" + pcm_name.substr(start, pcm_name.find(',', start) - start));
}

bool query_pcm(snd_ctl_t *control, snd_pcm_info_t *info, unsigned device, snd_pcm_stream_t stream) noexcept
{
    snd_pcm_info_set_device(info, device);
    snd_pcm_info_set_subdevice(info, 0);
    snd_pcm_info_set_stream(info, stream);
    return snd_ctl_pcm_info(control, info) == 0;
}

bool is_usb_card(int card, bool unknown_is_usb = false) noexcept
{
    if (card < 0)
        return unknown_is_usb;

    char path[64];
    std::snprintf(path, sizeof(path), "/sys/class/sound/card%d/usbid", card);
    if (::access(path, F_OK) == 0)
        return true;
    std::snprintf(path, sizeof(path), "/sys/class/sound/card%d/device", card);
    char resolved[PATH_MAX];
    return ::realpath(path, resolved) ? std::strstr(resolved, "/usb") != nullptr : unknown_is_usb;
}

bool is_usb_pcm(snd_pcm_t *handle) noexcept
{
    snd_pcm_info_t *info;
    snd_pcm_info_alloca(&info);
    return snd_pcm_info(handle, info) < 0 || is_usb_card(snd_pcm_info_get_card(info), /*unknown_is_usb=*/true);
}

} // namespace

std::string AlsaBackend::normalize_device_name(std::string card)
{
    if (card.empty())
        return "default";
    if (card == "default" || card.find(':') != std::string::npos)
        return card;
    return "hw:CARD=" + card + ",DEV=0";
}

AlsaBackend::PcmDirections AlsaBackend::probe_directions(const std::string &pcm_name, PcmDirections requested) noexcept
try
{
    const auto control = open_pcm_control(pcm_name);
    if (!control)
        return {};
    snd_pcm_info_t *info;
    snd_pcm_info_alloca(&info);
    return {requested.capture && query_pcm(control.get(), info, 0, SND_PCM_STREAM_CAPTURE),
            requested.playback && query_pcm(control.get(), info, 0, SND_PCM_STREAM_PLAYBACK)};
}
catch (...)
{
    return {};
}

bool AlsaBackend::is_usb_device(const std::string &pcm_name)
{
    const auto control = open_pcm_control(pcm_name);
    if (!control)
        return false;
    snd_ctl_card_info_t *info;
    snd_ctl_card_info_alloca(&info);
    return snd_ctl_card_info(control.get(), info) == 0 && is_usb_card(snd_ctl_card_info_get_card(info));
}

std::vector<DeviceInfo> AlsaBackend::enumerate_devices()
{
    std::vector<DeviceInfo> devices;
    snd_ctl_card_info_t *card_info;
    snd_ctl_card_info_alloca(&card_info);
    snd_pcm_info_t *capture_info, *playback_info;
    snd_pcm_info_alloca(&capture_info);
    snd_pcm_info_alloca(&playback_info);
    for (int card = -1;;)
    {
        const auto result = snd_card_next(&card);
        if (result < 0)
            throw Error(RetCode::IOFAILED, snd_strerror(result));
        if (card < 0)
            break;

        const auto control = open_control("hw:" + std::to_string(card));
        if (!control || snd_ctl_card_info(control.get(), card_info) < 0)
            continue;
        const std::string card_name = snd_ctl_card_info_get_name(card_info);
        const std::string selector = "hw:CARD=" + std::string(snd_ctl_card_info_get_id(card_info)) + ",DEV=";
        for (int pcm = -1; snd_ctl_pcm_next_device(control.get(), &pcm) == 0 && pcm >= 0;)
        {
            const auto device = static_cast<unsigned>(pcm);
            const auto capture = query_pcm(control.get(), capture_info, device, SND_PCM_STREAM_CAPTURE);
            const auto playback = query_pcm(control.get(), playback_info, device, SND_PCM_STREAM_PLAYBACK);
            if (!capture && !playback)
                continue;

            const std::string pcm_name = snd_pcm_info_get_name(playback ? playback_info : capture_info);
            auto description = card_name;
            if (!pcm_name.empty() && pcm_name != card_name)
                description += description.empty() ? pcm_name : " / " + pcm_name;
            devices.push_back({selector + std::to_string(pcm), std::move(description), capture, playback});
        }
    }
    return devices;
}

AlsaBackend::AlsaBackend(std::string device, bool use_mmap, bool fail_on_timeout)
    : ActiveBackend(true, fail_on_timeout), device_(std::move(device)), use_mmap_(use_mmap)
{
}

Result<PortSpec> AlsaBackend::configure_pcm(snd_pcm_t *handle, PortSpec requested,
                                            std::chrono::microseconds duration, std::size_t &buffer_frames) noexcept
{
    const auto access = use_mmap_ ? SND_PCM_ACCESS_MMAP_INTERLEAVED : SND_PCM_ACCESS_RW_INTERLEAVED;
    snd_pcm_hw_params_t *hw;
    snd_pcm_hw_params_alloca(&hw);
    if (snd_pcm_hw_params_any(handle, hw) < 0 ||
        snd_pcm_hw_params_set_access(handle, hw, access) < 0 ||
        snd_pcm_hw_params_set_channels(handle, hw, static_cast<unsigned>(requested.channels)) < 0)
        return RetCode::INVFMT;

    const std::pair<snd_pcm_format_t, SampleFormat> formats[] = {
        {SND_PCM_FORMAT_FLOAT_LE, SampleFormat::F32LE}, {SND_PCM_FORMAT_S32_LE, SampleFormat::S32LE},
        {SND_PCM_FORMAT_S24_3LE, SampleFormat::S24_3LE}, {SND_PCM_FORMAT_S24_LE, SampleFormat::S24LE},
        {SND_PCM_FORMAT_S16_LE, SampleFormat::S16LE}};
    snd_pcm_hw_params_t *format_params;
    snd_pcm_hw_params_alloca(&format_params);
    for (const auto &entry : formats)
    {
        snd_pcm_hw_params_copy(format_params, hw);
        if (snd_pcm_hw_params_set_format(handle, format_params, entry.first) < 0)
            continue;
        const PortSpec candidate(requested.bandwidth, requested.channels, entry.second);
        const auto spec = configure_format(handle, format_params, candidate, duration, buffer_frames);
        if (spec.ret_code() != RetCode::INVFMT)
            return spec;
    }
    return RetCode::INVFMT;
}

Result<PortSpec> AlsaBackend::configure_format(snd_pcm_t *handle, snd_pcm_hw_params_t *hw, PortSpec requested,
                                               std::chrono::microseconds duration, std::size_t &buffer_frames) noexcept
{
    auto hz = static_cast<unsigned>(requested.bandwidth);
    if (snd_pcm_hw_params_set_rate_near(handle, hw, &hz, nullptr) < 0 ||
        !is_bandwidth(static_cast<BandWidth>(hz)))
        return RetCode::INVFMT;
    const auto rate = static_cast<BandWidth>(hz);
    const auto budget = frames_in_period(rate, duration);
    if (!budget)
        return budget.ret_code();

    auto max_period = static_cast<snd_pcm_uframes_t>(budget.value());
    int max_dir = 0;
    if (snd_pcm_hw_params_set_period_size_max(handle, hw, &max_period, &max_dir) < 0)
        return RetCode::INVFMT;

    snd_pcm_hw_params_t *preferred;
    snd_pcm_hw_params_alloca(&preferred);
    snd_pcm_hw_params_copy(preferred, hw);
    if (snd_pcm_hw_params_set_periods_integer(handle, preferred) >= 0)
        snd_pcm_hw_params_copy(hw, preferred);

    auto period = static_cast<snd_pcm_uframes_t>(budget.value());
    int period_dir = -1;
    if (snd_pcm_hw_params_set_period_size_near(handle, hw, &period, &period_dir) < 0 || !period)
        return RetCode::INVFMT;

    auto target_periods = snd_pcm_stream(handle) == SND_PCM_STREAM_CAPTURE ? 4u : 2u;
    if (is_usb_)
    {
        const auto target_buffer = max_block_frames(rate, BlockPeriod::INR_20MS);
        target_periods = std::max(4u, static_cast<unsigned>((target_buffer + period - 1) / period));
    }
    snd_pcm_hw_params_copy(preferred, hw);
    auto periods = target_periods;
    if (snd_pcm_hw_params_set_periods_near(handle, preferred, &periods, nullptr) >= 0)
        hw = preferred;
    else if (period <= std::numeric_limits<snd_pcm_uframes_t>::max() / target_periods)
    {
        snd_pcm_hw_params_copy(preferred, hw);
        auto buffer = period * target_periods;
        if (snd_pcm_hw_params_set_buffer_size_near(handle, preferred, &buffer) >= 0)
            hw = preferred;
    }
    const auto rc = snd_pcm_hw_params(handle, hw);
    if (rc == -EINVAL || rc == -ENOSYS || rc == -EOPNOTSUPP)
        return RetCode::INVFMT;
    if (rc < 0)
        return alsa_error(rc);
    snd_pcm_uframes_t buffer = 0;
    if (snd_pcm_get_params(handle, &buffer, &period) < 0)
        return RetCode::IOFAILED;
    if (!period || period > budget.value())
        return RetCode::INVFMT;
    buffer_frames = buffer;
    set_device_max_frames(period);
    return PortSpec{rate, requested.channels, requested.format};
}

Result<PortSpec> AlsaBackend::on_open(bool capture, PortSpec requested, std::chrono::microseconds duration)
{
    if (requested.channels > std::numeric_limits<unsigned>::max())
        return RetCode::TOOLARGE;
    snd_pcm_t *handle = nullptr;
    const auto rc = snd_pcm_open(&handle, device_.c_str(), capture ? SND_PCM_STREAM_CAPTURE : SND_PCM_STREAM_PLAYBACK,
                                 SND_PCM_NONBLOCK);
    if (rc < 0)
        return alsa_error(rc);
    std::unique_ptr<snd_pcm_t, decltype(&snd_pcm_close)> pcm(handle, snd_pcm_close);

    is_usb_ = is_usb_pcm(handle);
    std::size_t buffer_frames = 0;
    const auto spec = configure_pcm(handle, requested, duration, buffer_frames);
    if (!spec)
        return spec;

    const auto frames = device_max_frames();
    snd_pcm_sw_params_t *sw;
    snd_pcm_sw_params_alloca(&sw);
    if (snd_pcm_sw_params_current(handle, sw) < 0 || snd_pcm_sw_params_set_avail_min(handle, sw, frames) < 0)
        return RetCode::IOFAILED;
    if (!capture)
    {
        snd_pcm_uframes_t boundary = 0;
        if (snd_pcm_sw_params_set_start_threshold(handle, sw, buffer_frames) < 0 ||
            snd_pcm_sw_params_set_silence_threshold(handle, sw, 0) < 0 ||
            snd_pcm_sw_params_get_boundary(sw, &boundary) < 0 ||
            snd_pcm_sw_params_set_silence_size(handle, sw, boundary) < 0)
            return RetCode::IOFAILED;
    }
    if (snd_pcm_sw_params(handle, sw) < 0)
        return RetCode::IOFAILED;

    const auto count = snd_pcm_poll_descriptors_count(handle);
    if (count <= 0)
        return RetCode::IOFAILED;
    std::vector<pollfd> descriptors(static_cast<std::size_t>(count) + 1);
    if (snd_pcm_poll_descriptors(handle, descriptors.data(), count) != count)
        return RetCode::IOFAILED;
    const auto wake = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake < 0)
        return RetCode::IOFAILED;

    descriptors.back() = {wake, POLLIN, 0};
    poll_ = std::move(descriptors);
    pcm_ = pcm.release();
    return spec;
}

RetCode AlsaBackend::on_start() noexcept
{
    std::uint64_t signal = 0;
    ssize_t bytes;
    do
        bytes = ::read(poll_.back().fd, &signal, sizeof(signal));
    while (bytes < 0 && errno == EINTR);
    if (bytes < 0 && errno != EAGAIN)
        return RetCode::IOFAILED;
    return prepare_stream();
}

RetCode AlsaBackend::prepare_stream() noexcept
{
    auto rc = snd_pcm_prepare(pcm_);
    if (rc >= 0 && is_capture())
    {
        rc = snd_pcm_start(pcm_);
        if (rc < 0)
            snd_pcm_drop(pcm_);
    }
    return rc < 0 ? alsa_error(rc) : RetCode{};
}

void AlsaBackend::on_stop() noexcept
{
    snd_pcm_drop(pcm_);
}

void AlsaBackend::on_cancel() noexcept
{
    constexpr std::uint64_t signal = 1;
    ssize_t bytes;
    do
        bytes = ::write(poll_.back().fd, &signal, sizeof(signal));
    while (bytes < 0 && errno == EINTR);
}

void AlsaBackend::on_close() noexcept
{
    if (!pcm_)
        return;
    ::close(poll_.back().fd);
    poll_.clear();
    snd_pcm_close(pcm_);
    pcm_ = nullptr;
}

RetCode AlsaBackend::recover(int error) noexcept
{
    if (error == -ESTRPIPE)
    {
        pollfd cancel{poll_.back().fd, POLLIN, 0};
        constexpr unsigned resume_attempts = 10;
        for (unsigned attempt = 1; ; ++attempt)
        {
            const auto resumed = snd_pcm_resume(pcm_);
            if (resumed >= 0)
            {
                AUDIO_ERROR_PRINT("device=\"%s\" alsa recover: %s", device_.c_str(), snd_strerror(error));
                return {};
            }
            if (resumed == -ENODEV || resumed == -ENXIO)
                return RetCode::DEVLOST;
            if (resumed != -EAGAIN || attempt == resume_attempts)
                break;

            int rc;
            do
                rc = ::poll(&cancel, 1, std::min(50, remaining_io_ms()));
            while (rc < 0 && errno == EINTR);
            if (rc < 0)
                return RetCode::IOFAILED;
            if (cancel.revents & POLLIN)
                return RetCode::CANCELLED;
            if (!remaining_io_ms())
                return RetCode::TIMEOUT;
        }
    }
    else if (error != -EPIPE)
        return alsa_error(error);
    const auto prepared = prepare_stream();
    if (prepared)
        AUDIO_ERROR_PRINT("device=\"%s\" alsa recover: %s", device_.c_str(), snd_strerror(error));
    return prepared;
}

RetCode AlsaBackend::wait_ready() noexcept
{
    for (;;)
    {
        const auto timeout = remaining_io_ms();
        if (!timeout)
            return RetCode::TIMEOUT;
        const auto rc = ::poll(poll_.data(), poll_.size(), timeout);
        if (!rc)
            return RetCode::TIMEOUT;
        if (rc < 0)
        {
            if (errno == EINTR)
                continue;
            return RetCode::IOFAILED;
        }
        if (poll_.back().revents & POLLIN)
            return RetCode::CANCELLED;
        unsigned short events = 0;
        const auto code = snd_pcm_poll_descriptors_revents(pcm_, poll_.data(), poll_.size() - 1, &events);
        if ((events & (POLLHUP | POLLNVAL)) ||
            ((code < 0 || (events & POLLERR)) && snd_pcm_state(pcm_) == SND_PCM_STATE_DISCONNECTED))
            return RetCode::DEVLOST;
        if (code < 0)
            return alsa_error(code);
        if (events & (POLLIN | POLLOUT | POLLERR))
            return {};
    }
}

Result<std::size_t> AlsaBackend::on_read(OBBlock output) noexcept
{
    const auto read_frames = use_mmap_ ? snd_pcm_mmap_readi : snd_pcm_readi;
    for (;;)
    {
        const auto ready = wait_ready();
        if (!ready)
            return ready;
        const auto rc = read_frames(pcm_, output.byte_view().data(), output.frames());
        if (rc > 0)
            return static_cast<std::size_t>(rc);
        if (rc < 0 && rc != -EAGAIN && rc != -EINTR)
        {
            const auto code = recover(static_cast<int>(rc));
            if (!code)
                return code;
        }
    }
}

Result<std::size_t> AlsaBackend::on_wait_writable() noexcept
{
    for (;;)
    {
        // Before auto-start, even a final fragment below avail_min must reach the DMA ring.
        if (snd_pcm_state(pcm_) == SND_PCM_STATE_PREPARED)
        {
            const auto frames = snd_pcm_avail_update(pcm_);
            if (frames > 0)
                return std::min<std::size_t>(frames, device_max_frames());
        }
        const auto ready = wait_ready();
        if (!ready)
            return ready;
        const auto frames = snd_pcm_avail_update(pcm_);
        if (frames > 0)
            return std::min<std::size_t>(frames, device_max_frames());
        if (frames < 0 && frames != -EAGAIN && frames != -EINTR)
        {
            const auto code = recover(static_cast<int>(frames));
            if (!code)
                return code;
        }
    }
}

RetCode AlsaBackend::on_write(IBBlock input) noexcept
{
    const auto width = input.spec().channels * sample_bytes(input.spec().format);
    const auto *bytes = input.byte_view().data();
    std::size_t written = 0;
    auto count = input.frames();
    const auto write_frames = use_mmap_ ? snd_pcm_mmap_writei : snd_pcm_writei;
    for (;;)
    {
        const auto rc = write_frames(pcm_, bytes + written * width, count);
        if (rc > 0)
        {
            written += static_cast<std::size_t>(rc);
            if (written == input.frames())
                return {};
        }
        else if (rc < 0 && rc != -EAGAIN && rc != -EINTR)
        {
            const auto code = recover(static_cast<int>(rc));
            if (!code)
                return code;
        }

        const auto next = on_wait_writable();
        if (!next)
            return next.ret_code();
        count = std::min(next.value(), input.frames() - written);
    }
}
