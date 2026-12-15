cmake_minimum_required(VERSION 3.16)
project(aereborn_examples LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Consume AEReborn as an external library:
# 1) Prebuilt library + headers (default): set AEREBORN_LIBRARY (or AEREBORN_LIB_DIR) and AEREBORN_INCLUDE_DIR.
# 2) Source subproject: set AEREBORN_SOURCE_DIR=/path/to/AEReborn (with AEREBORN_BUILD_SHARED=ON/OFF).
set(AEREBORN_SOURCE_DIR "" CACHE PATH "Path to AEReborn source directory to build as a subproject")
set(AEREBORN_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../include" CACHE PATH "Directory containing aereborn.h")
set(AEREBORN_LIB_DIR "" CACHE PATH "Directory containing the prebuilt aereborn library")

if(AEREBORN_SOURCE_DIR)
    add_subdirectory("${AEREBORN_SOURCE_DIR}" aereborn)
else()
    if(NOT EXISTS "${AEREBORN_INCLUDE_DIR}/aereborn.h")
        message(FATAL_ERROR "aereborn.h not found in AEREBORN_INCLUDE_DIR (${AEREBORN_INCLUDE_DIR}).")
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
endif()

add_executable(intercom_sender intercom_sender.cpp)
target_link_libraries(intercom_sender PRIVATE aereborn::aereborn)

add_executable(intercom_receiver intercom_receiver.cpp)
target_link_libraries(intercom_receiver PRIVATE aereborn::aereborn)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(Threads REQUIRED)
    add_executable(board_audio_service board_audio_service.c)
    target_link_libraries(board_audio_service PRIVATE aereborn::aereborn Threads::Threads)
endif()
