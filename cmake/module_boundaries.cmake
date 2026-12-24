# Architecture boundary checks for split Render/Scene/ECS targets.

foreach(_legacy_target ULRE.GraphicsContracts ULRE.Vulkan ULRE.SceneGraph ULRE.ECS)
    if(TARGET ${_legacy_target})
        message(FATAL_ERROR "Legacy aggregate target is forbidden: ${_legacy_target}")
    endif()
endforeach()

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/module_link_checks.cmake")

# Base layers must not link upward into product assembly or aliases.
set(_ulre_no_assembly_upward "ULRE::(Runtime|Engine)|ULRE\\.(WorldAssembly|Work|Runtime|Engine|ModuleBoundaryCheck)")

ulre_assert_no_link(ULRE.Render.Contracts "ULRE\\.(Render\\.Vulkan|Scene\\.|ECS)|${_ulre_no_assembly_upward}")
ulre_assert_no_link(ULRE.ShaderRuntimeContract "ULRE\\.(Render\\.|Scene\\.|ECS|ShaderMaterialData|ShaderCompiler|ShaderProgramBuild)|${_ulre_no_assembly_upward}")
ulre_assert_no_link(ULRE.ShaderMaterialData "ULRE\\.(Render\\.(Vulkan|DebugBridge)|Scene\\.|ECS|ShaderCompiler|ShaderProgramBuild)|${_ulre_no_assembly_upward}")
ulre_assert_no_link(ULRE.ShaderCompiler "ULRE\\.(Render\\.(Vulkan|DebugBridge)|Scene\\.Vulkan|ECS|ShaderProgramBuild)|${_ulre_no_assembly_upward}")
if(TARGET ULRE.ShaderProgramBuild)
    ulre_assert_no_link(ULRE.ShaderProgramBuild "ULRE\\.(Render\\.(Vulkan|DebugBridge)|Scene\\.Vulkan|ECS)|${_ulre_no_assembly_upward}")
endif()
ulre_assert_no_link(ULRE.Render.Vulkan "ULRE\\.(ECS|Scene\\.|Render\\.DebugBridge|ShaderMaterialData|ShaderProgramBuild|ShaderCompiler)|${_ulre_no_assembly_upward}")
if(TARGET ULRE.Render.DebugBridge)
    ulre_assert_no_link(ULRE.Render.DebugBridge "ULRE\\.(ShaderMaterialData|ShaderProgramBuild|ShaderCompiler)|${_ulre_no_assembly_upward}")
endif()
ulre_assert_no_link(ULRE.Scene.Core "ULRE\\.(Render\\.Vulkan|Render\\.DebugBridge|Scene\\.Assets|Scene\\.Vulkan|ECS)|${_ulre_no_assembly_upward}")
ulre_assert_no_link(ULRE.Asset.Data "ULRE\\.(Render\\.Vulkan|Render\\.DebugBridge|Scene\\.Vulkan|ECS)|${_ulre_no_assembly_upward}")
ulre_assert_no_link(ULRE.Scene.Vulkan "ULRE\\.(ECS|Render\\.DebugBridge)|${_ulre_no_assembly_upward}")
# ECS.Core may depend on the header-only backend-neutral Render.Contracts (e.g. ViewportInfo).
ulre_assert_no_link(ULRE.ECS.Core "ULRE\\.(World\\.|Render\\.(Vulkan|DebugBridge)|RENDER\\.|Scene\\.)|${_ulre_no_assembly_upward}")
ulre_assert_no_link(ULRE.ECS.Render "ULRE\\.(Render\\.Vulkan|Render\\.DebugBridge|Scene\\.Vulkan|World\\.Physics)|Jolt::|${_ulre_no_assembly_upward}")
ulre_assert_no_link(ULRE.ECS.Render.Vulkan "ULRE\\.World\\.Physics|Jolt::|${_ulre_no_assembly_upward}")
ulre_assert_no_link(ULRE.Render.CullDiagnostics "ULRE\\.(ECS\\.|Render\\.(Vulkan|DebugBridge)|Scene\\.Vulkan)|${_ulre_no_assembly_upward}")
# 组装层自身也不得向上链接 Runtime/Engine/Work 等聚合目标；仅允许其声明的基础模块。
ulre_assert_no_link(ULRE.WorldAssembly "ULRE::(Runtime|Engine)|ULRE\\.(Work|Runtime|Engine|ModuleBoundaryCheck)")

# Future domain targets are checked as soon as their target exists. Missing
# targets are allowed so each migration package can introduce its own boundary.
function(_ulre_assert_optional_no_link target forbidden)
    if(TARGET ${target})
        ulre_assert_no_link(${target} "${forbidden}")
    endif()
endfunction()

# Data planning must remain usable by offline tools without device/runtime layers.
_ulre_assert_optional_no_link(ULRE.Asset.Data "ULRE\\.(Scene\\.(Vulkan)|ECS|Render\\.(Vulkan|DebugBridge)|ShaderCompiler|ShaderProgramBuild)|${_ulre_no_assembly_upward}")
_ulre_assert_optional_no_link(ULRE.Asset.Runtime "ULRE\\.(Scene\\.Vulkan|ECS|Render\\.(Vulkan|DebugBridge)|ShaderCompiler|ShaderProgramBuild)|${_ulre_no_assembly_upward}")
_ulre_assert_optional_no_link(ULRE.World.Core "ULRE\\.(Render\\.(Vulkan|DebugBridge)|Scene\\.|ECS\\.Render|ShaderCompiler|ShaderProgramBuild)|Jolt::|${_ulre_no_assembly_upward}")
_ulre_assert_optional_no_link(ULRE.World.Physics "ULRE\\.(Render\\.(Vulkan|DebugBridge)|Scene\\.|ECS\\.Render)|${_ulre_no_assembly_upward}")
_ulre_assert_optional_no_link(ULRE.Render.Planning "ULRE\\.(ECS|Scene\\.Vulkan|Render\\.(Vulkan|DebugBridge)|ShaderCompiler|ShaderProgramBuild)|${_ulre_no_assembly_upward}")

if(ULRE_ENABLE_TESTS_GATES)
    include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/architecture_transitions.cmake")
    ulre_check_architecture_transitions()
endif()

if(ULRE_ENABLE_TESTS_GATES)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        set(_boundary_script "${CMAKE_CURRENT_SOURCE_DIR}/gate/boundary/check_module_boundaries.py")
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
endif()
