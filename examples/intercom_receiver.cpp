#include "aereborn.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

namespace
{

int parse_port(const char *text, unsigned limit)
{
    if (!*text || std::strspn(text, "0123456789") != std::strlen(text))
        return -1;
    const unsigned long value = std::strtoul(text, nullptr, 10);
    return value > limit ? -1 : static_cast<int>(value);
}

void check(ae_status status, const char *what)
{
    if (status != AE_OK)
        throw std::runtime_error(std::string(what) + ": " + ae_strerror(status));
}

} // namespace

int main(int argc, char **argv)
{
    const int parsed_port = argc == 3 ? parse_port(argv[2], 65535) : -1;
    if (argc != 3 || parsed_port < 0)
    {
        std::cerr << "Usage: " << argv[0] << " <local_ip> <local_port>\n";
        return 1;
    }

    try
    {
        ae_center *raw = nullptr;
        check(ae_create(0, 10, &raw), "ae_create");
        std::unique_ptr<ae_center, decltype(&ae_destroy)> audio(raw, ae_destroy);

        uint16_t port = static_cast<uint16_t>(parsed_port);
        check(ae_configure_network(audio.get(), port, argv[1], &port), "ae_configure_network");

        ae_node rx = 0;
        ae_node speaker = 0;
        check(ae_create_inet(audio.get(), 88, 48000, 2, &rx), "ae_create_inet");
        check(ae_create_odev(audio.get(), nullptr, &speaker), "ae_create_odev");
        check(ae_connect(audio.get(), rx, speaker), "ae_connect(rx, speaker)");
        check(ae_start(audio.get()), "ae_start");

        std::cout << "Listening on " << argv[1] << ':' << port << " (token=88). Press Enter to stop.\n";
        std::cin.get();
        return 0;
    }
    catch (const std::exception &error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
