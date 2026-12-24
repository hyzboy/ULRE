# 示例目标的显式依赖与发行形态回归检查（在 example/ 注册后执行）。

if(NOT ULRE_ENABLE_SHADER_PROGRAM_BUILD AND TARGET ULRE.ShaderProgramBuild)
    message(FATAL_ERROR "OFF form must not define ULRE.ShaderProgramBuild")
endif()

if(NOT ULRE_ENABLE_JOLT AND TARGET ULRE.World.Physics)
    message(FATAL_ERROR "OFF form must not define ULRE.World.Physics")
endif()

get_property(_ulre_declared_example_targets GLOBAL PROPERTY ULRE_DECLARED_EXAMPLE_TARGETS)
foreach(_ulre_example_target IN LISTS _ulre_declared_example_targets)
    if(TARGET ${_ulre_example_target})
        ulre_assert_no_link(${_ulre_example_target} "ULRE::(Runtime|Engine)|ULRE_(Runtime|Engine)|ULRE\\.(Runtime|Engine)")
        if(NOT ULRE_ENABLE_SHADER_PROGRAM_BUILD)
            ulre_assert_no_link(${_ulre_example_target} "ULRE\\.ShaderProgramBuild")
        endif()
    endif()
endforeach()

if(ULRE_ENABLE_TESTS_GATES)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    set(_ulre_example_dependency_script "${CMAKE_CURRENT_SOURCE_DIR}/gate/boundary/check_example_dependencies.py")
    if(Python3_Interpreter_FOUND AND EXISTS "${_ulre_example_dependency_script}")
        execute_process(
            COMMAND "${Python3_EXECUTABLE}" "${_ulre_example_dependency_script}" --repo-root "${CMAKE_CURRENT_SOURCE_DIR}"
            RESULT_VARIABLE _ulre_example_dependency_result
            OUTPUT_VARIABLE _ulre_example_dependency_output
            ERROR_VARIABLE _ulre_example_dependency_error
        )
        if(NOT _ulre_example_dependency_result EQUAL 0)
            message(FATAL_ERROR "Example dependency check failed:\n${_ulre_example_dependency_output}${_ulre_example_dependency_error}")
        endif()
        message(STATUS "${_ulre_example_dependency_output}")
        add_custom_target(ULRE.ExampleDependencyCheck
            COMMAND "${Python3_EXECUTABLE}" "${_ulre_example_dependency_script}" --repo-root "${CMAKE_CURRENT_SOURCE_DIR}"
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
            COMMENT "Checking example target dependency declarations")
        if(BUILD_TESTING)
            add_test(NAME example_dependency_check
                COMMAND "${Python3_EXECUTABLE}" "${_ulre_example_dependency_script}" --repo-root "${CMAKE_CURRENT_SOURCE_DIR}")
            set_tests_properties(example_dependency_check PROPERTIES LABELS "architecture")
        endif()
    elseif(DEFINED ENV{CI} OR DEFINED ENV{GITHUB_ACTIONS})
        message(FATAL_ERROR "Python3 is required for example dependency checks in CI.")
    else()
        message(WARNING "Python3 not found; example dependency source checker is unavailable locally (CMake target-link checks remain active).")
    endif()
endif()
