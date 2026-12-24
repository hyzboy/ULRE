SET(ECS_INCLUDE_PATH ${ROOT_INCLUDE_PATH}/hgl/ecs)

# ECS 调试/校验面（对拍器 + 诊断打印）。**开关与默认值的唯一台帐 = inc/hgl/common/RenderOptions.h §2**：
# 本 option 只表达「在所有构建配置里**强制打开**」；默认 OFF = 不下发宏 ⇒ 由台帐按配置决定（Debug 开 / Release 关）。
# 想「全配置强制关」：配置时另加 `-DCMAKE_CXX_FLAGS=-DULRE_ECS_DEBUG_API=0`（罕见）。
option(ULRE_ECS_DEBUG_API "在所有构建配置里强制打开 ECS 调试/校验面（OFF = 交给 RenderOptions.h 台帐：Debug 开 / Release 关）" OFF)
option(ULRE_ENABLE_CPU_CULL_PARITY_TEST "注册 CPU 剔除参考台架（每 60 帧 GPU 读回对拍）；默认关，生产管线不付那笔 stall" OFF)

# ── 源文件收集：按架构层递归扫描 ──────────────────────────────────────────────
# 实现文件按下方显式清单分流到 ECS.Core / ECS.Render / ECS.Render.Vulkan；
# 公开头文件同样登记到目标，只为 IDE 提供完整视图。
# 物理目录即架构层：components / core / systems/{tick,render} / support/<职能>。
# CONFIGURE_DEPENDS 使增删文件后自动重新 configure。
file(GLOB_RECURSE ECS_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/components/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/render/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/systems/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/support/*.cpp")
file(GLOB_RECURSE ECS_HEADERS CONFIGURE_DEPENDS
    "${ECS_INCLUDE_PATH}/components/*.h"
    "${ECS_INCLUDE_PATH}/core/*.h"
    "${ECS_INCLUDE_PATH}/render/*.h"
    "${ECS_INCLUDE_PATH}/systems/*.h"
    "${ECS_INCLUDE_PATH}/support/*.h")

# ── IDE 分组：物理目录 → 可读组名 ────────────────────────────────────────────
# 头文件与实现文件按同一目录落到同一组，不再分 `ECS` / `ECS\include` 两棵树。
# 每条只管辖本层目录（不递归）：子目录自己登记一条。漏登记的文件落到
# `ECS\Ungrouped` 并告警，不会从构建里消失。
set(ECS_GROUP_DIRS
    "components:Components"
    "core:Core"
    "core/system:Core\\System"
    "core/entity:Core\\Entity"
    "core/render:Core\\Render"
    "render/vulkan:Render\\Vulkan"
    "systems/tick:Systems\\Tick"
    "systems/render:Systems\\Render"
    "systems/render/frame:Systems\\Render\\Frame"
    "systems/render/collect:Systems\\Render\\Collect"
    "systems/render/buffer:Systems\\Render\\Buffer"
    "systems/render/light_shadow:Systems\\Render\\LightShadow"
    "systems/render/streaming:Systems\\Render\\Streaming"
    "support/cull:Support\\Culling"
    "support/curve:Support\\Curve"
    "support/spatial:Support\\Spatial"
    "support/transform:Support\\Transform"
    "support/assembly:Support\\Assembly"
    "support/camera:Support\\Camera"
    "support/storage:Support\\Storage"
    "support/material:Support\\Material"
    "support/render:Support\\Render"
    "support/pipeline:Support\\Pipeline"
    "support/lifecycle:Support\\Lifecycle"
    "support/line:Support\\Line"
    "support/instance:Support\\Instance"
    "support/impostor:Support\\Impostor"
    "support/dynamic:Support\\Dynamic"
    "support/particle:Support\\Particle"
    "support/spline:Support\\Spline"
    "support/primitive:Support\\Primitive"
    "support/text:Support\\Text"
    "support/hierarchy2d:Support\\Hierarchy2D"
    "support/debug:Support\\Debug")

set(ECS_GROUPED_FILES)
foreach(entry IN LISTS ECS_GROUP_DIRS)
    string(FIND "${entry}" ":" sep)
    string(SUBSTRING "${entry}" 0 ${sep} rel_dir)
    math(EXPR sep "${sep} + 1")
    string(SUBSTRING "${entry}" ${sep} -1 group_name)

    file(GLOB _ecs_group_src CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/${rel_dir}/*.cpp")
    file(GLOB _ecs_group_hdr CONFIGURE_DEPENDS
        "${ECS_INCLUDE_PATH}/${rel_dir}/*.h")

    if(_ecs_group_src)
        source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}/${rel_dir}"
            PREFIX "ECS\\${group_name}" FILES ${_ecs_group_src})
        list(APPEND ECS_GROUPED_FILES ${_ecs_group_src})
    endif()
    if(_ecs_group_hdr)
        source_group(TREE "${ECS_INCLUDE_PATH}/${rel_dir}"
            PREFIX "ECS\\${group_name}" FILES ${_ecs_group_hdr})
        list(APPEND ECS_GROUPED_FILES ${_ecs_group_hdr})
    endif()
endforeach()

# 兜底：未登记目录里的文件照样编译，只在 IDE 里落到 Ungrouped 并给出告警。
set(ECS_UNGROUPED_FILES)
foreach(_ecs_file IN LISTS ECS_SOURCES ECS_HEADERS)
    list(FIND ECS_GROUPED_FILES "${_ecs_file}" _ecs_idx)
    if(_ecs_idx EQUAL -1)
        list(APPEND ECS_UNGROUPED_FILES "${_ecs_file}")
    endif()
endforeach()
if(ECS_UNGROUPED_FILES)
    list(LENGTH ECS_UNGROUPED_FILES _ecs_ungrouped_count)
    message(WARNING
        "ULRE.ECS: ${_ecs_ungrouped_count} 个文件所在目录未登记到 ECS_GROUP_DIRS，"
        "已归入 IDE 分组 ECS\\Ungrouped：${ECS_UNGROUPED_FILES}")
    source_group("ECS\\Ungrouped" FILES ${ECS_UNGROUPED_FILES})
endif()


# ============================================================================
# ── 分层：ULRE.ECS.Core / ULRE.ECS.Render / ULRE.ECS.Render.Vulkan ───────────
#
# 判定口径（可机械复核，由 gate/boundary/check_module_boundaries.py 验证）：
#   · Core：include 闭包不出现 scene 或任何渲染后端头；
#   · Render：可依赖 Scene.Core/Scene.Assets 与共享渲染契约，但不依赖 Vulkan/Scene.Vulkan；
#   · Render.Vulkan：需要 Vulkan 后端或 Scene.Vulkan 的收集、批处理、管线与 GPU 表。
#   EntityID 归通用身份层 hgl/core/EntityID.h；ECS.Core 仍通过 Render.Contracts 使用 ViewportInfo（TransformAccessor）。
#
# 文件归属以 cmake/module_manifests.cmake 为唯一真源（构建与 Python 边界检查同源）。
# 完整归属先整体校验，再按功能开关裁剪启用集合。
include("${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/module_manifests.cmake")
ulre_module_manifest_validate()
ulre_module_manifest_to_abs(WORLD_CORE_SOURCES_ABS ${ULRE_WORLD_CORE_SOURCES})
ulre_module_manifest_to_abs(WORLD_CORE_HEADERS_ABS ${ULRE_WORLD_CORE_HEADERS})
ulre_module_manifest_to_abs(WORLD_PHYSICS_SOURCES_ABS ${ULRE_WORLD_PHYSICS_SOURCES})
ulre_module_manifest_to_abs(WORLD_PHYSICS_HEADERS_ABS ${ULRE_WORLD_PHYSICS_HEADERS})
ulre_module_manifest_to_abs(CULL_DIAGNOSTICS_SOURCES_ABS ${ULRE_CULL_DIAGNOSTICS_SOURCES})
ulre_module_manifest_to_abs(CULL_DIAGNOSTICS_HEADERS_ABS ${ULRE_CULL_DIAGNOSTICS_HEADERS})
ulre_module_manifest_to_abs(ECS_CORE_SOURCES_ABS ${ULRE_ECS_CORE_SOURCES})
ulre_module_manifest_to_abs(ECS_CORE_HEADERS_ABS ${ULRE_ECS_CORE_HEADERS})
ulre_module_manifest_to_abs(ECS_RENDER_SOURCES_ABS ${ULRE_ECS_RENDER_SOURCES})
ulre_module_manifest_to_abs(ECS_RENDER_HEADERS_ABS ${ULRE_ECS_RENDER_HEADERS})
ulre_module_manifest_to_abs(ECS_RENDER_VULKAN_SOURCES_ABS ${ULRE_ECS_RENDER_VULKAN_SOURCES})
ulre_module_manifest_to_abs(ECS_RENDER_VULKAN_HEADERS_ABS ${ULRE_ECS_RENDER_VULKAN_HEADERS})

# Observation-only cull diagnostics follow the existing DebugBridge switch.
# Supply history/HZB layout helpers remain available to production GPU culling.
if(NOT ULRE_ENABLE_DEBUG_BRIDGE)
    list(REMOVE_ITEM CULL_DIAGNOSTICS_SOURCES_ABS
        "${CMAKE_CURRENT_SOURCE_DIR}/support/cull/CullAcceptanceRunner.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/support/cull/CullDiagnosticComparator.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/support/cull/CullDiagnosticController.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/support/cull/CullDiagnosticIdentityMap.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/support/cull/CullDiagnosticMeshletLane.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/support/cull/CullDiagnosticPartition.cpp")
    list(REMOVE_ITEM CULL_DIAGNOSTICS_HEADERS_ABS
        "${ECS_INCLUDE_PATH}/support/cull/CullAcceptanceRunner.h"
        "${ECS_INCLUDE_PATH}/support/cull/CullDiagnosticComparator.h"
        "${ECS_INCLUDE_PATH}/support/cull/CullDiagnosticController.h"
        "${ECS_INCLUDE_PATH}/support/cull/CullDiagnosticIdentityMap.h"
        "${ECS_INCLUDE_PATH}/support/cull/CullDiagnosticMeshletLane.h"
        "${ECS_INCLUDE_PATH}/support/cull/CullDiagnosticPartition.h")
endif()

# Optional diagnostic implementations are removed only after the exhaustive
# source-manifest check, so the inventory remains authoritative in every build.
if(NOT ULRE_ENABLE_PROFILING)
    list(REMOVE_ITEM ECS_CORE_SOURCES_ABS
        "${CMAKE_CURRENT_SOURCE_DIR}/support/storage/FrameProfiler.cpp")
    list(REMOVE_ITEM ECS_RENDER_VULKAN_SOURCES_ABS
        "${CMAKE_CURRENT_SOURCE_DIR}/support/debug/ProfOverlaySystem.cpp")
endif()

# DebugView 是独立功能开关：与 DebugBridge 解耦，OFF 时整套调试视图
# （pass/controller/热键系统）不参与编译，ON 时即使 BRIDGE=OFF 也可用。
if(NOT ULRE_ENABLE_DEBUG_VIEW)
    list(REMOVE_ITEM ECS_CORE_SOURCES_ABS
        "${CMAKE_CURRENT_SOURCE_DIR}/support/debug/DebugViewController.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/support/debug/DebugViewPass.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/support/debug/ViewModeSystem.cpp")
    list(REMOVE_ITEM ECS_RENDER_VULKAN_SOURCES_ABS
        "${CMAKE_CURRENT_SOURCE_DIR}/support/debug/DebugViewController.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/support/debug/DebugViewPass.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/support/debug/ViewModeSystem.cpp")
endif()

# Core：零图形、零物理依赖的内核。
add_cm_library(ULRE.ECS.Core "ULRE" ${ECS_INCLUDE_PATH}
    ${ECS_CORE_SOURCES_ABS} ${ECS_CORE_HEADERS_ABS})

# World.Core：实体空间、CPU 变换、输入与 Gameplay 世界。
add_cm_library(ULRE.World.Core "ULRE" ${ECS_INCLUDE_PATH}
    ${WORLD_CORE_SOURCES_ABS} ${WORLD_CORE_HEADERS_ABS})

# World.Physics：可选物理刚体与模拟适配，依赖 World.Core 但不向 Core/Render 暴露具体后端。
if(ULRE_ENABLE_JOLT)
    find_package(Jolt CONFIG REQUIRED)
    add_cm_library(ULRE.World.Physics "ULRE" ${ECS_INCLUDE_PATH}
        ${WORLD_PHYSICS_SOURCES_ABS} ${WORLD_PHYSICS_HEADERS_ABS})
else()
    message(STATUS "ULRE_ENABLE_JOLT=OFF: skip ULRE.World.Physics, Jolt discovery, physics examples and tests")
endif()

# Cull observation layer: versioned diagnostics/history/HZB helpers live outside ECS.Contracts.
# Types remain in namespace hgl::ecs only for source compatibility; this target never links Vulkan or ECS.
add_cm_library(ULRE.Render.CullDiagnostics "ULRE" ${ECS_INCLUDE_PATH}
    ${CULL_DIAGNOSTICS_SOURCES_ABS} ${CULL_DIAGNOSTICS_HEADERS_ABS})
target_link_libraries(ULRE.Render.CullDiagnostics PUBLIC CMCore)

# Render：ECS 后端无关的渲染准备与描述数据。
add_cm_library(ULRE.ECS.Render "ULRE" ${ECS_INCLUDE_PATH}
    ${ECS_RENDER_SOURCES_ABS} ${ECS_RENDER_HEADERS_ABS})

# Render.Vulkan：ECS 的 Vulkan 执行适配（收集/批处理/管线/GPU 表/相机 GPU 行）。
add_cm_library(ULRE.ECS.Render.Vulkan "ULRE" ${ECS_INCLUDE_PATH}
    ${ECS_RENDER_VULKAN_SOURCES_ABS} ${ECS_RENDER_VULKAN_HEADERS_ABS})

# CMCore 是 PUBLIC：Core 的公开头直接用 AnsiString/ValueArray，且实现用 hgl::logger。
# 独立链接 ULRE.ECS.Core 的消费方（如 TestECSCoreBoundary）不应再自己猜这些依赖。
# Render.Contracts 仅用于 ViewportInfo 等后端无关契约；EntityID 已不在其中。
target_link_libraries(ULRE.ECS.Core PUBLIC CMCore CMMath ULRE.Debug ULRE.Render.Contracts)
target_link_libraries(ULRE.World.Core
    PUBLIC
        ULRE.ECS.Core
        ULRE.Render.Contracts)
if(TARGET ULRE.World.Physics)
    target_link_libraries(ULRE.World.Physics
        PUBLIC
            ULRE.World.Core
            Jolt::Jolt)
endif()
# Render 的图形集成依赖显式声明：ECS 不再是「靠根目标平铺链接才编得过」的库。
target_link_libraries(ULRE.ECS.Render
    PUBLIC
        ULRE.ECS.Core
        ULRE.World.Core
        ULRE.Scene.Core
        ULRE.Asset.Data
        ULRE.Render.Contracts
        ULRE.Render.Planning
        ULRE.ShaderMaterialData
        CMCore
        CMMath
        ULRE.Debug)

target_link_libraries(ULRE.ECS.Render.Vulkan
    PUBLIC
        ULRE.ECS.Render
        ULRE.ECS.Core
        ULRE.World.Core
        ULRE.Render.CullDiagnostics
        ULRE.Scene.Vulkan
        ULRE.Asset.Runtime
        ULRE.Render.Vulkan
        ULRE.ShaderMaterialData)

# 只在「强制打开」时下发；不下发时由 `inc/hgl/common/RenderOptions.h` §2 按 NDEBUG 决定（Debug 1 / Release 0）。
# ⚠ 不要在这里下发 `=0`：那会压过台帐的 Debug 默认值，让 Debug 也丢掉校验面（2026-10-13 统一时删掉的分支）。
if(ULRE_ECS_DEBUG_API)
    target_compile_definitions(ULRE.ECS.Core           PUBLIC ULRE_ECS_DEBUG_API=1)
    target_compile_definitions(ULRE.World.Core         PUBLIC ULRE_ECS_DEBUG_API=1)
    if(TARGET ULRE.World.Physics)
        target_compile_definitions(ULRE.World.Physics   PUBLIC ULRE_ECS_DEBUG_API=1)
    endif()
    target_compile_definitions(ULRE.ECS.Render         PUBLIC ULRE_ECS_DEBUG_API=1)
    target_compile_definitions(ULRE.ECS.Render.Vulkan  PUBLIC ULRE_ECS_DEBUG_API=1)
endif()

# CPU 剔除参考台架（每 60 帧 GPU 读回对拍；读回 stall ⇒ 默认关，生产不付这笔钱）。
# 台帐默认值见 `inc/hgl/common/RenderOptions.h` §2（`ULRE_ENABLE_CPU_CULL_PARITY_TEST`，默认 0）。
# 判定一律写 `#if ULRE_ENABLE_CPU_CULL_PARITY_TEST` —— 禁 `defined()`（值为 0 时它同样为真）。
if(ULRE_ENABLE_CPU_CULL_PARITY_TEST)
    target_compile_definitions(ULRE.ECS.Core          PRIVATE ULRE_ENABLE_CPU_CULL_PARITY_TEST=1)
    target_compile_definitions(ULRE.ECS.Render        PRIVATE ULRE_ENABLE_CPU_CULL_PARITY_TEST=1)
    target_compile_definitions(ULRE.ECS.Render.Vulkan PRIVATE ULRE_ENABLE_CPU_CULL_PARITY_TEST=1)
endif()
