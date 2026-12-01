#ifndef AEREBORN_TESTS_SUPPORT_DIAG_TEST_PORT_H
#define AEREBORN_TESTS_SUPPORT_DIAG_TEST_PORT_H

#include "core/error_handling.h"
#include "test_common.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <limits>
#ifdef _WIN32
#include <io.h>
#include <process.h>
#else
#include <unistd.h>
#endif

namespace aereborn
{
namespace test
{

// The startup log is the same port discovery mechanism used by a local operator.
template <class Start> std::uint16_t capture_diag_port(Start start)
{
#ifdef _WIN32
    const auto descriptor = ::_fileno;
    const auto duplicate = ::_dup;
    const auto redirect = ::_dup2;
    const auto close = ::_close;
    // MSVC's tmpfile writes to the drive root. Use the test working directory.
    const auto path = "aereborn-diag-" + std::to_string(::_getpid()) + ".log";
    const auto remove_log = make_scope_exit([&]() noexcept { std::remove(path.c_str()); });
    std::FILE *file = nullptr;
    check(::fopen_s(&file, path.c_str(), "w+b") == 0, "Open temporary diagnostics log");
#else
    const auto descriptor = ::fileno;
    const auto duplicate = ::dup;
    const auto redirect = ::dup2;
    const auto close = ::close;
    std::FILE *file = std::tmpfile();
#endif
    check(file != nullptr, "Open temporary diagnostics log");
    const auto close_log = make_scope_exit([&]() noexcept { std::fclose(file); });
    std::fflush(stdout);
    const int output = descriptor(stdout);
    const int saved = duplicate(output);
    check(saved >= 0, "Save standard output");
    {
        const auto restore = make_scope_exit([&]() noexcept {
            std::fflush(stdout);
            redirect(saved, output);
            close(saved);
        });
        check(redirect(descriptor(file), output) >= 0, "Capture standard output");
        start();
    }

    std::rewind(file);
    std::uint16_t port = 0;
    constexpr char prefix[] = "diag server listening on 127.0.0.1:";
    char line[512];
    while (std::fgets(line, sizeof(line), file))
    {
        std::fputs(line, stdout);
        if (const char *address = std::strstr(line, prefix))
        {
            const auto value = std::strtoul(address + sizeof(prefix) - 1, nullptr, 10);
            if (value <= std::numeric_limits<std::uint16_t>::max())
                port = static_cast<std::uint16_t>(value);
        }
    }
    return port;
}

} // namespace test
} // namespace aereborn

#endif // AEREBORN_TESTS_SUPPORT_DIAG_TEST_PORT_H
