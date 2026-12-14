#include "aereborn_cpp.h"
#include <cstdint>
#include <iostream>
#include <string>

using namespace aereborn;

int main(int argc, char *argv[])
{
    if (argc != 6)
    {
        std::cerr << "Usage: " << argv[0] << " <local_ip> <local_port> <dest_ip> <dest_port> <wav_path>\n";
        return 1;
    }

    const std::string local_ip = argv[1];
    const auto local_port = static_cast<std::uint16_t>(std::stoul(argv[2]));
    const std::string dest_ip = argv[3];
    const auto dest_port = static_cast<std::uint16_t>(std::stoul(argv[4]));
    const std::string wav_path = argv[5];

    constexpr std::uint8_t kSendToken = 66;
    constexpr std::uint8_t kRecvToken = 88;

    try
    {
        AudioCenter center(0, BlockPeriod::INR_10MS);
        configure_network(center, local_port, local_ip);
        NodeId wav = create_iwav(center, wav_path, /*repeat=*/-1);
        PortSpec spec = center.output_spec(wav);
        NodeId conv = create_convert(center, spec.bandwidth, BandWidth::Full, spec.channels);
        center.connect(wav, conv);
        NodeId tx = create_onet(center, kSendToken, BandWidth::Full, spec.channels, NetCodec::Opus);
        add_net_destination(center, tx, NetDestination{dest_ip, dest_port, kRecvToken});
        center.connect(conv, tx);
        center.start();

        std::cout << "Sending \"" << wav_path << "\" -> " << dest_ip << ":" << dest_port
                  << " (token=" << static_cast<int>(kRecvToken) << "). Press Enter to stop...\n";
        std::cin.get();

        center.stop();
    }
    catch (const Error &e)
    {
        std::cerr << "Audio error (" << static_cast<int>(e.code()) << "): " << e.what() << "\n";
        return 1;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
    return 0;
}