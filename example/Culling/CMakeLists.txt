# GPU 剔除（T3 线）：引擎 GPUCullSystem 的**正式示例**。
# 剔除以引擎为准（EntityGPU 表 + L2W 池 + GeometryAABB 池 → cull shader → gather 四表
# → ICB 接管 + 每批计数）；示例只装配实体与相机，不建 compute / 缓冲 / BDA 地址表。

ulre_example_project(GPUDrivenCull

    SOURCES GPUDrivenCull.cpp

    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData ULRE.InlineGeometry CMCore CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
# P5-B D7 验收台架：E1-E5 场景源（`CAF_SCENARIO`），供 `run_cull_acceptance` 判定。
# 台架同时依赖 Bridge（捕获/RPC）与 DebugView（D7 身份视图），两者缺一不建。
if(ULRE_ENABLE_DEBUG_BRIDGE AND ULRE_ENABLE_DEBUG_VIEW)
    ulre_example_project(CullAcceptanceFixture
        SOURCES CullAcceptanceFixture.cpp
        LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Render.Contracts ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData ULRE.InlineGeometry CMCore CMCoreType CMHash ${HGL_MATH_LIB}
        CAPABILITIES DEBUG_BRIDGE DEBUG_VIEW
    SHADER_PROGRAM_BUILD)
endif()

option(ULRE_ENABLE_GPU_SYNC_VALIDATION_TEST "Enable the interactive Vulkan synchronization validation test" OFF)
if(BUILD_TESTING AND ULRE_ENABLE_GPU_SYNC_VALIDATION_TEST AND TARGET GPUDrivenCull)
    add_test(NAME GPUCullSyncValidation
        COMMAND ${CMAKE_COMMAND}
            "-DEXAMPLE=$<TARGET_FILE:GPUDrivenCull>"
            "-DRUNTIME_DIR=${ULRE_RUNTIME_PATH}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/GPUCullSyncValidation.cmake")
    set_tests_properties(GPUCullSyncValidation PROPERTIES
        LABELS "vulkan;integration"
        RUN_SERIAL TRUE
        TIMEOUT 150)
endif()
