# Only transport and device discovery are shared with the standalone CLI.
add_library(aereborn_support OBJECT diag/diag_transport.cpp)
add_library(aereborn_engine OBJECT
    core/command_queue.cpp
    core/audio_engine.cpp
    core/draft_graph.cpp
    core/render_plan.cpp
    core/sinc_resampler.cpp
    core/audio_primitives.cpp
    plugins/dsp_nodes.cpp
    plugins/endpoint.cpp
    plugins/stream_nodes.cpp
    backend/backend.cpp
    backend/active_backend.cpp
    backend/pcm_backend.cpp
    backend/wav_backend.cpp
    backend/wav_file.cpp
    diag/graph_diagnostics.cpp
    net/jitter.cpp
    net/net_codec.cpp
    net/net_nodes.cpp
    net/rx_session.cpp
    net/tx_session.cpp
    net/wsola.cpp
    app/audio_center.cpp
    app/audio_plugins.cpp
    app/audio_io.cpp
    app/audio_net.cpp
    app/device_monitor.cpp
    app/device_service.cpp
    app/diag_service.cpp
    app/diag_meters.cpp
    app/graph_service.cpp
    app/net_service.cpp
    app/player_service.cpp
    ctl/control_client.cpp
)
if(AEREBORN_BUILD_SHARED)
    add_library(aereborn SHARED api/c_api.cpp api/c_ctl_api.cpp)
else()
    add_library(aereborn STATIC api/c_api.cpp api/c_ctl_api.cpp)
endif()
add_library(aereborn::aereborn ALIAS aereborn)

foreach(target aereborn_support aereborn_engine aereborn)
    set_target_properties(${target} PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON)
    target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
endforeach()
target_link_libraries(aereborn_support PUBLIC aereborn_asio)
target_link_libraries(aereborn_engine PRIVATE aereborn_asio)
target_include_directories(aereborn_engine PUBLIC "${PROJECT_SOURCE_DIR}/include")
if(AEREBORN_ENABLE_OPUS)
    target_link_libraries(aereborn_engine PRIVATE Opus::opus)
    set_source_files_properties(net/net_codec.cpp PROPERTIES COMPILE_DEFINITIONS AEREBORN_HAS_OPUS=1)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(aereborn_support PRIVATE backend/alsa_devices.cpp)
    target_link_libraries(aereborn_support PRIVATE ALSA::ALSA)
    target_sources(aereborn_engine PRIVATE backend/alsa_backend.cpp app/device_monitor_udev.cpp)
    target_link_libraries(aereborn_engine PRIVATE ALSA::ALSA aereborn_udev)
else()
    target_sources(aereborn_support PRIVATE backend/wasapi_devices.cpp)
    target_link_libraries(aereborn_support PRIVATE ole32 uuid)
    target_sources(aereborn_engine PRIVATE app/device_monitor_win.cpp backend/wasapi_backend.cpp)
    target_link_libraries(aereborn_engine PRIVATE ole32 uuid winmm)
endif()

target_link_libraries(aereborn PRIVATE aereborn_engine aereborn_support)
target_include_directories(aereborn PUBLIC "${PROJECT_SOURCE_DIR}/include")
if(AEREBORN_BUILD_SHARED)
    target_compile_definitions(aereborn PRIVATE AEREBORN_BUILDING_SHARED)
    aereborn_runtime(aereborn)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        set(exports "${CMAKE_CURRENT_BINARY_DIR}/aereborn.map")
        file(WRITE "${exports}" "{\n    global:\n        ae_*;\n    local:\n        *;\n};\n")
        target_link_options(aereborn PRIVATE "-Wl,--version-script=${exports}"
            -Wl,--exclude-libs,ALL -Wl,--no-undefined -Wl,--as-needed)
        set_property(TARGET aereborn APPEND PROPERTY LINK_DEPENDS "${exports}")
    elseif(MINGW)
        target_link_options(aereborn PRIVATE -Wl,--exclude-libs,ALL)
    endif()
    if(WIN32)
        set_target_properties(aereborn PROPERTIES PREFIX "")
    endif()
else()
    target_compile_definitions(aereborn PUBLIC AEREBORN_STATIC)
endif()
