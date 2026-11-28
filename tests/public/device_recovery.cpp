#include "audio_interface.h"
#include "tests/support/test_common.h"

#include <algorithm>
#include <array>
#include <atomic>
#if defined(AEREBORN_HAS_ALSA)
#include <cstdlib>
#include <cstring>
#include <fstream>
#endif

namespace
{

using namespace aereborn;
using namespace aereborn::test;
using namespace std::chrono_literals;

const DevConfig config{"", 0, BandWidth::Full, BlockPeriod::INR_05MS, 1};

void device_parameters()
{
    AudioCenter audio;
    auto invalid = config;
    invalid.bandwidth = BandWidth::Unknown;
    check(!audio.create_idev(invalid) && AudioCenter::last_error() == RetCode::EPARAM, "Reject invalid bandwidth");
    invalid = config;
    invalid.period = static_cast<BlockPeriod>(3);
    check(!audio.create_odev(invalid) && AudioCenter::last_error() == RetCode::EPARAM, "Reject invalid period");
    invalid = config;
    invalid.channels = 0;
    check(!audio.create_idev(invalid) && AudioCenter::last_error() == RetCode::EPARAM, "Reject zero channels");
    check(!audio.create_odev(config, static_cast<DevFlags>(16)) && AudioCenter::last_error() == RetCode::EPARAM,
          "Reject unknown flags");
    check(!audio.create_idev(config, DevFlags::RECOVERSOFT | DevFlags::RECOVERHARD) &&
              AudioCenter::last_error() == RetCode::EPARAM,
          "Reject mutually exclusive recovery flags");
    for (const auto recovery : {DevFlags::RECOVERSOFT, DevFlags::RECOVERHARD})
        check(!audio.create_idev(config, recovery | DevFlags::HOTPLUG) && AudioCenter::last_error() == RetCode::EPARAM,
              "Reject recovery flags combined with a USB slot");
    auto named = config;
    named.name = "default";
    check(!audio.create_odev(named, DevFlags::HOTPLUG) && AudioCenter::last_error() == RetCode::EPARAM,
          "Reject default as the USB slot name");
#if !defined(AEREBORN_HAS_ALSA) && !WINDOWS_OS_ENVIRONMENT
    check(!audio.create_odev(config, DevFlags::RECOVERHARD) && AudioCenter::last_error() == RetCode::IOFAILED,
          "A missing platform implementation cannot create a placeholder");
#endif
}

void count_status(NodeId, const char *, bool, RetCode, void *data)
{
    ++*static_cast<std::atomic<int> *>(data);
}

void device_usb_slots()
{
    std::atomic<int> calls{0};
    {
        AudioCenter audio(BlockPeriod::INR_05MS);
        check(audio.set_device_callback(count_status, &calls) == RetCode::OK, "Register a callback");
        const auto input = audio.create_idev(config, DevFlags::HOTPLUG | DevFlags::MEMCPY);
#if !WINDOWS_OS_ENVIRONMENT && (!defined(AEREBORN_HAS_ALSA) || !defined(AEREBORN_HAS_UDEV))
        check(!input, "A build without the platform audio backend or monitor cannot create USB slots");
#endif
        if (!input)
        {
            check(AudioCenter::last_error() == RetCode::IOFAILED, "An unavailable monitor rejects an empty USB slot");
            auto named = config;
            named.name = "hw:CARD=AERebornNoCard,DEV=0";
            check(!audio.create_odev(named, DevFlags::HOTPLUG) && AudioCenter::last_error() == RetCode::IOFAILED,
                  "An unavailable monitor also rejects a remembered USB slot");
            check(audio.dump_json().find("\"device_status\":") == std::string::npos,
                  "Failed USB slot creation leaves no hardware nodes");
            return;
        }
        const auto output = audio.create_odev(config, DevFlags::HOTPLUG);
        check(input && output, "Create one empty USB slot per direction");
        check(!audio.create_idev(config, DevFlags::HOTPLUG) && AudioCenter::last_error() == RetCode::BUSY,
              "Reject a second capture slot");
        check(!audio.create_odev(config, DevFlags::HOTPLUG) && AudioCenter::last_error() == RetCode::BUSY,
              "Reject a second playback slot");
        const auto monitor = audio.create_opull({BandWidth::Full, 1, SampleFormat::F32LE}, 5ms);
        check(monitor && audio.connect(input, output) == RetCode::OK && audio.connect(input, monitor) == RetCode::OK &&
                  audio.start() == RetCode::OK,
              "Run a graph with driverless USB slots in both directions");
        std::array<float, 240> samples;
        samples.fill(1.0f);
        wait_for([&] { return audio.pull(monitor, samples.data(), samples.size()) == samples.size(); },
                 "The downstream monitor keeps receiving frames");
        check(std::all_of(samples.begin(), samples.end(), [](float sample) { return sample == 0.0f; }),
              "The empty capture slot supplies silence");
        check(audio.stop() == RetCode::OK && audio.remove(input) == RetCode::OK &&
                  audio.create_idev(config, DevFlags::HOTPLUG),
              "Removal releases the slot for reuse");
    }
    check(calls == 0, "Empty slots and planned shutdown emit no notifications");
}

#if defined(AEREBORN_HAS_ALSA)

class VirtualPcm
{
  public:
    explicit VirtualPcm(bool available)
    {
        set_available(available);
        if (const auto *previous = std::getenv("ALSA_CONFIG_PATH"))
        {
            previous_path_ = previous;
            had_previous_path_ = true;
        }
        check(setenv("ALSA_CONFIG_PATH", path_.c_str(), 1) == 0, "Set the process-local ALSA configuration");
    }

