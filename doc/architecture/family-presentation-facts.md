# Family presentation facts and dynamic geometry (D10)

`FamilyPresentationFacts` is a pointer-free observation contract for render
families that keep their own execution pipeline. `BuildFamilyPresentationCandidates`
filters non-visible/non-drawable facts and stable-sorts them by pass, route,
family, layer, depth and stable identity. It owns no GPU resources and does not
replace any family's execution order.

`DynamicMeshRenderPipeline` now exports per-record `GetPresentationFacts` and
`CollectPresentationFacts`. CPU publishing keeps the existing version/update
path; a record is drawable only after a GPU version is current and ready.
Removal stops publication (or reports non-visible/non-drawable until reaped).
Dynamic geometry remains independent of physics/Jolt.

Evidence: `TestDynamicMeshContract` verifies published/unready/removed facts;
`TestDynamicMeshGPU`, `TestSplineMeshContract`, `TestSplineMeshGPU` preserve
update and retirement behavior.

## Particles (D11)

`ParticleRenderPipeline::GetPresentationFacts` exports stable `ParticleGPU` facts
with capacity as `item_count`, submitted draw count as `revision`, and readiness
derived from source binding/status. Simulation step ordering is untouched.
`TestParticleRenderGPU` checks facts, CPU/GPU counts, submission and shutdown;
`TestParticleContract`, `TestParticleSimulation`, and the
`GPUInstanceStaticParticles` example build provide the ordinary-particle and
static-instance comparison evidence.

## Impostor (D12)

`MakeImpostorPresentationFacts` and `ImpostorLodSystem::GetPresentationFacts`
derive pointer-free `Impostor` facts from the existing LOD decision. Loading or
unready decisions stay non-drawable and retain model fallback; completed
decisions publish one drawable quad. The dedicated view, texture and shadow
policy fields (`model_color_visible`, `model_shadow_visible`, billboard quad)
remain authoritative in the existing decision and are not rewritten here.

Evidence: `TestImpostorLod` checks loading/completed/disabled facts, and
`TestImpostorViews`, `TestImpostorBillboardGPU`, `TestImpostorGpuBatchGPU`,
`TestImpostorAssetLoadGPU`, `TestImpostorShadowGPU` preserve dedicated view,
batch, loading and shadow behavior.

## Lines (O10)

`LineRenderPipeline`, `SimpleLineRenderPipeline` and `DebugLineShapeManager`
export distinct `Line`, `SimpleLine` and `DebugLine` family facts. The two line
pipelines remain separate (LineQuad screen-space width versus LineList 1px),
and DebugLine keeps its own buffer/readiness path. Existing collect stats,
line counts, depth configuration and GPU buffers are unchanged.

Evidence: `TestSimpleLineContract` checks separate family facts and empty
non-drawable state; `TestLineUseGateGPU`, `TestLineGrowthGPU`,
`TestDebugLineShapeContract` and `TestPipelineRetireGPU` preserve line use
gates, growth/retirement and debug-line behavior. `TestLineShapeGenerator`
still has its pre-existing RetroCamera outline assertion failures (LSG-41),
unrelated to this change.

## Text (O11)

`TextRenderPipeline` exports pointer-free facts per existing font/layer bucket.
UI2D regular and HUD text stay in the shared `Text` family and keep current
layout/bucket order; `RenderLayer::Overlay` debug/stat text uses `StatText` and
is sorted after UI2D by `sort_layer` without changing any layout or submission
code. Counts come from published draw characters and generation.

Evidence: `TestTextRectLayout` checks family classification and empty facts;
`TestTextTeardown` and `TestTextBufferCoverageGPU` preserve text resource
publication, teardown and GPU coverage.

## 2D and overlays (O12)

`CullAndSort2DSystem::CollectPresentationFacts` exports `Sprite2D` facts in the
existing sorted order using layer, order and tree order as the common layer/
depth key. The Sprite2D bridge (`Sprite2DSyncSystem`), lazy Hierarchy2D group
installation, transparent layer order and diagnostic-off behavior are
unchanged. Gizmo overlay remains on its dedicated `RenderLayer::Gizmo` pass and
is not merged into the 2D node table.

Evidence: `TestDefaultSystemAssembly` checks lazy installation and 2D fact
ordering against existing sorted entries; `TestPrimitiveHandleLifecycle`
preserves Sprite bridge handle/use contracts.
