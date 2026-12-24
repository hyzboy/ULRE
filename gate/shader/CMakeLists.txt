cmake_minimum_required(VERSION 3.28)

macro(SetupToolTarget name)
    target_include_directories(${name}
        PRIVATE ${CMAKE_SOURCE_DIR}/src
                ${CMAKE_SOURCE_DIR}/gate/shader
                ${CMAKE_SOURCE_DIR}/other_engines/niagara/extern/glm
                ${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/include)
    set_property(TARGET ${name} PROPERTY FOLDER "ULRE/Gates/Shader")
    if(MSVC)
        set_target_properties(${name} PROPERTIES VS_DEBUGGER_WORKING_DIRECTORY ${ULRE_RUNTIME_PATH})
        set_property(TARGET ${name} PROPERTY VS_DPI_AWARE "PerMonitor")
    endif()
endmacro()

add_executable(VertexLoaderConsistency
    VertexLoaderConsistency.cpp)
SetupToolTarget(VertexLoaderConsistency)
if(BUILD_TESTING)
    add_test(NAME VerifyVertexLoaderConsistency
        COMMAND VertexLoaderConsistency ${CMAKE_SOURCE_DIR}/ShaderLibrary/module/vertex)
    set_tests_properties(VerifyVertexLoaderConsistency
        PROPERTIES LABELS "shader_tooling;baseline")
endif()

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
SetupToolTarget(ShaderResourceSchemaRegressionGate)
ulre_codegen_bind(ShaderResourceSchemaRegressionGate)
target_compile_definitions(ShaderResourceSchemaRegressionGate
    PRIVATE ULRE_REPO_ROOT="${CMAKE_SOURCE_DIR}")

if(BUILD_TESTING)
    add_test(NAME shader_resource_schema_regression_gate
        COMMAND ShaderResourceSchemaRegressionGate)
    set_tests_properties(shader_resource_schema_regression_gate
        PROPERTIES LABELS "shader_tooling;baseline"
                   WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    foreach(regression_group
            glsl interface descriptor cache materialization pipeline reflection module-invariants)
        add_test(NAME shader_resource_schema_regression_gate.${regression_group}
            COMMAND ShaderResourceSchemaRegressionGate ${regression_group})
        set_tests_properties(shader_resource_schema_regression_gate.${regression_group}
            PROPERTIES LABELS "shader_tooling;baseline;${regression_group}"
                       WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    endforeach()
endif()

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
    add_test(NAME scene_render_template_resolver_regression
        COMMAND ScenePassProfileResolverRegression
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(scene_render_template_resolver_regression
        PROPERTIES LABELS "shader_tooling;template")
    add_test(NAME shader_include_root_regression
        COMMAND ScenePassProfileResolverRegression --compiler-root
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(shader_include_root_regression
        PROPERTIES LABELS "shader_tooling;compiler")
endif()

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
    add_test(NAME shader_document_production_regression
        COMMAND ShaderDocumentProductionRegression --smoke
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(shader_document_production_regression
        PROPERTIES LABELS "shader_tooling;document;production")
endif()
