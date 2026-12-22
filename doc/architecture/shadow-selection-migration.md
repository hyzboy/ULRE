# Shadow selection and cascade migration (S11)

Shadow selection continues to use the existing `RenderCollectSystem` shadow
strategy (`PassScope` / `ShadowProxy` distance and caster facts), existing
cascade partition/projection code and sampler configuration. R34's readonly
candidate scan and execution-time identity resolution apply to shadow passes
without changing cascade splits, projection matrices or sampler assets. The
historical `CascadeShadowMap` summary and new regressions are recorded
separately below.

Evidence:

- `TestSyncShadowContrast`, `TestInstanceShadowGPU`,
  `TestCardShadowProductionGpuGate`, and `TestCardShadowPublicExclusionGPU`
  passed.
- `TestCSMIncrementalPass` reaches its existing sampler source-contract failure
  only: `contract/sampler.toml` / `SamplerPreset.cpp` reports the pre-existing
  forbidden old spelling `ClampToEdge` (exit 11). CSM coherence/coverage/spin
  checks before that gate passed; this baseline issue was not weakened or
  changed.
- `TestShadowUsesGPU`: 106/107 checks passed; the single failure is the global
  Vulkan validation guard triggered by the test's injected WSI present-failure
  path (`SwapchainColor` image presented in `UNDEFINED` after injected present
  failure), not a shadow-selection/cascade check. This validation symptom is
  recorded as a separate baseline diagnostic, not counted as a clean pass.
