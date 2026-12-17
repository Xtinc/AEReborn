#ifndef AEREBORN_CORE_PLATFORM_H
#define AEREBORN_CORE_PLATFORM_H

#if defined(_WIN32) || defined(_WIN64)
#include <sdkddkver.h>
#if _WIN32_WINNT >= 0x0600 // Windows Vista
#define AEREBORN_OS_WINDOWS 1
#else
#define AEREBORN_OS_WINDOWS 0
#endif
#else
#define AEREBORN_OS_WINDOWS 0
#endif

#if defined(__linux__) || defined(__linux) || defined(linux)
#define AEREBORN_OS_LINUX 1
#else
#define AEREBORN_OS_LINUX 0
#endif

#ifndef AEREBORN_CACHELINE_SIZE
#define AEREBORN_CACHELINE_SIZE 64
#endif

#endif // AEREBORN_CORE_PLATFORM_H
