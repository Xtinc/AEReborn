#include "audio_interface.h"

#include <exception>
#include <iostream>

using namespace aereborn;

int main()
{
    try
    {
        AudioCenter audio;
        const auto dukou = audio.create_iwav(AEREBORN_TEST_DATA "/dukou.wav", -1);
        const auto california = audio.create_iwav(AEREBORN_TEST_DATA "/CaliforniaHotel.wav", -1);

        const PortSpec mix_spec{BandWidth::CDQuality, 2, SampleFormat::F32P};
        DevConfig device; // An empty name selects the system default.
        device.bandwidth = BandWidth::CDQuality;
        const PortSpec playback_spec{device.bandwidth, device.channels, SampleFormat::F32P};

        const auto mix = audio.create_mixer(mix_spec.bandwidth, mix_spec.channels, 2);
        // The mixer sums both inputs. Halve the level before sending the mix to playback.
        const auto gain = audio.create_matrix(mix_spec.bandwidth, ChannelMap::identity(mix_spec.channels), 0.5f);
        const auto convert = audio.create_convert(mix_spec, playback_spec);
        const auto output = audio.create_odev(device);

        audio.connect(dukou, mix[0]);
        audio.connect(california, mix[1]);
        audio.connect(mix, gain);
        audio.connect(gain, convert);
        audio.connect(convert, output);

        audio.start();
        std::cout << "Playing both WAV excerpts on the default device. Press Enter to stop." << std::endl;
        std::cin.get();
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
