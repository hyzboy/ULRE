ulre_example_project(BillboardShowcase
    SOURCES BillboardShowcase.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core CMCore CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(BillboardSpiralShowcase
    SOURCES BillboardSpiralShowcase.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Assets ULRE.Scene.Core ULRE.ShaderMaterialData CMAssetsManage CMCore CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)