find_package(Boost REQUIRED)
find_package(Threads REQUIRED)
find_package(CLI11 REQUIRED)

add_library(neighbor STATIC join_options.cpp join_command.cpp console/console.cpp)
target_link_libraries(neighbor PUBLIC Boost::boost Threads::Threads)
target_include_directories(neighbor PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(neighbor PUBLIC swarm::types)
target_link_libraries(neighbor PRIVATE CLI11::CLI11)

if(TARGET swarm::process)
    target_link_libraries(neighbor PRIVATE swarm::process)
    add_subdirectory(agent)
    # Keep swarm::net's BOOST_ASIO_NO_DEPRECATED local to the agent integration.
    add_library(neighbor_runtime OBJECT join_runtime.cpp)
    target_link_libraries(neighbor_runtime PRIVATE swarm::agent swarm::measure swarm::auth)
    target_link_libraries(neighbor PRIVATE neighbor_runtime)
endif()

if(WIN32)
    target_link_libraries(neighbor PRIVATE iphlpapi ws2_32)
endif()
