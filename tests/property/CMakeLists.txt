swarm_add_test(
        NAME planner-property-test
        SOURCES planner-property-test.cpp
        LIBS swarm::planner
)

swarm_add_test(
        NAME planner-prediction-test
        SOURCES planner-prediction-test.cpp
        LIBS swarm::planner
)
target_compile_definitions(planner-prediction-test PRIVATE
        PLANNER_GGUF_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../unit/data/gguf"
)