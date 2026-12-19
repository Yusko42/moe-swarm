if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_executable(scope-probe scope-probe.cpp)
    target_link_libraries(scope-probe PRIVATE swarm::process)
    add_test(NAME systemd-memory-scope
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/memory-scope-test.py"
                "$<TARGET_FILE:scope-probe>" "$<TARGET_FILE:swarm>")
    set_tests_properties(systemd-memory-scope PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)

    add_executable(m04b-engine m04b-engine.cpp)
    target_link_libraries(m04b-engine PRIVATE swarm::process)
    add_executable(m04b-node m04b-node.cpp)
    add_executable(m04b-cli m04b-cli.cpp)
    target_link_libraries(m04b-cli PRIVATE swarm::process)
    find_package(Threads REQUIRED)
    target_link_libraries(m04b-node PRIVATE initiator swarm::process Threads::Threads)
    add_test(NAME systemd-m04b
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/m04b.py"
                "$<TARGET_FILE:m04b-node>" "$<TARGET_FILE:m04b-engine>")
    add_test(NAME systemd-m04b-cli
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/m04b-cli-test.py"
                "$<TARGET_FILE:m04b-cli>" "$<TARGET_FILE:m04b-engine>" "$<TARGET_FILE:swarm>")
    set_tests_properties(systemd-m04b systemd-m04b-cli PROPERTIES
        SKIP_RETURN_CODE 77 TIMEOUT 40 LABELS "systemd" RESOURCE_LOCK m04b_memory_pressure)
endif()
