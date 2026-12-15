if(AEREBORN_BUILD_CLI)
    aereborn_declare_vendor(nlohmann_json json-3.12.0 include/nlohmann/json.hpp
        https://github.com/nlohmann/json/archive/refs/tags/v3.12.0.tar.gz
        4b92eb0c06d10683f7447ce9406cb97cd4b453be18d7279320f7b2f025c10187)
    set(JSON_BuildTests OFF)
    set(JSON_Install OFF)
    FetchContent_MakeAvailable(nlohmann_json)
    add_subdirectory(ae-ctl)
endif()
if(AEREBORN_BUILD_RENDER_GRAPH)
    add_subdirectory(render_graph)
endif()
