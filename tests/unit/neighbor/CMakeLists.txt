add_subdirectory(console)

if(TARGET swarm::agent)
    add_subdirectory(agent)
endif()
