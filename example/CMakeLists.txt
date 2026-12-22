# 全部 example 共用一个建目标宏。
#
# 此前 14 个示例目录各自拷贝了一份 `macro(CreateProject name)`，内容近乎相同但已出现漂移
# （`VS_DPI_AWARE` 只在部分副本里；`${VULKAN_APP_FRAMEWORK}` 全仓从未定义因而恒为空）。
# 收归到这里之后，各示例目录的 CMakeLists 只剩「本目录要建哪些 target」这一件事。
#
# IDE 分组由相对 example/ 的路径推出：目录结构即分组结构，无需逐目录手写 FOLDER。
set(_ulre_example_root "${CMAKE_CURRENT_SOURCE_DIR}")

function(_ulre_example_finalize_target name)
    if(MSVC)
        set_target_properties(${name} PROPERTIES VS_DEBUGGER_WORKING_DIRECTORY ${ULRE_RUNTIME_PATH})
        set_property(TARGET ${name} PROPERTY VS_DPI_AWARE "PerMonitor")
    endif()

    file(RELATIVE_PATH _example_rel "${_ulre_example_root}" "${CMAKE_CURRENT_SOURCE_DIR}")
    set_property(TARGET ${name} PROPERTY FOLDER "ULRE/Example/${_example_rel}")
endfunction()

# 显式声明示例的源文件、直接依赖与所需可选能力；不隐式追加 ULRE::Engine。
# CAPABILITIES 只描述目标存在所需的条件，不改写全局编译宏。
function(ulre_example_project name)
    set_property(GLOBAL APPEND PROPERTY ULRE_DECLARED_EXAMPLE_TARGETS ${name})
    cmake_parse_arguments(ULRE_EXAMPLE "" "" "SOURCES;LIBS;CAPABILITIES" ${ARGN})
    if(ULRE_EXAMPLE_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR "ulre_example_project(${name}): unexpected arguments: ${ULRE_EXAMPLE_UNPARSED_ARGUMENTS}")
    endif()
    if(NOT ULRE_EXAMPLE_SOURCES)
        message(FATAL_ERROR "ulre_example_project(${name}): SOURCES must not be empty")
    endif()
    if(NOT ULRE_EXAMPLE_LIBS)
        message(FATAL_ERROR "ulre_example_project(${name}): LIBS must not be empty")
    endif()

    set(_supported_capabilities SHADER_PROGRAM_BUILD DEBUG_BRIDGE DEBUG_VIEW PROFILING)
    foreach(_capability IN LISTS ULRE_EXAMPLE_CAPABILITIES)
        if(NOT _capability IN_LIST _supported_capabilities)
            message(FATAL_ERROR "ulre_example_project(${name}): unknown capability '${_capability}'")
        endif()
    endforeach()

    if("SHADER_PROGRAM_BUILD" IN_LIST ULRE_EXAMPLE_CAPABILITIES AND NOT ULRE_ENABLE_SHADER_PROGRAM_BUILD)
        return()
    endif()
    if("DEBUG_BRIDGE" IN_LIST ULRE_EXAMPLE_CAPABILITIES AND NOT ULRE_ENABLE_DEBUG_BRIDGE)
        return()
    endif()
    if("DEBUG_VIEW" IN_LIST ULRE_EXAMPLE_CAPABILITIES AND NOT ULRE_ENABLE_DEBUG_VIEW)
        return()
    endif()
    if("PROFILING" IN_LIST ULRE_EXAMPLE_CAPABILITIES AND NOT ULRE_ENABLE_PROFILING)
        return()
    endif()

    add_executable(${name} ${ULRE_EXAMPLE_SOURCES})
    target_link_libraries(${name} PRIVATE ${ULRE_EXAMPLE_LIBS})
    _ulre_example_finalize_target(${name})
endfunction()

# 迁移期旧入口：保留现有目标，仅在迁移完成前使用。
macro(CreateProject name)
    add_executable(${name} ${ARGN})
    target_link_libraries(${name} ULRE::Engine)
    _ulre_example_finalize_target(${name})
endmacro()

add_subdirectory(GettingStarted)
add_subdirectory(Material)
add_subdirectory(Instancing)
add_subdirectory(Billboard)
add_subdirectory(Particles)
add_subdirectory(Impostor)
add_subdirectory(Transform)
add_subdirectory(Geometry)
add_subdirectory(Texture)
add_subdirectory(Offscreen)
add_subdirectory(Shadow)
add_subdirectory(Environment)
add_subdirectory(Text)
add_subdirectory(2D)
add_subdirectory(Interaction)
add_subdirectory(DebugDraw)
add_subdirectory(Diagnostics)
add_subdirectory(Culling)
add_subdirectory(ApiValidation)
add_subdirectory(Physics)
add_subdirectory(Assets)
add_subdirectory(Animation)
add_subdirectory(Benchmark)
