function(aereborn_test_group group source libraries)
    get_filename_component(suite "${source}" NAME_WE)
    set(target aereborn_${group}_${suite})
    add_executable(${target} ${group}/${source})
    target_link_libraries(${target} PRIVATE ${libraries})
    target_include_directories(${target} PRIVATE "${PROJECT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/source")
    if(group STREQUAL "bus" AND suite STREQUAL "wav_tests")
        target_compile_definitions(${target} PRIVATE AEREBORN_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data")
    endif()
    foreach(case IN LISTS ARGN)
        add_test(NAME ${group}.${case} COMMAND ${target} ${case})
        set_tests_properties(${group}.${case} PROPERTIES LABELS ${group} TIMEOUT 20 SKIP_RETURN_CODE 77)
    endforeach()
endfunction()

add_executable(aereborn_public_audio_host public/audio_host_tests.cpp)
target_link_libraries(aereborn_public_audio_host PRIVATE aereborn::aereborn)
add_test(NAME public.audio_host COMMAND aereborn_public_audio_host)
set_tests_properties(public.audio_host PROPERTIES LABELS public TIMEOUT 20)

add_executable(aereborn_public_audio_center public/audio_center_tests.cpp)
target_link_libraries(aereborn_public_audio_center PRIVATE aereborn::aereborn)
target_include_directories(aereborn_public_audio_center PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support"
    "${PROJECT_SOURCE_DIR}/source")
target_compile_definitions(aereborn_public_audio_center PRIVATE AEREBORN_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data")
foreach(case channel_map wav_routing_and_conversion live_control_and_cleanup concurrency_and_teardown
    callback_parameters callback_mix_and_diagnostics callback_explicit_conversion callback_live_control
    callback_isolation_and_drain push_pull_parameters push_pull_pcm push_pull_conversion
    push_pull_priority push_pull_concurrency push_pull_during_control_wait)
    add_test(NAME public.audio_center_${case} COMMAND aereborn_public_audio_center ${case})
    set_tests_properties(public.audio_center_${case} PROPERTIES LABELS public TIMEOUT 20)
endforeach()
if(MSVC)
    target_compile_options(aereborn_public_audio_host PRIVATE /W4 /WX)
    target_compile_options(aereborn_public_audio_center PRIVATE /W4 /WX)
else()
    target_compile_options(aereborn_public_audio_host PRIVATE -Wall -Wextra -Werror)
    target_compile_options(aereborn_public_audio_center PRIVATE -Wall -Wextra -Werror)
endif()
aereborn_test_group(public custom_node_tests.cpp aereborn::aereborn custom_node meter_levels)

set(device_tests device_parameters)
set(device_test_definitions)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND ALSA_FOUND)
    list(APPEND device_tests alsa_device_channel_defaults alsa_device_channel_maps alsa_device_format_selection
        device_offline_recovery
        device_callback_registration device_manual_restart device_default_offline device_format_failure)
    list(APPEND device_test_definitions AEREBORN_HAS_ALSA=1)
    if(UDEV_INCLUDE_DIR AND UDEV_LIBRARY)
        list(APPEND device_tests device_hotplug_waiting)
        list(APPEND device_test_definitions AEREBORN_HAS_UDEV=1)
    endif()
endif()
aereborn_test_group(public device_recovery_tests.cpp aereborn::aereborn ${device_tests})
target_compile_definitions(aereborn_public_device_recovery_tests PRIVATE ${device_test_definitions})
aereborn_test_group(public wav_player_tests.cpp aereborn::aereborn
    player_validation_and_lifecycle player_instances player_formats_and_repeat player_priority_and_gain
    player_recycles_files)

aereborn_test_group(bus wav_tests.cpp aereborn::aereborn
    four_channel_song_archive repeated_tracks_and_segments three_output_specs)
aereborn_test_group(bus routing_tests.cpp aereborn::aereborn
    subgroup_and_monitor parallel_pcm_algorithm live_input_switch)
aereborn_test_group(bus stream_tests.cpp aereborn::aereborn
    slow_callback_parallel_archive irregular_push_and_pull capture_gaps_keep_playback_timeline priority_mixer_silent_packets
    device_loss_and_rebind restart_shared_outputs)

aereborn_test_group(core audio_engine_tests.cpp aereborn::aereborn
    graph_constraints composite_node_id port_activity commit_failure_and_retry clock_boundary_barriers
    fractional_frames_and_ring_wrap port_mute_routing)
aereborn_test_group(core command_queue_tests.cpp aereborn::aereborn
    command_queue_sync_and_post command_queue_wake_between_batches command_queue_stop_and_concurrency
    command_queue_engine_control scope_exit_move)
aereborn_test_group(dsp plugin_tests.cpp aereborn::aereborn
    pcm_byte_values float_channel_bits matrix_and_mix_contracts matrix_and_mix_activity matrix_block_ramp
    mixer_priority_limits mixer_priority_transitions mixer_priority_single_frame_and_reset
    fractional_rate_and_antialias convert_activity_and_tail player_slots meter_samples_and_publication stateful_nodes_rejoin
    nlms_contracts_and_activity nlms_echo_and_noise_cancellation nlms_audio_center_integration)
aereborn_test_group(io backend_tests.cpp aereborn::aereborn
    endpoint_ownership_and_restart endpoint_prefill_bounds user_capture_contract user_capture_samples_and_restart
    channel_map_audio device_worker_errors device_worker_ignores_timeouts wav_seek_and_padding
    sample_clock_drift sample_clock_drift_long_periods)
aereborn_test_group(io diagnostics_tests.cpp aereborn::aereborn
    diagnostic_reports mixer_priority_diagnostics endpoint_diagnostics)
aereborn_test_group(io tx_session_tests.cpp aereborn::aereborn tx_split_deadlines)
aereborn_test_group(io network_tests.cpp "aereborn::aereborn;asio"
    network_protocol network_jitter network_jitter_histogram network_jitter_skew_and_discontinuities
    network_jitter_ols_accuracy network_jitter_ols_route_steps network_jitter_ols_timing_break
    network_jitter_ols_temperature_drift
    network_jitter_reordering network_jitter_decay
    network_clock_drift network_loopback network_shared_rx_scratch
    network_tx_periods network_tx_pacing network_tx_grid_lock network_tx_eos network_rx_eos network_eos_priority
    network_rx_periodic_refill network_rx_rate_recovery network_rx_po_watermark network_rx_priority_change
    network_rx_deadline network_rx_gap_early_plc network_rx_low_latency_steady network_rx_pending_fade
    network_rx_steady_jitter network_rx_window_recovery network_rx_overflow
    network_wsola_time_scaler network_rx_wsola_burst_recovery network_rx_delay_step_no_starvation
    network_mute_window
    network_standby_lru network_legacy_receive)
if(AEREBORN_ENABLE_OPUS)
    target_compile_definitions(aereborn_io_network_tests PRIVATE AEREBORN_TEST_OPUS=1)
    foreach(case network_opus_codec network_opus_tx network_opus_receive network_opus_loss)
        add_test(NAME io.${case} COMMAND aereborn_io_network_tests ${case})
        set_tests_properties(io.${case} PROPERTIES LABELS io TIMEOUT 20)
    endforeach()
endif()
aereborn_test_group(io diag_service_tests.cpp "aereborn::aereborn;asio"
    diag_protocol diag_snapshots diag_request_errors diag_meters diag_controls diag_invalid_frames diag_frame_timeouts
    diag_session_limit diag_dump_failures diag_write_timeout diag_inflight_shutdown diag_shutdown_stress)

if(TARGET ae-ctl)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_executable(aereborn_ae_ctl_host io/ae_ctl_host.cpp)
        target_include_directories(aereborn_ae_ctl_host PRIVATE "${PROJECT_SOURCE_DIR}/source")
        target_link_libraries(aereborn_ae_ctl_host PRIVATE aereborn::aereborn)
        foreach(case live views protocol terminal network devices meter control)
            add_test(NAME io.ae_ctl_${case} COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/io/ae_ctl_tests.py" ${case}
                "$<TARGET_FILE:ae-ctl>" "$<TARGET_FILE:aereborn_ae_ctl_host>")
            set_tests_properties(io.ae_ctl_${case} PROPERTIES LABELS io TIMEOUT 25)
        endforeach()
    endif()
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Windows")
    aereborn_test_group(io platform_tests.cpp aereborn::aereborn
        wasapi_rebind_after_open_error wasapi_device_names wasapi_capture wasapi_playback)
    set_property(TEST io.wasapi_capture io.wasapi_playback APPEND PROPERTY LABELS hardware)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND ALSA_FOUND)
    aereborn_test_group(io platform_tests.cpp aereborn::aereborn
        alsa_interleaved alsa_prefer_mmap alsa_public_endpoints alsa_capture alsa_playback)
    target_compile_definitions(aereborn_io_platform_tests PRIVATE AEREBORN_HAS_ALSA=1)
    set_property(TEST io.alsa_capture io.alsa_playback APPEND PROPERTY LABELS hardware)
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Windows" OR
   (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND ALSA_FOUND AND UDEV_INCLUDE_DIR AND UDEV_LIBRARY))
    add_executable(aereborn_io_usb_hotplug_hardware io/usb_hotplug_tests.cpp)
    target_link_libraries(aereborn_io_usb_hotplug_hardware PRIVATE aereborn::aereborn)
    target_include_directories(aereborn_io_usb_hotplug_hardware PRIVATE
        "${PROJECT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/source")
    add_test(NAME io.usb_hotplug_hardware COMMAND aereborn_io_usb_hotplug_hardware)
    set_tests_properties(io.usb_hotplug_hardware PROPERTIES LABELS "io;hardware" TIMEOUT 85 SKIP_RETURN_CODE 77)
