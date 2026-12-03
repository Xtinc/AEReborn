#include "audio_plugins.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <exception>
#include <iostream>
#include <string>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#endif

using namespace aereborn;

namespace
{
static_assert(ATOMIC_BOOL_LOCK_FREE == 2, "The interrupt flag must be lock-free");
std::atomic<bool> interrupted{false};

void on_interrupt(int)
{
    interrupted.store(true, std::memory_order_relaxed);
}
} // namespace

int main()
{
    try
    {
        const std::string dukou = AEREBORN_TEST_DATA "/dukou_excerpt.wav";
        const std::string california = AEREBORN_TEST_DATA "/california_hotel_excerpt.wav";
        const DevConfig device{"", BandWidth::Full, 2};

        AudioCenter audio;
        const auto player = create_player(audio, device.bandwidth, device.channels);
        const auto mix = create_mixer(audio, device.bandwidth, device.channels, 2);
        const auto output = create_odev(audio, device);

        audio.connect(player[0], mix[0]);
        audio.connect(player[1], mix[1]);
        set_high_priority(audio, mix[1], true);
        audio.connect(mix, output);

        std::signal(SIGINT, on_interrupt);
#ifdef _WIN32
        // A Windows launcher can pass its Ctrl+C ignore setting to this process.
        SetConsoleCtrlHandler(nullptr, FALSE);
#endif
        audio.start();
        std::cout << "Alternating WAV excerpts on the default device. Press Ctrl+C to stop." << std::endl;

        const auto play_then_stop = [&](const std::string &path, bool high_priority) {
            if (interrupted.load(std::memory_order_relaxed))
                return;

            play(audio, player, path, -1, high_priority);
            std::cout << "Playing " << path << (high_priority ? " (high priority)" : " (normal priority)") << std::endl;
            std::this_thread::sleep_for(std::chrono::seconds(2));
            stop_play(audio, player, path);
            std::cout << "Stopped " << path << std::endl;
            if (!interrupted.load(std::memory_order_relaxed))
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
        };

        while (!interrupted.load(std::memory_order_relaxed))
        {
            play_then_stop(dukou, false);
            play_then_stop(california, true);
        }
        std::cout << audio.dump_json();
        audio.stop();
        return 0;
    }
    catch (const std::exception &error)
    {
        std::cerr << "Playback failed: " << error.what() << '\n';
        return 1;
    }
}
