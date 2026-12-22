# Application and mixed-example consumer migration (M11)

Application/example CMake declarations keep explicit `LIBS` based on actual
capabilities rather than inheriting WorldAssembly or physics transitively.
`SimpleCube`, `DrawTriangle`, `GPUInstanceStaticParticles`, `GizmoUsage`,
`RenderToTexture`, `GPUDrivenCull`, and the Jolt-enabled
`Physics01BoxStacking` example build in the Debug configuration with generator
and shader-program-build enabled. Non-physics hosts link `ULRE.WorldAssembly`
without `ULRE.World.Physics`; the physics example links `ULRE.World.Physics`
explicitly. CMake's example dependency check passed during configure.

No legacy asset/planning forwarder include remains in application/example
production sources. Existing assembly consumer tests
(`TestWorldAssemblyLevelConsumer`, `TestWorldAssemblyGizmoConsumer`,
`TestWorldAssemblyOffscreenConsumer`) and non-physics/physics host builds are
the acceptance evidence.
