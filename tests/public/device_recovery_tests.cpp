#include "audio_plugins.h"
#include "app/device_service.h"
#include "app/graph_service.h"
#include "backend/pull_playback.h"
#include "core/platform.h"
#include "tests/support/io_fixture.h"
#include "tests/support/test_backend.h"
#include "tests/support/test_common.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <map>
#include <utility>
#include <vector>
#if defined(AEREBORN_HAS_ALSA)
#include <cstdlib>
#include <fstream>
#endif

namespace
{

using namespace aereborn;
using namespace aereborn::test;
using namespace std::chrono_literals;

constexpr auto block_period = BlockPeriod::INR_05MS;
const DevConfig config{"", BandWidth::Full, 1};

DevConfig with_flags(DevConfig device, DevFlags flags)
{
    device.flags = flags;
    return device;
}

class SimulatedDevices
{
  public:
    explicit SimulatedDevices(DeviceService::Timing timing, BlockPeriod period = block_period)
    {
        queue.sync([&] {
            graph = std::make_unique<GraphService>(queue, period);
            devices = std::make_unique<DeviceService>(queue, open, this, timing, enumerate, subscribe);
            devices->set_callback(report, this);
        });
    }

    ~SimulatedDevices()
    {
        const auto shutdown = [this]() noexcept {
            devices->shutdown();
            graph.reset();
            devices.reset();
        };
        queue.stop(std::cref(shutdown));
    }

    NodeId add(DevFlags flags)
    {
        auto named = config;
        named.name = "simulated";
        return devices->create_odev(*graph, with_flags(named, flags));
    }

    void emit(RawDeviceAction action, const char *id, RawDeviceDirection direction)
    {
        sink({action, direction, id, true});
    }

    void fail_worker(RetCode error)
    {
        check(current->wait_for_io(), "The worker reached the gated transfer");
        current->io_result = error;
        check(!current->run_batch(), "The gated failure terminates the worker");
        wait_for([&] { return !current->running(); }, "Worker publishes Stopped before signalling");
        current->stop(); // Ensure the signal has reached the queue while control is still busy.
    }

    void await_online(unsigned count)
    {
        wait_for([&] { return queue.sync([&] { return online >= count; }); }, "The control thread reports online");
    }

    CommandQueue queue;
    std::unique_ptr<GraphService> graph;
    std::unique_ptr<DeviceService> devices;
    TestBackend *current = nullptr;
    PortSpec spec{BandWidth::Full, 1, SampleFormat::S16LE};
    BackendCalls calls;
    RetCode start_result;
    unsigned online = 0;
    unsigned offline = 0;
    unsigned attempts = 0;
    bool available = true;
    bool control_callbacks = true;
    bool monitor_available = true;
    NodeId last_node;
    RetCode last_error;
    std::array<char, 128> last_device{};
    std::vector<std::string> usb_attempts;
    std::vector<std::string> capture_usb;
    std::vector<std::string> playback_usb;
    std::array<unsigned, 2> scans{};
    std::map<std::string, std::size_t> device_channels;

  private:
    static std::unique_ptr<ActiveBackend> open(void *context, const std::string &name, DevFlags flags)
    {
        auto &fixture = *static_cast<SimulatedDevices *>(context);
        ++fixture.attempts;
        if (has_flag(flags, DevFlags::HOTPLUG))
            fixture.usb_attempts.push_back(name);
        const auto found = fixture.device_channels.find(name);
        auto spec = fixture.spec;
        if (found != fixture.device_channels.end())
            spec.channels = found->second;
        if (!fixture.available || !spec.channels)
            throw Error(RetCode::DEVLOST);
        auto driver = std::make_unique<TestBackend>(spec, 240, &fixture.calls);
        driver->gated = true;
        driver->start_result = fixture.start_result;
        fixture.current = driver.get();
        return driver;
    }

    static std::vector<std::string> enumerate(void *context, bool capture)
    {
        auto &fixture = *static_cast<SimulatedDevices *>(context);
        ++fixture.scans[capture ? 0 : 1];
        return capture ? fixture.capture_usb : fixture.playback_usb;
    }

    static bool subscribe(void *context, DeviceMonitor::EventSink sink)
    {
        auto &fixture = *static_cast<SimulatedDevices *>(context);
        if (!fixture.monitor_available)
            return false;
        fixture.sink = std::move(sink);
        return true;
    }

    static void report(NodeId node, const char *name, bool online, RetCode error, void *context) noexcept
    {
        auto &fixture = *static_cast<SimulatedDevices *>(context);
        fixture.control_callbacks = fixture.control_callbacks && fixture.queue.on_thread();
        fixture.last_node = node;
        fixture.last_error = error;
        std::strncpy(fixture.last_device.data(), name, fixture.last_device.size() - 1);
        if (online)
            ++fixture.online;
        else
            ++fixture.offline;
    }

