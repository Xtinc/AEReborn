find_package(Threads REQUIRED)

include(FetchContent)
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()

function(aereborn_declare_vendor name subdir check_file url sha256)
    set(vendor_dir "${PROJECT_SOURCE_DIR}/vendor/${subdir}")
    if(EXISTS "${vendor_dir}/${check_file}")
        message(STATUS "Using vendored ${subdir}")
        FetchContent_Declare(${name} SOURCE_DIR "${vendor_dir}")
    else()
        FetchContent_Declare(${name} URL "${url}" URL_HASH "SHA256=${sha256}")
    endif()
endfunction()

aereborn_declare_vendor(asio asio-1.38.2 include/asio.hpp
    https://github.com/chriskohlhoff/asio/archive/refs/tags/asio-1-38-2.tar.gz
    9f2648fa483e58a6bf848d970ee0ea650ca19ed7769dfa520ed4f7b8d27af1db)
FetchContent_MakeAvailable(asio)

add_library(aereborn_asio INTERFACE)
target_include_directories(aereborn_asio SYSTEM INTERFACE "${asio_SOURCE_DIR}/include")
target_compile_definitions(aereborn_asio INTERFACE
    ASIO_STANDALONE
    ASIO_NO_DEPRECATED
    $<$<PLATFORM_ID:Windows>:_WIN32_WINNT=0x0601>
)
target_link_libraries(aereborn_asio INTERFACE Threads::Threads)
if(WIN32)
    target_link_libraries(aereborn_asio INTERFACE ws2_32 mswsock)
endif()

if(AEREBORN_ENABLE_OPUS)
    aereborn_declare_vendor(opus opus-1.6.1 CMakeLists.txt
        https://downloads.xiph.org/releases/opus/opus-1.6.1.tar.gz
        6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1)
    function(aereborn_add_opus)
        set(BUILD_TESTING OFF)
        set(BUILD_SHARED_LIBS OFF)
        set(OPUS_BUILD_SHARED_LIBRARY OFF)
        set(OPUS_BUILD_TESTING OFF)
        set(OPUS_BUILD_PROGRAMS OFF)
        set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF)
        set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF)
        set(CMAKE_POSITION_INDEPENDENT_CODE ON)
        set(OPUS_STATIC_RUNTIME OFF)
        if(AEREBORN_BUILD_SHARED AND aereborn_top_level)
            set(OPUS_STATIC_RUNTIME ON)
        endif()
        FetchContent_MakeAvailable(opus)
        if(TARGET opus)
            set_property(DIRECTORY "${opus_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL TRUE)
            set_target_properties(opus PROPERTIES POSITION_INDEPENDENT_CODE ON)
        endif()
    endfunction()
    aereborn_add_opus()
endif()
