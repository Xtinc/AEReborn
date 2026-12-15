#include "alsa_backend.h"
#include "backend/devices.h"
#include <alsa/asoundlib.h>
#include <unistd.h>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <utility>

using namespace aereborn;

namespace
{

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

} // namespace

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

bool AlsaBackend::is_usb_or_unknown_card(int card) noexcept
{
    if (card < 0)
        return true;

    char path[64];
    std::snprintf(path, sizeof(path), "/sys/class/sound/card%d/usbid", card);
    if (::access(path, F_OK) == 0)
        return true;
    std::snprintf(path, sizeof(path), "/sys/class/sound/card%d/device", card);
    char resolved[PATH_MAX];
    return !::realpath(path, resolved) || std::strstr(resolved, "/usb") != nullptr;
}

bool AlsaBackend::needs_usb_period_floor(const std::string &pcm_name)
{
    const auto control = open_pcm_control(pcm_name);
    if (!control)
        return true;
    snd_ctl_card_info_t *info;
    snd_ctl_card_info_alloca(&info);
    return snd_ctl_card_info(control.get(), info) < 0 || is_usb_or_unknown_card(snd_ctl_card_info_get_card(info));
}

std::vector<DeviceInfo> aereborn::enumerate_devices()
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
