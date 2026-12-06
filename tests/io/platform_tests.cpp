#include "tests/support/io_fixture.h"
#include "tests/support/test_center.h"
#include "audio_plugins.h"
#include "backend/alsa_backend.h"
#include "backend/null_backend.h"
#include "backend/pull_playback.h"
#include "backend/wasapi_backend.h"
#include "core/platform.h"
#include "plugins/matrix.h"
#include "plugins/mixer.h"
#include <cstdlib>

#if AEREBORN_OS_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <initguid.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <propidl.h>
#include <propsys.h>
#include <functiondiscoverykeys_devpkey.h>
#include <wrl/client.h>
#endif

namespace
{
using namespace aereborn;
using namespace aereborn::test;
using namespace std::chrono_literals;
constexpr std::size_t frames = 240;
const PortSpec pcm(rate, 1, SampleFormat::F32LE);

std::string stopped_device_error(AudioCenter &audio, NodeId id)
{
    const auto error = device_status_error(center_snapshot(audio), id, "stopped");
    check(!error.empty(), "The device reports a stopped state and error");
    return error;
}

void exercise_device(bool capture, DevConfig config, DevFlags flags = DevFlags::NONE,
                     BlockPeriod period = BlockPeriod::INR_10MS)
{
    AudioCenter audio(period);
    config.flags = flags;
    const auto device = capture ? create_idev(audio, config) : create_odev(audio, config);
    NodeId monitor;
    PortSpec spec;
    if (capture)
    {
        spec = audio.output_spec(device);
        spec.format = SampleFormat::F32LE;
        monitor = create_opull(audio, spec);
        audio.connect(device, monitor);
    }
    audio.start();
    wait_for([&] {
        const auto json = center_snapshot(audio);
        return json.find("\"device_status\":{\"state\":\"online\"") != std::string::npos &&
               json.find("\"steady\":true") != std::string::npos && json.find("\"drift_ppm\":") != std::string::npos;
    }, "The public endpoint exchanges frames and reports drift");
    if (capture)
    {
        std::vector<float> samples(frames * spec.channels);
        wait_for([&] { return pull(audio, monitor, samples.data(), frames) > 0; }, "Public capture supplies frames");
    }
    audio.stop();
}

class MonitoredDuplex
{
  public:
    explicit MonitoredDuplex(float input_gain)
    {
        const auto gain = engine_.emplace_node<Matrix>(rate, 1, input_gain);
        const auto source = engine_.emplace_node<FloatSource>(rate, 1, signal);
        const auto mix = engine_.emplace_node<Mixer>(rate, 1, 2);
        const auto tap = engine_.emplace_node<Playback>(rate, 1, 5ms);
        connect(engine_, capture_, gain);
        connect(engine_, gain, mix);
        connect(engine_, source, mix, 1);
        connect(engine_, mix, playback_);
        connect(engine_, mix, tap);
        engine_.commit();
        monitor_.bind(*engine_.node<Playback>(tap));
    }

    Capture &capture() { return *engine_.node<Capture>(capture_); }
    Playback &playback() { return *engine_.node<Playback>(playback_); }

    void start()
    {
        monitor_.start();
        clock_.start();
    }

    void verify_block()
    {
        const auto tick = engine_.tick_position();
        clock_.advance();
        check(monitor_.pull(block_.output(0, frames)) == frames, "The monitor delivers the whole block");
        for (std::size_t i = 0; i < frames; ++i)
            check(block_.sample(i) == signal(tick * frames + i, 0), "The monitor preserves the known mix");
    }

    void reset()
    {
        monitor_.stop();
        clock_.stop();
        engine_.reset();
    }

  private:
    static float signal(std::uint64_t frame, std::size_t) { return static_cast<float>(frame % 23) / 64; }

