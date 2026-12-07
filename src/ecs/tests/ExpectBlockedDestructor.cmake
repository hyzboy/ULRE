foreach(mode IN ITEMS ecs world table graphics)
    execute_process(
        COMMAND "${TEST_EXECUTABLE}" "--blocked-${mode}"
        RESULT_VARIABLE result
        TIMEOUT 15)
    if(NOT result STREQUAL "3" AND NOT result STREQUAL "Subprocess aborted")
        message(FATAL_ERROR "Blocked ${mode} destructor did not abort as expected: ${result}")
    endif()
endforeach()
