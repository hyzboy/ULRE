cmake_minimum_required(VERSION 3.28)

# 注意：本宏只"修饰"已由 add_executable 建好的 target（补 include 目录 / IDE 分组 / 调试工作目录），
# 不创建 target。此前它与 example/ 下同名宏语义完全不同，容易误用，故改名以示区别。
macro(SetupToolTarget name)

    target_include_directories(${name}
        PRIVATE ${CMAKE_SOURCE_DIR}/src
                ${CMAKE_SOURCE_DIR}/other_engines/niagara/extern/glm
                ${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/include)

    set_property(TARGET ${name} PROPERTY FOLDER "ULRE/Tools/ShaderProgramBuild")

    if(MSVC)
        set_target_properties(${name} PROPERTIES VS_DEBUGGER_WORKING_DIRECTORY ${ULRE_RUNTIME_PATH})
        set_property(TARGET ${name} PROPERTY VS_DPI_AWARE "PerMonitor")
    endif()
endmacro()

####################################################################################################

add_executable(VulkanPhysicalDeviceProfileCollector
    VulkanPhysicalDeviceProfileCollector.cpp)

target_link_libraries(VulkanPhysicalDeviceProfileCollector
    PRIVATE ULRE.Render.Vulkan
            CMCore
            CMMath
            CMCoreType)

SetupToolTarget(VulkanPhysicalDeviceProfileCollector)

####################################################################################################

# descriptor_macros.glsl / interstage_locations.glsl 的生成器已退场：
# 两者现在都是 ShaderConstGen（src/Tools/ShaderConstGen/）的产物，真源是
# inc/hgl/shader/contract/ 的契约枚举；构建期由 CMake 目标
# ULRE_CodeGen_ShaderConst 自动重跑，不再需要单功能 C++ 可执行文件与 --verify 门。

####################################################################################################

# s1_* 顶点 loader 宏一致性校验（规则从 GLSL 文本推导，无平行清单）
# 漏展开 HGL_*_LOADER = 属性静默为 0，无编译/运行期报错——故必须 CI 断言
add_executable(VertexLoaderConsistency
    VertexLoaderConsistency.cpp)

SetupToolTarget(VertexLoaderConsistency)

if(BUILD_TESTING)
    add_test(
        NAME VerifyVertexLoaderConsistency
        COMMAND VertexLoaderConsistency ${CMAKE_SOURCE_DIR}/ShaderLibrary/module/vertex)

    set_tests_properties(
        VerifyVertexLoaderConsistency
        PROPERTIES LABELS "shader_tooling;baseline")
endif()

####################################################################################################

add_executable(ShaderResourceSchemaRegressionGate
    ShaderResourceSchemaRegressionGate.cpp
    GateTestSupport.h
    GateGlsl.cpp
    GateInterface.cpp
    GateMaterialization.cpp
    GatePipeline.cpp
    GateCache.cpp)

target_link_libraries(ShaderResourceSchemaRegressionGate
    PRIVATE ULRE.ShaderProgramBuild
            ULRE.Scene.Vulkan
            ULRE.Debug
            ULRE.Render.Vulkan
            CMCore
            CMMath
            CMCoreType)
# SPVParseFlat.h / ShaderReflectionData.h 路径经 ULRE.ShaderCompiler PUBLIC 接口传播。
# ShaderLibrary 改为包内访问后经 hgl::render::*（AssetSourceMount，位于 ULRE.Scene.Assets/ULRE.Debug）。

SetupToolTarget(ShaderResourceSchemaRegressionGate)

# 本门禁 include 了 ShaderConstGen 生成的 `ShaderConstantsParity.gen.h`，
# 且运行期读取生成的 GLSL 契约文件 ⇒ 必须先跑完代码生成。
ulre_codegen_bind(ShaderResourceSchemaRegressionGate)

target_compile_definitions(ShaderResourceSchemaRegressionGate
    PRIVATE ULRE_REPO_ROOT="${CMAKE_SOURCE_DIR}")

if(BUILD_TESTING)
    add_test(
        NAME shader_resource_schema_regression_gate
        COMMAND ShaderResourceSchemaRegressionGate)

    set_tests_properties(
        shader_resource_schema_regression_gate
        PROPERTIES LABELS "shader_tooling;baseline"
                   WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

    # 每个分组单独成一个 ctest 用例，供 -L <group> 定向运行；全部检查由
    # 上面不带参数的用例（等价于 "all"）覆盖。
    foreach(regression_group
            glsl
            interface
            descriptor
            cache
            materialization
            pipeline
            reflection
            module-invariants)
        add_test(
            NAME shader_resource_schema_regression_gate.${regression_group}
            COMMAND ShaderResourceSchemaRegressionGate ${regression_group})
        set_tests_properties(
            shader_resource_schema_regression_gate.${regression_group}
            PROPERTIES LABELS "shader_tooling;baseline;${regression_group}"
                       WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    endforeach()
endif()

####################################################################################################

# ShaderConstGen `--check`：逐字节对拍已提交的 GLSL 宏 / parity 头与契约枚举
# 再生成结果，并跑 sampler_registry（sampler.toml 顺序 vs SamplerPresetId）、
# verify_glsl、require_include 三类只读校验。没有这条通道，"预设顺序被调换"
# 只在有人手动跑生成器时才会暴露（M-11）。仅在 Python/clang 探测成功时注册。
if(BUILD_TESTING AND ULRE_ENABLE_SHADER_CONST_CODEGEN
        AND ULRE_CODEGEN_PYTHON_EXE AND ULRE_CODEGEN_CLANG_EXE)
    add_test(
        NAME shader_const_gen_check
        COMMAND "${ULRE_CODEGEN_PYTHON_EXE}"
                "${CMAKE_SOURCE_DIR}/src/Tools/ShaderConstGen/shader_const_gen.py"
                --repo-root "${CMAKE_SOURCE_DIR}"
                --config    "${CMAKE_SOURCE_DIR}/src/Tools/ShaderConstGen/shader_const_gen.toml"
                --clang     "${ULRE_CODEGEN_CLANG_EXE}"
                --check
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(
        shader_const_gen_check
        PROPERTIES LABELS "shader_tooling;baseline;codegen")
endif()

####################################################################################################

add_executable(ScenePassProfileResolverRegression
    ScenePassProfileResolverRegression.cpp)

target_link_libraries(ScenePassProfileResolverRegression
    PRIVATE ULRE.ShaderProgramBuild
            ULRE.Scene.Vulkan
            ULRE.Debug
            CMCore
            CMCoreType)

SetupToolTarget(ScenePassProfileResolverRegression)

if(BUILD_TESTING)
    add_test(
        NAME scene_render_template_resolver_regression
        COMMAND ScenePassProfileResolverRegression
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        scene_render_template_resolver_regression
        PROPERTIES LABELS "shader_tooling;template")
    add_test(
        NAME shader_include_root_regression
        COMMAND ScenePassProfileResolverRegression --compiler-root
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        shader_include_root_regression
        PROPERTIES LABELS "shader_tooling;compiler")
endif()

####################################################################################################

add_executable(ShaderDocumentProductionRegression
    ShaderDocumentProductionRegression.cpp)

target_link_libraries(ShaderDocumentProductionRegression
    PRIVATE ULRE.ShaderProgramBuild
            ULRE.Scene.Vulkan
            ULRE.Debug
            ULRE.Render.Vulkan
            CMCore
            CMMath
            CMCoreType)

SetupToolTarget(ShaderDocumentProductionRegression)

if(BUILD_TESTING)
    add_test(
        NAME shader_document_production_regression
        COMMAND ShaderDocumentProductionRegression --smoke
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        shader_document_production_regression
        PROPERTIES LABELS "shader_tooling;document;production")
endif()

####################################################################################################
