find_package(CLI11 REQUIRED)

add_subdirectory(types)
add_subdirectory(log)
add_subdirectory(auth)
add_subdirectory(net)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_subdirectory(process)
    add_subdirectory(measure)
endif()

add_subdirectory(initiator)
add_subdirectory(neighbor)

add_executable(swarm main.cpp)
target_compile_definitions(swarm PRIVATE SWARM_VERSION="v${PROJECT_VERSION}")
target_link_libraries(swarm PRIVATE CLI11::CLI11 initiator)
target_link_libraries(swarm PRIVATE CLI11::CLI11 neighbor)
target_link_libraries(swarm PRIVATE model_profile)

if(EXISTS "${CMAKE_SOURCE_DIR}/ui/package.json" AND EXISTS "${CMAKE_SOURCE_DIR}/ui/dist")
    add_custom_command(TARGET swarm POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${CMAKE_SOURCE_DIR}/ui/dist"
                "$<TARGET_FILE_DIR:swarm>/ui"
        COMMENT "Copying UI static files next to swarm"
    )
endif()

if(TARGET swarm::process)
    target_link_libraries(swarm PRIVATE swarm::process)
endif()