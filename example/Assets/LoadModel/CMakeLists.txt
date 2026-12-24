# Uses CreateProject macro from example/CMakeLists.txt.

ulre_example_project(LoadModel

    SOURCES LoadModel.cpp

    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Asset.Data ULRE.Scene.Core ULRE.ShaderMaterialData CMCore CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
