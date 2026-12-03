#include "audio_plugins.h"
#include "core/platform.h"
#include "tests/support/io_fixture.h"
#include "tests/support/test_common.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <utility>
#if defined(AEREBORN_HAS_ALSA)
#include <cstdlib>
#include <fstream>
#endif

namespace
{

using namespace aereborn;
using namespace aereborn::test;
using namespace std::chrono_literals;

const DevConfig config{"", BandWidth::Full, 1};

DevConfig with_flags(DevConfig device, DevFlags flags)
{
    device.flags = flags;
    return device;
}

void device_parameters()
{
    AudioCenter audio;
    auto invalid = config;
    invalid.bandwidth = BandWidth::Unknown;
    expect_error(RetCode::EPARAM, [&] { create_idev(audio, invalid); });
    invalid = config;
    invalid.primary_map = ChannelMap::identity(2);
    expect_error(RetCode::EPARAM, [&] { create_idev(audio, invalid); });
    invalid = config;
    invalid.secondary_map = ChannelMap::to_mono(2);
    expect_error(RetCode::EPARAM, [&] { create_odev(audio, invalid); });
    invalid.secondary_map = ChannelMap::identity(1);
    invalid.primary_map = std::move(invalid.secondary_map);
    expect_error(RetCode::EPARAM, [&] { create_odev(audio, invalid); });
    expect_error(RetCode::EPARAM, [&] { create_odev(audio, with_flags(config, static_cast<DevFlags>(16))); });
    expect_error(RetCode::EPARAM, [&] { create_idev(audio, with_flags(config, DevFlags::RECOVERSOFT | DevFlags::RECOVERHARD)); });
    for (const auto recovery : {DevFlags::RECOVERSOFT, DevFlags::RECOVERHARD})
        expect_error(RetCode::EPARAM, [&] { create_idev(audio, with_flags(config, recovery | DevFlags::HOTPLUG)); });
    auto named = config;
    for (const auto *name : {"default", "hw:CARD=AERebornNoCard,DEV=0"})
    {
        named.name = name;
        expect_error(RetCode::EPARAM, [&] { create_idev(audio, with_flags(named, DevFlags::HOTPLUG)); });
        expect_error(RetCode::EPARAM, [&] { create_odev(audio, with_flags(named, DevFlags::HOTPLUG)); });
    }
#if !defined(AEREBORN_HAS_ALSA) && !AEREBORN_OS_WINDOWS
    expect_error(RetCode::IOFAILED, [&] { create_odev(audio, with_flags(config, DevFlags::RECOVERHARD)); });
#endif
}

#if defined(AEREBORN_HAS_ALSA)

void count_status(NodeId, const char *, bool, RetCode, void *data)
{
    ++*static_cast<std::atomic<int> *>(data);
}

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

void alsa_device_channel_defaults()
{
    VirtualPcm pcm(true);
    const auto check_channels = [](const DevConfig &input, const DevConfig &output, std::size_t channels) {
        AudioCenter audio;
        const auto capture = create_idev(audio, input);
        const auto playback = create_odev(audio, output);
        check(audio.output_spec(capture).channels == channels, "Capture exposes the expected graph channel count");
        audio.connect(capture, playback);
    };

    check_channels({}, {}, 2);
    check_channels(config, config, 1);
    DevConfig input;
    input.primary_map = ChannelMap::to_mono(2);
    DevConfig output;
    output.primary_map = ChannelMap::from_mono(2);
    check_channels(input, output, 1);
}

void alsa_device_channel_maps()
{
    VirtualPcm pcm(true);
    DevConfig input;
    input.secondary_map = ChannelMap::from_mono(2);
    auto output = input;
    output.secondary_map = ChannelMap::to_mono(2);

    AudioCenter audio(BlockPeriod::INR_05MS);
    auto capture = create_idev(audio, input);
    auto playback = create_odev(audio, output);
    audio.connect(capture, playback);
    const auto check_maps = [&](bool mapped) {
        const auto json = audio.dump_json();
        const std::string field = mapped ? "\"channel_map\":true" : "\"channel_map\":false";
        const auto first = json.find(field);
        check(first != std::string::npos && json.find(field, first + field.size()) != std::string::npos,
              "Both ALSA endpoints report the expected channel mapping");
        check(audio.output_spec(capture).channels == 2, "The graph keeps its fixed stereo capture port");
    };
    audio.start();
    check_maps(false);
    audio.stop();

    pcm.configure(R"(
pcm.default {
    type multi
    slaves.a.pcm { type null }
    slaves.a.channels 1
    bindings.0.slave a
    bindings.0.channel 0
}
)");
    expect_error(RetCode::INVFMT, [&] { audio.start(); });
    audio.remove(capture);
    audio.remove(playback);
    input.flags = DevFlags::MEMCPY;
    output.flags = DevFlags::MEMCPY;
    capture = create_idev(audio, input);
    playback = create_odev(audio, output);
    audio.connect(capture, playback);
    audio.start();
    check_maps(true);
    audio.stop();
}

void device_offline_recovery()
{
    VirtualPcm pcm(false);
    std::atomic<bool> default_reported{false};
    AudioCenter audio(BlockPeriod::INR_05MS);
    set_device_callback(audio, [](NodeId, const char *name, bool online, RetCode, void *data) {
        if (online)
            *static_cast<std::atomic<bool> *>(data) = std::strcmp(name, "default") == 0;
    }, &default_reported);
    expect_error(RetCode::DEVLOST, [&] { create_idev(audio, with_flags(config, DevFlags::MEMCPY)); });
    const auto input = create_idev(audio, with_flags(config, DevFlags::RECOVERSOFT | DevFlags::MEMCPY));
    const auto output = create_odev(audio, with_flags(config, DevFlags::RECOVERHARD | DevFlags::MEMCPY));
    const auto monitor = create_opull(audio, {BandWidth::Full, 1, SampleFormat::F32LE});
    check(input && output && monitor, "Create offline hardware endpoints and a monitor");
    audio.connect(input, output);
    audio.connect(input, monitor);
    float sample = 0.0f;
    check(push(audio, input, &sample, 1) == 0, "Hardware capture rejects passive push");
    check(pull(audio, output, &sample, 1) == 0, "Hardware playback rejects passive pull");
    audio.start();
    const auto started = std::chrono::steady_clock::now();
    check(device_has_state(audio, input, "waiting", "DEVLOST") &&
              device_has_state(audio, output, "waiting", "DEVLOST"),
          "Both offline placeholders report the bind failure");
    check(audio.dump_json().find("\"device\":\"default\"") != std::string::npos,
          "An empty fixed name reports default in diagnostics while waiting");

    std::array<float, 240> samples;
    samples.fill(1.0f);
    wait_for([&] { return pull(audio, monitor, samples.data(), samples.size()) == samples.size(); },
             "The monitor receives a complete graph block");
    check(std::all_of(samples.begin(), samples.end(), [](float sample) { return sample == 0.0f; }),
          "Offline capture supplies silence");

    audio.set_paused(output, true);
    audio.commit();
    pcm.set_available(true);
    wait_for([&] { return device_has_state(audio, input, "online"); }, "The next health check opens capture");
    check(default_reported, "An empty fixed name reports default when capture comes online");
    check(std::chrono::steady_clock::now() - started >= 950ms, "Capture honors the one-second health interval");
    check(device_has_state(audio, output, "stopped", "DEVLOST"), "Paused playback keeps its last bind error");
    audio.set_paused(output, false);
    audio.commit();
    check(device_has_state(audio, output, "online"), "Playback opens when it reenters the running plan");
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
        const auto output = create_odev(audio, with_flags(named, DevFlags::MEMCPY));
        set_device_callback(audio, count_status, &first);
        audio.start();
        check(first == 1 && device_has_state(audio, output, "online") &&
                  audio.dump_json().find("\"device\":\"named:playback\"") != std::string::npos,
              "Publish the successful start and include the device name in diagnostics");
        audio.set_paused(output, true);
        audio.commit();
        check(first == 1, "A committed pause emits no notification");
        set_device_callback(audio, count_status, &second);
        audio.set_paused(output, false);
        audio.commit();
        check(first == 1 && second == 1, "Resuming uses the replacement callback and caller data");
        audio.stop();
        audio.start();
        check(second == 2, "A planned stop is silent and the next start reports online");
        set_device_callback(audio, nullptr, &second);
        audio.stop();
        audio.start();
        check(second == 2, "Clearing the callback suppresses future calls");
        set_device_callback(audio, count_status, &second);
        audio.remove(output);
        check(second == 2, "Removing an online endpoint emits no notification");
        create_odev(audio, with_flags(named, DevFlags::MEMCPY));
        audio.commit();
        check(second == 3, "A live commit reports the new endpoint online");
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
        const auto output = create_odev(audio, with_flags(named, recovery | DevFlags::MEMCPY));
        audio.start();
        const auto state = recovery == DevFlags::NONE ? "failed" : "waiting";
        wait_for([&] { return device_has_state(audio, output, state, "IOFAILED"); }, "The worker reports the write failure");
        audio.stop();
        check(device_has_state(audio, output, "stopped", "IOFAILED"), "Stop retains the worker error");
        pcm.configure(healthy);
        audio.start();
        check(device_has_state(audio, output, "online"), "Restart opens the new PCM immediately");
        std::this_thread::sleep_for(30ms);
        check(device_has_state(audio, output, "online"), "Restart keeps using the working PCM");
    }

