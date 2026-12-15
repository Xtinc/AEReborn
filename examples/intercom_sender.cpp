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
    const int local_port = argc == 6 ? parse_port(argv[2], 65535) : -1;
    const int dest_port = argc == 6 ? parse_port(argv[4], 65535) : -1;
    if (argc != 6 || local_port < 0 || dest_port <= 0)
    {
        std::cerr << "Usage: " << argv[0] << " <local_ip> <local_port> <dest_ip> <dest_port> <wav_path>\n";
        return 1;
    }

    try
    {
        ae_center *raw = nullptr;
        check(ae_create(0, 10, &raw), "ae_create");
        std::unique_ptr<ae_center, decltype(&ae_destroy)> audio(raw, ae_destroy);

        check(ae_configure_network(audio.get(), static_cast<uint16_t>(local_port), argv[1], nullptr),
              "ae_configure_network");

        ae_node wav = 0;
        ae_node convert = 0;
        ae_node tx = 0;
        ae_spec spec{};
        check(ae_create_iwav(audio.get(), argv[5], -1, &wav), "ae_create_iwav");
        check(ae_output_spec(audio.get(), wav, &spec), "ae_output_spec");
        check(ae_create_convert(audio.get(), spec.rate, 48000, spec.channels, &convert), "ae_create_convert");
        check(ae_connect(audio.get(), wav, convert), "ae_connect(wav, convert)");

        const ae_status opus = ae_create_onet(audio.get(), 66, 48000, spec.channels, AE_OPUS, &tx);
        if (opus == AE_INVFMT)
            check(ae_create_onet(audio.get(), 66, 48000, spec.channels, AE_PCM, &tx), "ae_create_onet(PCM)");
        else
            check(opus, "ae_create_onet(Opus)");

        check(ae_add_net_destination(audio.get(), tx, argv[3], static_cast<uint16_t>(dest_port), 88),
              "ae_add_net_destination");
        check(ae_connect(audio.get(), convert, tx), "ae_connect(convert, tx)");
        check(ae_start(audio.get()), "ae_start");

        std::cout << "Sending " << argv[5] << " to " << argv[3] << ':' << argv[4]
                  << " (token=88). Press Enter to stop.\n";
        std::cin.get();
        return 0;
    }
    catch (const std::exception &error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
