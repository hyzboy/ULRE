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
