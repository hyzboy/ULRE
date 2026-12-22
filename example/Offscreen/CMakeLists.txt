# 离屏渲染：先渲染到纹理（颜色 / 深度），再作为贴图显示。

ulre_example_project(RenderToTexture

    SOURCES RenderToTexture.cpp

    LIBS ULRE.Work ULRE.WorldAssembly ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData ULRE.InlineGeometry CMCore CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(RenderToTextureColorDepth
    SOURCES RenderToTextureColorDepth.cpp
    LIBS ULRE.Work ULRE.WorldAssembly ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData ULRE.InlineGeometry CMCore CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(MultiWindowRT
    SOURCES MultiWindowRT.cpp
    LIBS ULRE.Work ULRE.WorldAssembly ULRE.ECS.Render.Vulkan ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Assets ULRE.ShaderMaterialData CMCore CMMath CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(MultiframeTargets
    SOURCES MultiframeTargets.cpp
    LIBS ULRE.Work ULRE.WorldAssembly ULRE.ECS.Render.Vulkan ULRE.Render.Vulkan ULRE.Scene.Vulkan CMCore CMCoreType ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(MultiviewSharedWorld
    SOURCES MultiviewSharedWorld.cpp
    LIBS ULRE.Work ULRE.WorldAssembly ULRE.ECS.Render.Vulkan ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core CMCore CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)