    Engine engine_{period};
    ClockedGraph clock_{engine_};
    const NodeId capture_ = engine_.emplace_node<Capture>(rate, 1, 10ms);
    const NodeId playback_ = engine_.emplace_node<Playback>(rate, 1, 10ms);
    PullSink monitor_{pcm};
    Pcm block_{pcm, frames};
};

#if defined(AEREBORN_HAS_ALSA)
void alsa_duplex(bool prefer_mmap)
{
    MonitoredDuplex graph(0.0f);
    AlsaBackend source("plug:null", prefer_mmap), sink("plug:null", prefer_mmap);
    for (int pass = 0; pass < 2; ++pass)
    {
        source.bind(graph.capture());
        sink.bind(graph.playback());
        source.start();
        sink.start();
        wait_for_capture(source, QueueState::target(source));
        graph.start();
        for (std::size_t tick = 0; tick < 16; ++tick)
            graph.verify_block();
        wait_for([&] { return QueueState::primed(sink); }, "ALSA consumes its playback queue");
        check(QueueState::primed(source) && source.running() && sink.running(), "Both ALSA streams reach steady state");
        source.unbind();
        sink.unbind();
        check(source.last_error() == RetCode::OK && sink.last_error() == RetCode::OK, "Both ALSA streams cancel cleanly");
        graph.reset();
    }
}

void alsa_interleaved() { alsa_duplex(false); }
void alsa_prefer_mmap() { alsa_duplex(true); }

void alsa_public_endpoints()
{
    const DevConfig virtual_pcm{"plug:null"};
    for (const auto period : {BlockPeriod::INR_02MS, BlockPeriod::INR_05MS, BlockPeriod::INR_10MS})
    {
        exercise_device(true, virtual_pcm, DevFlags::RECOVERSOFT | DevFlags::MEMCPY, period);
        exercise_device(false, virtual_pcm, DevFlags::NONE, period);
    }

    AudioCenter audio;
    DevConfig missing{"AERebornNoCard"};
    const auto directions = AlsaBackend::probe_directions(AlsaBackend::normalize_device_name(missing.name));
    check(!directions.capture && !directions.playback, "An absent card exposes neither PCM direction");
    check(stopped_device_error(audio, create_idev(audio, missing)) == "DEVLOST",
          "The absent capture card is created offline by default");
    missing.flags = DevFlags::RECOVERSOFT;
    check(stopped_device_error(audio, create_odev(audio, missing)) == "DEVLOST",
          "The absent playback card is created offline with recovery");
}
#endif

#if AEREBORN_OS_WINDOWS
void wasapi_rebind_after_open_error()
{
    MonitoredDuplex graph(1.0f);
    auto &input = graph.capture();
    auto &output = graph.playback();
    WasapiBackend bad_input("aereborn-missing-capture"), bad_output("aereborn-missing-render");
    NullBackend fallback_in(SampleFormat::S16LE), fallback_out(SampleFormat::S16LE);
    graph.start();
    graph.verify_block();
    expect_error(RetCode::DEVLOST, [&] { bad_input.bind(input); });
    expect_error(RetCode::DEVLOST, [&] { bad_output.bind(output); });
    for (const auto *backend : {&bad_input, &bad_output})
    {
        const auto failure = backend->last_failure();
        check(!backend->bound() && failure.operation && failure.hresult < 0,
              "WASAPI retains the native error and rolls back the binding");
    }
    graph.verify_block();
    fallback_in.bind(input);
    fallback_out.bind(output);
    fallback_in.start();
    fallback_out.start();
    for (int block = 0; block < 2; ++block)
    {
        wait_for_capture(fallback_in, frames);
        graph.verify_block();
    }
    wait_for([&] { return QueueState::queued(fallback_out) == 0; }, "Null consumes the replacement playback branch");
}

void wasapi_device_names()
{
    AudioCenter audio;
    expect_error(RetCode::EPARAM, [&] {
        create_idev(audio, {std::string(1, static_cast<char>(0xff)), BandWidth::Full, 2, DevFlags::RECOVERSOFT});
    });
    for (const auto *name : {"aereborn-missing-render", "{0.0.0.00000000}.{11223344-1234-4567-9876-0123456789AB}"})
        check(stopped_device_error(audio, create_odev(audio, {name})) == "DEVLOST",
              "Missing friendly names and endpoint IDs create offline playback endpoints");
    const auto create_default = [&](const char *name) {
        const auto id = create_odev(audio, {name, BandWidth::Full, 2, DevFlags::RECOVERSOFT});
        const auto error = stopped_device_error(audio, id);
        audio.remove(id);
        return error;
    };
    const auto implicit = create_default("");
    check(create_default("default") == implicit, "Empty and literal default names use the same selection rule");
}

std::wstring selected_device(bool capture)
{
    const auto *name = capture ? L"AEREBORN_WASAPI_CAPTURE_ID" : L"AEREBORN_WASAPI_PLAYBACK_ID";
    const auto size = GetEnvironmentVariableW(name, nullptr, 0);
    if (size == 0)
        return {};
    std::vector<wchar_t> value(size);
    const auto written = GetEnvironmentVariableW(name, value.data(), size);
    check(written && written < size, "The configured WASAPI endpoint ID is readable");
    return {value.data(), written};
}

std::string utf8(const std::wstring &id)
{
    const auto size = WideCharToMultiByte(CP_UTF8, 0, id.c_str(), -1, nullptr, 0, nullptr, nullptr);
    check(size > 1, "The configured WASAPI endpoint ID can be encoded");
    std::string result(static_cast<std::size_t>(size), '\0');
    check(WideCharToMultiByte(CP_UTF8, 0, id.c_str(), -1, &result[0], size, nullptr, nullptr) == size,
          "Convert the configured WASAPI endpoint ID to UTF-8");
    result.pop_back();
    return result;
}

DevConfig device_config(const std::wstring &id, std::wstring &friendly)
{
    using Microsoft::WRL::ComPtr;
    const auto initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    check(SUCCEEDED(initialized) || initialized == RPC_E_CHANGED_MODE, "COM is available for the WASAPI probe");
    const auto cleanup = [&]() noexcept {
        if (SUCCEEDED(initialized))
            CoUninitialize();
    };
    ScopeExit<decltype(cleanup)> com(cleanup);
    ComPtr<IMMDeviceEnumerator> devices;
    check(SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                     IID_PPV_ARGS(devices.GetAddressOf()))),
          "WASAPI enumerates endpoints");
    ComPtr<IMMDevice> device;
    check(SUCCEEDED(devices->GetDevice(id.c_str(), device.GetAddressOf())), "The configured endpoint exists");
    ComPtr<IPropertyStore> properties;
    check(SUCCEEDED(device->OpenPropertyStore(STGM_READ, properties.GetAddressOf())), "The endpoint exposes properties");
    PROPVARIANT name{};
    const auto clear_name = [&]() noexcept { PropVariantClear(&name); };
    ScopeExit<decltype(clear_name)> property(clear_name);
    check(SUCCEEDED(properties->GetValue(PKEY_Device_FriendlyName, &name)) && name.vt == VT_LPWSTR && name.pwszVal,
          "The endpoint exposes a friendly name");
    friendly = name.pwszVal;
    ComPtr<IAudioClient> client;
    check(SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                     reinterpret_cast<void **>(client.GetAddressOf()))),
          "The configured endpoint provides an audio client");
    WAVEFORMATEX *raw = nullptr;
    check(SUCCEEDED(client->GetMixFormat(&raw)), "WASAPI returns the endpoint mix format");
    const std::unique_ptr<WAVEFORMATEX, decltype(&CoTaskMemFree)> format(raw, CoTaskMemFree);
    const auto logical_rate = format->nSamplesPerSec == 48000 ? BandWidth::Wide : BandWidth::Full;
    return {utf8(id), logical_rate, format->nChannels};
}

