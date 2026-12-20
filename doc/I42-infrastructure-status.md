# I42 infrastructure status and repair record

Branch: `feature/asset-metadata-freshness`

This document records the I42 gate implementation followed by the review-driven repair pass. Claims below are limited to what was actually built and tested; unverified items are listed explicitly.

## Review-driven repair commits

| Area | Commit | Result |
|---|---|---|
| Outer frame authority / E5 hold | `6555bc4ce` | Observer snapshot and outer-frame epoch are owner-only at `managed_frame_depth == 1`; nested CSM/card `RenderTo` no longer validates or mutates outer authority. E5 model fallback hold uses the outer frame epoch, not per-pass `frame_serial`. `TestImpostorShadowGPU` emits zero nested snapshot-invalidation warnings and asserts outer epoch advances once per outer frame. |
| Shadow observation freshness | `36f936260` | Leases require non-zero world/observer/view/entity/topology/binding/source/draw/frame identities. Shadow slices require exact owner/snapshot world, observer, logical view and outer epoch match; stale or missing leases produce no slice and are never relabeled with current owner identity. Real CSM prepass leaves slices empty (fail-closed) until same-generation observation exists. |
| Coordinator close lifecycle | `e29c14c10` | `StopProducers` closes admission/cancels without waiting; `ReleaseAfterGpuQuiesce` releases renderers, scratch, published and registry references only after the close path proves quiescence. `Shutdown`/destructor wait at most once and remain idempotent. `GetImpostorDemandCoordinator`/peek reject after stop, preventing resurrection. External snapshot holders remain valid. |
| Demand ticket reconciliation | `33233f3c0` | ModelBatch pass-0 reconciles demand bindings against active entity indices and releases tickets for absent slots. Ledger producers are unregistered on release/reconcile/destruction. Ticket refusal count is observable. |
| Work budget and channel semantics | `593dd5da2` | Coordinator configures a non-zero default per-step work budget (default 1); initialization success/failure and capture submit/completion consume the same budget; failed views have bounded exponential retry backoff. Ticket channel is immutable; color/shadow use separate tickets joining the same union and budget. |
| Context feedback ledger | `ce0e5e8b4` | Context-owned `ImpostorFeedbackLedger` enforces 16 x 320 B = 5120 B per host frame across registered producers with per-ticket fair rotation, backpressure/denied counters, and independent ledgers per context. GPUCull registers/releases producers and reserves packets. |
| Live opt-in wiring | `726f609e8` | `WorldRenderRunner::SetImpostorDemandLiveEnabled(true)` (default off) pumps the coordinator once per outer host epoch. `ModelBatchBuildSystem` registers/unregisters auto-source tickets, polls GPU feedback requested bitmap through GPUCull, updates subscription demand, and binds the published partial snapshot while retaining model fallback when absent/invalid. GPU cold-start probe: first frame model=1, subscription and job created, only needed layer generated (ready 1/25), GPU decision reaches `Impostor`. |

## Verified tests

Repair verification commands:

```powershell
cmake --build E:\ULRE\build --config Release --target TestImpostorGpuBatchGPU TestImpostorJobGPU TestImpostorLifecycleGPU TestImpostorShadowGPU -- /m /v:minimal
ctest --test-dir E:\ULRE\build -C Release -R '^(TestImpostorGpuBatchGPU|TestImpostorJobGPU|TestImpostorLifecycleGPU|TestImpostorShadowGPU)$' --output-on-failure --timeout 300
ctest --test-dir E:\ULRE\build -C Release -R '^(TestImpostor.*|TestCullOutputStreamContract|TestFrameSubmission|TestInstanceShadowGPU|TestCardShadowCsmPartitionGPU)$' --output-on-failure --timeout 300
ctest --test-dir E:\ULRE\build -C Release --output-on-failure --timeout 300 -j 4
```

Results on Windows x64 Release:

- Modified GPU tests: 4/4 passed (`TestImpostorGpuBatchGPU`, `TestImpostorJobGPU`, `TestImpostorLifecycleGPU`, `TestImpostorShadowGPU`).
- I42 acceptance subset: 21/21 passed (16.72 s).
- Full CTest: 475 registered; 437 passed; 38 failed/not-run (8 not-run because executables missing). The failure list is identical to the pre-repair in-session full run. The original pre-session baseline commit was not independently rebuilt/re-run in this pass, so these failures are recorded as unresolved pre-existing failures rather than proven unrelated.
- Full Release build was not repeated after the repair commits; affected targets built successfully. Earlier full build failed only in the unrelated pre-existing `src/Tools/TexConv/cli/TexConv.vcxproj` custom step (MSB3073), which was not modified.

## Evidence details

- `TestImpostorGpuBatchGPU` logs `r7 live first_model=1 shared=1 job=1 ready=1 impostor=1 ... job_info=1 status=2 reason=0 ready_views=1/25` and exits 0. This proves opt-in host tick + GPU feedback + partial snapshot publication + proxy decision on one layer while 24 unneeded layers remain ungenerated.
- `TestImpostorGpuBatchGPU` R4 probe verifies absent-entity reconciliation releases demand bindings; R6 ledger probe verifies two producers each receive 8 packets (total 16, 5120 B), rotation across frames, solo producer 16, denied unregistered producer 0, and an independent second ledger 16.
- `TestImpostorJobGPU` verifies same-epoch pump idempotence, budget bounded per epoch, immutable ticket channel conflict rejection, stop rejects new work, release clears registry references while external snapshot remains valid.
- `TestImpostorLifecycleGPU` verifies replacement/cancel/retry, external snapshot hold, shutdown with active work, manager reuse and close ordering.
- `TestImpostorShadowGPU` verifies real multi-cascade frames without observer snapshot invalidation warnings.

## Implemented earlier I42 gates (retained)

- E5 fail-closed late proxy recording failure; frame abort without submit and model fallback.
- G5a versioned demand wire v2 (64 B header, 320 B packet, 16-packet/5120 B frame), ticket registry, consumer validation, ring retirement.
- F1 frozen observer snapshot + explicit shadow owner scope + observation records separate from color visibility.
- F2a diagnostic shadow slices; F2 fail-closed eligibility contract with production shadow suppression still disabled; F3 fallback matrix.
- G5 context-owned coordinator; G6 bounded completion/failed-init accounting and append-only ready layer publication; G6 shadow-direction demand union.

## Remaining boundaries / not fully verified

- Live dual-context isolation uses separate context-owned coordinators/ledgers; the new R7 live cold-start probe exercised one live world. Existing B6 tests dual ECS worlds sharing one graphics context, not two independent live contexts.
- End-to-end live-path cancellation during convert/upload, ring exhaustion rotation under full live load, and external snapshot hold during in-flight sampling are covered only by component/lifecycle probes, not one combined live cold-start scenario.
- Full texture/capture residency and synchronization timeline instrumentation and peak-byte telemetry are not wired as a context telemetry surface.
- Shadow proxy suppression remains opt-in disabled (original models cast shadows).
- I43 follow-up remains as previously listed; I44 not started.
