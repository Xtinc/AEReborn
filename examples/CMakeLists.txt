add_executable(play_mix play_mix.cpp)
target_link_libraries(play_mix PRIVATE aereborn::aereborn)
target_compile_definitions(play_mix PRIVATE AEREBORN_TEST_DATA="${PROJECT_SOURCE_DIR}/tests/data")

add_executable(clocked_graph clocked_graph.cpp)
target_link_libraries(clocked_graph PRIVATE aereborn_test_plugins)
target_include_directories(clocked_graph PRIVATE "${PROJECT_SOURCE_DIR}")

add_executable(wave_test wav_routing.cpp)
target_link_libraries(wave_test PRIVATE aereborn_test_plugins)
target_include_directories(wave_test PRIVATE "${PROJECT_SOURCE_DIR}")