void wasapi_device(bool input, const std::wstring &id)
{
    std::wstring friendly;
    auto config = device_config(id, friendly);
    const auto endpoint_id = WasapiBackend::resolve_device_id(config.name, input);
    check(!endpoint_id.empty(), "Resolve the configured endpoint ID without opening a stream");
    for (const auto period : {BlockPeriod::INR_02MS, BlockPeriod::INR_05MS, BlockPeriod::INR_10MS})
        exercise_device(input, config, DevFlags::MEMCPY, period);
    AudioCenter audio;
    expect_error(RetCode::EPARAM, [&] { input ? create_odev(audio, config) : create_idev(audio, config); });
    if (friendly.empty())
        return;
    const auto create_named = [&] {
        config.name = utf8(friendly);
        return input ? create_idev(audio, config) : create_odev(audio, config);
    };
    NodeId named;
    try
    {
        named = create_named();
    }
    catch (const Error &error)
    {
        check(error.code() == RetCode::EPARAM, "A friendly name resolves or reports ambiguity");
    }
    if (named)
    {
        check(WasapiBackend::resolve_device_id(config.name, input) == endpoint_id &&
                  center_snapshot(audio).find("\"device\":\"" + endpoint_id + '"') != std::string::npos,
              "The name lookup and the bound endpoint report the same ID");
        audio.remove(named);
    }
    if (friendly.size() > 1 && friendly.back() <= 0x7f)
    {
        friendly.pop_back();
        // A shorter name may match a different endpoint exactly, with a different channel count.
        try
        {
            const auto result = stopped_device_error(audio, create_named());
            check(result == "OK" || result == "INVFMT", "A friendly-name substring reaches device selection");
        }
        catch (const Error &error)
        {
            check(error.code() == RetCode::EPARAM, "A friendly-name substring can be ambiguous");
        }
    }
}
#endif
} // namespace

