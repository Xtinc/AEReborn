#include "tests/support/test_center.h"
#include "core/sinc_resampler.h"
#include "diag/graph_diagnostics.h"
#include "tests/support/io_fixture.h"
#include <array>
#include <fstream>
#include <future>
#include <limits>
#if defined(__linux__)
#include <dirent.h>
#include <sys/stat.h>
#endif

namespace
{
using namespace aereborn;
using namespace aereborn::test;
using namespace std::chrono_literals;

constexpr auto idle_voice = "{\"phase\":\"idle\",\"file\":null,\"high\":false,\"gain\":null}";

void write_level(const std::string &path, std::size_t frames, float level, std::size_t channels = 1)
{
    Pcm wave({BandWidth::Full, channels, SampleFormat::F32LE}, frames);
    for (std::size_t frame = 0; frame < frames; ++frame)
        for (std::size_t ch = 0; ch < channels; ++ch)
            wave.set(frame, ch, level);
    write_wave(path, wave);
}

// Independent little-endian fixtures also cover on-disk formats that WavFile can only read.
void write_fixture(const std::string &path, std::uint32_t rate, unsigned bits, unsigned tag,
                   std::uint64_t sample, std::size_t frames)
{
    std::vector<std::uint8_t> bytes;
    const auto text = [&](const char *value) { bytes.insert(bytes.end(), value, value + 4); };
    const auto number = [&](std::uint64_t value, unsigned width) {
        for (unsigned i = 0; i < width; ++i)
            bytes.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
    };
    const auto width = bits / 8;
    const auto payload = frames * width;
    text("RIFF");
    number(36 + payload + (payload % 2), 4);
    text("WAVE");
    text("fmt ");
    number(16, 4);
    number(tag, 2);
    number(1, 2);
    number(rate, 4);
    number(rate * width, 4);
    number(width, 2);
    number(bits, 2);
    text("data");
    number(payload, 4);
    for (std::size_t frame = 0; frame < frames; ++frame)
        number(sample, width);
    if (payload % 2)
        bytes.push_back(0);
    std::ofstream file(path, std::ios::binary);
    file.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    file.close();
    check(static_cast<bool>(file), "Write the raw WAV fixture");
}

class PullAudio
{
  public:
    PullAudio(TestCenter &audio, std::size_t block, std::size_t channels = 1, BandWidth bandwidth = BandWidth::Full)
        : audio_(audio), block_(block), pcm_({bandwidth, channels, SampleFormat::F32LE}, 4 * block),
          sink_(create_opull(audio, pcm_.spec))
    {
    }

    NodeId sink() const { return sink_; }
    void drain() { while (io::pull(*audio_.graph, sink_, pcm_.bytes.data(), pcm_.frames)) {} }

    // Pull continuously and return the samples starting at the first frame selected by the predicate.
    template <class Match> std::vector<float> collect(Match match, std::size_t count)
    {
        std::vector<float> samples;
        wait_for([&] {
            const auto frames = io::pull(*audio_.graph, sink_, pcm_.bytes.data(), pcm_.frames);
            for (std::size_t frame = 0; frame < frames; ++frame)
            {
                const auto sample = pcm_.sample(frame);
                for (std::size_t ch = 1; ch < pcm_.spec.channels; ++ch)
                    check(sample == pcm_.sample(frame, ch), "The mono routes reach both stereo channels equally");
                if (!samples.empty() || match(sample))
                    samples.push_back(sample);
            }
            return samples.size() >= count;
        }, "Observe the expected audio at the pull sink");
        return samples;
    }

    void expect_clip(const std::vector<float> &expected)
    {
        const auto signal = [](float sample) { return std::abs(sample) > 1e-7f; };
        const auto first = std::find_if(expected.begin(), expected.end(), signal);
        check(first != expected.end(), "Expected clip has a signal");
        const auto frames = static_cast<std::size_t>(expected.end() - first);
        const auto actual = collect(signal, frames + block_);
        for (std::size_t frame = 0; frame < frames; ++frame)
            check(std::abs(actual[frame] - first[frame]) < 1e-6f, "Every clip sample follows the expected timeline");
        check(std::all_of(actual.begin() + frames, actual.end(), [](float sample) { return sample == 0.0f; }),
              "Only silence follows the final clip frame");
    }

