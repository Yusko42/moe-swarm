find_package(CLI11 REQUIRED)

add_subdirectory(types)
add_subdirectory(net)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_subdirectory(process)
    add_subdirectory(measure)
endif()

add_subdirectory(initiator)
add_subdirectory(neighbor)

add_executable(swarm main.cpp)
target_link_libraries(swarm PRIVATE CLI11::CLI11 initiator)
target_link_libraries(swarm PRIVATE CLI11::CLI11 neighbor)
target_link_libraries(swarm PRIVATE model_profile)

if(TARGET swarm::process)
    target_link_libraries(swarm PRIVATE swarm::process)
endif()