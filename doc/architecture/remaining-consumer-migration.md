# Remaining diagnostic, example and test consumers (M12)

Remaining test consumers of planning forwarders were migrated to canonical
`hgl/render/planning/*` headers. Tests that require the ECS component-mask
adapter continue to include the ECS `RenderStrategyTable.h` compatibility
wrapper; it is a real adapter, not a stale alias. Legacy forwarder headers and
`ULRE.Scene.Assets` were removed in M13 after the zero-consumer check; no
assertion or screenshot baseline was deleted or rewritten to make a failing
test pass.

Diagnostic/example builds and representative family suites:

- `RenderDiagnosticsFixture`, `CascadeShadowMap`, `Physics01BoxStacking`, and
  the earlier M11 examples build with the migrated headers.
- 13 selected CTest suites passed: `TestDefaultSystemAssembly`,
  `TestCullOutputStreamContract`, `TestSimpleLineContract`,
  `TestDynamicMeshContract`, `TestParticleRenderGPU`, `TestImpostorLod`,
  `TestMaterialBindingBoundary`, `TestRenderStrategyTable`,
  `TestTextRectLayout`, `TestPassCandidateExtraction`,
  `TestPresentationFacts`, `TestModelAsset`, and
  `TestMultiMaterialModelTemplate`.
- Existing baseline diagnostics remain separately reported: CSM sampler source
  contract (`ClampToEdge`) and `TestLineShapeGenerator` LSG-41 RetroCamera
  geometry assertions.
