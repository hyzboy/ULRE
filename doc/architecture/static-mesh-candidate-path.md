# Static mesh candidate and template path (S10)

Ordinary static meshes enter the shared production path through:

1. `RenderCollectSystem` acquiring one `WorldRenderSyncHandoff` and emitting
   read-only `PassCandidateIdentity` values via `CollectPrimitiveCandidates`;
2. execution-time entity resolution and the existing template normalization
   (`EnsurePrimitiveModelTemplate` / `EnsureAutomaticPrimitiveTemplate`);
3. `RenderBatchPipeline` selection, sorting and batching with primitive
   topology included in template-group keys;
4. the single existing recording path in `PrimitiveRenderSystem` /
   `PrimitiveRenderPipeline`. Unready candidates do not get a second draw.

No parallel static-mesh execution path or duplicate submission was added in
this task. The existing production wiring already covers the acceptance path;
this commit records the path and validation evidence.

Evidence:

- `DrawTriangle` and `SimpleCube` examples build against the migrated headers.
- `TestPresentationFacts` and `TestPassCandidateExtraction` cover candidate
  filtering/sorting and identity extraction.
- `TestPrimitiveHandleLifecycle` covers inline/registry binding and source
  contracts forbidding raw-entity candidate caching.
- `TestMaterialBindingBoundary` covers template primitive-type batch keys.
- `TestStaticMeshMultiMaterial` and `TestStaticMeshModelProgressive` preserve
  template material and progressive loading behavior.
