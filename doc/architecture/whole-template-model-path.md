# Whole-template model path (G10)

Whole-template models continue to enter the shared render path through the
existing `GPUModelRefComponent` / `GPUInstancedModelBatchComponent` carriers and
template material tables. Node/part layout, material rows, primitive topology,
Meshlet mapping and template retirement remain in their existing owners.
`RenderCollectSystem` publishes one template carrier, not per-part primitive
snapshots; failed template preparation is tracked by entity identity and does
not publish a partial model. Template materials are released only through the
existing manager/proof-gated retirement path.

Evidence: `TestModelAsset`, `TestModelAutoInstantiate`,
`TestStaticMeshModelProgressive`, `TestMultiMaterialModelTemplate`,
`TestModelMaterialBinding`, and `TestModelStreamingSystem` pass, covering
template counts, material bindings, failure rollback/retry, multi-material and
progressive loading, and shared read lifetime.

## Instances and indirect draws (G11)

Instance and template expansion keep the existing GPU tables and indirect
command path. Empty batches produce no commands, alpha blending keeps its layer
and draw behavior, model-to-entity/group mappings and indirect instance counts
remain driven by the existing planning/GPU cull contracts. The source contract
test now checks the extracted `BatchPlanning.h` alignment/row summation rather
than the pre-extraction inline spelling; semantic capacity checks are retained.

Evidence: `TestInstanceTransformGPU`, `TestInstanceAlphaBlendGPU`,
`TestInstanceShadowGPU`, `TestModelIndirectUsesGPU`, `TestBatchPlanKeys`,
`TestBatchLayoutStaging`, `TestGPUModelComponents`, `TestGPUModelTemplate`,
`TestGPUModelExpansionParity`, and `TestGPUModelExpansionAggregation` pass.
