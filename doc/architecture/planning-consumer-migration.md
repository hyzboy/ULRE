# Planning consumer header migration (M10)

Tools and standalone planning consumers now include the canonical headers under
`hgl/render/planning/` directly. ECS headers that require the ECS component-mask
adapter continue to include the ECS `RenderStrategyTable.h` compatibility wrapper,
which forwards to the planning table; that adapter is not a standalone planning
contract.

Legacy forwarders and the `ULRE.Scene.Assets` alias were removed in M13 after
all consumers moved to canonical headers/targets. Primitive format/parser/writer
and unknown-version behavior is unchanged.

Evidence: `TestRenderPlanningStandalone`, `TestAssetPlanningStandalone`,
`TestPrimitiveAssetFile`, `TestPrimitiveHandleLifecycle`,
`TestMaterialDataRowBinding`, `TestGeometryAssetFile`,
`TestGeometryAssetOwnership`, and `TestImpostorAssetLoadGPU` passed. No missing
samples were reported by these suites.
