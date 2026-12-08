find_package(CLI11 REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(Boost REQUIRED)
find_package(Threads REQUIRED)

# httplib-based HTTP server is implemented with POSIX headers (arpa/inet.h,
# ifaddrs.h) and is built on Linux only until the migration to swarm::net.
set(INITIATOR_SOURCES
    create_options.cpp
    create_command.cpp
    registry/node_registry.cpp
    http/http_server.cpp
    loop/timer_service.cpp
)

if(NOT WIN32)
    find_package(httplib CONFIG REQUIRED)
    list(APPEND INITIATOR_SOURCES http/http_server.cpp)
endif()

add_library(initiator STATIC ${INITIATOR_SOURCES})
target_include_directories(initiator PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(initiator
    PUBLIC  swarm::types
            Boost::boost                    # header-only
            Threads::Threads
    PRIVATE CLI11::CLI11
            nlohmann_json::nlohmann_json
)

if(NOT WIN32)
    target_link_libraries(initiator PRIVATE httplib::httplib)
endif()
add_subdirectory(model_profile)
