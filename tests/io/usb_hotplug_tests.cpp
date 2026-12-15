#include "app/audio_center.h"
#include "tests/support/test_center.h"
#include "core/platform.h"
#include "tests/support/test_common.h"
#if AEREBORN_OS_WINDOWS
#include "backend/wasapi_backend.h"
#endif
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <cstdlib>
#include <mutex>

namespace
{
constexpr float duplicate[] = {1, 1};

using namespace aereborn;
using namespace aereborn::test;
using namespace std::chrono_literals;

struct StatusChange
{
    NodeId node;
    std::string device;
    bool online;
    RetCode error;
};

class DeviceLog
{
  public:
    void subscribe(AudioCenter &audio)
    {
        set_device_callback(audio, [](ae_node node, const char *device, bool online, ae_status error, void *data) {
            auto &log = *static_cast<DeviceLog *>(data);
            {
                const std::lock_guard<std::mutex> lock(log.mutex_);
                log.events_.push_back({NodeId{node}, device, online, RetCode::Code(error)});
            }
            log.ready_.notify_one();
        }, this);
    }

    std::string expect(NodeId node, bool online, const char *failure)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        check(ready_.wait_for(lock, 15s, [&] { return next_ < events_.size(); }), failure);
        const auto &event = events_[next_++];
        check(event.node == node && event.online == online &&
                  event.error == (online ? RetCode::OK : RetCode::DEVLOST) && !event.device.empty(),
              "Verify the endpoint, device name, state, and error");
        std::cout << (online ? "Online " : "Offline ") << event.device << std::endl;
        return event.device;
    }

  private:
    std::mutex mutex_;
    std::condition_variable ready_;
    std::vector<StatusChange> events_;
    std::size_t next_ = 0;
};

NodeId start_slot(AudioCenter &audio, DevConfig config, bool capture, double &phase)
{
    config.flags = DevFlags::HOTPLUG | DevFlags::MEMCPY;
    const auto slot = capture ? create_idev(audio, config) : create_odev(audio, config);
    const PortSpec pcm{config.bandwidth, config.channels, SampleFormat::F32LE};
    if (capture)
    {
        const auto sink = create_opull(audio, pcm);
        audio.connect(slot, sink);
    }
    else
    {
        const auto source = create_icallback(audio, pcm, [](void *output, std::size_t frames, ae_spec spec,
                                                          void *data) {
            auto &phase = *static_cast<double *>(data);
            auto *samples = static_cast<float *>(output);
            constexpr double turn = 6.283185307179586;
            constexpr auto step = turn * 440 / 48000;
            for (std::size_t i = 0; i < frames; ++i)
            {
                const auto sample = static_cast<float>(0.08 * std::sin(phase));
                for (std::size_t ch = 0; ch < spec.channels; ++ch)
                    *samples++ = sample;
                phase += step;
                if (phase >= turn)
                    phase -= turn;
            }
        }, &phase);
        audio.connect(source, slot);
    }
    audio.start();
    return slot;
}

DevConfig hardware_config()
{
    DevConfig config;
    config.channels = 2;
    if (const auto *channels = std::getenv("AEREBORN_USB_HOTPLUG_CHANNELS"))
    {
        std::size_t parsed = 0;
        config.channels = std::stoul(channels, &parsed);
        check(channels[parsed] == '\0' && config.channels > 0 && config.channels <= 1024,
              "Set a valid USB channel count");
    }
    return config;
}

void exercise_hotplug(bool capture)
{
    const auto config = hardware_config();
    double phase = 0;
    std::string id;
    {
        DeviceLog log;
        AudioCenter audio(0);
        log.subscribe(audio);
        const auto slot = start_slot(audio, config, capture, phase);
        check(center_snapshot(audio).find("\"device_status\":{\"state\":\"waiting\"") != std::string::npos,
              "An empty slot starts offline");
        std::cout << "Plug in a compatible USB audio device now." << std::endl;
        id = log.expect(slot, true, "USB arrival did not come online");
        std::cout << "Unplug the device now." << std::endl;
        check(log.expect(slot, false, "USB removal was not reported") == id, "Removal matches the initial ID");
        std::cout << "Plug the same device back into the same port." << std::endl;
        check(log.expect(slot, true, "USB device did not reconnect") == id, "Reconnect keeps the PCM/endpoint ID");
    }

    {
        DeviceLog log;
        AudioCenter audio(0);
        log.subscribe(audio);
        const auto slot = start_slot(audio, config, capture, phase);
        check(log.expect(slot, true, "Cold start did not discover the connected USB device") == id,
              "Cold discovery uses the same PCM/endpoint ID as the arrival event");
        std::cout << "Unplug the device again." << std::endl;
        check(log.expect(slot, false, "Cold-started device removal was not reported") == id,
              "Removal matches the ID from cold discovery");
    }

    AudioCenter audio(0);
    start_slot(audio, config, capture, phase);
    check(center_snapshot(audio).find("\"device_status\":{\"state\":\"waiting\",\"error\":\"OK\"") != std::string::npos,
          "A slot waits without error when no USB device is present");
}

