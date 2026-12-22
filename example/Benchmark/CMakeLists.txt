# ─────────────────────────────────────────────────────────────────────────────
# Benchmark —— 阶段八 实机压测工程（T8.1 场景 / T8.2 监控）
#
# 与 `src/ecs/tests/TestGPUModelStress.cpp`（无头 CPU 口径）互补：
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
# T8.3：把压测包成 CTest。默认关——它需要**真实 Vulkan 设备 + 能开窗口的会话**，
# 无头 CI 上必然失败；按 example/Culling 的既有约定用选项隔离。
option(ULRE_ENABLE_GPU_MODEL_STRESS_TEST "注册 GPU 模型实机压测（729 棋盘 + 350 骰子，需真实 GPU）" OFF)

# 该压测的验收判据（ChessboardStressValidate.cmake）必须读到 P3/P4 剖析报表，
# 而报表由 `FrameProfiler` 在 `ULRE_ENABLE_PROFILING=1` 下才产生：
# 关闭时 `SampleCount()` 恒为 0，示例的报表块整块跳过 ⇒ 脚本必然失败在
# 「稳态运行未打印 P3 快路径报表」，与渲染正确性无关。
# 因此把两个选项绑定，避免在关闭 profiling 的配置下注册一个不可能通过的测试。
if(BUILD_TESTING AND ULRE_ENABLE_GPU_MODEL_STRESS_TEST AND NOT ULRE_ENABLE_PROFILING)
    message(WARNING
        "GPUModelChessboardStress 需要 ULRE_ENABLE_PROFILING=ON（P3/P4 报表来源），"
        "当前为 OFF ⇒ 不注册该测试。若确需压测验收，请以 -DULRE_ENABLE_PROFILING=ON 重新配置。")
endif()

if(BUILD_TESTING AND ULRE_ENABLE_GPU_MODEL_STRESS_TEST AND ULRE_ENABLE_PROFILING AND TARGET ChessboardStress)
    add_test(NAME GPUModelChessboardStress
        COMMAND ${CMAKE_COMMAND}
            "-DEXAMPLE=$<TARGET_FILE:ChessboardStress>"
            "-DRUNTIME_DIR=${ULRE_RUNTIME_PATH}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/ChessboardStressValidate.cmake")
    set_tests_properties(GPUModelChessboardStress PROPERTIES
        LABELS "vulkan;integration;stress"
        RUN_SERIAL TRUE
        TIMEOUT 300)
endif()
