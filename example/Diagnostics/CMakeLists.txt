ulre_example_project(TextureFormat
    SOURCES TextureFormat.cpp
    LIBS ULRE.Render.Vulkan CMCore ${HGL_MATH_LIB})
# 诊断台架同时依赖 Bridge 与 DebugView，两者缺一不建。
if(ULRE_ENABLE_DEBUG_BRIDGE AND ULRE_ENABLE_DEBUG_VIEW)
    ulre_example_project(RenderDiagnosticsFixture
        SOURCES RenderDiagnosticsFixture.cpp
        LIBS ULRE.Work ULRE.WorldAssembly ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData ULRE.Debug CMCore ${HGL_MATH_LIB}
        CAPABILITIES DEBUG_BRIDGE DEBUG_VIEW
    SHADER_PROGRAM_BUILD)
endif()
