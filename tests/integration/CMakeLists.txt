if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(Threads REQUIRED)
    swarm_add_test(
        NAME cgroup-test
        SOURCES cgroup-test.cpp
        LIBS swarm::process
    )
    swarm_add_test(
        NAME process-test
        SOURCES process-test.cpp
        LIBS swarm::process Threads::Threads
    )

    add_subdirectory(initiator/engine)
    add_subdirectory(initiator/autopilot)
endif()
