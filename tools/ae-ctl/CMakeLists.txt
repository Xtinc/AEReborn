add_executable(ae-ctl
    main.cpp
    ae_ctl.cpp
    diag_client.cpp
    diag_view.cpp
    term_ui.cpp
)
target_include_directories(ae-ctl PRIVATE "${PROJECT_SOURCE_DIR}/source")
target_link_libraries(ae-ctl PRIVATE aereborn::aereborn asio nlohmann_json::nlohmann_json)
