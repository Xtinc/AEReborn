cmake_minimum_required(VERSION 3.16)

project(aereborn VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

include(FetchContent)
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/vendor/asio-1.38.2/include/asio.hpp")
    message(STATUS "Using vendored Asio 1.38.2")
    FetchContent_Declare(asio SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/asio-1.38.2")
else()
    FetchContent_Declare(asio
        URL https://github.com/chriskohlhoff/asio/archive/refs/tags/asio-1-38-2.tar.gz
        URL_HASH SHA256=9f2648fa483e58a6bf848d970ee0ea650ca19ed7769dfa520ed4f7b8d27af1db
    )
endif()
FetchContent_MakeAvailable(asio)

add_library(asio INTERFACE)
target_include_directories(asio SYSTEM INTERFACE "${asio_SOURCE_DIR}/include")
target_compile_definitions(asio INTERFACE
    ASIO_STANDALONE
    ASIO_NO_DEPRECATED
    $<$<PLATFORM_ID:Windows>:_WIN32_WINNT=0x0601>
)
target_link_libraries(asio INTERFACE Threads::Threads)
if(WIN32)
    target_link_libraries(asio INTERFACE ws2_32 mswsock)
endif()

option(AEREBORN_ENABLE_OPUS "Enable Opus network codec support" ON)
if(AEREBORN_ENABLE_OPUS)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/vendor/opus-1.6.1/CMakeLists.txt")
        message(STATUS "Using vendored Opus 1.6.1")
        FetchContent_Declare(opus SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/opus-1.6.1")
    else()
        FetchContent_Declare(opus
            URL https://downloads.xiph.org/releases/opus/opus-1.6.1.tar.gz
            URL_HASH SHA256=6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1
        )
    endif()
    function(aereborn_add_opus)
        # Opus also reads BUILD_TESTING. Keep AEReborn's CTest setting outside this scope.
        set(BUILD_TESTING OFF)
        set(OPUS_BUILD_TESTING OFF)
        set(OPUS_BUILD_PROGRAMS OFF)
        FetchContent_MakeAvailable(opus)
    endfunction()
    aereborn_add_opus()
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(ALSA QUIET)
    if(ALSA_FOUND)
        find_path(UDEV_INCLUDE_DIR NAMES libudev.h)
        find_library(UDEV_LIBRARY NAMES udev)
    endif()
endif()

add_subdirectory(source)

include(CTest)
option(BUILD_EXAMPLES "Build AEReborn examples" ON)
option(BUILD_TOOLS "Enable AEReborn CLI tool targets" ON)

if(BUILD_TESTING OR BUILD_EXAMPLES)
    enable_language(C)
endif()

if(BUILD_TOOLS)
    add_subdirectory(tools)
endif()

if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
if(BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()