endif()
aereborn_test_group(regression allocation_tests.cpp "aereborn::aereborn;aereborn::ctl"
    commit_allocation_rollback backend_allocation_rollback
    channel_map_allocation_failure passive_registry_allocation_rollback binding_transitions meter_edit_rollback graph_service_binding_rollback
    graph_service_allocation_rollback graph_service_live_commit_failure
    command_queue_sync_without_heap audio_center_stop_without_heap audio_center_destroy_without_heap
    audio_center_diag_startup_rollback control_allocation_failure
    render_and_passive_io_without_heap active_workers_without_heap player_render_without_heap)

add_executable(aereborn_c_api_tests public/c_api_tests.c)
set_target_properties(aereborn_c_api_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS OFF)
target_link_libraries(aereborn_c_api_tests PRIVATE aereborn::aereborn)
add_test(NAME public.c_api COMMAND aereborn_c_api_tests "${CMAKE_CURRENT_SOURCE_DIR}/data/dukou_excerpt.wav")
set_tests_properties(public.c_api PROPERTIES LABELS public TIMEOUT 20)

add_executable(aereborn_public_control_client public/control_client_tests.cpp)
target_compile_definitions(aereborn_public_control_client PRIVATE AEREBORN_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data")
target_link_libraries(aereborn_public_control_client PRIVATE aereborn::aereborn aereborn::ctl asio)
target_include_directories(aereborn_public_control_client PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support"
    "${PROJECT_SOURCE_DIR}/source")
set(control_tests control_node_names control_client_validation_and_controls control_client_live_audio_and_reconnect
    control_request_timeout)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    list(APPEND control_tests control_process_restart)
endif()
foreach(case IN LISTS control_tests)
    add_test(NAME public.${case} COMMAND aereborn_public_control_client ${case})
    set_tests_properties(public.${case} PROPERTIES LABELS public TIMEOUT 20)
endforeach()

add_executable(aereborn_c_ctl_tests public/c_ctl_tests.c)
set_target_properties(aereborn_c_ctl_tests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS OFF)
target_link_libraries(aereborn_c_ctl_tests PRIVATE aereborn::aereborn aereborn::ctl)
add_test(NAME public.c_ctl COMMAND aereborn_c_ctl_tests "${CMAKE_CURRENT_SOURCE_DIR}/data/dukou_excerpt.wav")
set_tests_properties(public.c_ctl PROPERTIES LABELS public TIMEOUT 20)

add_executable(aereborn_public_ctl_standalone public/ctl_standalone_tests.cpp)
target_link_libraries(aereborn_public_ctl_standalone PRIVATE aereborn::ctl)
add_test(NAME public.ctl_standalone COMMAND aereborn_public_ctl_standalone)
set_tests_properties(public.ctl_standalone PROPERTIES LABELS public TIMEOUT 20)

if(MSVC)
    target_compile_options(aereborn_public_control_client PRIVATE /W4 /WX)
    target_compile_options(aereborn_public_ctl_standalone PRIVATE /W4 /WX)
else()
    target_compile_options(aereborn_public_control_client PRIVATE -Wall -Wextra -Werror)
    target_compile_options(aereborn_public_ctl_standalone PRIVATE -Wall -Wextra -Werror)
endif()
