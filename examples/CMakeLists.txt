cmake_minimum_required(VERSION 3.16)
project(aereborn_examples LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(AEREBORN_STATIC "Link against a prebuilt static aereborn library (Windows)" OFF)
option(BOARD_AUDIO_SDK_SHARED "Build board_audio_sdk as a shared library" OFF)
option(BOARD_AUDIO_SDK_BUILD_DEMO "Build board_audio_demo executable" ON)
option(BOARD_AUDIO_SDK_BUILD_TESTS "Build board_audio_sdk_test executable" ON)

set(AEREBORN_SOURCE_DIR "" CACHE PATH "Optional path to AEReborn source tree")
set(AEREBORN_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../include" CACHE PATH "Directory containing aereborn.h")
set(AEREBORN_LIB_DIR "" CACHE PATH "Directory containing the prebuilt aereborn library")

if(AEREBORN_SOURCE_DIR)
    enable_language(CXX)
    add_subdirectory("${AEREBORN_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/aereborn")
else()
    if(NOT EXISTS "${AEREBORN_INCLUDE_DIR}/aereborn.h" OR NOT EXISTS "${AEREBORN_INCLUDE_DIR}/aereborn_ctl.h")
        message(FATAL_ERROR "aereborn.h and aereborn_ctl.h not found in AEREBORN_INCLUDE_DIR (${AEREBORN_INCLUDE_DIR}).")
    endif()
    find_library(AEREBORN_LIBRARY NAMES aereborn HINTS "${AEREBORN_LIB_DIR}" NO_DEFAULT_PATH)
    if(NOT AEREBORN_LIBRARY OR NOT EXISTS "${AEREBORN_LIBRARY}")
        message(FATAL_ERROR "Prebuilt aereborn library not found. Set AEREBORN_LIBRARY, AEREBORN_LIB_DIR, or AEREBORN_SOURCE_DIR.")
    endif()
    add_library(aereborn::aereborn UNKNOWN IMPORTED)
    set_target_properties(aereborn::aereborn PROPERTIES
        IMPORTED_LOCATION "${AEREBORN_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${AEREBORN_INCLUDE_DIR}"
    )
    if(AEREBORN_STATIC)
        set_property(TARGET aereborn::aereborn APPEND PROPERTY INTERFACE_COMPILE_DEFINITIONS AEREBORN_STATIC)
    endif()
endif()

foreach(example intercom_sender intercom_receiver)
    add_executable(${example} ${example}.c)
    target_link_libraries(${example} PRIVATE aereborn::aereborn)
endforeach()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(Threads REQUIRED)
    add_executable(board_audio_service board_audio/board_audio_service.c)
    target_link_libraries(board_audio_service PRIVATE aereborn::aereborn Threads::Threads)
endif()

if(BOARD_AUDIO_SDK_SHARED)
    add_library(board_audio_sdk SHARED board_audio/board_audio_sdk.c)
    target_compile_definitions(board_audio_sdk
        PRIVATE BOARD_AUDIO_SDK_BUILDING_SHARED
        INTERFACE BOARD_AUDIO_SDK_SHARED
    )
    set_target_properties(board_audio_sdk PROPERTIES C_VISIBILITY_PRESET hidden)
else()
    add_library(board_audio_sdk STATIC board_audio/board_audio_sdk.c)
endif()

add_library(board_audio::sdk ALIAS board_audio_sdk)
target_include_directories(board_audio_sdk PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/board_audio")
target_link_libraries(board_audio_sdk PUBLIC aereborn::aereborn)

if(BOARD_AUDIO_SDK_BUILD_DEMO)
    add_executable(board_audio_demo board_audio/board_audio_demo.c)
    target_link_libraries(board_audio_demo PRIVATE board_audio::sdk)
    if(UNIX)
        target_link_libraries(board_audio_demo PRIVATE m)
    endif()
endif()

if(BOARD_AUDIO_SDK_BUILD_TESTS)
    add_executable(board_audio_sdk_test board_audio/board_audio_sdk_test.c)
    target_link_libraries(board_audio_sdk_test PRIVATE board_audio::sdk)
    if(UNIX)
        target_link_libraries(board_audio_sdk_test PRIVATE m)
    endif()
endif()
