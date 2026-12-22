# Transition retirement (M13)

All entries in `cmake/architecture_transitions.json` were re-checked across
main-repository sources, CMake, scripts and tests. After the consumer migrations
(M10/M12) there were zero remaining consumers of the legacy forwarders and the
`ULRE.Scene.Assets` alias.

Removed:

- `inc/hgl/scene/vulkan/assets/{AssetLoadGraph,ModelDependencyExtractor,ModelLoadPlan,PrimitiveAssetSpec,PrimitiveAssetFile}.h`;
- `inc/hgl/ecs/support/pipeline/{BatchOrdering,BatchPlanning,MaterialSelectionFacts,MaterialSelectionPolicy,RenderPassSlot}.h`;
- `inc/hgl/ecs/support/pipeline/RenderStrategyTable.h` (its ECS component-mask
  conversion was moved to the explicit adapter
  `inc/hgl/ecs/support/pipeline/EcsRenderPlanningAdapter.h`);
- the `ULRE.Scene.Assets` CMake alias.

The transition registry is now empty (`transitions: []`) and the module
boundary check passes. The declaration rule forbids the new ECS adapter from
`ULRE.ECS.Core`, preserving the core-without-render dependency edge. The CSM
source contract now points at the canonical planning strategy header, keeping
the existing strategy assertions intact.

Validation: `python -B scripts/tests/test_architecture_transitions.py` (6
tests) passed; `python -B scripts/check_module_boundaries.py --repo-root .`
passed; CMake configure's module/example boundary checks passed; sanitized
representative targets rebuilt (`TestRenderStrategyTable`,
`TestCSMIncrementalPass`, `TestSceneVulkanContextConsumer`,
`TestPrimitiveAssetFile`, `SimpleCube`); targeted tests passed except the
documented pre-existing CSM sampler `ClampToEdge` baseline failure.