    pcm.set_available(true);
    AudioCenter audio;
    auto defaults = config;
    defaults.name = "default";
    const auto output = create_odev(audio, with_flags(defaults, DevFlags::MEMCPY));
    audio.start();
    audio.stop();
    pcm.set_available(false);
    expect_error(RetCode::DEVLOST, [&] { audio.start(); });
    pcm.set_available(true);
    audio.start();
    check(device_has_state(audio, output, "online"), "A later restart opens the available default PCM");

    audio.set_paused(output, true);
    audio.commit();
    pcm.set_available(false);
    audio.set_paused(output, false);
    expect_error(RetCode::DEVLOST, [&] { audio.commit(); });
    check(device_has_state(audio, output, "stopped", "DEVLOST"), "A device error during commit stops the graph");
    pcm.set_available(true);
    audio.start();
    check(device_has_state(audio, output, "online"), "Restart uses the plan published by the failed commit");
}

#endif

} // namespace

int main(int argc, char **argv)
{
    return run_tests(argc, argv, {{"device_parameters", device_parameters},
#if defined(AEREBORN_HAS_ALSA)
                                 {"alsa_device_channel_defaults", alsa_device_channel_defaults},
                                 {"alsa_device_channel_maps", alsa_device_channel_maps},
                                 {"device_offline_recovery", device_offline_recovery},
                                 {"device_callback_registration", device_callback_registration},
                                 {"device_manual_restart", device_manual_restart},
#endif
                                 });
}
