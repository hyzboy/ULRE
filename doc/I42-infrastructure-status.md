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

## H2 capacity and synchronization evidence

Measured on Release Windows x64 (this run):

| Gate / probe | Result | Time |
|---|---:|---:|
| `TestImpostorJobGPU` | passed | 0.75 s |
| `TestImpostorLifecycleGPU` | passed | 0.78 s |
| `TestImpostorGpuBatchGPU` | passed | 1.35 s |
| `TestImpostorGpuConvertGPU` | passed | 0.84 s |
| `TestImpostorShadowGPU` | passed | 1.07 s |
| `TestInstanceShadowGPU` | passed | 2.70 s |
| `TestCardShadowCsmPartitionGPU` | passed | 0.94 s |
| `TestImpostorEndToEndGPU` | passed | 1.32 s |
| 21-test I42 acceptance subset | 21/21 passed | 16.50 s |

Contract capacities (compile-time asserted constants):

- Demand wire v2: 64 B header + 64 x 4 B layer bitmap = 320 B packet; 16 packets per host frame = 5120 B (`kImpostorDemandFrameBytes`); feedback ring = 4 slots; max 128 active tickets; max 2048 layers per ticket.
- Work budget: `SetMaxInFlightCaptures` default 4 in-flight captures; `StepIncremental` caps completions and captures per step by `max_captures_per_step`; failed init and failed `InitializeSnapshotResources` consume the same per-step capture budget; ready published layers are never re-captured in place.
- Color and shadow-direction subscriptions share one ticket union and one per-epoch `StepIncremental` budget (no separate shadow quota).
- Existing waits vs added waits: no new blocking wait was added in cancellation/retirement paths; G6 charges completion work at poll time instead of waiting. Full timeline instrumentation (capture/texture read-write timestamps, peak residency ledger, exact multi-segment draw counts) is not yet wired as a context-owned telemetry surface and is listed as follow-up.

## H3 contract update and support scope

Verified opt-in paths:

- Color on-demand generation through the context-owned `ImpostorDemandCoordinator` with explicit host `PumpImpostorFrame(epoch)` ticks; same-epoch replay is idempotent.
- Shadow-direction demand only as an additional ticket/channel on the same coordinator union and work budget.
- GPU proxy record failure fallback (E5), observer view snapshot ownership (F1), diagnostic shadow observation slices (F2a), and fail-closed shadow proxy eligibility (F2) are contract/GPU-probed.
- Shadow proxy eligibility currently evaluates only; production shadow suppression remains opt-in disabled and falls back to drawing the original shadow casters.
- Diagnostic incremental generation (`StepIncremental`) is bounded by per-step capture count and in-flight capture cap; ready published layers are append-only and never overwritten in place.

Fallback policy:

- Any late proxy record failure aborts the managed frame without submit and falls back to the model path on the next frame.
- Invalid/expired demand tickets, mismatched producer domains, and unknown subscriptions are rejected without mutating published snapshots.
- Failed init or failed snapshot resource initialization consumes the same per-step capture budget as successful work.

Deliberately not claimed as complete in I42:

- Single context-owned ledger enforcing the full 16-packet x 320 B host-frame feedback quota across all producers and all async convert/upload queues with retry/backoff.
- Live production registration/ticket consumption wiring and automatic host tick in the render frame loop.
- Full texture capture/convert residency and synchronization timeline instrumentation.

## Handoff to I43 (not I44)

1. Wire the live frame host to call `PumpImpostorFrame` once per host epoch and register/unregister `ModelBatchSystem` demand tickets in production, keeping the existing opt-in boundary.
2. Add the single context-owned feedback ledger enforcing the 16 x 320 B frame quota, bounded async convert/upload queues, retry/backoff, and peak residency/bytes telemetry.
3. Add end-to-end cold-start lifecycle coverage for cancellation during convert/upload, ring exhaustion rotation, and external snapshot hold during in-flight sampling on the live path.
4. Keep shadow proxy suppression disabled until eligibility is validated under real cascade/light-direction scenes; do not start I44 work in this handoff.

## Known boundaries / follow-up

- Host-wide 16 packets x 320 B feedback quota and bounded async convert/upload queues with retry backoff are not yet fully enforced as one context-owned ledger.
- Live frame host tick and production registration/consumption wiring remain diagnostic-gated.
- `TestCSMIncrementalPass` has a pre-existing unrelated content assertion failure (`MaterialFallback` log text absent from `MaterialResolver.cpp`).