  private:
    TestCenter &audio_;
    const std::size_t block_;
    Pcm pcm_;
    const NodeId sink_;
};

std::uint64_t engine_counter(const std::string &json, const char *name)
{
    const auto key = std::string("\"") + name + "\":";
    const auto at = json.find(key);
    check(at != std::string::npos, "The engine counter appears in diagnostics");
    return std::stoull(json.substr(at + key.size()));
}

void player_validation_and_lifecycle()
{
    TempWave files("player-lifecycle");
    const auto stereo = files.path("-stereo.wav");
    write_level(stereo, 480, 0.25f, 2);
    constexpr std::size_t voice_count = 8;
    std::array<std::string, voice_count + 1> mono;
    for (std::size_t i = 0; i < mono.size(); ++i)
    {
        mono[i] = files.path(("-" + std::to_string(i) + ".wav").c_str());
        write_level(mono[i], 480, 0.125f);
    }
    const auto path = "./" + mono.front();
    TestCenter audio("", 0);
    check_status(play(audio, {}, path), RetCode::ENODE);
    check_status(stop_play(audio, {}), RetCode::ENODE);
    expect_error(RetCode::EPARAM, [&] { create_player(audio, BandWidth::Unknown); });
    expect_error(RetCode::EPARAM, [&] { create_player(audio, BandWidth::Full, 0); });

    const auto player = create_player(audio, BandWidth::Full, 1);
    std::string idle_voices = idle_voice;
    for (std::size_t i = 1; i < voice_count; ++i)
        idle_voices += std::string(",") + idle_voice;
    idle_voices += "]}";
    check(center_snapshot(audio).find("\"player_status\":{\"online\":false,\"voices\":[" + idle_voices)
              != std::string::npos,
          "A new player reports every configured voice as idle");
    PullAudio capture(audio, 480);
    audio.connect(player, capture.sink());
    check(audio.output_spec(player[0]) == PortSpec(BandWidth::Full, 1, SampleFormat::F32P) &&
              audio.output_spec(player[0]) == audio.output_spec(player[1]), "Both outputs have the requested F32P spec");
    check_status(play(audio, player, path), RetCode::ESTATE);
    audio.start();
    check_status(play(audio, player, ""), RetCode::EPARAM);
    check_status(play(audio, player, std::string("a\0b", 3)), RetCode::EPARAM);
    check_status(play(audio, player, path, 0, false, std::numeric_limits<float>::infinity()), RetCode::EPARAM);
    check_status(play(audio, player, path, 0, false, std::numeric_limits<float>::quiet_NaN()), RetCode::EPARAM);
    check_status(play(audio, player, path, 0, false, -0.25f), RetCode::EPARAM);
    check_status(play(audio, player, stereo), RetCode::INVFMT);
    const auto unsupported = files.path("-unsupported-rate.wav");
    for (const auto rate : {88200u, 96000u})
    {
        expect_error(RetCode::EPARAM, [&] { create_player(audio, static_cast<BandWidth>(rate)); });
        write_fixture(unsupported, rate, 16, 1, 0x1000, 480);
        check_status(play(audio, player, unsupported), RetCode::INVFMT);
    }

    const auto generation = engine_counter(center_snapshot(audio), "plan");
    audio.disconnect(capture.sink());
    check_status(play(audio, player, path, -1));
    capture.collect([](float sample) { return sample == 0.125f; }, 2 * 480);
    check_status(play(audio, player, path + ".missing"), RetCode::IOFAILED);
    capture.collect([](float sample) { return sample == 0.125f; }, 2 * 480);
    check_status(play(audio, player, path), RetCode::BUSY);
    check_status(play(audio, player, mono[1], -1, true, 0.25f)); // Port 1 is unconnected on this player.
    for (std::size_t i = 2; i < mono.size() - 1; ++i)
        check_status(play(audio, player, mono[i], -1, true)); // Port 1 is unconnected on this player.
    check_status(play(audio, player, mono.back()), RetCode::BUSY);
    wait_for([&] {
        const auto json = center_snapshot(audio);
        return json.find("\"type\":\"Player\"") != std::string::npos &&
               json.find("\"player\":{\"capacity\":1920,\"slots\":[") != std::string::npos &&
               json.find("{\"online\":true,\"high\":true,\"frames\":") != std::string::npos;
    }, "Diagnostics show normal and high player slots and their queue sizes");
    const auto snapshot = center_snapshot(audio);
    check(snapshot.find("\"dirty\":true") != std::string::npos && engine_counter(snapshot, "plan") == generation,
          "Playing preserves the current plan and the pending disconnect");
    const auto backends = snapshot.substr(snapshot.find("\"backends\":"));
    const auto has_backend = [&](NodeId id) {
        return backends.find("\"node\":" + std::to_string(id.node()) + ",\"state\":") != std::string::npos;
    };
    check(has_backend(capture.sink()) && !has_backend(player),
          "Only actual backends appear in the backend section");

    const auto normal = "{\"phase\":\"playing\",\"file\":\"" + mono.front() + "\",\"high\":false,\"gain\":";
    const auto priority = "{\"phase\":\"playing\",\"file\":\"" + mono[1] + "\",\"high\":true,\"gain\":0.25}";
    wait_for([&] {
        return center_snapshot(audio).find("\"player_status\":{\"online\":true,\"voices\":[" +
                                     normal + "1}," + priority) != std::string::npos;
    }, "The first two voices report file names, priority and gain in slot order");
    check_status(stop_play(audio, player, path));
    check(center_snapshot(audio).find(std::string("\"voices\":[") + idle_voice + ',' + priority) != std::string::npos,
          "Stopping an individual voice clears its diagnostics in place");
    check_status(stop_play(audio, player, path));
    check_status(stop_play(audio, player));
    check_status(play(audio, player, mono[1], -1, true));
    check_status(play(audio, player, path, -1));
    check_status(stop_play(audio, player, path));
    check_status(play(audio, player, path, -1, true));
    check_status(stop_play(audio, player));
    check_status(stop_play(audio, player));
    const auto stopped = center_snapshot(audio);
    check(stopped.find("\"player_status\":{\"online\":true,\"voices\":[" + idle_voices)
              != std::string::npos && engine_counter(stopped, "plan") == generation,
          "Stopping all voices clears their diagnostics and preserves the plan");

    audio.commit();
    check_status(play(audio, player, path), RetCode::ESTATE);
    audio.connect(player, capture.sink());
    audio.commit();
    check_status(play(audio, player, path, -1));
    audio.set_paused(player, true);
    audio.commit();
    check(center_snapshot(audio).find("\"player_status\":{\"online\":false,\"voices\":[" + idle_voices)
              != std::string::npos,
          "Committing a pause takes the binding offline and clears its voices");
    check_status(play(audio, player, path), RetCode::ESTATE);
    audio.set_paused(player, false);
    audio.commit();
    check_status(play(audio, player, path, -1));
    audio.stop();
    check_status(play(audio, player, path), RetCode::ESTATE);
    audio.start();

    std::promise<void> playing;
    auto started = playing.get_future();
    auto caller = std::async(std::launch::async, [&] {
        check_status(play(audio, player, path, -1));
        playing.set_value();
        for (int pass = 0; pass < 20; ++pass)
        {
            auto status = stop_play(audio, player, path);
            if (status)
                status = play(audio, player, path, -1);
            if (status == RetCode::ENODE)
                return;
            check_status(status);
        }
    });
    check(started.wait_for(3s) == std::future_status::ready, "The concurrent caller starts playback before removal");
    audio.remove(player);
    caller.get();
    check_status(play(audio, player, path), RetCode::ENODE);
    check_status(stop_play(audio, player), RetCode::ENODE);
    const auto replacement = create_player(audio, BandWidth::Full, 1);
    check(replacement != player, "The replacement has a new graph handle");
    audio.connect(replacement[1], capture.sink());
    check_status(play(audio, replacement, path), RetCode::ESTATE);
    audio.commit();
    check_status(play(audio, replacement, path, -1, true, 0.5f));
    capture.collect([](float sample) { return sample == 0.0625f; }, 2 * 480);
    // The replacement's voice is active when the center leaves scope.
}

std::vector<float> resampled_level(BandWidth source, std::size_t frames, BandWidth dest = BandWidth::Full)
{
    SincResampler resampler;
    resampler.prepare(1, source, dest);
    std::vector<float> input(frames + resampler.tail_frames(), 0.0f);
    std::fill_n(input.begin(), frames, 0.25f);
    std::vector<float> output(SincResampler::max_output_frames(source, dest, input.size()));
    const auto result = resampler.process({input.data(), 1, input.size(), input.size()},
                                          {output.data(), 1, output.size(), output.size()});
    check(result.consumed == input.size(), "Reference resampling consumes the clip and the filter tail");
    output.resize(result.produced);
    return output;
}

void player_instances()
{
    TempWave files("player-instances");
    const auto path = files.path("-mono.wav");
    const auto native = files.path("-mono-16k.wav");
    const auto multichannel = files.path("-stereo.wav");
    constexpr std::size_t frames = 480;
    write_level(path, frames, 0.25f);
    write_fixture(native, 16000, 16, 1, 0x2000, 160);
    write_level(multichannel, frames, 0.25f, 2);

    TestCenter audio("", 0);
    const auto mono = create_player(audio, BandWidth::Full, 1);
    const auto stereo = create_player(audio, BandWidth::Wide);
    PullAudio mono_out(audio, frames);
    PullAudio stereo_out(audio, 160, 2, BandWidth::Wide);
    audio.connect(mono, mono_out.sink());
    audio.connect(stereo[1], stereo_out.sink());
    audio.start();

    check_status(play(audio, stereo[1], path), RetCode::EPORT);
    check_status(stop_play(audio, mono_out.sink()), RetCode::ETYPE);
    check_status(play(audio, stereo, native, 0, true));
    stereo_out.expect_clip(std::vector<float>(160, 0.25f));
    check_status(play(audio, stereo, path, 0, true));
    stereo_out.expect_clip(resampled_level(BandWidth::Full, frames, BandWidth::Wide));
    check_status(play(audio, stereo, multichannel, 0, true));
    stereo_out.expect_clip(resampled_level(BandWidth::Full, frames, BandWidth::Wide));
    check_status(play(audio, mono, path, -1, false, 0.5f));
    check_status(play(audio, stereo, path, -1, true));
    mono_out.collect([](float sample) { return sample == 0.125f; }, frames);
    stereo_out.collect([](float sample) { return std::abs(sample - 0.25f) < 1e-6f; }, 320);

    check_status(stop_play(audio, mono));
    mono_out.drain();
    const auto silence = mono_out.collect([](float sample) { return sample == 0.0f; }, frames);
    check(std::all_of(silence.begin(), silence.end(), [](float sample) { return sample == 0.0f; }),
          "Stopping one player leaves its output silent");
    audio.remove(mono);
    audio.commit();
    stereo_out.drain();
    const auto playing = stereo_out.collect([](float sample) { return std::abs(sample - 0.25f) < 1e-6f; }, 320);
    check(std::all_of(playing.begin(), playing.end(), [](float sample) { return std::abs(sample - 0.25f) < 1e-6f; }),
          "Removing a player leaves the other reader and both of its channels running");
}

void player_formats_and_repeat()
{
    TempWave files("player-formats");
    TestCenter audio("", 0);
    const auto player = create_player(audio, BandWidth::Full, 1);
    PullAudio capture(audio, 480);
    audio.connect(player, capture.sink());
    audio.start();
    struct Format { unsigned bits, tag; std::uint64_t word; };
    const Format formats[]{{8, 1, 160}, {16, 1, 0x2000}, {24, 1, 0x200000}, {32, 1, 0x20000000},
                           {32, 3, 0x3e800000}, {64, 3, 0x3fd0000000000000}};
    constexpr std::size_t frames = 511;
    for (std::size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); ++i)
    {
        const auto path = files.path(("-" + std::to_string(i) + ".wav").c_str());
        const auto &format = formats[i];
        write_fixture(path, 48000, format.bits, format.tag, format.word, frames);
        const int repeat = i % 2 ? 2 : 0;
        check_status(play(audio, player, path, repeat));
        capture.expect_clip(std::vector<float>(frames * (repeat + 1), 0.25f));
    }

