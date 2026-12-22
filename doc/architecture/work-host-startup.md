# Work host startup boundary (H12)

`ULRE.Work` owns window/frame driving and the `WorkObject` lifecycle only. Its
link interface contains no `ULRE.WorldAssembly`, `ULRE.World.Physics`, or Jolt
target; concrete applications choose those libraries explicitly. Physics
examples link `ULRE.World.Physics`, while non-physics examples such as
`SimpleCube` and `DrawTriangle` build with `ULRE.WorldAssembly` and no physics
target. `WorkManager` continues to drive the existing ECS render call and host
frame hook; default render configuration is unchanged.

Evidence: `ULRE.Work` target interface inspected (no WorldAssembly/Physics/Jolt
edge), `TestAppFrameworkClose` passed, `SimpleCube`/`DrawTriangle` and
`GPUInstanceStaticParticles` build without physics; physics examples retain
explicit `ULRE.World.Physics` links.
