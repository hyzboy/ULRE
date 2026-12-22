# 材质：PBR/Lit 配方、材质数据行(SSBO)、纹理集、运行时切换与 MaterialRecipe 入口。

ulre_example_project(MaterialRecipeEntry

    SOURCES MaterialRecipeEntry.cpp

    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData ULRE.InlineGeometry CMCoreType ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(PBRMeshTextureArrayGrid
    SOURCES PBRMeshTextureArrayGrid.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.ShaderMaterialData ULRE.InlineGeometry CMCore CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(PBRMatrix
    SOURCES PBRMatrix.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.ShaderMaterialData CMCore CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(PBRAdvanced
    SOURCES PBRAdvanced.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.ShaderMaterialData CMCore CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(SingleSphereMaterialSwitch
    SOURCES SingleSphereMaterialSwitch.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData ULRE.InlineGeometry CMCore CMCoreType ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(BasicLitMeshes
    SOURCES BasicLitMeshes.cpp
    LIBS ULRE.Work ULRE.WorldAssembly ULRE.ECS.Render.Vulkan ULRE.Scene.Vulkan CMCore ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(FullPrecisionLitMeshes
    SOURCES FullPrecisionLitMeshes.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData ULRE.InlineGeometry CMCore ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(CoverageVariants
    SOURCES CoverageVariants.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData ULRE.InlineGeometry CMCore CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(AlphaModes
    SOURCES AlphaModes.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData ULRE.InlineGeometry CMCore CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(MaterialErrorFallback
    SOURCES MaterialErrorFallback.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData ULRE.InlineGeometry CMCore CMCoreType ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(GLTF_DamagedHelmet
    SOURCES GLTF_DamagedHelmet.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Assets ULRE.Scene.Core ULRE.ShaderMaterialData CMCore CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(GLTF_FlightHelmet
    SOURCES GLTF_FlightHelmet.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Assets ULRE.Scene.Core ULRE.ShaderMaterialData CMCore CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)