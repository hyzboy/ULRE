ulre_example_project(AtmosphereSkyMinimal
    SOURCES AtmosphereSkyMinimal.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Render.Contracts ULRE.Scene.Vulkan ULRE.InlineGeometry CMCore CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(AtmosphereSkySunGizmo

    SOURCES AtmosphereSkySunGizmo.cpp

    LIBS ULRE.Work ULRE.WorldAssembly ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Contracts ULRE.Scene.Vulkan ULRE.InlineGeometry ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(AtmosphereSkyAmbient

    SOURCES AtmosphereSkyAmbient.cpp

    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData ULRE.InlineGeometry CMCore ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(BasicLitSunDirection

    SOURCES BasicLitSunDirection.cpp

    LIBS ULRE.Work ULRE.WorldAssembly ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData ULRE.InlineGeometry CMCore ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(IBLEnvironment

    SOURCES IBLEnvironment.cpp

    LIBS ULRE.Work ULRE.WorldAssembly ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData ULRE.InlineGeometry CMCore CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(IBLEnvironmentMipStream
    SOURCES IBLEnvironmentMipStream.cpp
    LIBS ULRE.Work ULRE.WorldAssembly ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData ULRE.InlineGeometry CMCore CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(SkyEnvironmentShowcase

    SOURCES SkyEnvironmentShowcase.cpp

    LIBS ULRE.Work ULRE.WorldAssembly ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData ULRE.InlineGeometry CMCore CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(SkyCubeSphere

    SOURCES SkyCubeSphere.cpp

    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Scene.Vulkan ULRE.ShaderMaterialData ULRE.InlineGeometry ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(SkyCubeSphereOct

    SOURCES SkyCubeSphereOct.cpp

    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Scene.Vulkan ULRE.ShaderMaterialData ULRE.InlineGeometry ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(SkyLambertDome

    SOURCES SkyLambertDome.cpp

    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Scene.Vulkan ULRE.ShaderMaterialData ULRE.InlineGeometry ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)