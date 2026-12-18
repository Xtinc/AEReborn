#include "tests/support/test_center.h"
#include "core/platform.h"
#include "tests/support/io_fixture.h"
#include "tests/support/test_common.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <utility>
#if AEREBORN_OS_LINUX
#include <cstdlib>
#include <fstream>
#endif

namespace
{
constexpr float duplicate[] = {1, 1};
constexpr float average[] = {0.5f, 0.5f};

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
    TestCenter audio("", 0);
    auto invalid = config;
    invalid.bandwidth = BandWidth::Unknown;
    expect_error(RetCode::EPARAM, [&] { create_idev(audio, invalid); });
    invalid = config;
    invalid.primary_map = DeviceMap({2, 2, nullptr});
    expect_error(RetCode::EPARAM, [&] { create_idev(audio, invalid); }, {"DevConfig.primary_map"});
    invalid = config;
    invalid.secondary_map = DeviceMap({2, 1, average});
    expect_error(RetCode::EPARAM, [&] { create_odev(audio, invalid); }, {"DevConfig.secondary_map"});
    invalid.secondary_map = DeviceMap({1, 1, nullptr});
    invalid.primary_map = std::move(invalid.secondary_map);
    check(invalid.secondary_map.empty(), "Moving the secondary map leaves it unset");
#if AEREBORN_OS_LINUX || AEREBORN_OS_WINDOWS
    check(static_cast<bool>(create_odev(audio, invalid)), "An unset secondary map is accepted");
#else
    expect_error(RetCode::IOFAILED, [&] { create_odev(audio, invalid); });
#endif
    expect_error(RetCode::EPARAM, [&] { create_odev(audio, with_flags(config, static_cast<DevFlags>(16))); },
                 {"DevConfig.flags", "unknown bits"});
    expect_error(RetCode::EPARAM, [&] { create_idev(audio, with_flags(config, DevFlags::RECOVERSOFT | DevFlags::RECOVERHARD)); },
                 {"mutually exclusive"});
    for (const auto recovery : {DevFlags::RECOVERSOFT, DevFlags::RECOVERHARD})
        expect_error(RetCode::EPARAM, [&] { create_idev(audio, with_flags(config, recovery | DevFlags::HOTPLUG)); });
    auto named = config;
    for (const auto *name : {"default", "hw:CARD=AERebornNoCard,DEV=0"})
    {
        named.name = name;
        expect_error(RetCode::EPARAM, [&] { create_idev(audio, with_flags(named, DevFlags::HOTPLUG)); },
                     {"DevConfig.name", "HOTPLUG"});
        expect_error(RetCode::EPARAM, [&] { create_odev(audio, with_flags(named, DevFlags::HOTPLUG)); },
                     {"DevConfig.name", "HOTPLUG"});
    }
    named.name = std::string("default\0suffix", 14);
    expect_error(RetCode::EPARAM, [&] { create_idev(audio, named); }, {"DevConfig.name contains NUL"});
    invalid = config;
    invalid.format = static_cast<SampleFormat>(99);
    expect_error(RetCode::EPARAM, [&] { create_idev(audio, invalid); }, {"DevConfig.format"});
    expect_error(RetCode::EPARAM, [&] { create_odev(audio, invalid); }, {"DevConfig.format"});
#if !AEREBORN_OS_LINUX && !AEREBORN_OS_WINDOWS
    expect_error(RetCode::IOFAILED, [&] { create_idev(audio, config); });
    expect_error(RetCode::IOFAILED, [&] { create_odev(audio, with_flags(config, DevFlags::RECOVERHARD)); });
#endif
}

#if AEREBORN_OS_LINUX

