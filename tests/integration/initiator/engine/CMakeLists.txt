find_package(nlohmann_json CONFIG REQUIRED)
find_package(Boost REQUIRED)
find_package(tl-expected CONFIG REQUIRED)
find_package(Python3 REQUIRED COMPONENTS Interpreter)

add_executable(engine-emulator-test
    engine-emulator-test.cpp
)

target_link_libraries(engine-emulator-test
    PRIVATE
        swarm::engine
        swarm::process
        swarm::net
        swarm::dispatcher
        swarm::types
        Boost::headers
        nlohmann_json::nlohmann_json
        tl::expected
        GTest::gtest_main
)

target_compile_features(engine-emulator-test PRIVATE cxx_std_20)

target_compile_definitions(engine-emulator-test PRIVATE
    EMULATOR_SCRIPT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/../../engine_emulator/engine.py"
)

target_compile_definitions(engine-emulator-test PRIVATE
    EMULATOR_SCRIPT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/../../engine_emulator/engine.py"
    PYTHON_EXECUTABLE="${Python3_EXECUTABLE}"
)

gtest_discover_tests(engine-emulator-test)