# 文本渲染：SDF 字形、多行 / 竖排排版、多字体源与描边效果。

ulre_example_project(TextDraw

    SOURCES TextDraw.cpp

    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Assets ULRE.Scene.Core CMCore CMCoreType ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(DrawMultiLineText
    SOURCES DrawMultiLineText.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Assets CMCore CMCoreType ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(SDFTextEffects
    SOURCES SDFTextEffects.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core CMMath CMCoreType ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(MultiFontSource
    SOURCES MultiFontSource.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core CMMath CMCoreType ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(TextVertical
    SOURCES TextVertical.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Assets ULRE.Scene.Core CMCore CMCoreType ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(TextRectLayout
    SOURCES TextRectLayout.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core CMCore CMMath CMCoreType ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(TextDrawMonoBitmap
    SOURCES TextDrawMonoBitmap.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core CMCore CMCoreType ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(TextLiveEditShowcase
    SOURCES TextLiveEditShowcase.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core CMCore CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)