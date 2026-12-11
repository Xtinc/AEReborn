add_library(aereborn STATIC
    core/command_queue.cpp
    core/audio_engine.cpp
    core/sinc_resampler.cpp
    core/audio_primitives.cpp
    plugins/convert.cpp
    plugins/endpoint.cpp
    plugins/matrix.cpp
    plugins/meter.cpp
    plugins/mixer.cpp
    plugins/net_node.cpp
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
    net/jitter_buffer.cpp
    net/jitter_histogram.cpp
    net/net_codec.cpp
    app/audio_center.cpp
    app/audio_plugins.cpp
    app/channel_map.cpp
    app/device_monitor.cpp
    app/device_service.cpp
    app/diag_service.cpp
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
    target_link_libraries(aereborn PRIVATE ole32 uuid winmm)
endif()
