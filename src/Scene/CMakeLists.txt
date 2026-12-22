# ============================================================================
# ULRE Scene targets
#
# Files are partitioned by dependency closure:
#   · Scene.Core   : backend-independent scene types and data
#   · Asset.Data   : backend-independent asset specs, formats and loaders
#   · Scene.Vulkan : scene code that consumes the Vulkan backend
#
# Consumers link the target matching their needs; Scene.Vulkan publicly
# propagates Scene.Core and Scene.Assets through normal target dependencies.
# ============================================================================

set(SG_INCLUDE_PATH ${ROOT_INCLUDE_PATH}/hgl/scene)

# 文件归属以 cmake/module_manifests.cmake 为唯一真源（构建与 Python 边界检查同源）。
# 完整归属先整体校验，再按平台裁剪启用集合。
include("${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/module_manifests.cmake")
ulre_module_manifest_validate()
ulre_module_manifest_to_abs(SG_CORE_FILES ${ULRE_SCENE_CORE_FILES})
ulre_module_manifest_to_abs(SG_ASSET_FILES ${ULRE_SCENE_ASSET_FILES})
ulre_module_manifest_to_abs(SG_VULKAN_FILES ${ULRE_SCENE_VULKAN_FILES})

set(SG_VULKAN_ENABLED_FILES ${SG_VULKAN_FILES})
set(SG_FONT_WIN_SOURCES
    "${ULRE_MODULE_MANIFEST_REPO_ROOT}/src/Scene/font/FontDataSourceWin.cpp"
    "${ULRE_MODULE_MANIFEST_REPO_ROOT}/src/Scene/font/FontDataSourceWin.h")
set(SG_FONT_FREETYPE_SOURCES
    "${ULRE_MODULE_MANIFEST_REPO_ROOT}/src/Scene/font/FontDataSourceFreeType.cpp"
    "${ULRE_MODULE_MANIFEST_REPO_ROOT}/src/Scene/font/FontDataSourceFreeType.h")
if(WIN32)
    if(ULRE_WIN32_FREETYPE)
        list(REMOVE_ITEM SG_VULKAN_ENABLED_FILES ${SG_FONT_WIN_SOURCES})
        find_package(Freetype REQUIRED)
    else()
        list(REMOVE_ITEM SG_VULKAN_ENABLED_FILES ${SG_FONT_FREETYPE_SOURCES})
    endif()
else()
    list(REMOVE_ITEM SG_VULKAN_ENABLED_FILES ${SG_FONT_WIN_SOURCES})
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(FREETYPE REQUIRED freetype2)
endif()

# ── 引擎侧 meshoptimizer ──────────────────────────────────────────────────
set(ULRE_MESHOPTIMIZER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../Tools/GLTFConvert/meshoptimizer")
add_library(ULRE.MeshOptimizer STATIC
    "${ULRE_MESHOPTIMIZER_DIR}/src/allocator.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/clusterizer.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/indexanalyzer.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/indexcodec.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/indexgenerator.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/meshletcodec.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/meshletutils.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/opacitymap.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/overdrawoptimizer.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/partition.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/quantization.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/rasterizer.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/remesher.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/simplifier.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/spatialorder.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/stripifier.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/tangentspace.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/vcacheoptimizer.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/vertexcodec.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/vertexfilter.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/vfetchoptimizer.cpp")
target_include_directories(ULRE.MeshOptimizer PUBLIC "${ULRE_MESHOPTIMIZER_DIR}/src")
set_target_properties(ULRE.MeshOptimizer PROPERTIES CXX_SCAN_FOR_MODULES OFF)

add_cm_library(ULRE.Scene.Core "ULRE" ${SG_INCLUDE_PATH} ${SG_CORE_FILES})
target_include_directories(ULRE.Scene.Core PUBLIC ${ROOT_INCLUDE_PATH})
target_link_libraries(ULRE.Scene.Core
    PUBLIC
        ULRE.Render.Contracts
        ULRE.ShaderMaterialData
        CMCore
        CMMath
        ULRE.Debug
    PRIVATE
        ULRE.MeshOptimizer)

add_cm_library(ULRE.Asset.Data "ULRE" ${SG_INCLUDE_PATH} ${SG_ASSET_FILES})
target_include_directories(ULRE.Asset.Data PUBLIC ${ROOT_INCLUDE_PATH})
target_link_libraries(ULRE.Asset.Data
    PUBLIC
        ULRE.Scene.Core
        ULRE.Render.Contracts
        ULRE.ShaderMaterialData
    PRIVATE
        CMAssetsManage
        CMUtil
        ULRE.Debug)
add_library(ULRE.Scene.Assets ALIAS ULRE.Asset.Data)

add_cm_library(ULRE.Scene.Vulkan "ULRE" ${SG_INCLUDE_PATH} ${SG_VULKAN_ENABLED_FILES})
target_include_directories(ULRE.Scene.Vulkan PUBLIC ${ROOT_INCLUDE_PATH})
target_link_libraries(ULRE.Scene.Vulkan
    PUBLIC
        ULRE.Scene.Core
        ULRE.Asset.Data
        ULRE.Asset.Runtime
        ULRE.Render.Contracts
        ULRE.Render.Vulkan
        ULRE.ShaderMaterialData
    PRIVATE
        ULRE.MeshOptimizer
        CMAssetsManage
        CMUtil
        CM2D
        CMCore
        CMMath
        ULRE.Debug
        ULRE.ShaderCompiler)

# 生成器运行时编译路径仅在生成器目标存在时链接；OFF 形态对应 TU 编译期按宏剥离。
if(TARGET ULRE.ShaderProgramBuild)
    target_link_libraries(ULRE.Scene.Vulkan PRIVATE ULRE.ShaderProgramBuild)
endif()

if(WIN32 AND ULRE_WIN32_FREETYPE)
    target_link_libraries(ULRE.Scene.Vulkan PRIVATE Freetype::Freetype)
elseif(NOT WIN32)
    target_link_libraries(ULRE.Scene.Vulkan PRIVATE ${FREETYPE_LIBRARIES})
endif()

add_subdirectory(InlineGeometry)
target_link_libraries(ULRE.Scene.Vulkan PRIVATE ULRE.InlineGeometry)
