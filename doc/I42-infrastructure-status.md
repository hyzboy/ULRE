# I42 infrastructure status

Branch: `feature/asset-metadata-freshness`

## G7 acceptance evidence

Command:

```
ctest --test-dir E:\ULRE\build -C Release -R '^(TestImpostor.*|TestCullOutputStreamContract|TestFrameSubmission|TestInstanceShadowGPU|TestCardShadowCsmPartitionGPU)$' --output-on-failure --timeout 300
```

Result: 21/21 passed (Release, Windows x64), including:

- `TestImpostorJobGPU`: bounded incremental work, failed-init budget charge, shared color/shadow ticket union, one work budget per host epoch, idempotent pump, shared snapshot registry.
- `TestImpostorLifecycleGPU`: replacement/cancel/retry, old snapshot external hold after replacement, batch view replacement, shutdown with active work, manager reuse, scoped manager teardown and device close ordering.
- `TestImpostorGpuBatchGPU`: proxy record failure contracts (E5), dual-context isolation, fallback to model, D5b camera create/destroy/recreate topology, world teardown.
- `TestImpostorShadowGPU`, `TestInstanceShadowGPU`, `TestCardShadowCsmPartitionGPU`, `TestImpostorEndToEndGPU`: shadow observation slices, shadow fallback matrix, CSM partition, end-to-end path.
- `TestCullOutputStreamContract`, `TestFrameSubmission`: CPU wire/record contracts.

## Implemented gates

- E5: fail-closed late proxy record failure; sealed draw list, one-shot fault injection, frame abort without submit, model fallback.
- G5a: versioned demand wire (ticket + producer domain), registry, consumer tombstones/atomic validation, copy use-set and ring retirement.
- F1: frozen outer `ObserverViewSnapshot`, explicit shadow observation owner scope, observation records decoupled from color visibility.
- F2a: diagnostic per-owner/cascade shadow slices from the actual light view; original model never suppressed.
- F2: fail-closed `EvaluateShadowProxyEligibility`; production shadow suppression remains disabled.
- F3: shadow fallback matrix coverage.
- G5: context-owned `ImpostorDemandCoordinator` (registry + job manager), `AcquireJobSnapshot`, idempotent host epoch pump, lazy creation, shutdown.
- G6: completion-rate and failed-init work budget accounting; append-only publication guard for already `Ready` layers.
- G6 shadow feedback: shadow-direction demand joins the same ticket registry and union; no independent shadow quota.

## H1 full build and regression audit

- Full Release build (`cmake --build E:\ULRE\build --config Release -- /m /v:minimal`): ULRE engine, ECS, render, scene, shader tooling and the test/example targets built; the only build failure was `src/Tools/TexConv/cli/TexConv.vcxproj` (MSB3073 custom step). `src/Tools/TexConv` is the pre-existing unrelated STL-only tool subtree and was not modified.
- Full CTest (`ctest --test-dir E:\ULRE\build -C Release --output-on-failure --timeout 300 -j 4`): 475 registered; 437 passed, 38 reported failed, of which 8 were `Not Run` because their executables were not built after the build failure.
- Executed failures are outside the I42 gate surface or pre-existing content/source-contract assertions, including `TestCSMIncrementalPass` (missing `MaterialFallback` log text in `MaterialResolver.cpp`), `TestGPUModelExpansionAggregation` (source/shader contract assertion), `TestBufferHandleLifecycle` (source-scan BO count assertions), shader-schema baseline gates, and several resource-retirement/telemetry contract tests. They were not modified by I42.
- I42 acceptance subset rerun sequentially: 21/21 passed (see G7).
- Resource retirement: `TestImpostorLifecycleGPU` passed manager scope teardown, shutdown with active work (`ActiveJobCount==0`, `ActiveEstimatedBytes==0`), external snapshot hold after replacement/cancel, manager reuse after shutdown, and `DestroyDependents`/close ordering. `TestImpostorGpuBatchGPU` passed dual-context isolation and world teardown. `TestImpostorJobGPU` passed scoped manager destruction with active work.

## Known boundaries / follow-up

- Host-wide 16 packets x 320 B feedback quota and bounded async convert/upload queues with retry backoff are not yet fully enforced as one context-owned ledger.
- Live frame host tick and production registration/consumption wiring remain diagnostic-gated.
- `TestCSMIncrementalPass` has a pre-existing unrelated content assertion failure (`MaterialFallback` log text absent from `MaterialResolver.cpp`).