int main(int argc, char **argv)
{
#if AEREBORN_OS_WINDOWS
    if (argc > 1)
    {
        const std::string name(argv[1]);
        if (name == "wasapi_capture" || name == "wasapi_playback")
        {
            const bool capture = name == "wasapi_capture";
            try
            {
                const auto device = selected_device(capture);
                if (device.empty())
                {
                    std::cout << "SKIP: configure the WASAPI " << (capture ? "capture" : "playback") << " endpoint ID\n";
                    return 77;
                }
                wasapi_device(capture, device);
                return 0;
            }
            catch (const std::exception &error)
            {
                std::cerr << "FAIL: " << name << ": " << error.what() << '\n';
                return 1;
            }
        }
    }
    return run_tests(argc, argv, {{"wasapi_rebind_after_open_error", wasapi_rebind_after_open_error},
                                  {"wasapi_device_names", wasapi_device_names}});
#elif defined(AEREBORN_HAS_ALSA)
    if (argc > 1 && (std::strcmp(argv[1], "alsa_capture") == 0 || std::strcmp(argv[1], "alsa_playback") == 0))
    {
        const bool capture = std::strcmp(argv[1], "alsa_capture") == 0;
        const auto *name = std::getenv(capture ? "AEREBORN_ALSA_CAPTURE_PCM" : "AEREBORN_ALSA_PLAYBACK_PCM");
        if (!name || !*name)
            return 77;
        try
        {
            DevConfig config{name};
            const auto *channels = std::getenv(capture ? "AEREBORN_ALSA_CAPTURE_CHANNELS" : "AEREBORN_ALSA_PLAYBACK_CHANNELS");
            if (channels && *channels)
            {
                std::size_t parsed = 0;
                const auto count = std::stoul(channels, &parsed);
                check(channels[parsed] == '\0' && count > 0 && count <= 1024, "Set a valid ALSA channel count");
                config.channels = count;
            }
            exercise_device(capture, config, DevFlags::MEMCPY);
            return 0;
        }
        catch (const std::exception &error)
        {
            std::cerr << "FAIL: " << argv[1] << ": " << error.what() << '\n';
            return 1;
        }
    }
    return run_tests(argc, argv, {{"alsa_interleaved", alsa_interleaved}, {"alsa_prefer_mmap", alsa_prefer_mmap},
                                  {"alsa_public_endpoints", alsa_public_endpoints}});
#endif
}
