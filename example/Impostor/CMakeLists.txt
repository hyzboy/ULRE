# Impostor：FlightHelmet 实时生成、显示、导出与预烘焙加载示例。
ulre_example_project(ImpostorShowcase
    SOURCES ImpostorShowcase.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core CMCore CMMath CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)