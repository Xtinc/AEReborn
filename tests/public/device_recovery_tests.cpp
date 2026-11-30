#include "audio_plugins.h"
#include "app/device_service.h"
#include "app/graph_service.h"
#include "core/platform.h"
#include "tests/support/test_backend.h"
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

class SimulatedDevices
{
  public:
    explicit SimulatedDevices(DeviceService::Timing timing)
    {
        queue.sync([&] {
            graph = std::make_unique<GraphService>(queue, config.period);
            devices = std::make_unique<DeviceService>(queue, open, this, timing);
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
        return devices->create_odev(*graph, named, flags);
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
    RetCode start_result;
    unsigned online = 0;
    unsigned offline = 0;
    unsigned attempts = 0;
    RetCode last_offline;
    bool available = true;
    bool control_callbacks = true;

  private:
    static std::unique_ptr<ActiveBackend> open(void *context, const std::string &, const DevConfig &, DevFlags)
    {
        auto &fixture = *static_cast<SimulatedDevices *>(context);
        ++fixture.attempts;
        if (!fixture.available)
            throw Error(RetCode::DEVLOST);
        auto driver = std::make_unique<TestBackend>(PortSpec(BandWidth::Full, 1, SampleFormat::S16LE), 240);
        driver->gated = true;
        driver->start_result = fixture.start_result;
        fixture.current = driver.get();
        return driver;
    }

    static void report(NodeId, const char *, bool online, RetCode error, void *context) noexcept
    {
        auto &fixture = *static_cast<SimulatedDevices *>(context);
        fixture.control_callbacks = fixture.control_callbacks && fixture.queue.on_thread();
        if (online)
            ++fixture.online;
        else
        {
            ++fixture.offline;
            fixture.last_offline = error;
        }
    }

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
        wait_for([&] { return fixture.queue.sync([&] { return fixture.last_offline == error; }); },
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
    invalid.period = static_cast<BlockPeriod>(3);
    expect_error(RetCode::EPARAM, [&] { create_odev(audio, invalid); });
    invalid = config;
    invalid.channels = 0;
    expect_error(RetCode::EPARAM, [&] { create_idev(audio, invalid); });
    expect_error(RetCode::EPARAM, [&] { create_odev(audio, config, static_cast<DevFlags>(16)); });
    expect_error(RetCode::EPARAM, [&] { create_idev(audio, config, DevFlags::RECOVERSOFT | DevFlags::RECOVERHARD); });
    for (const auto recovery : {DevFlags::RECOVERSOFT, DevFlags::RECOVERHARD})
        expect_error(RetCode::EPARAM, [&] { create_idev(audio, config, recovery | DevFlags::HOTPLUG); });
    auto named = config;
    named.name = "default";
    expect_error(RetCode::EPARAM, [&] { create_odev(audio, named, DevFlags::HOTPLUG); });
#if !defined(AEREBORN_HAS_ALSA) && !AEREBORN_OS_WINDOWS
    expect_error(RetCode::IOFAILED, [&] { create_odev(audio, config, DevFlags::RECOVERHARD); });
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
        set_device_callback(audio, count_status, &calls);
        NodeId input;
        try
        {
            input = create_idev(audio, config, DevFlags::HOTPLUG | DevFlags::MEMCPY);
        }
        catch (const Error &error)
        {
            check(error.code() == RetCode::IOFAILED, "An unavailable monitor rejects an empty USB slot");
            auto named = config;
            named.name = "hw:CARD=AERebornNoCard,DEV=0";
            expect_error(RetCode::IOFAILED, [&] { create_odev(audio, named, DevFlags::HOTPLUG); });
            check(audio.dump_json().find("\"device_status\":") == std::string::npos,
                  "Failed USB slot creation leaves no hardware nodes");
            return;
        }
#if !AEREBORN_OS_WINDOWS && (!defined(AEREBORN_HAS_ALSA) || !defined(AEREBORN_HAS_UDEV))
        check(false, "A build without the platform audio backend or monitor cannot create USB slots");
#endif
        const auto output = create_odev(audio, config, DevFlags::HOTPLUG);
        check(input && output, "Create one empty USB slot per direction");
        expect_error(RetCode::BUSY, [&] { create_idev(audio, config, DevFlags::HOTPLUG); });
        expect_error(RetCode::BUSY, [&] { create_odev(audio, config, DevFlags::HOTPLUG); });
        const auto monitor = create_opull(audio, {BandWidth::Full, 1, SampleFormat::F32LE}, 5ms);
        audio.connect(input, output);
        audio.connect(input, monitor);
        audio.start();
        std::array<float, 240> samples;
        samples.fill(1.0f);
        wait_for([&] { return pull(audio, monitor, samples.data(), samples.size()) == samples.size(); },
                 "The downstream monitor keeps receiving frames");
        check(std::all_of(samples.begin(), samples.end(), [](float sample) { return sample == 0.0f; }),
              "The empty capture slot supplies silence");
        audio.stop();
        audio.remove(input);
        check(static_cast<bool>(create_idev(audio, config, DevFlags::HOTPLUG)),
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
    set_device_callback(audio, [](NodeId, const char *name, bool online, RetCode, void *data) {
        if (online)
            *static_cast<std::atomic<bool> *>(data) = std::strcmp(name, "default") == 0;
    }, &default_reported);
    expect_error(RetCode::DEVLOST, [&] { create_idev(audio, config, DevFlags::MEMCPY); });
    const auto input = create_idev(audio, config, DevFlags::RECOVERSOFT | DevFlags::MEMCPY);
    const auto output = create_odev(audio, config, DevFlags::RECOVERHARD | DevFlags::MEMCPY);
    const auto monitor = create_opull(audio, {BandWidth::Full, 1, SampleFormat::F32LE}, 5ms);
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
        const auto output = create_odev(audio, named, DevFlags::MEMCPY);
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
        create_odev(audio, named, DevFlags::MEMCPY);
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
        const auto output = create_odev(audio, named, recovery | DevFlags::MEMCPY);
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
    const auto output = create_odev(audio, defaults, DevFlags::MEMCPY);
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
                                 {"device_usb_slots", device_usb_slots},
                                 {"device_worker_notifications", device_worker_notifications},
                                 {"device_reopen_deadlines", device_reopen_deadlines},
#if defined(AEREBORN_HAS_ALSA)
                                 {"device_offline_recovery", device_offline_recovery},
                                 {"device_callback_registration", device_callback_registration},
                                 {"device_manual_restart", device_manual_restart},
#endif
                                 });
}
