if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_executable(scope-probe scope-probe.cpp)
    target_link_libraries(scope-probe PRIVATE swarm::process)
    add_test(NAME systemd-memory-scope
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/memory-scope-test.py"
                "$<TARGET_FILE:scope-probe>" "$<TARGET_FILE:swarm>")
    set_tests_properties(systemd-memory-scope PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
    add_test(NAME systemd-create-e2e
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/create-e2e-test.py"
                "$<TARGET_FILE:swarm>")
    set_tests_properties(systemd-create-e2e PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
endif()
