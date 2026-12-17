find_package(tl-expected CONFIG REQUIRED)

add_library(planner STATIC planner.cpp prediction.cpp)
add_library(swarm::planner ALIAS planner)
target_include_directories(planner PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_link_libraries(planner PUBLIC swarm::types model_profile tl::expected)