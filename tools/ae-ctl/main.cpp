#include "ae_ctl.h"
#include <exception>
#include <iostream>
#ifdef _WIN32
#include <cstdio>
#include <fcntl.h>
#include <io.h>
#include <windows.h>

static void configure_output(aereborn::UiMode mode)
{
    if (mode != aereborn::UiMode::Rich)
        return;
    for (const auto target : {STD_OUTPUT_HANDLE, STD_ERROR_HANDLE})
    {
        const auto handle = ::GetStdHandle(target);
        DWORD flags = 0;
        if (::GetConsoleMode(handle, &flags))
            ::SetConsoleMode(handle, flags | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    }
    ::SetConsoleOutputCP(CP_UTF8);
}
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
        return aereborn::AeCtl::run(argc, argv, std::cin, std::cout, std::cerr, configure_output);
#else
        return aereborn::AeCtl::run(argc, argv, std::cin, std::cout, std::cerr);
#endif
    }
    catch (const std::exception &error)
    {
        std::cerr << "ae-ctl: " << aereborn::terminal_text(error.what()) << '\n';
        return 1;
    }
}
