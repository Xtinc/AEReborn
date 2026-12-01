#include "ae_ctl.h"
#include "diag_view.h"
#include <exception>
#include <iostream>
#ifdef _WIN32
#include <cstdio>
#include <fcntl.h>
#include <io.h>
#endif

int main(int argc, char **argv)
{
    try
    {
        const auto port = argc == 2 ? aereborn::parse_port(argv[1]) : std::uint16_t{0};
        if (argc > 2 || (argc == 2 && port == 0))
        {
            std::cerr << "Usage: ae-ctl [port] (1-65535)\n";
            return 1;
        }
#ifdef _WIN32
        // Preserve raw dump bytes when stdout goes to a pipe or file.
        const auto output = ::_fileno(stdout);
        if (output >= 0 && !::_isatty(output) && ::_setmode(output, _O_BINARY) == -1)
        {
            std::cerr << "ae-ctl: could not configure standard output\n";
            return 1;
        }
#endif
        return aereborn::AeCtl(std::cin, std::cout, std::cerr).run(port);
    }
    catch (const std::exception &error)
    {
        std::cerr << "ae-ctl: " << aereborn::terminal_text(error.what()) << '\n';
        return 1;
    }
}
