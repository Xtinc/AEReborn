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
#ifdef _WIN32
        // Preserve raw dump bytes when stdout goes to a pipe or file.
        const auto output = ::_fileno(stdout);
        if (output >= 0 && !::_isatty(output) && ::_setmode(output, _O_BINARY) == -1)
        {
            std::cerr << "ae-ctl: could not configure standard output\n";
            return 1;
        }
#endif
        return aereborn::AeCtl::run(argc, argv, std::cin, std::cout, std::cerr);
    }
    catch (const std::exception &error)
    {
        std::cerr << "ae-ctl: " << aereborn::terminal_text(error.what()) << '\n';
        return 1;
    }
}
