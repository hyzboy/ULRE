# 2D World 层级管理演示：Transform2D 树级联、Layer2D 排序、子树裁切、HUD。

ulre_example_project(Hierarchy2DShowcase

    SOURCES Hierarchy2DShowcase.cpp

    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Core ULRE.Scene.Vulkan ULRE.Scene.Core CMCoreType ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(Sprite2DShowcase
    SOURCES Sprite2DShowcase.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Core ULRE.Scene.Vulkan ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)