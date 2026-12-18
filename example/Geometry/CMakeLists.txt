include_directories(${CMAKE_CURRENT_SOURCE_DIR}/../../src/Scene/Vulkan)        # For GeometryTest

# 2026-12-09：_Obsolete/ 已正式弃用并从仓库删除
#   ExtrudedPolygonTest  —— 旧版手动销毁路径退役，未保留替代实现
#   WallsFromPolyline    —— 旧版手动顶点池/几何销毁路径退役，不再保留源码

# 线渲染几何
CreateProject(MixedBufferMeshes                  MixedBufferMeshes.cpp)
CreateProject(LineRender                        LineRender.cpp)
CreateProject(SimpleLineRender                  SimpleLineRender.cpp)
CreateProject(DynamicMeshShowcase                DynamicMeshShowcase.cpp)
CreateProject(SplineMeshShowcase                 SplineMeshShowcase.cpp)
CreateProject(SplineCurveEditor                  SplineCurveEditor.cpp)

add_subdirectory(LoadGeometry)
add_subdirectory(LoadModel)
add_subdirectory(ClusterCutProbe)