    const auto empty = files.path("-empty.wav");
    write_fixture(empty, 48000, 16, 1, 0, 0);
    check_status(play(audio, player, empty, -1));
    check_status(play(audio, player, empty, -1));
    const auto narrow = files.path("-16k.wav");
    const auto cd = files.path("-44k.wav");
    write_fixture(narrow, 16000, 16, 1, 0x2000, frames);
    write_fixture(cd, 44100, 24, 1, 0x200000, frames);
    check_status(play(audio, player, narrow, 2));
    capture.expect_clip(resampled_level(BandWidth::Wide, 3 * frames));
    check_status(play(audio, player, cd, 2));
    capture.expect_clip(resampled_level(BandWidth::CDQuality, 3 * frames));
    check_status(play(audio, player, narrow, -1));
    const auto loop = capture.collect([](float sample) { return sample > 0.2f; }, 2400);
    check(std::all_of(loop.begin(), loop.end(), [](float sample) { return sample > 0.2f; }),
          "Infinite repetition keeps a continuous signal past the end of the first pass");
    check_status(stop_play(audio, player));
    audio.stop();

    // A long render block requires several small slices before playback opens the slot.
    for (auto tick : {BlockPeriod::INR_05MS, BlockPeriod::INR_10MS, BlockPeriod::INR_20MS})
    {
        TestCenter timed("", 0, tick);
        const auto source = create_player(timed, BandWidth::Full, 1);
        if (tick == BlockPeriod::INR_05MS)
            check(center_snapshot(timed).find("\"player\":{\"capacity\":1440,") != std::string::npos,
                  "The 5 ms graph can buffer the player's 10 ms disk batches");
        PullAudio samples(timed, 48 * static_cast<std::size_t>(tick));
        timed.connect(source, samples.sink());
        timed.start();
        check_status(play(timed, source, cd, 5));
        samples.expect_clip(resampled_level(BandWidth::CDQuality, 6 * frames));
    }

