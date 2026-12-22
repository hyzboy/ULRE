include_directories(${CMAKE_CURRENT_SOURCE_DIR}/../../src/Scene/Vulkan)        # For GeometryTest

# 2026-12-09：_Obsolete/ 已正式弃用并从仓库删除
#   ExtrudedPolygonTest  —— 旧版手动销毁路径退役，未保留替代实现
#   WallsFromPolyline    —— 旧版手动顶点池/几何销毁路径退役，不再保留源码

# 线渲染几何
ulre_example_project(MixedBufferMeshes
    SOURCES MixedBufferMeshes.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData ULRE.InlineGeometry CMCore ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(LineRender
    SOURCES LineRender.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan CMMath CMCoreType ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(SimpleLineRender
    SOURCES SimpleLineRender.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan CMMath CMCoreType ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(DynamicMeshShowcase
    SOURCES DynamicMeshShowcase.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core CMCore CMMath CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(SplineMeshShowcase
    SOURCES SplineMeshShowcase.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.World.Core ULRE.World.Physics ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData ULRE.InlineGeometry CMCore CMMath CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD JOLT)
ulre_example_project(SplineCurveEditor
    SOURCES SplineCurveEditor.cpp
    LIBS ULRE.Work ULRE.WorldAssembly ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.ShaderMaterialData CMCore CMMath CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
add_subdirectory(ClusterCutProbe)
