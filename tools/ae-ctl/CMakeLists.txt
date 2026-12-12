add_executable(ae-ctl
    ae_ctl.cpp
    diag_client.cpp
    diag_snapshot.cpp
    diag_format.cpp
    diag_network.cpp
    diag_nodes.cpp
    diag_view.cpp
    term_input.cpp
    term_ui.cpp
)
target_include_directories(ae-ctl PRIVATE "${PROJECT_SOURCE_DIR}/source")
target_link_libraries(ae-ctl PRIVATE aereborn::aereborn asio nlohmann_json::nlohmann_json)
