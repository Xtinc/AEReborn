find_program(AEREBORN_NODE NAMES node nodejs)
if(CMAKE_CROSSCOMPILING)
    message(FATAL_ERROR "Cannot build render_graph: packaging requires a native Linux or Windows build")
elseif(NOT AEREBORN_NODE)
    message(FATAL_ERROR "Cannot build render_graph: Node.js was not found")
elseif(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/node_modules/esbuild/package.json")
    message(FATAL_ERROR "Cannot build render_graph: run npm --prefix tools/render_graph ci first")
endif()

set(output_dir "${CMAKE_CURRENT_BINARY_DIR}")
if(CMAKE_RUNTIME_OUTPUT_DIRECTORY)
    set(output_dir "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
endif()
set(renderer "${output_dir}/render_graph${CMAKE_EXECUTABLE_SUFFIX}")
add_custom_command(OUTPUT "${renderer}"
    COMMAND "${CMAKE_COMMAND}" -E env
        "AEREBORN_RENDER_GRAPH_BUILD_DIR=${PROJECT_BINARY_DIR}"
        "AEREBORN_RENDER_GRAPH_OUTPUT_DIR=${output_dir}"
        "${AEREBORN_NODE}" build_exe.js
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    DEPENDS build_exe.js render_graph_exe.mjs render_graph.js graph_cards.js
            graph_layout.js graph_snapshot.js graph_svg.js package-lock.json
    VERBATIM)
add_custom_target(render_graph ALL DEPENDS "${renderer}")
