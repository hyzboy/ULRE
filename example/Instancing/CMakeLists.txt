# 实例化：RenderCollector 自动合并（同几何 / 同材质 / 同程序）批量绘制。

ulre_example_project(AutoInstance

    SOURCES AutoInstance.cpp

    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Core ULRE.Scene.Vulkan ULRE.ShaderMaterialData ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(AutoMergeMaterialInstance
    SOURCES AutoMergeMaterialInstance.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Core ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData CMCore CMCoreType ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(GPUModelChessboard
    SOURCES GPUModelChessboard.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Render.Contracts ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData ULRE.InlineGeometry CMCore CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(GPUModelMultiMaterial
    SOURCES GPUModelMultiMaterial.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core CMCore CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(GPUInstancedDataRows
    SOURCES GPUInstancedDataRows.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData CMCore CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(GPUInstancedMultiMesh
    SOURCES GPUInstancedMultiMesh.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData CMCore CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(GPUInstanceBatch
    SOURCES GPUInstanceBatch.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core CMCore CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(GPUInstanceTextureArray
    SOURCES GPUInstanceTextureArray.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Assets ULRE.Scene.Core CMCore CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
option(ULRE_ENABLE_GPU_MODEL_MULTI_MATERIAL_TEST "Run multi-material regression on a real Vulkan device" OFF)
if(BUILD_TESTING AND ULRE_ENABLE_GPU_MODEL_MULTI_MATERIAL_TEST AND TARGET GPUModelMultiMaterial)
    add_test(NAME GPUModelMultiMaterialIntegration
        COMMAND ${CMAKE_COMMAND}
            "-DEXAMPLE=$<TARGET_FILE:GPUModelMultiMaterial>"
            "-DRUNTIME_DIR=${ULRE_RUNTIME_PATH}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/GPUModelMultiMaterialValidate.cmake")
    set_tests_properties(GPUModelMultiMaterialIntegration PROPERTIES
        LABELS "vulkan;integration;gpu-model"
        RUN_SERIAL TRUE
        TIMEOUT 380)
endif()
