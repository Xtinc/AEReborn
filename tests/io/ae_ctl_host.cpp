#include "audio_plugins.h"
#include <fstream>
#include <iostream>
#include <string>

int main(int argc, char **argv)
{
    if (argc != 2)
        return 1;
    using namespace aereborn;
    AudioCenter center;
    const auto source = create_ipush(center, {BandWidth::Full, 1, SampleFormat::S16LE});
    const auto mixer = create_mixer(center, BandWidth::Full, 1, 1);
    const auto matrix = create_matrix(center, BandWidth::Full, ChannelMap::identity(1), 0.5f);
    const auto sink = create_opull(center, {BandWidth::Full, 1, SampleFormat::S16LE});
    center.connect(source, mixer);
    center.connect(mixer, matrix);
    center.connect(matrix, sink);
    center.commit();

    std::ofstream snapshot(argv[1], std::ios::binary);
    snapshot << center.dump_json();
    snapshot.close();
    if (!snapshot)
        return 1;
    std::cout << "READY" << std::endl;

    std::string command;
    while (std::getline(std::cin, command) && command == "change")
    {
        set_gain(center, matrix, 0.25f);
        std::cout << "CHANGED" << std::endl;
    }
}
