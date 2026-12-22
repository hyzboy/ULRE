# World assembly level and SimpleScene consumers (H10)

`LevelLoader` and `SimpleScene` remain in `ULRE.WorldAssembly` and consume the
existing ECS/Scene assembly objects without adding a Work dependency or a
second render/device owner. Level runtime nodes keep self-created geometry
ownership separate from borrowed `GeometryHandle` identities; inline/primitive
assets retain their existing lifetime rules, and failed loads release entries
incrementally through the existing idempotent runtime-node release flags.
`SimpleScene` continues building primitives, materials and cameras through the
existing builders. WorldAssembly has no `hgl/work`, `WorkManager` or
`AppFramework` reference in production sources.

Evidence: `TestLevelFile`, `TestLevelRefs`, `TestLevelLoadGPU`,
`TestWorldAssemblyLevelConsumer`, `TestWorldAssemblyOffscreenConsumer`, and
`TestWorldAssemblyGizmoConsumer` passed, covering file loading, borrowed asset
identity, GPU level load, failure/release paths and independent assembly
consumers.