void count_status(ae_node, const char *, bool, ae_status, void *data)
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

    void set_mono() const
    {
        configure(R"(
pcm.default {
    type multi
    slaves.a.pcm { type null }
    slaves.a.channels 1
    bindings.0.slave a
    bindings.0.channel 0
}
)");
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

bool device_has_state(TestCenter &audio, NodeId device, const char *state, const char *error = "OK")
{
    return device_status_error(center_snapshot(audio), device, state) == error;
}

void alsa_device_channel_defaults()
{
    VirtualPcm pcm(true);
    const auto check_channels = [](const DevConfig &input, const DevConfig &output, std::size_t channels) {
        TestCenter audio("", 0);
        const auto capture = create_idev(audio, input);
        const auto playback = create_odev(audio, output);
        check(audio.output_spec(capture).channels == channels, "Capture exposes the expected graph channel count");
        audio.connect(capture, playback);
    };

    check_channels({}, {}, 2);
    check_channels(config, config, 1);
    DevConfig input;
    input.primary_map = DeviceMap({2, 1, average});
    DevConfig output;
    output.primary_map = DeviceMap({1, 2, duplicate});
    check_channels(input, output, 1);
}

void alsa_device_channel_maps()
{
    VirtualPcm pcm(true);
    DevConfig input;
    input.secondary_map = DeviceMap({1, 2, duplicate});
    auto output = input;
    output.secondary_map = DeviceMap({2, 1, average});

    TestCenter audio("", 0, BlockPeriod::INR_05MS);
    auto capture = create_idev(audio, input);
    auto playback = create_odev(audio, output);
    audio.connect(capture, playback);
    const auto check_maps = [&](bool mapped) {
        const auto json = center_snapshot(audio);
        const std::string field = mapped ? "\"channel_map\":true" : "\"channel_map\":false";
        const auto first = json.find(field);
        check(first != std::string::npos && json.find(field, first + field.size()) != std::string::npos,
              "Both ALSA endpoints report the expected channel mapping");
        check(audio.output_spec(capture).channels == 2, "The graph keeps its fixed stereo capture port");
    };
    audio.start();
    check_maps(false);
    audio.stop();

    pcm.set_mono();
    audio.start();
    check(device_has_state(audio, capture, "failed", "INVFMT") &&
              device_has_state(audio, playback, "failed", "INVFMT"),
          "MMAP negotiation failure leaves both mapped endpoints offline");
    audio.stop();
    audio.remove(capture);
    audio.remove(playback);
    audio.commit();
    input.flags = DevFlags::MEMCPY;
    output.flags = DevFlags::MEMCPY;
    capture = create_idev(audio, input);
    playback = create_odev(audio, output);
    audio.connect(capture, playback);
    audio.start();
    check_maps(true);
    audio.stop();
}

void device_default_offline()
{
    VirtualPcm pcm(false);
    const DevConfig missing{"aereborn_missing:offline", BandWidth::Full, 1};
    const PortSpec spec{BandWidth::Full, 1, SampleFormat::F32LE};
    struct Status
    {
        NodeId capture;
        NodeId playback;
        int capture_offline = 0;
        int playback_offline = 0;
        int events = 0;
    } status;
    TestCenter audio("", 0, BlockPeriod::INR_05MS);
    set_device_callback(audio, [](ae_node id, const char *, bool online, ae_status error, void *data) {
        auto &status = *static_cast<Status *>(data);
        ++status.events;
        if (online || error != AE_DEVLOST)
            return;
        if (id == status.capture.raw)
            ++status.capture_offline;
        else if (id == status.playback.raw)
            ++status.playback_offline;
    }, &status);
    status.capture = create_idev(audio, missing);
    status.playback = create_odev(audio, missing);
    check(device_has_state(audio, status.capture, "stopped", "DEVLOST") &&
              device_has_state(audio, status.playback, "stopped", "DEVLOST") && status.events == 0,
          "Missing fixed devices publish stopped nodes and defer notifications until start");

    const auto source = create_ipush(audio, spec);
    const auto mix = create_mixer(audio, BandWidth::Full, 1, 2);
    const auto sink = create_opull(audio, spec);
    audio.connect(status.capture, mix[0]);
    check_status(set_high_priority(audio, mix[0], true));
    audio.connect(source, mix[1]);
    audio.connect(mix, sink);
    audio.connect(mix, status.playback);
    audio.start();
    check(device_has_state(audio, status.capture, "failed", "DEVLOST") &&
              device_has_state(audio, status.playback, "failed", "DEVLOST"),
          "Missing fixed devices enter the running plan with their actual open error");
    check(status.capture_offline == 1 && status.playback_offline == 1 && status.events == 2,
          "Each fixed device reports its failed start once");

    std::array<float, 240> signal, received;
    signal.fill(0.25f);
    check(io::push(*audio.graph, source, signal.data(), signal.size()) == signal.size(), "Send a block on the healthy route");
    wait_for([&] { return io::pull(*audio.graph, sink, received.data(), received.size()) == received.size() && received == signal; },
             "An offline high-priority microphone leaves the normal input audible");
}

void device_format_failure()
{
    VirtualPcm pcm(false);
    pcm.set_mono();
    TestCenter audio("", 0);
    const auto fixed = create_odev(audio, {"default", BandWidth::Full, 2, DevFlags::MEMCPY});
    const auto recovering = create_odev(audio, {"default", BandWidth::Full, 2, DevFlags::RECOVERSOFT | DevFlags::MEMCPY});
    check(device_has_state(audio, fixed, "stopped", "INVFMT") && device_has_state(audio, recovering, "stopped", "INVFMT"),
          "Create stereo placeholders for a mono-only PCM");
    audio.start();
    check(device_has_state(audio, fixed, "failed", "INVFMT") && device_has_state(audio, recovering, "failed", "INVFMT"),
          "An incompatible format is failed in both recovery modes");
    pcm.set_available(true);
    std::this_thread::sleep_for(1100ms);
    check(device_has_state(audio, recovering, "failed", "INVFMT"), "Soft recovery does not retry an incompatible format");
}

void alsa_device_format_selection()
{
    VirtualPcm pcm(true);
    const auto check_format = [](SampleFormat requested, const char *expected, const char *message) {
        TestCenter audio("", 0);
        DevConfig device{"default", BandWidth::Full, 2, DevFlags::MEMCPY};
        device.format = requested;
        const auto output = create_odev(audio, device);
        audio.start();
        const auto json = center_snapshot(audio);
        if (expected)
            check(device_status_error(json, output, "online") == "OK" &&
                      json.find(std::string("\"format\":\"") + expected + '"') != std::string::npos, message);
        else
            check(device_status_error(json, output, "failed") == "INVFMT", message);
    };

    check_format(SampleFormat::F32P, "S16LE", "Auto negotiation prefers S16LE first");
    check_format(SampleFormat::S32LE, "S32LE", "Explicit format overrides the default");

    pcm.configure(R"(
pcm.default {
    type lfloat
    slave {
        pcm { type null }
        format S16_LE
    }
}
)");
    check_format(SampleFormat::F32P, "F32LE", "Auto negotiation skips unsupported formats");
    check_format(SampleFormat::S16LE, nullptr, "Explicit format fails with INVFMT without fallback");
    check_format(SampleFormat::F32LE, "F32LE", "Explicit format succeeds when supported");
}

void device_offline_recovery()
{
    VirtualPcm pcm(false);
    struct Status
    {
        std::atomic<bool> default_reported{false};
        std::atomic<int> missing{0};
    } status;
    TestCenter audio("", 0, BlockPeriod::INR_05MS);
    set_device_callback(audio, [](ae_node, const char *name, bool online, ae_status error, void *data) {
        auto &status = *static_cast<Status *>(data);
        if (online)
            status.default_reported = std::strcmp(name, "default") == 0;
        else if (error == AE_DEVLOST)
            ++status.missing;
    }, &status);
    const auto input = create_idev(audio, with_flags(config, DevFlags::RECOVERSOFT | DevFlags::MEMCPY));
    const auto output = create_odev(audio, with_flags(config, DevFlags::RECOVERHARD | DevFlags::MEMCPY));
    const auto monitor = create_opull(audio, {BandWidth::Full, 1, SampleFormat::F32LE});
    check(input && output && monitor, "Create offline hardware endpoints and a monitor");
    audio.connect(input, output);
    audio.connect(input, monitor);
    float sample = 0.0f;
    check(io::push(*audio.graph, input, &sample, 1) == 0, "Hardware capture rejects passive push");
    check(io::pull(*audio.graph, output, &sample, 1) == 0, "Hardware playback rejects passive pull");
    audio.start();
    const auto started = std::chrono::steady_clock::now();
    check(device_has_state(audio, input, "waiting", "DEVLOST") &&
              device_has_state(audio, output, "waiting", "DEVLOST"),
          "Both offline placeholders report the bind failure");
    check(audio.journal.summary().errors == 2, "Each offline endpoint reports one failure");
    std::this_thread::sleep_for(1100ms);
    check(audio.journal.summary().errors == 2, "Retrying an offline device does not flood the journal");
    check(status.missing == 2, "Both recovery modes report their initial failure");
    check(center_snapshot(audio).find("\"device\":\"default\"") != std::string::npos,
          "An empty fixed name reports default in diagnostics while waiting");

    std::array<float, 240> samples;
    samples.fill(1.0f);
    wait_for([&] { return io::pull(*audio.graph, monitor, samples.data(), samples.size()) == samples.size(); },
             "The monitor receives a complete graph block");
    check(std::all_of(samples.begin(), samples.end(), [](float sample) { return sample == 0.0f; }),
          "Offline capture supplies silence");

    audio.set_paused(output, true);
    audio.commit();
    pcm.set_available(true);
    wait_for([&] { return device_has_state(audio, input, "online"); }, "The next health check opens capture");
    check(status.default_reported, "An empty fixed name reports default when capture comes online");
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
        TestCenter audio("", 0);
        const auto output = create_odev(audio, with_flags(named, DevFlags::MEMCPY));
        set_device_callback(audio, count_status, &first);
        audio.start();
        check(first == 1 && device_has_state(audio, output, "online") &&
                  center_snapshot(audio).find("\"device\":\"named:playback\"") != std::string::npos,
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
        audio.commit();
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
        TestCenter audio("", 0);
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
    std::atomic<int> failed_commits{0};
    TestCenter audio("", 0);
    auto defaults = config;
    defaults.name = "default";
    const auto output = create_odev(audio, with_flags(defaults, DevFlags::MEMCPY));
    audio.start();
    audio.stop();
    pcm.set_available(false);
    audio.start();
    check(device_has_state(audio, output, "failed", "DEVLOST"), "An unavailable default PCM starts offline");
    pcm.set_available(true);
    std::this_thread::sleep_for(1100ms);
    check(device_has_state(audio, output, "failed", "DEVLOST"), "An unmanaged device stays offline until manually restarted");
    audio.stop();
    audio.start();
    check(device_has_state(audio, output, "online"), "A later restart opens the available default PCM");

    set_device_callback(audio, [](ae_node, const char *, bool online, ae_status error, void *data) {
        if (!online && error == AE_DEVLOST)
            ++*static_cast<std::atomic<int> *>(data);
    }, &failed_commits);
    audio.set_paused(output, true);
    audio.commit();
    pcm.set_available(false);
    audio.set_paused(output, false);
    audio.commit();
    const auto snapshot = center_snapshot(audio);
    check(failed_commits == 1 && device_status_error(snapshot, output, "failed") == "DEVLOST" &&
              snapshot.find("\"state\":\"Running\"") != std::string::npos,
          "An online commit reports the device failure once and keeps the graph running");
    pcm.set_available(true);
    audio.set_paused(output, true);
    audio.commit();
    audio.set_paused(output, false);
    audio.commit();
    check(device_has_state(audio, output, "online"), "A resumed endpoint reopens the PCM during an online commit");
}

void device_hotplug_waiting()
{
    VirtualPcm pcm(false);
    std::atomic<int> events{0};
    TestCenter audio("", 0);
    set_device_callback(audio, count_status, &events);
    const auto slot = create_odev(audio, with_flags(config, DevFlags::HOTPLUG));
    expect_error(RetCode::BUSY, [&] { create_odev(audio, with_flags(config, DevFlags::HOTPLUG)); });
    audio.start();
    check(device_has_state(audio, slot, "waiting") && events == 0,
          "A USB slot with no available PCM waits without generating an offline notification");
}

#endif

} // namespace

int main(int argc, char **argv)
{
    return run_tests(argc, argv, {{"device_parameters", device_parameters},
#if AEREBORN_OS_LINUX
                                 {"alsa_device_channel_defaults", alsa_device_channel_defaults},
                                 {"alsa_device_channel_maps", alsa_device_channel_maps},
                                 {"device_default_offline", device_default_offline},
                                 {"device_format_failure", device_format_failure},
                                 {"alsa_device_format_selection", alsa_device_format_selection},
                                 {"device_offline_recovery", device_offline_recovery},
                                 {"device_callback_registration", device_callback_registration},
                                 {"device_manual_restart", device_manual_restart},
                                 {"device_hotplug_waiting", device_hotplug_waiting},
#endif
                                 });
}
