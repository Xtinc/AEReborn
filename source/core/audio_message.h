#ifndef AEREBORN_CORE_AUDIO_MESSAGE_H
#define AEREBORN_CORE_AUDIO_MESSAGE_H

#include <cstdio>

// Expand a parenthesized list for the traditional MSVC preprocessor.
// The empty trailing string keeps the variadic argument list nonempty in C++14.
#define AEREBORN_AUDIO_MESSAGE(args) AEREBORN_AUDIO_MESSAGE_IMPL args
#define AEREBORN_AUDIO_MESSAGE_IMPL(level, format, ...) \
    std::printf("[" level "] %s(%d): " format "%s\n", __func__, __LINE__, __VA_ARGS__)

#define AUDIO_INFO_PRINT(...)                                    \
    do                                                           \
    {                                                            \
        AEREBORN_AUDIO_MESSAGE(("INF", __VA_ARGS__, ""));          \
    } while (0)

#define AUDIO_ERROR_PRINT(...)                                   \
    do                                                           \
    {                                                            \
        AEREBORN_AUDIO_MESSAGE(("ERR", __VA_ARGS__, ""));          \
        std::fflush(stdout);                                     \
    } while (0)

#endif // AEREBORN_CORE_AUDIO_MESSAGE_H
