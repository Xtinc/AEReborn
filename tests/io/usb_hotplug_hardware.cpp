#include "audio_interface.h"
#include "tests/support/test_common.h"
#if WINDOWS_OS_ENVIRONMENT
#include "backend/wasapi_backend.h"
#endif
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <cstdlib>
#include <mutex>

namespace
{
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
        check(audio.set_device_callback([](NodeId node, const char *device, bool online, RetCode error, void *data) {
            auto &log = *static_cast<DeviceLog *>(data);
            {
                const std::lock_guard<std::mutex> lock(log.mutex_);
                log.events_.push_back({node, device, online, error});
            }
            log.ready_.notify_one();
        }, this) == RetCode::OK, "Register the hardware notification callback");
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

NodeId start_slot(AudioCenter &audio, const DevConfig &config, bool capture, double &phase)
{
    const auto flags = DevFlags::HOTPLUG | DevFlags::MEMCPY;
    const auto slot = capture ? audio.create_idev(config, flags) : audio.create_odev(config, flags);
    check(static_cast<bool>(slot), AudioCenter::last_error().what());
    const PortSpec pcm{config.bandwidth, config.channels, SampleFormat::F32LE};
    if (capture)
    {
        const auto sink = audio.create_opull(pcm);
        check(sink && audio.connect(slot, sink) == RetCode::OK, "Connect the USB capture slot");
    }
    else
    {
        const auto source = audio.create_icallback(pcm, [](const void *, void *output, std::size_t frames, PortSpec spec,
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
        check(source && audio.connect(source, slot) == RetCode::OK, "Send a quiet test tone to the USB playback slot");
    }
    check(audio.start() == RetCode::OK, "Start the USB slot graph");
    return slot;
}

DevConfig hardware_config()
{
    DevConfig config;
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
    auto config = hardware_config();
    double phase = 0;
    {
        DeviceLog log;
        AudioCenter audio;
        log.subscribe(audio);
        const auto slot = start_slot(audio, config, capture, phase);
        check(audio.dump_json().find("\"device_status\":{\"state\":\"waiting\"") != std::string::npos,
              "An empty slot starts offline");
        std::cout << "Plug in a compatible USB audio device now." << std::endl;
        config.name = log.expect(slot, true, "USB arrival did not come online");
        std::cout << "Unplug the device now." << std::endl;
        check(log.expect(slot, false, "USB removal was not reported") == config.name, "Removal matches the initial ID");
        std::cout << "Plug the same device back into the same port." << std::endl;
        check(log.expect(slot, true, "USB device did not reconnect") == config.name, "Reconnect keeps the PCM/endpoint ID");
    }

    {
        DeviceLog log;
        AudioCenter audio;
        log.subscribe(audio);
        const auto id = config.name;
#if WINDOWS_OS_ENVIRONMENT
        if (const auto *friendly = std::getenv("AEREBORN_USB_HOTPLUG_FRIENDLY_NAME"))
            config.name = friendly;
#endif
        const auto slot = start_slot(audio, config, capture, phase);
        check(log.expect(slot, true, "Starting with a saved device name did not come online") == id,
              "The remembered device starts and reports its stable endpoint ID");
#if WINDOWS_OS_ENVIRONMENT
        if (config.name != id)
        {
            check(audio.stop() == RetCode::OK, "Stop the friendly-name endpoint before removal");
            std::cout << "Unplug the device again while stopped." << std::endl;
            wait_for([&] { return WasapiBackend::resolve_device_id(config.name, capture).empty(); },
                     "Windows did not report the friendly-name endpoint unplugged", 15s);
            std::this_thread::sleep_for(500ms);
            check(audio.start() == RetCode::OK, "Restart the stopped slot after removal");
            check(audio.dump_json().find("\"device_status\":{\"state\":\"waiting\",\"error\":\"OK\"") != std::string::npos,
                  "Removing the endpoint by ID clears the saved friendly-name target");
            return;
        }
#endif
        std::cout << "Unplug the device again." << std::endl;
        check(log.expect(slot, false, "Remembered device removal was not reported") == id,
              "The remembered device reports removal");
    }

    AudioCenter audio;
    start_slot(audio, config, capture, phase);
    check(audio.dump_json().find("\"device_status\":{\"state\":\"waiting\"") != std::string::npos,
          "A saved device name starts offline when the hardware is unplugged");
}

void exercise_incompatible_arrival()
{
    auto config = hardware_config();
    const auto *saved = std::getenv("AEREBORN_USB_HOTPLUG_SAVED_DEVICE");
    check(saved && *saved, "Provide the saved playback device ID while it is unplugged");
    config.name = saved;
    double phase = 0;
    AudioCenter audio;
    start_slot(audio, config, false, phase);
    constexpr auto waiting_for_saved = "\"device_status\":{\"state\":\"waiting\",\"error\":\"DEVLOST\"";
    check(audio.dump_json().find(waiting_for_saved) != std::string::npos, "Start with the saved device absent");
    std::cout << "Plug in a playback device with an incompatible channel count." << std::endl;
    wait_for([&] {
        return audio.dump_json().find("\"device_status\":{\"state\":\"waiting\",\"error\":\"INVFMT\"") != std::string::npos;
    }, "The new playback device did not report a channel mismatch", 15s);
    check(audio.stop() == RetCode::OK && audio.start() == RetCode::OK, "Restart the slot");
    check(audio.dump_json().find(waiting_for_saved) != std::string::npos,
          "The slot still attempts to open the original saved device");
}

#if LINUX_OS_ENVIRONMENT
void exercise_direction_isolation()
{
    double phase = 0;
    DeviceLog log;
    AudioCenter audio;
    log.subscribe(audio);
    DevConfig microphone;
    microphone.channels = 1;
    const auto input = audio.create_idev(microphone, DevFlags::HOTPLUG | DevFlags::MEMCPY);
    const auto sink = audio.create_opull({microphone.bandwidth, microphone.channels, SampleFormat::F32LE});
    check(input && sink && audio.connect(input, sink) == RetCode::OK, "Connect the mono USB capture slot");
    const auto output = start_slot(audio, hardware_config(), false, phase);

    std::cout << "Plug in the playback-only USB device." << std::endl;
    const auto speaker = log.expect(output, true, "The playback device did not come online");
    std::cout << "Plug in the capture-only USB microphone. Check that the test tone continues." << std::endl;
    const auto mic = log.expect(input, true, "The microphone did not come online");
    check(audio.set_paused(output, true) == RetCode::OK && audio.commit() == RetCode::OK, "Pause playback");

    std::cout << "Unplug the microphone while playback is paused." << std::endl;
    check(log.expect(input, false, "The microphone removal was not reported") == mic, "Match the microphone ID");
    std::cout << "Plug the microphone back in." << std::endl;
    check(log.expect(input, true, "The microphone did not return") == mic, "Keep the original microphone ID");
    check(audio.set_paused(output, false) == RetCode::OK && audio.commit() == RetCode::OK, "Resume playback");
    check(log.expect(output, true, "Playback did not resume on the original device") == speaker,
          "A capture-only arrival leaves the paused playback target intact");
}

void exercise_known_card_change()
{
    double phase = 0;
    DeviceLog log;
    AudioCenter audio;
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
#elif WINDOWS_OS_ENVIRONMENT
void exercise_default_isolation()
{
    double phase = 0;
    DeviceLog log;
    AudioCenter audio;
    log.subscribe(audio);
    const auto config = hardware_config();
    const auto fixed = audio.create_odev(config, DevFlags::RECOVERSOFT);
    check(static_cast<bool>(fixed), "Create the fixed default playback endpoint");
    const auto output = start_slot(audio, config, false, phase);
    const auto previous = log.expect(fixed, true, "The original Windows default playback did not come online");

    std::cout << "Plug in a USB playback device that Windows selects as the new default." << std::endl;
    const auto usb = log.expect(output, true, "The USB slot did not take over the new playback endpoint");
    check(usb != previous, "The USB endpoint differs from the fixed endpoint");
    wait_for([&] { return WasapiBackend::resolve_device_id("default", false) == usb; },
             "Windows selects the USB endpoint as its default", 5s);
    const auto fixed_online = "\"device_status\":{\"state\":\"online\",\"error\":\"OK\",\"device\":\"" + previous + '"';
    check(audio.dump_json().find(fixed_online) != std::string::npos, "The fixed endpoint stays on the original device");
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
#if LINUX_OS_ENVIRONMENT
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
#elif WINDOWS_OS_ENVIRONMENT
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
