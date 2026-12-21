add_library(test_center STATIC support/test_center.cpp)
target_include_directories(test_center PRIVATE "${PROJECT_SOURCE_DIR}/source")
target_link_libraries(test_center PUBLIC aereborn_support)

function(aereborn_test_group group source)
    get_filename_component(suite "${source}" NAME_WE)
    set(target aereborn_${group}_${suite})
    add_executable(${target} ${group}/${source})
    target_link_libraries(${target} PRIVATE test_center)
    target_include_directories(${target} PRIVATE "${PROJECT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/source")
    foreach(case IN LISTS ARGN)
        set(name ${group}.${case})
        if(suite STREQUAL "audio_center_tests" AND NOT case STREQUAL "audio_host")
            set(name app.audio_center_${case})
        endif()
        add_test(NAME ${name} COMMAND ${target} ${case})
        set_tests_properties(${name} PROPERTIES LABELS ${group} TIMEOUT 20 SKIP_RETURN_CODE 77)
    endforeach()
endfunction()

aereborn_test_group(app audio_center_tests.cpp audio_host
    channel_map wav_routing_and_conversion live_control_and_cleanup concurrency_and_teardown
    callback_parameters callback_mix_and_diagnostics callback_explicit_conversion callback_live_control
    callback_isolation_and_drain push_pull_parameters push_pull_pcm push_pull_conversion
    push_pull_priority push_pull_concurrency push_pull_during_control_wait)
set(control_tests control_node_names control_client_validation_and_controls control_client_live_audio_and_reconnect
    control_request_timeout)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    list(APPEND control_tests control_process_restart)
endif()
aereborn_test_group(app control_client_tests.cpp ${control_tests})
foreach(target aereborn_app_audio_center_tests aereborn_app_control_client_tests)
    target_compile_definitions(${target} PRIVATE AEREBORN_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data")
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /WX)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Werror)
    endif()
endforeach()

aereborn_test_group(app custom_node_tests.cpp custom_node meter_levels)
aereborn_test_group(app user_dsp_tests.cpp dsp_isolation dsp_exception dsp_fractional)

set(device_tests device_parameters)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    list(APPEND device_tests alsa_device_channel_defaults alsa_device_channel_maps alsa_device_format_selection
        device_offline_recovery device_callback_registration device_manual_restart device_default_offline
        device_format_failure device_hotplug_waiting)
endif()
aereborn_test_group(app device_recovery_tests.cpp ${device_tests})
aereborn_test_group(app wav_player_tests.cpp
    player_validation_and_lifecycle player_instances player_formats_and_repeat player_priority_and_gain
    player_recycles_files)

aereborn_test_group(bus wav_tests.cpp
    four_channel_song_archive repeated_tracks_and_segments three_output_specs)
