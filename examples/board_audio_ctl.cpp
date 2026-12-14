#include "aereborn_ctl_cpp.h"
#include <iostream>
#include <stdexcept>

using namespace aereborn;

unsigned number(const std::string &text, unsigned maximum)
{
    if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos)
        throw std::invalid_argument("Expected a decimal port or token");
    const auto value = std::stoul(text);
    if (value > maximum)
        throw std::out_of_range("Port or token out of range");
    return static_cast<unsigned>(value);
}

int main(int argc, char **argv)
{
    const std::string action = argc > 1 ? argv[1] : "";
    if (!((argc == 2 && action == "clear") || (argc == 5 && (action == "add" || action == "remove"))))
    {
        std::cerr << "Usage: " << argv[0] << " add|remove <peer_ipv4> <udp_port> <receive_token>\n"
                  << "       " << argv[0] << " clear\n";
        return 1;
    }
    try
    {
        ControlClient client;
        auto status = client.connect(17900);
        if (status && action == "clear")
            status = client.clear_net_destinations("tx");
        else if (status)
        {
            const NetDestination dest{argv[2], static_cast<std::uint16_t>(number(argv[3], 65535)),
                                      static_cast<std::uint8_t>(number(argv[4], 255))};
            status = action == "add" ? client.add_net_destination("tx", dest)
                                     : client.remove_net_destination("tx", dest);
        }
        if (!status)
            throw Error(status);
    }
    catch (const std::exception &error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
