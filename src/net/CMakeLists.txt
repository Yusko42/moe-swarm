cmake_minimum_required(VERSION 3.22)

find_package(Boost CONFIG REQUIRED)

add_library(swarm_net STATIC
    src/error.cpp
    src/endpoint.cpp
    src/interfaces.cpp
    src/socket_options.cpp
    src/http_types.cpp
    src/router.cpp
    src/sse.cpp
    src/sse_stream.cpp
    src/rate_limiter.cpp
    src/http_server.cpp
    src/http_client.cpp
)
add_library(swarm::net ALIAS swarm_net)

target_include_directories(swarm_net PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(swarm_net PUBLIC swarm::types)
target_compile_definitions(swarm_net PUBLIC BOOST_ASIO_NO_DEPRECATED)

if(TARGET Boost::headers)
    target_link_libraries(swarm_net PUBLIC Boost::headers)
elseif(TARGET Boost::boost)
    target_link_libraries(swarm_net PUBLIC Boost::boost)
else()
    message(FATAL_ERROR "Boost CMake package does not provide Boost::headers or Boost::boost")
endif()

# Boost.System is header-only since 1.69; link the target when the package
# still exports it (non-header-only Conan builds do).
if(TARGET Boost::system)
    target_link_libraries(swarm_net PUBLIC Boost::system)
endif()

if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 12)
    target_compile_options(swarm_net PUBLIC -fcoroutines)
endif()

if(WIN32)
    target_link_libraries(swarm_net PUBLIC ws2_32 mswsock iphlpapi)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(swarm_net PUBLIC Threads::Threads)
endif()
