# ─────────────────────────────────────────────────────────────────────────────
# Benchmark —— 阶段八 实机压测工程（T8.1 场景 / T8.2 监控）
#
# 与 `test/ecs/TestGPUModelStress.cpp`（无头 CPU 口径）互补：
#   无头台架量「不碰显卡时」的 CPU 记账/内存收益（10,000 模型 / 40,000 部件）；
#   本目录跑**真机渲染路径**，规模受引擎三个 4096 硬上限约束（见各示例文件头注释）。
# ─────────────────────────────────────────────────────────────────────────────

ulre_example_project(ChessboardStress

    SOURCES 01_ChessboardStress.cpp

    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.World.Core ULRE.World.Physics ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData ULRE.InlineGeometry CMCore CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD JOLT)
ulre_example_project(MultiframeSubmissionBench
    SOURCES MultiframeSubmissionBench.cpp
    LIBS ULRE.Work ULRE.WorldAssembly ULRE.ECS.Render.Vulkan ULRE.Render.Vulkan ULRE.Scene.Vulkan CMCore ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(LargeSceneBaselineExample
    SOURCES LargeSceneBaselineExample.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Asset.Data ULRE.Scene.Core ULRE.ShaderMaterialData CMAssetsManage CMCore CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
