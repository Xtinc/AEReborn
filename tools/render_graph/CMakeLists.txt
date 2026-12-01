if(NOT CMAKE_HOST_SYSTEM_NAME MATCHES "^(Linux|Windows)$")
    return()
endif()

find_program(AEREBORN_NODE NAMES node nodejs)
if(NOT AEREBORN_NODE)
    message(STATUS "AEReborn skipped the render_graph target because Node.js was not found")
    return()
endif()

set(renderer render_graph)
if(CMAKE_HOST_WIN32)
    set(renderer render_graph.exe)
endif()

add_custom_target(render_graph
    COMMAND ${CMAKE_COMMAND} -E env
        "AEREBORN_RENDER_GRAPH_BUILD_DIR=${PROJECT_BINARY_DIR}"
        "AEREBORN_RENDER_GRAPH_OUTPUT_DIR=${CMAKE_CURRENT_BINARY_DIR}"
        "${AEREBORN_NODE}" build_exe.js
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    BYPRODUCTS "${CMAKE_CURRENT_BINARY_DIR}/${renderer}"
    USES_TERMINAL
    VERBATIM
)
