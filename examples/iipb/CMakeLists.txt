cmake_minimum_required(VERSION 3.16)
project(iipb LANGUAGES C)

find_package(Threads REQUIRED)
set(AEREBORN_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../include" CACHE PATH "Directory containing aereborn.h")
set(AEREBORN_LIBRARY "${CMAKE_CURRENT_SOURCE_DIR}/../../build/bin/libaereborn.so" CACHE FILEPATH "AEReborn shared library")
if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    if(NOT EXISTS "${AEREBORN_INCLUDE_DIR}/aereborn.h" OR NOT EXISTS "${AEREBORN_LIBRARY}")
        message(FATAL_ERROR "Set AEREBORN_INCLUDE_DIR and AEREBORN_LIBRARY to the AEReborn SDK header directory and libaereborn.so")
    endif()
endif()

add_executable(iipb iipb.c algorithm.c)
set_target_properties(iipb PROPERTIES
    C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    BUILD_RPATH "$ORIGIN")
target_include_directories(iipb PRIVATE "${AEREBORN_INCLUDE_DIR}")
target_link_libraries(iipb PRIVATE "${AEREBORN_LIBRARY}" Threads::Threads)

# Add the vendor header directory and shared library here when replacing algorithm.c.
