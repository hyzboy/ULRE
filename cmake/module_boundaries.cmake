# Architecture boundary checks for split Render/Scene/ECS targets.

foreach(_legacy_target ULRE.GraphicsContracts ULRE.Vulkan ULRE.SceneGraph ULRE.ECS)
    if(TARGET ${_legacy_target})
        message(FATAL_ERROR "Legacy aggregate target is forbidden: ${_legacy_target}")
    endif()
endforeach()

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/module_link_checks.cmake")

ulre_assert_no_link(ULRE.Render.Contracts "ULRE\\.(Render\\.Vulkan|Scene\\.|ECS)")
ulre_assert_no_link(ULRE.Render.Vulkan "ULRE\\.(ECS|Scene\\.|Render\\.DebugBridge)")
ulre_assert_no_link(ULRE.Scene.Core "ULRE\\.(Render\\.Vulkan|Render\\.DebugBridge|Scene\\.Assets|Scene\\.Vulkan|ECS)")
ulre_assert_no_link(ULRE.Scene.Assets "ULRE\\.(Render\\.Vulkan|Render\\.DebugBridge|Scene\\.Vulkan|ECS)")
# ECS.Core may depend on the header-only backend-neutral Render.Contracts (e.g. ViewportInfo).
ulre_assert_no_link(ULRE.ECS.Core "ULRE\\.(Render\\.(Vulkan|DebugBridge)|RENDER\\.|Scene\\.)")
ulre_assert_no_link(ULRE.ECS.Render "ULRE\\.(Render\\.Vulkan|Render\\.DebugBridge|Scene\\.Vulkan)")

find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    set(_boundary_script "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_module_boundaries.py")
    execute_process(
        COMMAND "${Python3_EXECUTABLE}" "${_boundary_script}" --repo-root "${CMAKE_CURRENT_SOURCE_DIR}"
        RESULT_VARIABLE _boundary_result
        OUTPUT_VARIABLE _boundary_output
        ERROR_VARIABLE _boundary_error
    )
    if(NOT _boundary_result EQUAL 0)
        message(FATAL_ERROR "Module include boundary check failed:\n${_boundary_output}${_boundary_error}")
    endif()
    message(STATUS "${_boundary_output}")
    add_custom_target(ULRE.ModuleBoundaryCheck
        COMMAND "${Python3_EXECUTABLE}" "${_boundary_script}" --repo-root "${CMAKE_CURRENT_SOURCE_DIR}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Checking Render/Scene/ECS include boundaries")
    if(BUILD_TESTING)
        add_test(NAME module_boundary_check
            COMMAND "${Python3_EXECUTABLE}" "${_boundary_script}" --repo-root "${CMAKE_CURRENT_SOURCE_DIR}")
        set_tests_properties(module_boundary_check PROPERTIES LABELS "architecture")
    endif()
else()
    if(DEFINED ENV{CI} OR DEFINED ENV{GITHUB_ACTIONS})
        message(FATAL_ERROR "Python3 is required for module boundary checks in CI.")
    endif()
    message(WARNING "Python3 not found; include-boundary checker target is unavailable locally (CMake target-link checks remain active).")
endif()
