#include "core/audio_engine.h"
#include "plugins/matrix.h"
#include "plugins/meter.h"
#include "plugins/mixer.h"
#include "plugins/tone.h"
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>

int main()
{
    using namespace aereborn;
    try
    {
        Engine engine(BlockPeriod::INR_05MS);
        const auto tone = engine.emplace_node<Tone>(BandWidth::Full, 1);
        const auto mix = engine.emplace_node<Mixer>(BandWidth::Full, 1, 1);
        const auto matrix = engine.emplace_node<Matrix>(BandWidth::Full, 1);
        const auto sink = engine.emplace_node<Meter>(BandWidth::Full, 1);
        engine.connect(tone, mix);
        engine.connect(mix, matrix);
        engine.connect(matrix, sink);
        auto *gain = engine.node<Matrix>(matrix);
        const auto *meter = engine.node<Meter>(sink);
        engine.commit();
        engine.start();
        const auto wait = [&]
        {
            const auto target = engine.tick_position() + 4;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (engine.tick_position() < target)
            {
                if (std::chrono::steady_clock::now() > deadline)
                    throw std::runtime_error("Audio timeout");
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            std::cout << "tick=" << engine.tick_position() << " peak=" << meter->stats().peak << '\n';
        };
        wait();
        gain->set_gain(0.5f);
        wait();
        engine.stop();
    }
    catch (const std::exception &error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
