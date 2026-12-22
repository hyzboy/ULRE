# 入门：最小可运行的单个图元（三角形 / 立方体 / 球体），ECS 骨架最短路径。

ulre_example_project(DrawTriangle
    SOURCES DrawTriangle.cpp ../Shared/ExampleBoundedRun.h
    LIBS ULRE.Work ULRE.WorldAssembly CMCore
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(SimpleCube
    SOURCES SimpleCube.cpp ../Shared/ExampleBoundedRun.h
    LIBS ULRE.Work ULRE.WorldAssembly CMCore CMCoreType
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(SimpleSphere
    SOURCES SimpleSphere.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData CMCoreType ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)