# Tests are quarantined here and only configured when ULRE_ENABLE_TESTS_GATES=ON.
if(NOT ULRE_ENABLE_TESTS_GATES)
    return()
endif()

add_subdirectory(ecs)
add_subdirectory(render/planning)
add_subdirectory(world_assembly)
add_subdirectory(asset_runtime)