    const auto wide = files.path("-48k.wav");
    write_level(wide, frames, 0.25f);
    TestCenter downsample("", 0, BlockPeriod::INR_05MS);
    const auto source = create_player(downsample, BandWidth::Narrow, 1);
    PullAudio samples(downsample, 40, 1, BandWidth::Narrow);
    downsample.connect(source, samples.sink());
    downsample.start();
    check_status(play(downsample, source, wide, 2));
    samples.expect_clip(resampled_level(BandWidth::Full, 3 * frames, BandWidth::Narrow));
}

void player_priority_and_gain()
{
    TempWave files("player-priority");
    const auto bgm = files.path("-bgm.wav"), mic = files.path("-mic.wav");
    const auto message = files.path("-message.wav"), alarm = files.path("-alarm.wav");
    constexpr std::size_t block = 480;
    write_level(bgm, block, 0.25f, 2);
    write_level(mic, block, 0.5f, 2);
    write_level(message, block, 0.125f, 2);
    write_level(alarm, 2 * block, 0.0625f, 2);

    TestCenter audio("", 0);
    const auto player = create_player(audio);
    const auto mix = create_mixer(audio, BandWidth::Full, 2, 2);
    PullAudio capture(audio, block, 2);
    audio.connect(player[0], mix[0]);
    audio.connect(player[1], mix[1]);
    audio.connect(mix, capture.sink());
    check_status(set_high_priority(audio, mix[1], true));
    audio.start();
    check_status(play(audio, player, bgm, -1, false, 1.0f));
    check_status(play(audio, player, message, -1));
    capture.collect([](float sample) { return sample == 0.375f; }, block);

    check_status(play(audio, player, mic, -1, true));
    const auto mic_fade = capture.collect([](float sample) { return sample > 0.5f; }, 2 * block);
    for (std::size_t i = 0; i < block; ++i)
        check(std::abs(mic_fade[i] - (0.5f + 0.375f * (block - 1 - i) / block)) < 1e-6f &&
                  mic_fade[block + i] == 0.5f, "Mic fades both normal voices out over one block");

    check_status(play(audio, player, alarm, 0, true));
    const auto both_high = capture.collect([](float sample) { return sample == 0.5625f; }, 3 * block);
    for (std::size_t i = 0; i < 2 * block; ++i)
        check(both_high[i] == 0.5625f, "Both high-priority voices sum while normal voices remain suppressed");
    check(both_high[2 * block] == 0.5f, "Mic keeps the normal voices suppressed after the alarm ends");
    check_status(stop_play(audio, player, mic));
    const auto mic_release = capture.collect([](float sample) { return sample < 0.5f; }, 2 * block);
    for (std::size_t i = 0; i < block; ++i)
        check(std::abs(mic_release[i] - 0.375f * (i + 1) / block) < 1e-6f &&
                  mic_release[block + i] == 0.375f, "Stopping the last high-priority input restores normal gain");

    check_status(play(audio, player, alarm, 0, true));
    const auto alarm_fade = capture.collect([](float sample) { return sample > 0.375f; }, 4 * block);
    for (std::size_t i = 0; i < block; ++i)
        check(std::abs(alarm_fade[i] - (0.0625f + 0.375f * (block - 1 - i) / block)) < 1e-6f &&
                  alarm_fade[block + i] == 0.0625f &&
                  std::abs(alarm_fade[2 * block + i] - 0.375f * (i + 1) / block) < 1e-6f &&
                  alarm_fade[3 * block + i] == 0.375f, "Alarm alone suppresses and then restores the normal voices");

    check_status(stop_play(audio, player, message));
    capture.collect([](float sample) { return sample == 0.25f; }, block);
    check_status(play(audio, player, message, -1, false, 0.5f));
    capture.collect([](float sample) { return sample == 0.3125f; }, block);
    check_status(stop_play(audio, player, message));
    check_status(play(audio, player, message, -1, false, 0.0f));
    capture.collect([](float sample) { return sample == 0.25f; }, block);
}

