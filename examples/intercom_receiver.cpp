#include "aereborn_cpp.h"
#include <cstdint>
#include <iostream>
#include <string>

using namespace aereborn;

int main(int argc, char *argv[])
{
    if (argc != 3)
    {
        std::cerr << "Usage: " << argv[0] << " <local_ip> <local_port>\n";
        return 1;
    }

    const std::string local_ip = argv[1];
    const auto local_port = static_cast<std::uint16_t>(std::stoul(argv[2]));
    constexpr std::uint8_t kRecvToken = 88;
    try
    {
        AudioCenter center(0, BlockPeriod::INR_10MS);
        configure_network(center, local_port, local_ip);
        NodeId rx = create_inet(center, kRecvToken, BandWidth::Full, 2);
        NodeId speaker = create_odev(center);
        center.connect(rx[0], speaker);
        center.start();

        std::cout << "Listening on " << local_ip << ":" << local_port << " (token=" << static_cast<int>(kRecvToken)
                  << "). Press Enter to stop...\n";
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