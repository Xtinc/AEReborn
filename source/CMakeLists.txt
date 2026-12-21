add_library(aereborn_engine OBJECT
    diag/control_client.cpp
    diag/diag_transport.cpp
    core/command_queue.cpp
    core/audio_engine.cpp
    core/graph.cpp
    core/graph_compiler.cpp
    core/render_plan.cpp
    core/sinc_resampler.cpp
    core/audio_primitives.cpp
    plugins/dsp_nodes.cpp
    plugins/endpoint.cpp
    plugins/user_dsp.cpp
    plugins/stream_nodes.cpp
    backend/backend.cpp
    backend/device_monitor.cpp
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
    app/audio_io.cpp
    app/device_service.cpp
    app/diag_service.cpp
    app/graph_service.cpp
    app/net_service.cpp
    app/player_service.cpp
)
if(AEREBORN_BUILD_SHARED)
    add_library(aereborn SHARED app/c_api.cpp app/c_ctl_api.cpp)
else()
    add_library(aereborn STATIC app/c_api.cpp app/c_ctl_api.cpp)
endif()
add_library(aereborn::aereborn ALIAS aereborn)

foreach(target aereborn_engine aereborn)
    set_target_properties(${target} PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON)
    target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
endforeach()
target_link_libraries(aereborn_engine PUBLIC aereborn_asio)
target_include_directories(aereborn_engine PUBLIC "${PROJECT_SOURCE_DIR}/include")
if(AEREBORN_ENABLE_OPUS)
    target_link_libraries(aereborn_engine PRIVATE Opus::opus)
    set_source_files_properties(net/net_codec.cpp PROPERTIES COMPILE_DEFINITIONS AEREBORN_HAS_OPUS=1)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(aereborn_engine PRIVATE backend/alsa_backend.cpp backend/device_monitor_udev.cpp)
    target_link_libraries(aereborn_engine PRIVATE ALSA::ALSA aereborn_udev)
else()
    target_sources(aereborn_engine PRIVATE backend/device_monitor_win.cpp backend/wasapi_backend.cpp)
    target_link_libraries(aereborn_engine PRIVATE ole32 uuid winmm)
endif()

# Share one archive across white-box tests and the standalone CLI.
if(AEREBORN_BUILD_CLI OR (aereborn_top_level AND BUILD_TESTING))
    add_library(aereborn_support STATIC)
    target_link_libraries(aereborn_support PUBLIC aereborn_engine)
endif()

target_link_libraries(aereborn PRIVATE aereborn_engine)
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
