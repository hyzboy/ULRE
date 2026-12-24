set(WORLD_ASSEMBLY_INCLUDE_PATH ${ROOT_INCLUDE_PATH}/hgl/world/assembly)

file(GLOB_RECURSE WORLD_ASSEMBLY_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp")
file(GLOB_RECURSE WORLD_ASSEMBLY_PRIVATE_HEADERS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/*.inl")
file(GLOB_RECURSE WORLD_ASSEMBLY_PUBLIC_HEADERS CONFIGURE_DEPENDS
    "${WORLD_ASSEMBLY_INCLUDE_PATH}/*.h")

source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}"
    PREFIX "WorldAssembly\\Implementation"
    FILES ${WORLD_ASSEMBLY_SOURCES} ${WORLD_ASSEMBLY_PRIVATE_HEADERS})
source_group(TREE "${WORLD_ASSEMBLY_INCLUDE_PATH}"
    PREFIX "WorldAssembly\\Public"
    FILES ${WORLD_ASSEMBLY_PUBLIC_HEADERS})

add_cm_library(ULRE.WorldAssembly "ULRE" ${WORLD_ASSEMBLY_INCLUDE_PATH}
    ${WORLD_ASSEMBLY_SOURCES}
    ${WORLD_ASSEMBLY_PRIVATE_HEADERS}
    ${WORLD_ASSEMBLY_PUBLIC_HEADERS})

target_include_directories(ULRE.WorldAssembly PUBLIC ${ROOT_INCLUDE_PATH})
# 公开头（OffscreenWorld/LevelLoader/Gizmo）只以完整类型暴露 ECS 核心/渲染、
# ECS.Render.Vulkan 的 CullMode 与 Render.Vulkan 的 Vulkan 声明；Scene 类型已
# 收窄为前向声明与实现细节，因此本目标对 Scene 的直接边降为私有。静态库的私有
# 依赖仍由 CMake 作为 LINK_ONLY 传播，供最终链接解析实现符号；ECS.Render.Vulkan
# 自身公开契约所需的 Scene 类型仍按该目标声明的 PUBLIC 边传播，不在本目标重复。
target_link_libraries(ULRE.WorldAssembly
    PUBLIC
        ULRE.ECS.Core
        ULRE.World.Core
        ULRE.ECS.Render
        ULRE.ECS.Render.Vulkan
        ULRE.Render.Vulkan
    PRIVATE
        ULRE.Scene.Core
        ULRE.Asset.Data
        ULRE.Scene.Vulkan)