void exercise_incompatible_arrival()
{
    double phase = 0;
    AudioCenter audio(0);
    start_slot(audio, hardware_config(), false, phase);
    check(center_snapshot(audio).find("\"device_status\":{\"state\":\"waiting\",\"error\":\"OK\"") != std::string::npos,
          "Start with all USB playback devices unplugged");
    std::cout << "Plug in a playback device with an incompatible channel count." << std::endl;
    constexpr auto incompatible = "\"device_status\":{\"state\":\"waiting\",\"error\":\"INVFMT\"";
    wait_for([&] {
        return center_snapshot(audio).find(incompatible) != std::string::npos;
    }, "The new playback device did not report a channel mismatch", 15s);
    audio.stop();
    audio.start();
    check(center_snapshot(audio).find(incompatible) != std::string::npos,
          "A startup scan also rejects the incompatible device");
}

#if AEREBORN_OS_LINUX
void exercise_cold_map()
{
    const auto *fixed_id = std::getenv("AEREBORN_USB_HOTPLUG_FIXED_DEVICE");
    check(fixed_id && *fixed_id, "Provide the fixed capture device's ALSA hardware name");
    double phase = 0;
    DeviceLog log;
    AudioCenter audio(0);
    log.subscribe(audio);
    auto fixed_config = hardware_config();
    fixed_config.name = fixed_id;
    const auto fixed = create_idev(audio, fixed_config);
    const auto sink = create_opull(audio, {fixed_config.bandwidth, fixed_config.channels, SampleFormat::F32LE});
    audio.connect(fixed, sink);
    DevConfig stereo;
    stereo.channels = 2;
    stereo.secondary_map = DeviceMap({1, 2, duplicate});
    const auto slot = start_slot(audio, stereo, true, phase);
    const auto fixed_name = log.expect(fixed, true, "The fixed capture endpoint did not start");
    const auto usb = log.expect(slot, true, "Cold start did not discover the mono USB microphone");
    check(usb != fixed_name && center_snapshot(audio).find("\"channel_map\":true") != std::string::npos,
          "The USB slot avoids the fixed endpoint and uses the mono capture map");
    std::cout << "Unplug the USB microphone now." << std::endl;
    check(log.expect(slot, false, "Removal of the USB microphone was not reported") == usb,
          "Removal matches the ID from cold discovery");
}

void exercise_direction_isolation()
{
    double phase = 0;
    DeviceLog log;
    AudioCenter audio(0);
    log.subscribe(audio);
    DevConfig microphone;
    microphone.channels = 1;
    microphone.flags = DevFlags::HOTPLUG | DevFlags::MEMCPY;
    const auto input = create_idev(audio, microphone);
    const auto sink = create_opull(audio, {microphone.bandwidth, microphone.channels, SampleFormat::F32LE});
    audio.connect(input, sink);
    const auto output = start_slot(audio, hardware_config(), false, phase);

    std::cout << "Plug in the playback-only USB device." << std::endl;
    const auto speaker = log.expect(output, true, "The playback device did not come online");
    std::cout << "Plug in the capture-only USB microphone. Check that the playback signal continues." << std::endl;
    const auto mic = log.expect(input, true, "The microphone did not come online");
    audio.set_paused(output, true);
    audio.commit();

    std::cout << "Unplug the microphone while playback is paused." << std::endl;
    check(log.expect(input, false, "The microphone removal was not reported") == mic, "Match the microphone ID");
    std::cout << "Plug the microphone back in." << std::endl;
    check(log.expect(input, true, "The microphone did not return") == mic, "Keep the original microphone ID");
    audio.set_paused(output, false);
    audio.commit();
    check(log.expect(output, true, "Playback did not resume on the original device") == speaker,
          "A capture-only arrival leaves the paused playback target intact");
}

