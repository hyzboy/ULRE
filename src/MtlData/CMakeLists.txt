# ULRE.ShaderMaterialData —— 材质/着色器「数据面」。
#
# 这一层是运行时真正需要的：TOML 材质配方解析、配方→ResolvedMaterial 解析、渲染模板解析、
# SPV 产物库、ShaderCreateInfo 的纯数据成员、采样器预设表。它零 GLSL 文本发射、零 glslang，
# 因此发行形态（ULRE_ENABLE_SHADER_PROGRAM_BUILD=0）也照常链接。
#
# GlslModule* 与 ShaderCodeResourceManifest 是材质/着色器元数据，归本层；
# 物理阶段源解析、options 生成及 SPIR-V 编译则由 ULRE.ShaderProgramBuild 消费。
# 跨界的唯一**构建行为**通道是 inc/hgl/mtl/ShaderProgramBuildBackend.h —— 这个接缝
# 头的接口吃本层的材质定义 / 构建请求，所以它连同槽位 .cpp 都归本层。
#
# 头清单归属判据：本层有对应 .cpp，或本层源文件直接包含该头。

include("${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/module_manifests.cmake")
ulre_module_manifest_to_abs(SHADERMATERIALDATA_FILES ${ULRE_SHADER_MATERIAL_DATA_FILES})

if(NOT ULRE_ENABLE_DEBUG_VIEW)
    list(FILTER SHADERMATERIALDATA_FILES EXCLUDE REGEX "/DebugViewRecipe\.cpp$")
endif()

add_cm_library(ULRE.ShaderMaterialData "ULRE"
    ${ROOT_INCLUDE_PATH}/hgl/mtl

    ${SHADERMATERIALDATA_FILES}
)

# 数据面吃契约类型（ShaderProgramKey / ShaderArtifactContract / 设备 profile）。PUBLIC：
# 吃掉本库的目标同样需要这些类型。
target_link_libraries(ULRE.ShaderMaterialData PUBLIC ULRE.ShaderRuntimeContract
                                                    ULRE.Debug
                                                    ULRE.Render.Contracts)

# MaterialRecipeFile / MaterialDataBlockFile 走 `hgl::serialize` 统一通路；该库的
# 文本/字节入口已下沉为 CMAssetsManage 的实现细节，不再是头文件 inline，需真链。
target_link_libraries(ULRE.ShaderMaterialData PRIVATE CMAssetsManage)
