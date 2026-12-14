add_library(aereborn STATIC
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
    app/c_api.cpp
    app/audio_plugins.cpp
    app/audio_io.cpp
    app/audio_net.cpp
    app/channel_map.cpp
    app/device_monitor.cpp
    app/device_service.cpp
    app/diag_service.cpp
    app/diag_meters.cpp
    app/graph_service.cpp
    app/net_service.cpp
    app/player_service.cpp
)
add_library(aereborn::aereborn ALIAS aereborn)

target_include_directories(aereborn
    PUBLIC  "${PROJECT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}"
)
target_compile_features(aereborn PUBLIC cxx_std_14)
target_link_libraries(aereborn PRIVATE Threads::Threads asio)

if(AEREBORN_ENABLE_OPUS)
    target_link_libraries(aereborn PRIVATE Opus::opus)
    set_source_files_properties(net/net_codec.cpp PROPERTIES COMPILE_DEFINITIONS AEREBORN_HAS_OPUS=1)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    if(ALSA_FOUND)
        target_sources(aereborn PRIVATE backend/alsa_backend.cpp)
        target_link_libraries(aereborn PRIVATE ALSA::ALSA)
        target_compile_definitions(aereborn PRIVATE AEREBORN_HAS_ALSA=1)
        message(STATUS "AEReborn found the ALSA library at ${ALSA_LIBRARY}")
        if(UDEV_INCLUDE_DIR AND UDEV_LIBRARY)
            target_sources(aereborn PRIVATE app/device_monitor_udev.cpp)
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
    target_sources(aereborn PRIVATE app/device_monitor_win.cpp backend/wasapi_backend.cpp)
    target_link_libraries(aereborn PRIVATE ole32 uuid winmm)
endif()

add_library(aereborn_ctl STATIC
    diag/diag_transport.cpp
    ctl/control_client.cpp
    ctl/c_ctl_api.cpp
)
add_library(aereborn::ctl ALIAS aereborn_ctl)

target_include_directories(aereborn_ctl
    PUBLIC  "${PROJECT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}"
)
target_compile_features(aereborn_ctl PUBLIC cxx_std_14)
target_link_libraries(aereborn_ctl PRIVATE Threads::Threads asio)
