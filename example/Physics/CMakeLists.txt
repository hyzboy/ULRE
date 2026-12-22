# JoltPhysics 对接范例 1~4（GUI 可视化）
# 场景搭建来自 src/ecs/tests/PhysicsScenarios.cpp（与无头测试共用同一真源）
ulre_example_project(Physics01BoxStacking
    SOURCES 01_BoxStacking.cpp PhysicsAppCommon.h ../../src/ecs/tests/PhysicsScenarios.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.World.Core ULRE.World.Physics ULRE.ECS.Core ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData CMCore CMMath ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD JOLT)
ulre_example_project(Physics02CapsuleCompound
    SOURCES 02_CapsuleCompound.cpp PhysicsAppCommon.h ../../src/ecs/tests/PhysicsScenarios.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.World.Core ULRE.World.Physics ULRE.ECS.Core ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData CMCore CMMath ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD JOLT)
ulre_example_project(Physics03KinematicPlatform
    SOURCES 03_KinematicPlatform.cpp PhysicsAppCommon.h ../../src/ecs/tests/PhysicsScenarios.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.World.Core ULRE.World.Physics ULRE.ECS.Core ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData CMCore CMMath ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD JOLT)
ulre_example_project(Physics04RaycastSensor
    SOURCES 04_RaycastSensor.cpp PhysicsAppCommon.h ../../src/ecs/tests/PhysicsScenarios.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.World.Core ULRE.World.Physics ULRE.ECS.Core ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData CMCore CMMath ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD JOLT)
ulre_example_project(PhysicsCollisionExample
    SOURCES PhysicsCollisionExample.cpp ../Shared/AssetProbe.h
    LIBS ULRE.ECS.Render.Vulkan ULRE.World.Core ULRE.World.Physics ULRE.ECS.Core ULRE.Asset.Data CMCore CMCoreType ${HGL_MATH_LIB}
    CAPABILITIES JOLT)