    DeviceMonitor::EventSink sink;
};

void device_worker_notifications()
{
    SimulatedDevices fixture({30s, 30s});
    for (const auto error : {RetCode::DEVLOST, RetCode::IOFAILED, RetCode::TIMEOUT})
    {
        const auto node = fixture.queue.sync([&] {
            const auto id = fixture.add(DevFlags::NONE);
            fixture.graph->start();
            fixture.fail_worker(error);
            return id;
        });
        wait_for([&] { return fixture.queue.sync([&] { return fixture.last_error == error; }); },
                 "The worker exit wakes control with its error");
        fixture.queue.sync([&] {
            fixture.graph->stop();
            fixture.graph->remove(node);
        });
    }
    fixture.queue.sync([&] {
        check(fixture.online == 3 && fixture.offline == 3, "Exactly one callback per transition");
        fixture.add(DevFlags::NONE);
        fixture.graph->start();
        fixture.fail_worker(RetCode::DEVLOST);
        fixture.graph->stop();
        fixture.graph->start();
        fixture.queue.wake();
        check(fixture.current->running(), "Restart installs a healthy stream before the old signal runs");
    });
    fixture.queue.sync([&] {
        check(fixture.offline == 3 && fixture.online == 5 && fixture.control_callbacks,
              "Stale exits and active stops do not report a fault on a healthy stream");
        fixture.graph->stop();
        fixture.add(DevFlags::NONE);
        fixture.current->start_result = RetCode::IOFAILED;
        expect_error(RetCode::IOFAILED, [&] { fixture.graph->start(); });
        check(fixture.online == 5 && fixture.offline == 3, "A failed graph start publishes no device notifications");
    });
}

void device_reopen_deadlines()
{
    {
        SimulatedDevices fixture({35ms, 30s});
        fixture.queue.sync([&] {
            fixture.available = false;
            fixture.add(DevFlags::RECOVERSOFT);
            fixture.graph->start();
        });
        wait_for([&] { return fixture.queue.sync([&] { return fixture.attempts >= 3; }); },
                 "Only a waiting device schedules retries");
        const auto previous_attempts = fixture.queue.sync([&] {
            fixture.available = true;
            fixture.start_result = RetCode::IOFAILED;
            return fixture.attempts;
        });
        wait_for([&] { return fixture.queue.sync([&] { return fixture.attempts >= previous_attempts + 2; }); },
                 "A device that binds but fails to start keeps retrying");
        fixture.queue.sync([&] {
            check(fixture.online == 0 && fixture.offline == 0, "Failed retries publish no device transitions");
            fixture.start_result = {};
        });
        fixture.await_online(1);
        const auto attempts = fixture.queue.sync([&] { return fixture.attempts; });
        std::this_thread::sleep_for(100ms);
        fixture.queue.sync([&] {
            check(fixture.attempts == attempts, "A successful retry disarms the reconnect deadline");
            fixture.graph->stop();
        });
    }
    {
        SimulatedDevices fixture({30s, 100ms});
        fixture.queue.sync([&] {
            fixture.add(DevFlags::RECOVERHARD);
            fixture.graph->start();
        });
        wait_for([&] { return fixture.queue.sync([&] { return fixture.attempts >= 2; }); },
                 "A hard recovery deadline reopens the online driver");
        fixture.queue.sync([&] {
            check(fixture.online == 1 && fixture.offline == 0, "Successful scheduled reopen is silent");
            fixture.graph->stop();
        });
        const auto attempts = fixture.queue.sync([&] { return fixture.attempts; });
        std::this_thread::sleep_for(150ms);
        fixture.queue.sync([&] {
            check(fixture.attempts == attempts, "Stopping cancels the next hard recovery deadline");
        });
    }
}

void device_parameters()
{
    AudioCenter audio;
    auto invalid = config;
    invalid.bandwidth = BandWidth::Unknown;
    expect_error(RetCode::EPARAM, [&] { create_idev(audio, invalid); });
    invalid = config;
    invalid.channels = 0;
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

void device_channel_map_selection()
{
    SimulatedDevices fixture({30s, 30s});
    fixture.queue.sync([&] {
        auto stereo = config;
        stereo.channels = 2;
        stereo.secondary_map = ChannelMap::from_mono(2);
        auto capture = fixture.devices->create_idev(*fixture.graph, stereo);
        check(fixture.calls.opens == 2 && fixture.calls.closes == 1 && fixture.attempts == 1 &&
                  fixture.current->device_spec().channels == 1 && fixture.current->logical_spec().channels == 2 &&
                  fixture.current->uses_channel_map(),
              "Incompatible primary capture rolls back before the mono backup opens on the same driver");
        check(fixture.graph->node<Capture>(capture).capacity() == 962 && QueueState::target(*fixture.current) == 481,
              "Capture prefills to half the smaller hardware queue");
        fixture.graph->remove(capture);

        fixture.spec.channels = 2;
        capture = fixture.devices->create_idev(*fixture.graph, stereo);
        check(fixture.calls.opens == 3 && !fixture.current->uses_channel_map(),
              "The default stereo route opens directly before the mono backup");
        fixture.graph->remove(capture);

        stereo.channels = 0;
        stereo.primary_map = ChannelMap::select(2, {1, 0});
        stereo.secondary_map = ChannelMap::identity(2);
        expect_error(RetCode::EPARAM, [&] { fixture.devices->create_idev(*fixture.graph, stereo); });
        expect_error(RetCode::EPARAM, [&] { fixture.devices->create_odev(*fixture.graph, stereo); });
        check(fixture.calls.opens == 3 && fixture.attempts == 2,
              "Equal hardware channel counts are rejected before any device is opened");

        stereo.secondary_map = ChannelMap::from_mono(2);
        capture = fixture.devices->create_idev(*fixture.graph, stereo);
        check(fixture.calls.opens == 4 && fixture.current->uses_channel_map() &&
                  fixture.graph->output_spec(capture).channels == 2 &&
                  fixture.graph->dump_json().find("\"channel_map\":true") != std::string::npos,
              "Capture derives graph channels from the primary map and reports the applied mapping");
        fixture.graph->remove(capture);
        fixture.spec.channels = 4;

        stereo.primary_map = ChannelMap::identity(2);
        stereo.secondary_map = ChannelMap::to_mono(2);
        expect_error(RetCode::INVFMT, [&] {
            fixture.devices->create_odev(*fixture.graph, stereo);
        });
        check(fixture.calls.opens == 6 && fixture.calls.closes == 6,
              "An unsupported stream rolls back both distinct attempts");
        fixture.spec.channels = 2;
        const auto playback = fixture.devices->create_odev(*fixture.graph, stereo);
        check(!fixture.current->uses_channel_map(), "An explicit identity is a passthrough");
        check(fixture.graph->node<Playback>(playback).capacity() == 962 && QueueState::target(*fixture.current) == 481,
              "Playback prefills to half the smaller hardware queue");
        fixture.graph->start();
        fixture.graph->stop();
        fixture.spec.channels = 1;
        fixture.graph->start();
        check(fixture.current->device_spec().channels == 1 && fixture.current->logical_spec().channels == 2 &&
                  fixture.current->uses_channel_map() && fixture.graph->node<Playback>(playback).spec().channels == 2,
              "Reopening the same endpoint selects the backup and preserves the graph channel count");
        fixture.graph->stop();
    });

    SimulatedDevices fast_graph({30s, 30s}, BlockPeriod::INR_02MS);
    fast_graph.queue.sync([&] {
        const auto capture = fast_graph.devices->create_idev(*fast_graph.graph, config);
        check(fast_graph.current->device_max_frames() == 240 &&
                  fast_graph.graph->node<Capture>(capture).capacity() == 674,
              "A 2 ms graph uses a 5 ms hardware I/O budget and the shared queue sizing rule");
        const auto playback = fast_graph.devices->create_odev(*fast_graph.graph, config);
        fast_graph.graph->connect(capture, playback);
        fast_graph.graph->start();
        fast_graph.graph->stop();
    });
}

void device_usb_slots()
{
    SimulatedDevices unavailable({30s, 30s});
    unavailable.queue.sync([&] {
        unavailable.monitor_available = false;
        expect_error(RetCode::IOFAILED, [&] {
            unavailable.devices->create_idev(*unavailable.graph, with_flags(config, DevFlags::HOTPLUG));
        });
        check(unavailable.graph->dump_json().find("\"device_status\":") == std::string::npos,
              "An unavailable monitor rejects the slot without leaving a node behind");
    });

    SimulatedDevices fixture({30s, 30s});
    fixture.queue.sync([&] {
        auto &graph = *fixture.graph;
        auto &devices = *fixture.devices;
        const auto flags = DevFlags::HOTPLUG | DevFlags::MEMCPY;
        const auto input = devices.create_idev(graph, with_flags(config, flags));
        const auto output = devices.create_odev(graph, with_flags(config, DevFlags::HOTPLUG));
        check(input && output, "Create one empty USB slot per direction");
        expect_error(RetCode::BUSY, [&] { devices.create_idev(graph, with_flags(config, flags)); });
        expect_error(RetCode::BUSY, [&] { devices.create_odev(graph, with_flags(config, flags)); });
        check(fixture.attempts == 0 && fixture.scans == std::array<unsigned, 2>{0, 0},
              "Creating slots does not enumerate or open devices");

        const auto monitor = graph.add_node(std::make_unique<Playback>(BandWidth::Full, 1, 5ms));
        PullSink sink({BandWidth::Full, 1, SampleFormat::F32LE});
        graph.connect(input, output);
        graph.connect(input, monitor);
        graph.commit();
        sink.bind(graph.node<Playback>(monitor));
        sink.start();
        graph.start();
        check(fixture.scans == std::array<unsigned, 2>{1, 1} && fixture.attempts == 0 && fixture.online == 0,
              "Both directions scan once and wait without a callback when empty");
        std::array<float, 240> samples;
        samples.fill(1.0f);
        wait_for([&] {
            return sink.transfer_pcm(reinterpret_cast<std::uint8_t *>(samples.data()), samples.size()) == samples.size();
        }, "The downstream monitor keeps receiving frames");
        check(std::all_of(samples.begin(), samples.end(), [](float sample) { return sample == 0.0f; }),
              "The empty capture slot supplies silence");

        fixture.emit(RawDeviceAction::Added, "USB_Mic", RawDeviceDirection::Capture);
        check(fixture.online == 1 && fixture.last_node == input && fixture.last_error == RetCode::OK &&
                  std::strcmp(fixture.last_device.data(), "USB_Mic") == 0,
              "An arrival brings only the matching direction online");
        fixture.device_channels["USB_Incompatible"] = 2;
        fixture.emit(RawDeviceAction::Added, "USB_Incompatible", RawDeviceDirection::Capture);
        check(fixture.online == 1 && fixture.offline == 0 &&
                  fixture.usb_attempts == std::vector<std::string>{"USB_Mic", "USB_Incompatible", "USB_Mic"} &&
                  graph.dump_json().find("\"device_status\":{\"state\":\"online\",\"error\":\"OK\",\"device\":\"USB_Mic\"") !=
                      std::string::npos,
              "An incompatible arrival restores the active device without reporting a transition");
        fixture.emit(RawDeviceAction::Removed, "USB_Mic", RawDeviceDirection::Capture);
        check(fixture.offline == 1 && fixture.last_error == RetCode::DEVLOST &&
                  fixture.scans == std::array<unsigned, 2>{1, 1},
              "Removal reports device loss and waits without another scan");
        graph.stop();
        graph.remove(input);
        check(static_cast<bool>(devices.create_idev(graph, with_flags(config, flags))),
              "Removal releases the slot for reuse");
    });
}

void device_usb_cold_start()
{
    SimulatedDevices fixture({30s, 30s});
    fixture.queue.sync([&] {
        constexpr auto fixed_id = "hw:CARD=Fixed,DEV=0";
        constexpr auto offline_id = "hw:CARD=Offline,DEV=0";
        constexpr auto paused_id = "hw:CARD=Paused,DEV=0";
        constexpr auto bad_id = "hw:CARD=FourChannels,DEV=0";
        constexpr auto mono_id = "hw:CARD=Mono,DEV=0";
        auto &graph = *fixture.graph;
        auto &devices = *fixture.devices;
        auto stereo = config;
        stereo.channels = 2;
        stereo.secondary_map = ChannelMap::from_mono(2);
        fixture.capture_usb = {fixed_id, offline_id, paused_id, bad_id, mono_id};
        fixture.device_channels = {{offline_id, 0}, {bad_id, 4}};
        const auto slot = devices.create_idev(graph, with_flags(stereo, DevFlags::HOTPLUG));
        check(fixture.attempts == 0 && fixture.scans[0] == 0,
              "A slot created before the fixed endpoints defers all hardware selection");
        auto named = config;
#if defined(AEREBORN_HAS_ALSA)
        named.name = "plughw:CARD=Fixed,DEV=0";
#else
        named.name = fixed_id;
#endif
        const auto fixed = devices.create_idev(graph, named);
        named.name = offline_id;
        devices.create_idev(graph, with_flags(named, DevFlags::RECOVERSOFT));
        named.name = paused_id;
        graph.set_paused(devices.create_idev(graph, named), true);
        graph.connect(fixed, graph.add_node(std::make_unique<Playback>(BandWidth::Full, 1, 5ms)));
        graph.connect(slot, graph.add_node(std::make_unique<Playback>(BandWidth::Full, 2, 5ms)));
        const auto previous_opens = fixture.calls.opens;

        graph.start();
        check(fixture.scans == std::array<unsigned, 2>{1, 0} &&
                  fixture.usb_attempts == std::vector<std::string>{bad_id, mono_id},
              "The startup scan skips fixed, offline and paused selections before trying compatible devices");
        const auto diagnostics = graph.dump_json();
        check(fixture.calls.opens == previous_opens + 4 && fixture.online == 2 && fixture.control_callbacks &&
                  diagnostics.find("\"device\":\"hw:CARD=Mono,DEV=0\"") != std::string::npos &&
                  diagnostics.find("\"channel_map\":true") != std::string::npos,
              "Cold start tries both maps and brings the mono device online with the secondary map");

        fixture.emit(RawDeviceAction::Removed, mono_id, RawDeviceDirection::Capture);
        check(fixture.offline == 1 && fixture.last_node == slot && fixture.last_error == RetCode::DEVLOST &&
                  std::strcmp(fixture.last_device.data(), mono_id) == 0,
              "Removing the device opened by discovery reports the same ID");
        graph.stop();
        fixture.capture_usb = {fixed_id, offline_id, paused_id};
        graph.start();
        check(fixture.scans[0] == 2 && fixture.usb_attempts.size() == 2 &&
                  graph.dump_json().find("\"device_status\":{\"state\":\"waiting\",\"error\":\"OK\"") != std::string::npos,
              "An entirely claimed scan leaves the slot waiting and clears the previous error");
    });
}

void device_usb_restart()
{
    SimulatedDevices fixture({30s, 30s});
    fixture.queue.sync([&] {
        auto &graph = *fixture.graph;
        const auto slot = fixture.devices->create_odev(graph, with_flags(config, DevFlags::HOTPLUG));
        const auto first = "USB_A";
        const auto missing = "USB_Missing";
        const auto last = "USB_B";
        const auto direction = RawDeviceDirection::Playback;
        fixture.playback_usb = {last, first};
        fixture.emit(RawDeviceAction::Added, first, direction);
        check(fixture.usb_attempts.empty(), "A stopped slot records, but does not open, an arrival");
        graph.start();
        graph.stop();
        graph.start();
        check(fixture.scans[1] == 0 && fixture.usb_attempts == std::vector<std::string>{first, first} &&
                  fixture.online == 2 && fixture.last_node == slot && fixture.last_error == RetCode::OK &&
                  std::strcmp(fixture.last_device.data(), first) == 0,
              "The recorded arrival wins over enumeration and is remembered on restart");

        graph.set_paused(slot, true);
        graph.commit();
        fixture.emit(RawDeviceAction::Removed, first, direction);
        fixture.emit(RawDeviceAction::Added, missing, direction);
        fixture.device_channels[missing] = 0;
        fixture.playback_usb = {missing, last};
        graph.set_paused(slot, false);
        graph.commit();
        check(fixture.scans[1] == 1 && fixture.usb_attempts == std::vector<std::string>{first, first, missing, last} &&
                  fixture.online == 3 && std::strcmp(fixture.last_device.data(), last) == 0,
              "A running commit scans after a stale target and skips a duplicate enumeration entry");

        graph.stop();
        fixture.emit(RawDeviceAction::Removed, last, direction);
        fixture.playback_usb = {first};
        graph.start();
        check(fixture.scans[1] == 2 && fixture.usb_attempts.back() == first && fixture.online == 4 && fixture.offline == 0,
              "Removal while stopped clears the target without an offline callback");
    });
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

void alsa_device_channel_maps()
{
    VirtualPcm pcm(true);
    auto input = config;
    input.channels = 2;
    input.secondary_map = ChannelMap::from_mono(2);
    auto output = input;
    output.secondary_map = ChannelMap::to_mono(2);

    AudioCenter audio(block_period);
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
                                 {"device_channel_map_selection", device_channel_map_selection},
                                 {"device_usb_slots", device_usb_slots},
                                 {"device_usb_cold_start", device_usb_cold_start},
                                 {"device_usb_restart", device_usb_restart},
                                 {"device_worker_notifications", device_worker_notifications},
                                 {"device_reopen_deadlines", device_reopen_deadlines},
#if defined(AEREBORN_HAS_ALSA)
                                 {"alsa_device_channel_maps", alsa_device_channel_maps},
                                 {"device_offline_recovery", device_offline_recovery},
                                 {"device_callback_registration", device_callback_registration},
                                 {"device_manual_restart", device_manual_restart},
#endif
                                 });
}
