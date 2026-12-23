# Release and bounded runtime acceptance (M15)

> 后续修复与复验见 [`followup-acceptance.md`](followup-acceptance.md)；本页保留当时的 Release 运行记录。

## Builds

- Clean multi-config tree `build-m14-sg-on-jolt-on` built the representative
  Release examples: `CascadeShadowMap`, `RenderToTexture`, `ImpostorShowcase`,
  `DualWorldShadows`, `GPUInstanceStaticParticles`, and `SimpleCube`.
- Clean diagnostic-off tree `build-m15-diag-off` (`DEBUG_BRIDGE=OFF`,
  `DEBUG_VIEW=OFF`, `PROFILING=OFF`, generator/Jolt ON) built Release
  `SimpleCube`, `RenderToTexture`, `TestECSCoreBoundary`, and
  `TestDefaultSystemAssembly`. Both selected CTest targets passed, and a bounded
  diagnostic-off `SimpleCube` run exited 0 with `status=Closed` and
  `AppFramework` close arbitration `status=0` (no unclosed live device).

## Bounded example runs (Release, repo root, 20 s process timeout unless noted)

| Example | Command/env | Result |
|---|---|---|
| CascadeShadowMap | `CSM_FRAMES=12 CSM_SELFCHECK=1` | Exit 0. `[CSMSELF] PASS`, distinct=4 (>=2), `fnv1a64=0x8F69A9FDCC252783`; close `status=Closed`. Historical baseline Debug summary `0x1711...`/exit 1 is not reproduced as a hard Release pixel pin; Release intentionally pins dimensions/distinct only. |
| RenderToTexture | `RTT_FRAMES=12 RTT_SELFCHECK=1` | Exit 0. `[RTTSELF] PASS`, 1280x720, distinct=185 (>=50), digest `0x2FE508B8C8EF5568`; close `status=Closed`. A non-fatal `[RTTORT] FAIL` diagnostic line remains in the log and is recorded separately from the passed selfcheck. |
| ImpostorShowcase | `IMP_FRAMES=12 IMP_SELFCHECK=1` | Exit 0. `[IMPSELF] PASS`, 1280x720, distinct=244 (>=2), digest `0x00C2D0608F51283D`; close `status=Closed`. Baseline loading-frame failure is not observed in this bounded Release run. |
| DualWorldShadows | `DWS_FRAMES=32 DWS_SELFCHECK=1` (30 s) | Exit 0. All four sample frames (1/9/17/25) completed; main-world digest stayed unchanged when child light changed, child digest changed when child light changed and stayed unchanged when main light changed: `[DWS] PASS`. Close `status=Closed`, no unclosed live device. The baseline access violation (`0xC0000005`) is not reproduced; 12 frames is insufficient for the 25-frame selfcheck. |
| GPUInstanceStaticParticles | `GSP_FRAMES=48 GSP_SELFCHECK=1` | Exit 1, same baseline symptom: `[GSPSELF] FAIL` expecting default-zero digest while observed digest matches baseline `0x765F9A1624C04555`; close still `status=Closed`. Recorded as an existing selfcheck/expectation configuration limitation, not a clean pass. |
| SimpleCube | `SC_FRAMES=12`, both normal and diagnostic-off Release | Exit 0 in both; close `status=Closed` and no unclosed live device. |

## Unverified / recovery conditions

- `LoadModelMeshletPipelineCheck` was not re-run in this turn because the
  baseline already lacks a converted `*.model` fixture and no verified new input
  sample is available; recovery condition is a valid GLTF input and regenerated
  converter/model output.
- `TestCSMIncrementalPass` still has its pre-existing Debug sampler source
  contract failure (`ClampToEdge` in `SamplerPreset.cpp`), unchanged and not
  weakened; recovery requires a separate sampler spelling migration while
  preserving `contract/sampler.toml` behavior.
- Release does not pin pixel digests by design; frame digest differences from
  Debug baselines are recorded above and not treated as hard failures unless
  dimensions/distinct bounds fail.
