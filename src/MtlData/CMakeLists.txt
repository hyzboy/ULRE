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

set(SHADERMATERIALDATA_FILES
    # ── 材质配方、配方→领域合成与领域契约 ──
    ${ROOT_INCLUDE_PATH}/hgl/mtl/MaterialResolver.h
    MaterialResolver.cpp
    ${ROOT_INCLUDE_PATH}/hgl/mtl/MaterialVertexFacts.h
    ${ROOT_INCLUDE_PATH}/hgl/mtl/MaterialRecipeFile.h
    MaterialRecipeFile.cpp
    ${ROOT_INCLUDE_PATH}/hgl/mtl/MaterialRecipeInherit.h
    MaterialRecipeInherit.cpp
    ${ROOT_INCLUDE_PATH}/hgl/mtl/MaterialDataBlockSpec.h
    ${ROOT_INCLUDE_PATH}/hgl/mtl/MaterialDataBlockFile.h
    MaterialDataBlockFile.cpp
    ${ROOT_INCLUDE_PATH}/hgl/mtl/MaterialRecipe.h
    # 调试视图配方随功能开关裁剪；协议词汇在 Render.Contracts。
    ${ROOT_INCLUDE_PATH}/hgl/mtl/DebugViewRecipe.h
    DebugViewRecipe.cpp
    # 材质源贴图的投影表示（2D / cubemap / 八面体展开图）。纯数据判定，只读
    # recipe 里的 resource_id 后缀；不改装载路径，也不新增材质领域。
    ${ROOT_INCLUDE_PATH}/hgl/mtl/MaterialTextureProjection.h
    MaterialTextureProjection.cpp
    ${ROOT_INCLUDE_PATH}/hgl/mtl/MaterialVertexVaryingConfig.h
    # ── GLSL code-module 描述、元数据与文件注册表（纯数据/资源闭包）──
    ${ROOT_INCLUDE_PATH}/hgl/mtl/GlslModule.h
    GlslModule.cpp
    ${ROOT_INCLUDE_PATH}/hgl/mtl/GlslModuleFile.h
    GlslModuleFile.cpp
    ${ROOT_INCLUDE_PATH}/hgl/mtl/GlslModuleMetadata.h
    GlslModuleMetadata.cpp
    ${ROOT_INCLUDE_PATH}/hgl/mtl/GlslModuleRegistry.h
    GlslModuleRegistry.cpp
    GlslModuleRegistryPack.cpp
    ${ROOT_INCLUDE_PATH}/hgl/mtl/ShaderCodeResourceManifest.h
    ShaderCodeResourceManifest.cpp
    # ── 表面领域契约（Fixed-Code Domain Shaders 的单一真源）──
    # 只做「声明 → 契约校验」这一件事：零 GLSL 发射、零着色器编译，
    # 因此发行形态也必须链接（与 MaterialRecipeFile 同层）。
    ${ROOT_INCLUDE_PATH}/hgl/mtl/MaterialDomain.h
    MaterialDomain.cpp
    # 主着色器的唯一可变输入（generated/frag_options.glsl）。它**发射 GLSL 文本**，
    # 是本层「零 GLSL 文本发射」表述的唯一例外，但边界仍然干净：发射的是一份
    # 十几行的宏表（兼作 program 身份），不是可执行着色器源码 —— 本层依旧零
    # glslang、零模板拼装，发行形态（ULRE_ENABLE_SHADER_PROGRAM_BUILD=0）照常链接。
    ${ROOT_INCLUDE_PATH}/hgl/mtl/DomainOptions.h
    DomainOptionsEmitter.cpp
    # ── 领域主着色器模板表（领域 + pass → 固定 .frag 文件）──
    # 只有「查表」，没有拼装：废除生成器之后主着色器不再是生成物，
    # 运行时只需要知道该编哪个文件。发行形态照常链接。
    ${ROOT_INCLUDE_PATH}/hgl/mtl/DomainEntrySource.h
    DomainEntrySource.cpp
    # ── 渲染模板解析 ──
    ${ROOT_INCLUDE_PATH}/hgl/mtl/PassProfile.h
    PassProfile.cpp
    ${ROOT_INCLUDE_PATH}/hgl/mtl/ScenePassProfileResolver.h
    ScenePassProfileResolver.cpp
    # ── SPV 产物库 ──
    ${ROOT_INCLUDE_PATH}/hgl/mtl/ShaderArtifactStore.h
    ShaderArtifactStore.cpp
    # ── ShaderCreateInfo 纯数据成员 + 构建上下文 ──
    ${ROOT_INCLUDE_PATH}/hgl/mtl/ShaderCreateInfo.h
    ShaderCreateInfo.cpp
    ${ROOT_INCLUDE_PATH}/hgl/mtl/ShaderCreateInfoMap.h
    ${ROOT_INCLUDE_PATH}/hgl/mtl/ShaderBuildContext.h
    # ── 运行时 → 生成器接缝（槽位；两套实现先到先得）──
    ${ROOT_INCLUDE_PATH}/hgl/mtl/ShaderProgramBuildBackend.h
    ShaderProgramBuildBackend.cpp
    # ── 采样器预设 / 着色器库与缓存根路径 / 枚举文本 ──
    ${ROOT_INCLUDE_PATH}/hgl/mtl/SamplerPreset.h
    SamplerPreset.cpp
    ${ROOT_INCLUDE_PATH}/hgl/mtl/ShaderLibraryPath.h
    ${ROOT_INCLUDE_PATH}/hgl/mtl/ShaderCacheRoot.h
    ${ROOT_INCLUDE_PATH}/hgl/mtl/VkEnumText.h
    # ── 发行形态的两份查表清单 ──
    # 两份清单的磁盘编解码共享 ShaderManifestFileCodec.h（模块内部头，不放 inc/）。
    ShaderManifestFileCodec.h
    ${ROOT_INCLUDE_PATH}/hgl/mtl/ShaderProgramManifest.h
    ShaderProgramManifest.cpp
    ${ROOT_INCLUDE_PATH}/hgl/mtl/ShaderProgramManifestKey.h
    ShaderProgramManifestKey.cpp
    ${ROOT_INCLUDE_PATH}/hgl/mtl/ShaderProgramManifestBackend.h
    ShaderProgramManifestBackend.cpp
    ${ROOT_INCLUDE_PATH}/hgl/mtl/ShaderComputeProgramManifest.h
    ShaderComputeProgramManifest.cpp
    # ── 管线状态与顶点模式枚举（下层/运行时强依赖，程序构建侧仅作为上层消费者）──
    # 归属判据：MaterialRecipe.h / MaterialDomain.cpp 直接用它们，而
    # VKPipeline.h（Vulkan 层）持有 MaterialPipelineConfig 成员 —— 这些消费者都在
    # 本层或本层之下，程序构建侧只是上层的顺带使用者。
    ${ROOT_INCLUDE_PATH}/hgl/mtl/PipelineConfig.h
    ${ROOT_INCLUDE_PATH}/hgl/mtl/MeshShaderMode.h
    ${ROOT_INCLUDE_PATH}/hgl/common/RenderTargetOutputConfig.h)

if(NOT ULRE_ENABLE_DEBUG_VIEW)
    list(REMOVE_ITEM SHADERMATERIALDATA_FILES DebugViewRecipe.cpp)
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