void exercise_known_card_change()
{
    double phase = 0;
    DeviceLog log;
    AudioCenter audio(0);
    log.subscribe(audio);
    const auto output = start_slot(audio, hardware_config(), false, phase);
    std::cout << "Plug in compatible playback device A." << std::endl;
    const auto first = log.expect(output, true, "Device A did not come online");
    std::cout << "Plug in compatible playback device B." << std::endl;
    const auto second = log.expect(output, true, "Device B did not come online");
    check(first != second, "Device B takes over from device A");
    std::cout << "Trigger a udev change on card A, wait one second, then unplug device B." << std::endl;
    check(log.expect(output, false, "Card A reclaimed the slot or device B removal was not reported") == second,
          "Device B stays online until it is unplugged");
}
#elif AEREBORN_OS_WINDOWS
void exercise_cold_default()
{
    const auto preferred = WasapiBackend::resolve_device_id("default", false);
    check(!preferred.empty(), "Select a compatible USB playback endpoint as the Windows default");
    double phase = 0;
    DeviceLog log;
    AudioCenter audio(0);
    log.subscribe(audio);
    const auto slot = start_slot(audio, hardware_config(), false, phase);
    check(log.expect(slot, true, "The default USB playback endpoint did not start") == preferred,
          "A new center prefers the Windows default USB playback endpoint");
    std::cout << "Unplug the default USB playback device now." << std::endl;
    check(log.expect(slot, false, "Removal of the default USB device was not reported") == preferred,
          "Removal matches the selected endpoint ID");
}

void exercise_default_isolation()
{
    double phase = 0;
    DeviceLog log;
    AudioCenter audio(0);
    log.subscribe(audio);
    const auto config = hardware_config();
    auto fixed_config = config;
    fixed_config.flags = DevFlags::RECOVERSOFT;
    const auto fixed = create_odev(audio, fixed_config);
    check(static_cast<bool>(fixed), "Create the fixed default playback endpoint");
    const auto output = start_slot(audio, config, false, phase);
    const auto previous = log.expect(fixed, true, "The original Windows default playback did not come online");

    std::cout << "Plug in a USB playback device that Windows selects as the new default." << std::endl;
    const auto usb = log.expect(output, true, "The USB slot did not take over the new playback endpoint");
    check(usb != previous, "The USB endpoint differs from the fixed endpoint");
    wait_for([&] { return WasapiBackend::resolve_device_id("default", false) == usb; },
             "Windows selects the USB endpoint as its default", 5s);
    const auto fixed_online = "\"device_status\":{\"state\":\"online\",\"error\":\"OK\",\"device\":\"" + previous + '"';
    check(center_snapshot(audio).find(fixed_online) != std::string::npos, "The fixed endpoint stays on the original device");
}
#endif

} // namespace

int main()
{
    const auto *mode = std::getenv("AEREBORN_USB_HOTPLUG");
    if (!mode || !*mode)
        return 77;
    try
    {
        if (std::strcmp(mode, "incompatible") == 0)
        {
            exercise_incompatible_arrival();
            return 0;
        }
#if AEREBORN_OS_LINUX
        if (std::strcmp(mode, "cold-map") == 0)
        {
            exercise_cold_map();
            return 0;
        }
        if (std::strcmp(mode, "isolation") == 0)
        {
            exercise_direction_isolation();
            return 0;
        }
        if (std::strcmp(mode, "change") == 0)
        {
            exercise_known_card_change();
            return 0;
        }
#elif AEREBORN_OS_WINDOWS
        if (std::strcmp(mode, "cold-default") == 0)
        {
            exercise_cold_default();
            return 0;
        }
        if (std::strcmp(mode, "default") == 0)
        {
            exercise_default_isolation();
            return 0;
        }
#endif
        const auto capture = std::strcmp(mode, "capture") == 0;
        check(capture || std::strcmp(mode, "playback") == 0, "Set AEREBORN_USB_HOTPLUG to a documented test mode");
        exercise_hotplug(capture);
        return 0;
    }
    catch (const std::exception &error)
    {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
