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
    target_link_libraries(asio INTERFACE ws2_32)
endif()

add_library(aereborn STATIC
    core/command_queue.cpp
    core/audio_engine.cpp
    core/sinc_resampler.cpp
    core/audio_primitives.cpp
    plugins/convert.cpp
    plugins/endpoint.cpp
    plugins/matrix.cpp
    plugins/mixer.cpp
    plugins/player.cpp
    backend/backend.cpp
    backend/null_backend.cpp
    backend/pull_playback.cpp
    backend/push_capture.cpp
    backend/callback_capture.cpp
    backend/callback_playback.cpp
    backend/wav_backend.cpp
    backend/wav_file.cpp
    diag/graph_diagnostics.cpp
    app/audio_center.cpp
    app/audio_plugins.cpp
    app/channel_map.cpp
    app/device_monitor.cpp
    app/device_service.cpp
    app/diag_service.cpp
    app/graph_service.cpp
    app/player_service.cpp
)
add_library(aereborn::aereborn ALIAS aereborn)

target_include_directories(aereborn
    PUBLIC  "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}"
)
target_compile_features(aereborn PUBLIC cxx_std_14)
target_link_libraries(aereborn PRIVATE Threads::Threads asio)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(ALSA QUIET)
    if(ALSA_FOUND)
        target_sources(aereborn PRIVATE backend/alsa_backend.cpp)
        target_link_libraries(aereborn PRIVATE ALSA::ALSA)
        target_compile_definitions(aereborn PRIVATE AEREBORN_HAS_ALSA=1)
        message(STATUS "AEReborn found the ALSA library at ${ALSA_LIBRARY}")
        find_path(UDEV_INCLUDE_DIR NAMES libudev.h)
        find_library(UDEV_LIBRARY NAMES udev)
        if(UDEV_INCLUDE_DIR AND UDEV_LIBRARY)
            target_include_directories(aereborn PRIVATE "${UDEV_INCLUDE_DIR}")
            target_link_libraries(aereborn PRIVATE "${UDEV_LIBRARY}")
            target_compile_definitions(aereborn PRIVATE AEREBORN_HAS_UDEV=1)
            message(STATUS "AEReborn enabled Linux device monitoring with ${UDEV_LIBRARY}")
        else()
            message(STATUS "AEReborn skipped Linux device monitoring because the libudev development files were not found")
        endif()
    else()
        message(STATUS "AEReborn skipped ALSA because its development library or headers were not found")
    endif()
elseif(CMAKE_SYSTEM_NAME STREQUAL "Windows")
    target_sources(aereborn PRIVATE backend/wasapi_backend.cpp)
    target_link_libraries(aereborn PRIVATE ole32 uuid cfgmgr32 winmm)
endif()

include(CTest)
option(BUILD_EXAMPLES "Build AEReborn examples" ON)
option(BUILD_TOOLS "Build AEReborn CLI tools" ON)

if(BUILD_TESTING OR BUILD_EXAMPLES)
    add_subdirectory(tests/support)
endif()
if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
if(BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()
if(BUILD_TOOLS)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/vendor/json-3.12.0/CMakeLists.txt" AND
       EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/vendor/json-3.12.0/include/nlohmann/json.hpp")
        message(STATUS "Using vendored nlohmann_json 3.12.0")
        FetchContent_Declare(nlohmann_json SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/json-3.12.0")
    else()
        FetchContent_Declare(nlohmann_json
            URL https://github.com/nlohmann/json/archive/refs/tags/v3.12.0.tar.gz
            URL_HASH SHA256=4b92eb0c06d10683f7447ce9406cb97cd4b453be18d7279320f7b2f025c10187
        )
    endif()
    set(JSON_BuildTests OFF CACHE INTERNAL "")
    FetchContent_MakeAvailable(nlohmann_json)
    add_subdirectory(ae_ctl)
endif()