target_compile_definitions(aereborn_bus_wav_tests PRIVATE AEREBORN_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data")
aereborn_test_group(bus routing_tests.cpp
    subgroup_and_monitor parallel_pcm_algorithm live_input_switch)
aereborn_test_group(bus stream_tests.cpp
    slow_callback_parallel_archive irregular_push_and_pull capture_gaps_keep_playback_timeline priority_mixer_silent_packets
    device_loss_and_rebind restart_shared_outputs)

aereborn_test_group(core graph_compiler_tests.cpp compile_schedule buffer_lifetimes separate_pools pool_limits detached_plan)
aereborn_test_group(core audio_engine_tests.cpp
    graph_constraints composite_node_id port_activity commit_failure_and_retry clock_boundary_barriers
    fractional_frames_and_ring_wrap port_mute_routing)
aereborn_test_group(core command_queue_tests.cpp
    command_queue_sync_and_post command_queue_wake_between_batches command_queue_stop_and_concurrency
    command_queue_engine_control scope_exit_move)
aereborn_test_group(dsp plugin_tests.cpp
    pcm_byte_values float_channel_bits matrix_and_mix_contracts matrix_and_mix_activity matrix_block_ramp
    mixer_priority_limits mixer_priority_transitions mixer_priority_single_frame_and_reset
    delay_timing fractional_rate_and_antialias convert_activity_and_tail player_slots meter_samples_and_publication stateful_nodes_rejoin
    nlms_contracts_and_activity nlms_echo_and_noise_cancellation nlms_audio_center_integration)
aereborn_test_group(io backend_tests.cpp
    endpoint_ownership_and_restart endpoint_prefill_bounds user_capture_contract user_capture_samples_and_restart
    channel_map_audio device_worker_errors device_worker_ignores_timeouts wav_seek_and_padding
    sample_clock_drift sample_clock_drift_long_periods)
aereborn_test_group(io diagnostics_tests.cpp
    diagnostic_reports mixer_priority_diagnostics endpoint_diagnostics)
aereborn_test_group(io tx_session_tests.cpp tx_split_deadlines)
set(network_tests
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
    network_source_identity network_standby_lru network_legacy_receive)
if(AEREBORN_ENABLE_OPUS)
    list(APPEND network_tests network_opus_codec network_opus_tx network_opus_receive network_opus_loss)
endif()
aereborn_test_group(io network_tests.cpp ${network_tests})
if(AEREBORN_ENABLE_OPUS)
    target_compile_definitions(aereborn_io_network_tests PRIVATE AEREBORN_TEST_OPUS=1)
endif()
aereborn_test_group(io diag_service_tests.cpp
    diag_protocol diag_journal diag_snapshots diag_request_errors diag_meters diag_controls diag_invalid_frames diag_frame_timeouts
    diag_session_limit diag_dump_failures diag_write_timeout diag_inflight_shutdown diag_shutdown_stress)

if(TARGET ae-ctl)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_executable(aereborn_ae_ctl_host io/ae_ctl_host.cpp)
        target_include_directories(aereborn_ae_ctl_host PRIVATE "${PROJECT_SOURCE_DIR}/source")
        target_link_libraries(aereborn_ae_ctl_host PRIVATE test_center)
        foreach(case live views protocol terminal network devices meter control routing dsp)
            add_test(NAME io.ae_ctl_${case} COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/io/ae_ctl_tests.py" ${case}
                "$<TARGET_FILE:ae-ctl>" "$<TARGET_FILE:aereborn_ae_ctl_host>")
            set_tests_properties(io.ae_ctl_${case} PROPERTIES LABELS io TIMEOUT 25)
        endforeach()
        foreach(case automatic all_ports backend player network matrix mute_and_suppression parallel invalid mixed
                     reference meter names dump)
            add_test(NAME io.ae_ctl_svg_${case} COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/io/ae_ctl_svg_tests.py" "$<TARGET_FILE:ae-ctl>" Renderer.test_${case})
            set_tests_properties(io.ae_ctl_svg_${case} PROPERTIES LABELS "io;svg" TIMEOUT 25)
        endforeach()
    endif()
endif()
if(WIN32)
    aereborn_test_group(io platform_tests.cpp
        wasapi_rebind_after_open_error wasapi_device_names wasapi_capture wasapi_playback)
    set_property(TEST io.wasapi_capture io.wasapi_playback APPEND PROPERTY LABELS hardware)
else()
    aereborn_test_group(io platform_tests.cpp
        alsa_interleaved alsa_prefer_mmap alsa_public_endpoints alsa_capture alsa_playback)
    set_property(TEST io.alsa_capture io.alsa_playback APPEND PROPERTY LABELS hardware)
endif()
add_executable(aereborn_io_usb_hotplug_hardware io/usb_hotplug_tests.cpp)
target_link_libraries(aereborn_io_usb_hotplug_hardware PRIVATE test_center)
target_include_directories(aereborn_io_usb_hotplug_hardware PRIVATE
    "${PROJECT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/source")
add_test(NAME io.usb_hotplug_hardware COMMAND aereborn_io_usb_hotplug_hardware)
set_tests_properties(io.usb_hotplug_hardware PROPERTIES LABELS "io;hardware" TIMEOUT 85 SKIP_RETURN_CODE 77)
aereborn_test_group(regression allocation_tests.cpp
    commit_allocation_rollback backend_allocation_rollback
    channel_map_allocation_failure passive_registry_allocation_rollback binding_transitions meter_edit_rollback graph_service_binding_rollback
    graph_service_allocation_rollback graph_service_live_commit_failure
    command_queue_sync_without_heap audio_center_stop_without_heap audio_center_destroy_without_heap
    audio_center_diag_startup_rollback control_allocation_failure
    render_and_passive_io_without_heap active_workers_without_heap player_render_without_heap
    network_io_without_heap)

foreach(suite c_api c_ctl ctl_standalone)
    set(target aereborn_${suite}_tests)
    add_executable(${target} public/${suite}_tests.c)
    set_target_properties(${target} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS OFF)
    target_link_libraries(${target} PRIVATE aereborn::aereborn)
    set(args)
    if(NOT suite STREQUAL "ctl_standalone")
        list(APPEND args "${CMAKE_CURRENT_SOURCE_DIR}/data/dukou_excerpt.wav")
    endif()
    add_test(NAME public.${suite} COMMAND ${target} ${args})
    set_tests_properties(public.${suite} PROPERTIES LABELS public TIMEOUT 20)
endforeach()

add_executable(aereborn_dsp_exception_tests public/dsp_exception_tests.cpp)
target_link_libraries(aereborn_dsp_exception_tests PRIVATE aereborn::aereborn Threads::Threads)
add_test(NAME public.dsp_exception COMMAND aereborn_dsp_exception_tests)
set_tests_properties(public.dsp_exception PROPERTIES LABELS public TIMEOUT 10)

if(AEREBORN_BUILD_SHARED AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_NM)
    add_test(NAME public.exports COMMAND "${CMAKE_COMMAND}"
        "-DNM=${CMAKE_NM}" "-DLIB=$<TARGET_FILE:aereborn>" "-DINCLUDE_DIR=${PROJECT_SOURCE_DIR}/include"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/public/exports.cmake")
    set_tests_properties(public.exports PROPERTIES LABELS public)
endif()
