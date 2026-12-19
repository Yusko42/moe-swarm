find_package(Boost REQUIRED)
find_package(Threads REQUIRED)

add_library(neighbor STATIC join_options.cpp join_command.cpp console/console.cpp)
target_link_libraries(neighbor PUBLIC Boost::boost Threads::Threads)
target_include_directories(neighbor PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(neighbor PUBLIC swarm::types)

if(TARGET swarm::process)
    target_link_libraries(neighbor PRIVATE swarm::process)
    add_subdirectory(agent)
    target_sources(neighbor PRIVATE join_runtime.cpp)
    target_link_libraries(neighbor PRIVATE swarm::agent swarm::measure swarm::auth)
endif()

if(WIN32)
    target_link_libraries(neighbor PRIVATE iphlpapi ws2_32)
endif()
