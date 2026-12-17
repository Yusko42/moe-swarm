find_package(nlohmann_json CONFIG REQUIRED)
find_package(Boost REQUIRED)
find_package(tl-expected CONFIG REQUIRED)

add_library(swarm_http STATIC
    src/http_server.cpp
    src/http_application.cpp
    src/agent_protocol.cpp
    src/chat_protocol.cpp
    src/state_json.cpp
    src/static_files.cpp
    src/registry_backend.cpp
    src/dispatcher_backend.cpp
    src/stubs.cpp
)
add_library(swarm::http ALIAS swarm_http)

target_include_directories(swarm_http
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/.."
)
target_link_libraries(swarm_http
    PUBLIC
        swarm::types
        swarm::net
        swarm::dispatcher
        swarm::registry
        Boost::boost
        tl::expected
        nlohmann_json::nlohmann_json
)

if(EXISTS "${CMAKE_SOURCE_DIR}/ui/package.json")
    target_compile_definitions(swarm_http PRIVATE SWARM_UI_DIST_DIR="${CMAKE_SOURCE_DIR}/ui/dist")
endif()
