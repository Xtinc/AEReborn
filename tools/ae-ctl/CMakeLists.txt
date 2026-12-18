add_executable(ae-ctl
    ae_ctl.cpp
    diag_snapshot.cpp
    diag_format.cpp
    diag_network.cpp
    diag_nodes.cpp
    diag_view.cpp
    graph_cards.cpp
    graph_edits.cpp
    graph_layout.cpp
    graph_routing.cpp
    graph_svg.cpp
    term_input.cpp
    term_ui.cpp
)
target_include_directories(ae-ctl PRIVATE "${PROJECT_SOURCE_DIR}/source")
target_compile_definitions(ae-ctl PRIVATE AEREBORN_VERSION="${PROJECT_VERSION}")
target_link_libraries(ae-ctl PRIVATE aereborn_support nlohmann_json::nlohmann_json)
if(MSVC)
    target_compile_options(ae-ctl PRIVATE /utf-8)
endif()
aereborn_runtime(ae-ctl)
