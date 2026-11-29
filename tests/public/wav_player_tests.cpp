#include "audio_plugins.h"
#include "core/sinc_resampler.h"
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
    PullAudio(AudioCenter &audio, std::size_t block, std::size_t channels = 1, BandWidth bandwidth = BandWidth::Full)
        : audio_(audio), block_(block), pcm_({bandwidth, channels, SampleFormat::F32LE}, 4 * block),
          sink_(create_opull(audio, pcm_.spec, 40ms))
    {
    }

    NodeId sink() const { return sink_; }
    void drain() { while (pull(audio_, sink_, pcm_.bytes.data(), pcm_.frames)) {} }

    // Pull continuously and return the samples starting at the first frame selected by the predicate.
    template <class Match> std::vector<float> collect(Match match, std::size_t count)
    {
        std::vector<float> samples;
        wait_for([&] {
            const auto frames = pull(audio_, sink_, pcm_.bytes.data(), pcm_.frames);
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
    AudioCenter &audio_;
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
    std::array<std::string, 7> mono;
    for (std::size_t i = 0; i < mono.size(); ++i)
    {
        mono[i] = files.path(("-" + std::to_string(i) + ".wav").c_str());
        write_level(mono[i], 480, 0.125f);
    }
    const auto &path = mono.front();
    AudioCenter audio;
    expect_error(RetCode::EPARAM, [&] { create_player(audio, BandWidth::Unknown); });
    expect_error(RetCode::EPARAM, [&] { create_player(audio, BandWidth::Full, 0); });
    expect_error(RetCode::EPARAM, [&] { create_player(audio, BandWidth::Full, 1, 0); });
    expect_error(RetCode::EPARAM, [&] { create_player(audio, BandWidth::Full, 1, 1, 1us); });
    expect_error(RetCode::TOOLARGE, [&] { create_player(audio, BandWidth::Full, 1, 65); });
    expect_error(RetCode::TOOLARGE, [&] {
        create_player(audio, BandWidth::Full, 1, 1, std::chrono::microseconds::max());
    });

    const auto player = create_player(audio, BandWidth::Full, 1);
    const auto other = create_player(audio, BandWidth::Full, 1, 1);
    const auto mix = create_mixer(audio, BandWidth::Full, 1, 2);
    PullAudio capture(audio, 480);
    audio.connect(player[0], mix[0]);
    audio.connect(other[1], mix[1]);
    audio.connect(mix, capture.sink());
    check(audio.output_spec(player[0]) == PortSpec(BandWidth::Full, 1, SampleFormat::F32P) &&
              audio.output_spec(player[0]) == audio.output_spec(player[1]), "Both outputs have the requested F32P spec");
    expect_error(RetCode::ESTATE, [&] { play(audio, player, path); });
    expect_error(RetCode::EPORT, [&] { play(audio, player[1], path); });
    expect_error(RetCode::ETYPE, [&] { stop_play(audio, mix); });
    expect_error(RetCode::ENODE, [&] { play(audio, {}, path); });
    audio.start();
    expect_error(RetCode::EPARAM, [&] { play(audio, player, ""); });
    expect_error(RetCode::EPARAM, [&] { play(audio, player, std::string("a\0b", 3)); });
    expect_error(RetCode::EPARAM, [&] { play(audio, player, path, 0, false, std::numeric_limits<float>::infinity()); });
    expect_error(RetCode::EPARAM, [&] { set_player_gain(audio, std::numeric_limits<float>::quiet_NaN()); });
    expect_error(RetCode::EPARAM, [&] { set_player_gain(audio, -0.25f); });
    expect_error(RetCode::INVFMT, [&] { play(audio, player, stereo); });
    expect_error(RetCode::IOFAILED, [&] { play(audio, player, path + ".missing"); });

    const auto generation = engine_counter(audio.dump_json(), "plan");
    audio.disconnect(mix[0]);
    play(audio, player, path, -1);
    capture.collect([](float sample) { return sample == 0.125f; }, 2 * 480);
    expect_error(RetCode::BUSY, [&] { play(audio, player, path); });
    for (std::size_t i = 1; i < mono.size() - 1; ++i)
        play(audio, player, mono[i], -1, true); // Port 1 is unconnected on this player.
    expect_error(RetCode::BUSY, [&] { play(audio, player, mono.back()); });
    play(audio, other, path, -1, true);
    wait_for([&] {
        const auto json = audio.dump_json();
        return json.find("\"type\":\"Player\"") != std::string::npos &&
               json.find("\"player\":{\"capacity\":3840,\"slots\":[") != std::string::npos &&
               json.find("{\"online\":true,\"high\":true,\"frames\":") != std::string::npos;
    }, "Diagnostics show normal and high player slots and their queue sizes");
    const auto snapshot = audio.dump_json();
    check(snapshot.find("\"dirty\":true") != std::string::npos && engine_counter(snapshot, "plan") == generation,
          "Playing preserves the current plan and the pending disconnect");
    const auto backends = snapshot.substr(snapshot.find("\"backends\":"));
    check(backends.find("\"node\":" + std::to_string(capture.sink().node()) + ',') != std::string::npos &&
              backends.find("\"node\":" + std::to_string(player.node()) + ',') == std::string::npos &&
              backends.find("\"node\":" + std::to_string(other.node()) + ',') == std::string::npos,
          "Only actual backends appear in the backend section");

    stop_play(audio, path);
    stop_play(audio, path);
    stop_play(audio, player);
    play(audio, player, mono[1], -1, true);
    play(audio, player, path, -1);
    stop_play(audio, player, path);
    play(audio, other, path, -1, true);
    stop_play(audio, other, path);
    stop_play(audio, other, path);
    play(audio, other, path, -1, true);
    stop_play(audio, other);
    stop_play(audio, other);
    set_player_gain(audio, 0.5f);
    check(engine_counter(audio.dump_json(), "plan") == generation, "Stopping and adjusting gain do not commit the graph");

    audio.commit();
    expect_error(RetCode::ESTATE, [&] { play(audio, player, path); });
    audio.connect(player, mix[0]);
    audio.commit();
    play(audio, player, path, -1);
    audio.set_paused(player, true);
    audio.commit();
    expect_error(RetCode::ESTATE, [&] { play(audio, player, path); });
    audio.set_paused(player, false);
    audio.commit();
    play(audio, player, path, -1);
    audio.stop();
    expect_error(RetCode::ESTATE, [&] { play(audio, player, path); });
    audio.start();

    play(audio, other, path, -1, true);
    std::promise<void> playing;
    auto started = playing.get_future();
    auto caller = std::async(std::launch::async, [&] {
        play(audio, player, path, -1);
        playing.set_value();
        for (int pass = 0; pass < 20; ++pass)
        {
            try
            {
                stop_play(audio, player, path);
                play(audio, player, path, -1);
            }
            catch (const Error &error)
            {
                check(error.code() == RetCode::ENODE, "Only concurrent removal invalidates the handle");
                return;
            }
        }
    });
    check(started.wait_for(3s) == std::future_status::ready, "The concurrent caller starts playback before removal");
    audio.remove(player);
    caller.get();
    expect_error(RetCode::ENODE, [&] { play(audio, player, path); });
    stop_play(audio, path);
    audio.commit();
    play(audio, other, path, -1, true, 2.0f);
    capture.collect([](float sample) { return sample == 0.25f; }, 2 * 480);
    // The second player's reader is active when the center leaves scope.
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

void player_formats_and_repeat()
{
    TempWave files("player-formats");
    AudioCenter audio;
    const auto player = create_player(audio, BandWidth::Full, 1, 1);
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
        play(audio, player, path, repeat);
        capture.expect_clip(std::vector<float>(frames * (repeat + 1), 0.25f));
    }

    const auto empty = files.path("-empty.wav");
    write_fixture(empty, 48000, 16, 1, 0, 0);
    play(audio, player, empty, -1);
    play(audio, player, empty, -1);
    const auto narrow = files.path("-16k.wav");
    const auto cd = files.path("-44k.wav");
    write_fixture(narrow, 16000, 16, 1, 0x2000, frames);
    write_fixture(cd, 44100, 24, 1, 0x200000, frames);
    play(audio, player, narrow, 2);
    capture.expect_clip(resampled_level(BandWidth::Wide, 3 * frames));
    play(audio, player, cd, 2);
    capture.expect_clip(resampled_level(BandWidth::CDQuality, 3 * frames));
    play(audio, player, narrow, -1);
    const auto loop = capture.collect([](float sample) { return sample > 0.2f; }, 2400);
    check(std::all_of(loop.begin(), loop.end(), [](float sample) { return sample > 0.2f; }),
          "Infinite repetition keeps a continuous signal past the end of the first pass");
    stop_play(audio, player);
    audio.stop();

    // A long render block requires several small slices before playback opens the slot.
    for (auto tick : {BlockPeriod::INR_02MS, BlockPeriod::INR_05MS, BlockPeriod::INR_20MS, BlockPeriod::INR_40MS})
    {
        AudioCenter timed(tick);
        const auto source = create_player(timed, BandWidth::Full, 1, 1, 3ms);
        PullAudio samples(timed, PortSpec(BandWidth::Full, 1, SampleFormat::F32P).max_frames(tick));
        timed.connect(source, samples.sink());
        timed.start();
        play(timed, source, cd, 5);
        samples.expect_clip(resampled_level(BandWidth::CDQuality, 6 * frames));
    }

    const auto wide = files.path("-48k.wav");
    write_level(wide, frames, 0.25f);
    AudioCenter downsample(BlockPeriod::INR_05MS);
    const auto source = create_player(downsample, BandWidth::Narrow, 1, 1, 125us);
    PullAudio samples(downsample, 40, 1, BandWidth::Narrow);
    downsample.connect(source, samples.sink());
    downsample.start();
    play(downsample, source, wide, 2);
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
    write_level(message, block, 0.125f);
    write_level(alarm, 2 * block, 0.0625f);

    AudioCenter audio;
    const auto stereo = create_player(audio);
    const auto mono = create_player(audio, BandWidth::Full, 1);
    const auto mix = create_mixer(audio, BandWidth::Full, 2, 4);
    const auto map_normal = create_matrix(audio, BandWidth::Full, ChannelMap::from_mono(2));
    const auto map_high = create_matrix(audio, BandWidth::Full, ChannelMap::from_mono(2));
    PullAudio capture(audio, block, 2);
    audio.connect(stereo[0], mix[0]);
    audio.connect(stereo[1], mix[1]);
    audio.connect(mono[0], map_normal);
    audio.connect(mono[1], map_high);
    audio.connect(map_normal, mix[2]);
    audio.connect(map_high, mix[3]);
    audio.connect(mix, capture.sink());
    set_high_priority(audio, mix[1], true);
    set_high_priority(audio, mix[3], true);
    audio.start();
    play(audio, stereo, bgm, -1, false, 1.0f);
    play(audio, mono, message, -1);
    capture.collect([](float sample) { return sample == 0.375f; }, block);

    play(audio, stereo, mic, -1, true);
    const auto mic_fade = capture.collect([](float sample) { return sample > 0.5f; }, 2 * block);
    for (std::size_t i = 0; i < block; ++i)
        check(std::abs(mic_fade[i] - (0.5f + 0.375f * (block - 1 - i) / block)) < 1e-6f &&
                  mic_fade[block + i] == 0.5f, "Mic fades both normal inputs out over one block");

    play(audio, mono, alarm, 0, true);
    const auto both_high = capture.collect([](float sample) { return sample == 0.5625f; }, 3 * block);
    for (std::size_t i = 0; i < 2 * block; ++i)
        check(both_high[i] == 0.5625f, "Both high-priority inputs sum while normal inputs remain suppressed");
    check(both_high[2 * block] == 0.5f, "Mic keeps the normal inputs suppressed after the alarm ends");
    stop_play(audio, stereo, mic);
    const auto mic_release = capture.collect([](float sample) { return sample < 0.5f; }, 2 * block);
    for (std::size_t i = 0; i < block; ++i)
        check(std::abs(mic_release[i] - 0.375f * (i + 1) / block) < 1e-6f &&
                  mic_release[block + i] == 0.375f, "Stopping the last high-priority input restores normal gain");

    play(audio, mono, alarm, 0, true);
    const auto alarm_fade = capture.collect([](float sample) { return sample > 0.375f; }, 4 * block);
    for (std::size_t i = 0; i < block; ++i)
        check(std::abs(alarm_fade[i] - (0.0625f + 0.375f * (block - 1 - i) / block)) < 1e-6f &&
                  alarm_fade[block + i] == 0.0625f &&
                  std::abs(alarm_fade[2 * block + i] - 0.375f * (i + 1) / block) < 1e-6f &&
                  alarm_fade[3 * block + i] == 0.375f, "Alarm alone suppresses and then restores the normal inputs");

    set_player_gain(audio, 0.0f);
    const auto ramp = capture.collect([](float sample) { return sample < 0.375f; }, 2 * block);
    for (std::size_t i = 0; i < block; ++i)
        check(std::abs(ramp[i] - (0.25f + 0.125f * (block - 1 - i) / block)) < 1e-6f &&
                  ramp[block + i] == 0.25f, "Only the inherited voice follows the gain ramp");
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
    AudioCenter audio(BlockPeriod::INR_02MS);
    const auto player = create_player(audio, BandWidth::Full, 1, 1);
    PullAudio capture(audio, 96);
    audio.connect(player, capture.sink());
    audio.start();
    play(audio, player, path, -1);
#if defined(__linux__)
    check(file_is_open(path), "A looping voice retains its file");
#endif
    stop_play(audio, player);
#if defined(__linux__)
    check(!file_is_open(path), "Explicit stop releases the reader immediately");
#endif
    capture.drain();
    // Observe two silence blocks before the finite-playback checks.
    capture.collect([](float sample) { return sample == 0.0f; }, 192);
    const std::vector<float> expected(frames, 0.25f);
    const auto renamed = files.path("-renamed.wav");
    for (int pass = 0; pass < 32; ++pass)
    {
        play(audio, player, path);
#if defined(__linux__)
        if (pass == 0)
        {
            wait_for([&] { return audio.dump_json().find("\"online\":true,\"high\":false") != std::string::npos; },
                     "The reader publishes the finite clip to the graph");
            check(!file_is_open(path), "The file is closed when the final slice has been queued");
        }
#endif
        capture.expect_clip(expected);
#if defined(__linux__)
        check(!file_is_open(path), "EOF returns the descriptor without waiting for another control call");
#endif
        check(std::rename(path.c_str(), renamed.c_str()) == 0 && std::rename(renamed.c_str(), path.c_str()) == 0,
              "An already played file can be renamed immediately");
    }
}

} // namespace

int main(int argc, char **argv)
{
    return aereborn::test::run_tests(argc, argv,
                                    {{"player_validation_and_lifecycle", player_validation_and_lifecycle},
                                     {"player_formats_and_repeat", player_formats_and_repeat},
                                     {"player_priority_and_gain", player_priority_and_gain},
                                     {"player_recycles_files", player_recycles_files}});
}