    ~VirtualPcm()
    {
        if (had_previous_path_)
            setenv("ALSA_CONFIG_PATH", previous_path_.c_str(), 1);
        else
            unsetenv("ALSA_CONFIG_PATH");
    }

    void set_available(bool available) const
    {
        configure(available ? "pcm.default { type null }\n" : "# No default PCM\n");
    }

    void configure(const char *definition) const
    {
        std::ofstream next(replacement_);
        next << definition;
        next.close();
        check(static_cast<bool>(next) && std::rename(replacement_.c_str(), path_.c_str()) == 0,
              "Replace the ALSA configuration atomically");
    }

  private:
    TempWave files_{"device-recovery"};
    const std::string path_ = files_.path(".conf");
    const std::string replacement_ = files_.path(".next");
    std::string previous_path_;
    bool had_previous_path_ = false;
};

bool device_has_state(const AudioCenter &audio, NodeId device, const char *state, const char *error = "OK")
{
    const auto json = audio.dump_json();
    const auto node = json.find("{\"id\":" + std::to_string(device.node()) + ',');
    const auto status = std::string("\"device_status\":{\"state\":\"") + state + "\",\"error\":\"" + error + '"';
    return json.find(status, node) < json.find('\n', node);
}

void device_offline_recovery()
{
    VirtualPcm pcm(false);
    std::atomic<bool> default_reported{false};
    AudioCenter audio(BlockPeriod::INR_05MS);
    check(audio.set_device_callback([](NodeId, const char *name, bool online, RetCode, void *data) {
        if (online)
            *static_cast<std::atomic<bool> *>(data) = std::strcmp(name, "default") == 0;
    }, &default_reported) == RetCode::OK, "Register the default device callback");
    check(!audio.create_idev(config, DevFlags::MEMCPY) && AudioCenter::last_error() == RetCode::DEVLOST,
          "An unavailable PCM fails immediately without recovery");
    const auto input = audio.create_idev(config, DevFlags::RECOVERSOFT | DevFlags::MEMCPY);
    const auto output = audio.create_odev(config, DevFlags::RECOVERHARD | DevFlags::MEMCPY);
    const auto monitor = audio.create_opull({BandWidth::Full, 1, SampleFormat::F32LE}, 5ms);
    check(input && output && monitor, "Create offline hardware endpoints and a monitor");
    check(audio.connect(input, output) == RetCode::OK && audio.connect(input, monitor) == RetCode::OK,
          "Connect the offline endpoints through the public graph");
    audio.push(input, nullptr, 0);
    check(AudioCenter::last_error() == RetCode::ETYPE, "Hardware capture rejects passive push");
    audio.pull(output, nullptr, 0);
    check(AudioCenter::last_error() == RetCode::ETYPE, "Hardware playback rejects passive pull");
    check(audio.start() == RetCode::OK, "Start the graph with unavailable devices");
    const auto started = std::chrono::steady_clock::now();
    check(device_has_state(audio, input, "waiting", "DEVLOST") &&
              device_has_state(audio, output, "waiting", "DEVLOST"),
          "Both offline placeholders report the bind failure");
    check(audio.dump_json().find("\"device\":\"default\"") != std::string::npos,
          "An empty fixed name reports default in diagnostics while waiting");

    std::array<float, 240> samples;
    samples.fill(1.0f);
    wait_for([&] { return audio.pull(monitor, samples.data(), samples.size()) == samples.size(); },
             "The monitor receives a complete graph block");
    check(std::all_of(samples.begin(), samples.end(), [](float sample) { return sample == 0.0f; }),
          "Offline capture supplies silence");

    check(audio.set_paused(output, true) == RetCode::OK && audio.commit() == RetCode::OK,
          "Commit a pause while playback is waiting");
    pcm.set_available(true);
    wait_for([&] { return device_has_state(audio, input, "online"); }, "The next health check opens capture");
    check(default_reported, "An empty fixed name reports default when capture comes online");
    check(std::chrono::steady_clock::now() - started >= 950ms, "Capture honors the one-second health interval");
    check(device_has_state(audio, output, "stopped", "DEVLOST"), "Paused playback keeps its last bind error");
    check(audio.set_paused(output, false) == RetCode::OK && audio.commit() == RetCode::OK &&
              device_has_state(audio, output, "online"),
          "Playback opens when it reenters the running plan");
}

void device_callback_registration()
{
    VirtualPcm pcm(true);
    pcm.configure("pcm.named { @args [ NAME ] @args.NAME { type string } type null }\n");
    auto named = config;
    named.name = "named:playback";
    std::atomic<int> first{0};
    std::atomic<int> second{0};
    {
        AudioCenter audio;
        const auto output = audio.create_odev(named, DevFlags::MEMCPY);
        check(output && audio.set_device_callback(count_status, &first) == RetCode::OK && audio.start() == RetCode::OK,
              "Start a named fixed device using the public API");
        check(first == 1 && device_has_state(audio, output, "online") &&
                  audio.dump_json().find("\"device\":\"named:playback\"") != std::string::npos,
              "Publish the successful start and include the device name in diagnostics");
        check(audio.set_paused(output, true) == RetCode::OK && audio.commit() == RetCode::OK && first == 1,
              "A committed pause emits no notification");
        check(audio.set_device_callback(count_status, &second) == RetCode::OK &&
                  audio.set_paused(output, false) == RetCode::OK && audio.commit() == RetCode::OK &&
                  first == 1 && second == 1,
              "Resuming uses the replacement callback and caller data");
        check(audio.stop() == RetCode::OK && audio.start() == RetCode::OK && second == 2,
              "A planned stop is silent and the next start reports online");
        check(audio.set_device_callback(nullptr, &second) == RetCode::OK && audio.stop() == RetCode::OK &&
                  audio.start() == RetCode::OK && second == 2,
              "Clearing the callback suppresses future calls");
        check(audio.set_device_callback(count_status, &second) == RetCode::OK && audio.remove(output) == RetCode::OK,
              "Remove an online endpoint without reporting a hardware failure");
        check(audio.create_odev(named, DevFlags::MEMCPY) && audio.commit() == RetCode::OK && second == 3,
              "A live commit reports the new endpoint online");
    }
    check(first == 1 && second == 3, "Destroying an online endpoint emits no notification");
}

void device_manual_restart()
{
    VirtualPcm pcm(true);
    auto named = config;
    named.name = "restart:playback";
    const char *faulty = "pcm.restart { @args [ NAME ] @args.NAME { type string } "
                         "type file slave.pcm { type null } file \"/dev/full\" format raw }\n";
    const char *healthy = "pcm.restart { @args [ NAME ] @args.NAME { type string } type null }\n";
    for (const auto recovery : {DevFlags::NONE, DevFlags::RECOVERSOFT, DevFlags::RECOVERHARD})
    {
        pcm.configure(faulty);
        AudioCenter audio;
        const auto output = audio.create_odev(named, recovery | DevFlags::MEMCPY);
        check(output && audio.start() == RetCode::OK, "Start a named PCM whose writes fail");
        const auto state = recovery == DevFlags::NONE ? "failed" : "waiting";
        wait_for([&] { return device_has_state(audio, output, state, "IOFAILED"); }, "The worker reports the write failure");
        check(audio.stop() == RetCode::OK && device_has_state(audio, output, "stopped", "IOFAILED"),
              "Stop retains the worker error");
        pcm.configure(healthy);
        check(audio.start() == RetCode::OK && device_has_state(audio, output, "online"),
              "Restart opens the new PCM immediately");
        std::this_thread::sleep_for(30ms);
        check(device_has_state(audio, output, "online"), "Restart keeps using the working PCM");
    }

    pcm.set_available(true);
    AudioCenter audio;
    auto defaults = config;
    defaults.name = "default";
    const auto output = audio.create_odev(defaults, DevFlags::MEMCPY);
    check(output && audio.start() == RetCode::OK && audio.stop() == RetCode::OK, "Stop a healthy default stream");
    pcm.set_available(false);
    check(audio.start() == RetCode::DEVLOST, "Restart resolves the current default instead of using the old PCM");
    pcm.set_available(true);
    check(audio.start() == RetCode::OK && device_has_state(audio, output, "online"),
          "A later restart opens the available default PCM");
}

#endif

} // namespace

int main(int argc, char **argv)
{
    return run_tests(argc, argv, {{"device_parameters", device_parameters},
                                 {"device_usb_slots", device_usb_slots},
#if defined(AEREBORN_HAS_ALSA)
                                 {"device_offline_recovery", device_offline_recovery},
                                 {"device_callback_registration", device_callback_registration},
                                 {"device_manual_restart", device_manual_restart},
#endif
                                 });
}
