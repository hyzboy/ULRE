# Gates are quarantined here and only configured when ULRE_ENABLE_TESTS_GATES=ON.
if(NOT ULRE_ENABLE_TESTS_GATES)
    return()
endif()

add_subdirectory(boundary)
add_subdirectory(domain)
if(ULRE_ENABLE_SHADER_PROGRAM_BUILD)
    add_subdirectory(shader)
endif()
add_subdirectory(examples)