#if defined(__linux__)
bool file_is_open(const std::string &path)
{
    struct stat expected{};
    check(stat(path.c_str(), &expected) == 0, "Read the playback fixture identity");
    const std::unique_ptr<DIR, int (*)(DIR *)> directory(opendir("/proc/self/fd"), closedir);
    check(static_cast<bool>(directory), "Inspect this process's open file descriptors");
    while (const auto *entry = readdir(directory.get()))
    {
        struct stat actual{};
        if (fstatat(dirfd(directory.get()), entry->d_name, &actual, 0) == 0 &&
            actual.st_dev == expected.st_dev && actual.st_ino == expected.st_ino)
            return true;
    }
    return false;
}
#endif

void player_recycles_files()
{
    TempWave files("player-recycle");
    const auto path = files.path();
    constexpr std::size_t frames = 199;
    write_level(path, frames, 0.25f);
    TestCenter audio("", 0, BlockPeriod::INR_05MS);
    const auto player = create_player(audio, BandWidth::Full, 1);
    PullAudio capture(audio, 240);
    audio.connect(player, capture.sink());
    audio.start();
    check_status(play(audio, player, path, -1));
#if defined(__linux__)
    check(file_is_open(path), "A looping voice retains its file");
#endif
    check_status(stop_play(audio, player));
#if defined(__linux__)
    check(!file_is_open(path), "Explicit stop releases the reader immediately");
#endif
    capture.drain();
    // Observe two silence blocks before the finite-playback checks.
    capture.collect([](float sample) { return sample == 0.0f; }, 480);
    const std::vector<float> expected(frames, 0.25f);
    const auto renamed = files.path("-renamed.wav");
    for (int pass = 0; pass < 32; ++pass)
    {
        check_status(play(audio, player, path));
        capture.expect_clip(expected);
#if defined(__linux__)
        check(!file_is_open(path), "EOF returns the descriptor without waiting for another control call");
#endif
        if (pass == 0)
            wait_for([&] {
                const auto json = center_snapshot(audio);
                return json.find(std::string("\"player_status\":{\"online\":true,\"voices\":[") +
                                 idle_voice + ",") != std::string::npos;
            }, "Natural completion closes the slot before any replay or stop");
        check(std::rename(path.c_str(), renamed.c_str()) == 0 && std::rename(renamed.c_str(), path.c_str()) == 0,
              "An already played file can be renamed immediately");
    }
#if defined(__linux__)
    write_level(renamed, 48000 * 3, 0.25f);
    check_status(play(audio, player, renamed));
    std::ofstream(renamed, std::ios::trunc).close();
    wait_for([&] { return audio.journal.summary().errors != 0; }, "Truncation interrupts background playback");
    check_status(stop_play(audio, player));
    const auto log = journal_json(audio.journal);
    check(audio.journal.summary().errors == 1 &&
          log.find("\"module\":\"player\",\"node\":" + std::to_string(player.node())) != std::string::npos &&
          log.find("read failed: ") != std::string::npos, "Report one read failure for the affected player");
#endif
}

} // namespace

int main(int argc, char **argv)
{
    return aereborn::test::run_tests(argc, argv,
                                    {{"player_validation_and_lifecycle", player_validation_and_lifecycle},
                                     {"player_instances", player_instances},
                                     {"player_formats_and_repeat", player_formats_and_repeat},
                                     {"player_priority_and_gain", player_priority_and_gain},
                                     {"player_recycles_files", player_recycles_files}});
}
