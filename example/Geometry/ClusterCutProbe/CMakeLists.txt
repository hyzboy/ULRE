# C3b-2 探针：GPU compute cut 与 CPU 参考 cut 逐 ID 对拍（需真实设备）
ulre_example_project(ClusterCutProbe
    SOURCES ClusterCutProbe.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Assets ULRE.Scene.Core CMCore CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)