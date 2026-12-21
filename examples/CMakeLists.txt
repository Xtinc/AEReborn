cmake_minimum_required(VERSION 3.16)
project(aereborn_examples LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(AEREBORN_BUILD_SHARED OFF)
option(AEREBORN_ENABLE_OPUS "Enable Opus network audio" OFF)
add_subdirectory(.. aereborn EXCLUDE_FROM_ALL)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(Threads REQUIRED)
    add_executable(board_service board_audio/board_service.c)
    target_link_libraries(board_service PRIVATE aereborn::aereborn Threads::Threads)

    # IIPB consumes the prebuilt shared library, independently of the static examples.
    add_subdirectory(iipb iipb-build EXCLUDE_FROM_ALL)
endif()

add_library(board_audio_sdk SHARED board_audio/board_audio_sdk.c)
target_include_directories(board_audio_sdk PUBLIC board_audio/include)
target_compile_definitions(board_audio_sdk PRIVATE BOARD_AUDIO_SDK_BUILDING_SHARED)
target_link_libraries(board_audio_sdk PRIVATE aereborn::aereborn)
set_target_properties(board_audio_sdk PROPERTIES C_VISIBILITY_PRESET hidden)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(board_audio_sdk PRIVATE -Wl,--exclude-libs,ALL)
endif()

add_executable(board_audio_demo board_audio/board_audio_demo.c)
target_link_libraries(board_audio_demo PRIVATE board_audio_sdk)
if(UNIX)
    target_link_libraries(board_audio_demo PRIVATE m)
endif()
