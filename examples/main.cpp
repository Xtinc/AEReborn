#include "audio_interface.h"

#include <iostream>
#include <stdexcept>
#include <string>

namespace
{

using namespace aereborn;

void check(RetCode status, const char *operation)
{
    if (!status)
        throw std::runtime_error(std::string(operation) + ": " + status.what());
}

NodeId check_node(NodeId node, const char *operation)
{
    if (!node)
        check(AudioCenter::last_error(), operation);
    return node;
}

} // namespace

int main()
{
    try
    {
        AudioCenter audio;
        const auto dukou = check_node(audio.create_iwav(AEREBORN_TEST_DATA "/dukou.wav", -1), "Open dukou WAV");
        const auto california = check_node(audio.create_iwav(AEREBORN_TEST_DATA "/CaliforniaHotel.wav", -1),
                                           "Open California Hotel WAV");

        const PortSpec mix_spec{BandWidth::CDQuality, 2, SampleFormat::F32P};
        DevConfig device; // An empty name selects the system default.
        device.bandwidth = BandWidth::CDQuality;
        const PortSpec playback_spec{device.bandwidth, device.channels, SampleFormat::F32P};

        const auto mix = check_node(audio.create_mixer(mix_spec.bandwidth, mix_spec.channels, 2), "Create mixer");
        // The mixer sums both inputs. Halve the level before sending the mix to playback.
        const auto gain =
            check_node(audio.create_matrix(mix_spec.bandwidth, ChannelMap::identity(mix_spec.channels), 0.5f),
                       "Create gain matrix");
        const auto convert = check_node(audio.create_convert(mix_spec, playback_spec), "Create 44.1 kHz converter");
        const auto output = check_node(audio.create_odev(device), "Open default stereo playback device");

        check(audio.connect(dukou, mix[0]), "Connect dukou to mixer");
        check(audio.connect(california, mix[1]), "Connect California Hotel to mixer");
        check(audio.connect(mix, gain), "Connect mixer to gain matrix");
        check(audio.connect(gain, convert), "Connect gain matrix to converter");
        check(audio.connect(convert, output), "Connect converter to playback");

        check(audio.start(), "Start playback");
        std::cout << "Playing both WAV excerpts on the default device. Press Enter to stop." << std::endl;
        std::cin.get();
        std::cout << audio.dump_json();
        check(audio.stop(), "Stop playback");
        return 0;
    }
    catch (const std::exception &error)
    {
        std::cerr << "Playback failed: " << error.what() << '\n';
        return 1;
    }
}
