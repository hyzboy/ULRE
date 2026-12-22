ulre_example_project(GPUInstanceStaticParticles
    SOURCES GPUInstanceStaticParticles.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Assets ULRE.Scene.Core CMAssetsManage CMCore CMMath CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(GPUInstanceDynamicParticles
    SOURCES GPUInstanceDynamicParticles.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan CMCore CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(GPUParticleSimulation
    SOURCES GPUParticleSimulation.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.Render.Vulkan ULRE.Scene.Vulkan CMCore CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)