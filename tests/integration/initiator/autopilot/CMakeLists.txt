find_package(Python3 REQUIRED COMPONENTS Interpreter)

swarm_add_test(
    NAME autopilot-integration-test
    SOURCES autopilot-integration-test.cpp
    LIBS swarm::autopilot swarm::engine swarm::registry swarm::loop swarm::process
)

target_compile_definitions(autopilot-integration-test PRIVATE
    TEST_DATA_DIR="${PROJECT_SOURCE_DIR}/tests/unit/data"
    EMULATOR_SCRIPT_PATH="${PROJECT_SOURCE_DIR}/tests/integration/engine_emulator/engine.py"
    PYTHON_EXECUTABLE="${Python3_EXECUTABLE}"
)
