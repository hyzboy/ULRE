ulre_example_project(SkinRenderExample
    SOURCES SkinRenderExample.cpp ../Shared/AssetProbe.h
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Assets ULRE.Scene.Core ULRE.ShaderMaterialData CMAssetsManage CMCore CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(SkinAnimExample
    SOURCES SkinAnimExample.cpp ../Shared/AssetProbe.h
    LIBS ULRE.Scene.Assets CMCore CMCoreType ${HGL_MATH_LIB})
ulre_example_project(MorphTargetExample
    SOURCES MorphTargetExample.cpp ../Shared/AssetProbe.h
    LIBS ULRE.Scene.Assets CMCore CMCoreType ${HGL_MATH_LIB})