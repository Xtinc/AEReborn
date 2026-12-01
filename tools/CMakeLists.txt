if(EXISTS "${PROJECT_SOURCE_DIR}/vendor/json-3.12.0/CMakeLists.txt" AND
   EXISTS "${PROJECT_SOURCE_DIR}/vendor/json-3.12.0/include/nlohmann/json.hpp")
    message(STATUS "Using vendored nlohmann_json 3.12.0")
    FetchContent_Declare(nlohmann_json SOURCE_DIR "${PROJECT_SOURCE_DIR}/vendor/json-3.12.0")
else()
    FetchContent_Declare(nlohmann_json
        URL https://github.com/nlohmann/json/archive/refs/tags/v3.12.0.tar.gz
        URL_HASH SHA256=4b92eb0c06d10683f7447ce9406cb97cd4b453be18d7279320f7b2f025c10187
    )
endif()
set(JSON_BuildTests OFF CACHE INTERNAL "")
FetchContent_MakeAvailable(nlohmann_json)
add_subdirectory(ae-ctl)
add_subdirectory(render_graph)
