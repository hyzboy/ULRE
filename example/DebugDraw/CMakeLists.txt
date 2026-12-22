# 调试可视化：包围盒、坐标轴、地面网格等场景辅助绘制。

ulre_example_project(RenderBoundBox

    SOURCES RenderBoundBox.cpp

    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData ULRE.InlineGeometry CMCore CMMath CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(RenderBoundBoxLineList
    SOURCES RenderBoundBoxLineList.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData ULRE.InlineGeometry CMCore CMMath CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(RenderDebugLineShapes
    SOURCES RenderDebugLineShapes.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan CMCore CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(RenderSceneCurves
    SOURCES RenderSceneCurves.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan CMCore CMMath CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(SimplestAxis
    SOURCES SimplestAxis.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Scene.Vulkan ULRE.ShaderMaterialData ULRE.InlineGeometry CMCore CMCoreType ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(PlaneGrid3D
    SOURCES PlaneGrid3D.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Render.Contracts ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData ULRE.InlineGeometry CMCore CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
option(ULRE_ENABLE_RENDER_BOUND_BOX_TEST "Run bounding-box line topology regression on a real Vulkan device" OFF)
if(BUILD_TESTING AND ULRE_ENABLE_RENDER_BOUND_BOX_TEST AND TARGET RenderBoundBox)
    add_test(NAME RenderBoundBoxIntegration
        COMMAND ${CMAKE_COMMAND}
            "-DEXAMPLE=$<TARGET_FILE:RenderBoundBox>"
            "-DRUNTIME_DIR=${ULRE_RUNTIME_PATH}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/RenderBoundBoxValidate.cmake")
    set_tests_properties(RenderBoundBoxIntegration PROPERTIES
        LABELS "vulkan;integration;render"
        RUN_SERIAL TRUE
        TIMEOUT 140)
endif()
