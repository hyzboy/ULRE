# Render Diagnostics Workflow

## Purpose
Diagnose ULRE Vulkan rendering failures through engine-embedded telemetry instead of screenshots or third-party frame captures.

## Prerequisites

- Debug channel `debugbridge` is enabled in `ULRE_DEBUG.toml`.
- ULRE has created a Vulkan device so `DebugBridgeServer` can start.
- The MCP server is launched with `python tools/ulre-mcp-server/mcp_server.py`.

## Diagnosis order

`get_render_health` has no complete production alert coverage: an empty ledger
is reported as unavailable, not healthy. `get_pass_metrics` returns synchronized
frame snapshots and pass times but not all stored Vulkan statistics. Collection
is bounded-partial: a frame whose queries stay unavailable for `kMaxCollectAttempts`
polls is published with `partial:true` and `dropped_pass_count>0` (available
passes keep recording order), so one stuck query can no longer freeze history —
`no_gpu_history` alongside live submissions now means the queries themselves
never executed, not a queue-head deadlock. `timestamp_period_ns` and `frame_id`
ride with the snapshot for unit and source-frame verification. The
main-scene primitive pipeline inspector is frame/world scoped; fast-path replay
and bounded entity-sample coverage are explicit. See
`doc/render-introspection-handoff.md` for current limitations.

1. Call `get_render_health`.
2. Classify alerts:
   - `Camera`: viewport/projection/Z convention mismatch.
   - `TextureManager`: missing asset or fallback binding.
   - `Pipeline`: shader or pipeline creation failure.
3. Call `get_pass_metrics` and rank passes by `gpu_time_ms`.
   Call `inspect_render_pipeline` to inspect its `world_id`, `frame_serial`,
   stage `coverage`, and metric units. Use `trace_entity_render_state` with the
   same selectors; `Unknown` means the entity was not covered, not that it rendered.
   `audit_cache_invariants` is tri-state; only a complete evaluation can return PASS.
4. `dump_render_target` and `dump_buffer` are deprecated compatibility tools. They return `deprecated_dump_api`; use `list_capture_targets` + `capture_frame` or `list_capture_buffers` + `capture_buffer` instead.
5. Call `list_capture_targets`, then `capture_frame` with an available swapchain, Debug View or explicitly opted-in managed offscreen `target_id` and a supported `attachment`. Poll `get_capture_status` using the returned `request_id`; release terminal status with `release_capture`. Queued requests expire after 30 seconds. Use `list_capture_buffers` and `capture_buffer` for registered GPU buffers; DrawCount `frame_id` is a dispatch sequence, while `source_world_id/source_frame_serial` identify its source world frame. This survivor count is not actual GPU draw execution.
   Use `color_depth` when both attachments must belong to the same submitted frame.
6. Use `analyze_capture` with the returned `metadata_path` for luminance, R32F depth, normals or surface. Debug View color has a binary alpha mask; swapchain statistics include background. Unknown color space requires an explicit override.
7. For masked world-position bounds, request `color_depth` on the Debug View target and pass its depth `metadata_path` plus the same result's color `metadata_path` as `mask_metadata_path`. The pair must match group, frame, target, camera and viewport. Swapchain `clear_depth` is recorded from the actual full clear when known; otherwise it is null and depth analysis remains unavailable. Unmasked reconstruction still requires `allow_unverified_depth_producers`.
8. `compare_captures` verifies compatible image layout and context when available. Strict captures require viewport/camera provenance. Ordinary offscreen captures may use explicit `allow_pixel_only_unverified: true` with `allow_unverified_context: true`; this reports scene/device/camera/viewport as unverified and is not a baseline verdict.
9. When the symptom looks like data corruption or a tearing-like artifact rather than a bad pixel value, use `inspect_sync_trace` to read the recorded barrier for a specific `capture_id`, then `audit_sync_trace` to check the declarations against them. See "Resource synchronization trace" below for why the overall verdict is normally `UNKNOWN`.
10. Conclude with a reproducible root cause and the exact engine subsystem/file to change.

## Two-phase cull and generation audit

`inspect_render_pipeline` carries two additive nodes:

- `cull_streams`: `available`, `early_draw_count`, `late_draw_count`,
  `shadow_draw_count`, `reason`. Counts come from `GPUCullSystem.DrawCount`
  (`CullOutputStream`: `MainEarly=0`, `Shadow=1`, `MainLate=2`). They are sampled
  only while the `debugbridge` channel is enabled: the engine waits the last
  submit fence once per frame and reads 16 bytes. Treat such a session as a
  diagnostic session, never as a performance measurement.
- `part_history`: `available`, `hzb_mode` (`Off` / `Single` / `TwoPhase`),
  `history_valid`, `read_index`, `write_index`, `zero_generation_entities`,
  `hzb_build` (`width`, `height`, `mip_count`, `reversed_z`, `build_mask`,
  `reduce_count`, `early_built`, `final_built`, `single_built`).
  `zero_generation_entities` counts `Active` `EntityGPU` rows whose
  `entity_generation == 0`, which the GPU treats as "unpublished". It is
  collected by a full-table scan only while `debugbridge` is enabled.
  `hzb_build` is per-frame CPU bookkeeping from successful scheduled HZB
  reduction recordings; it does not add GPU work.

`audit_cache_invariants` evaluates:

- `ActiveEntityZeroGenerationViolation`: `FAIL` when an active row has
  `entity_generation == 0`, or when an `entity_trace.samples` entry reports
  `generation == 0`; the evidence lists up to 8 violating sample names.
- `TwoPhaseHistoryStarvation`: `FAIL` when `hzb_mode == "TwoPhase"`,
  `history_valid == true`, `early_draw_count == 0` and `late_draw_count > 0`.
  Cold start (`history_valid == false`) is `PASS` with
  `cold_start_history_invalid`; a non-TwoPhase run is `PASS` with
  `hzb_mode_not_two_phase`; unavailable counts or a legacy snapshot without
  `part_history` is `UNKNOWN`, never `PASS`.
- `TwoPhaseHZBBuildIncomplete`: `FAIL` when `hzb_mode == "TwoPhase"` but
  `hzb_build` does not report both `early_built` and `final_built` with
  `reduce_count == 2`; non-TwoPhase is `PASS` with `hzb_mode_not_two_phase`;
  missing metrics are `UNKNOWN`.

`CullIdentity` bypasses entity/part/meshlet culling in the main gather, so that
frame invalidates part history instead of publishing it; other debug views keep
publishing. For unattended finite-frame checks use `CB_DEBUG_VIEW=<mode>` with
`CB_FRAMES=N`.

## Resource synchronization trace

Three tools, in increasing order of interpretation:

| Tool | What it does | What it does not do |
|---|---|---|
| `get_sync_trace` (bridge method) | returns one page of a published capture: declared `use` events plus the barriers actually recorded | no aggregation, no fence, no readback |
| `inspect_sync_trace` (MCP) | passes selectors and `capture_id`/`cursor`/`limit` straight through | does not merge pages or summarize |
| `audit_sync_trace` (MCP) | pulls a capture's full page set and runs eight rules | does not claim GPU execution |

Prerequisites: `ULRE_DEBUG.toml` must enable `vksync` (or `vksyncshadow`)
before the frame is recorded. Enabling the channel later only affects frames
recorded afterwards; the 8-frame history is what it is.

Paging contract:

- `world_id` + `frame_serial` may be given together; both omitted means the
  newest capture. Giving only one means "any world" / "any serial".
- Paging must pass `capture_id` and `cursor` together and must not also pass
  a selector. Mixing them returns `cursor_requires_capture_id_only`.
- `limit` defaults to 128, caps at 256, and is rejected outside `[1,256]`.
- A page is truncated by real encoded bytes at 256 KiB. If one entry cannot
  fit, the call fails with `entry_exceeds_page_byte_limit` rather than
  returning a silently short page.
- An evicted capture returns `capture_expired` with the latest id. It never
  falls back to the newest capture.

Serialization rules worth knowing when reading the JSON:

- `stage`/`access` are `{"hex":"0x0000...","names":[...]}`. Never parse the
  number form: 64-bit masks do not survive JavaScript numbers.
- `capture_id`, `world_id`, `resource_id`, `generation`, `event_id` are
  decimal **strings** for the same reason. `frame_serial` stays a number.
- `events[]` is one ordered sequence where each entry carries
  `"entry":"use"` or `"entry":"barrier"`. Uses come first, then barriers.
- Manual barriers carry `"dependency_reasons":["reason_unknown"]`. That is
  deliberate: the engine has no causal data for them and will not invent it.
- `gpu_completion` is always `"unknown"`.

`audit_sync_trace` rules and their three states:

| Rule | PASS | FAIL | UNKNOWN |
|---|---|---|---|
| `declared_use_present` | declared uses exist | — | capture has no uses |
| `capture_completeness` | no drops | — | any dropped event/use |
| `submit_state` | — | submission failed | submitted (GPU completion unproven) or any other state |
| `manual_barrier_reasons` | no manual barriers | — | any manual barrier |
| `dependency_direction` | every barrier has a destination scope and a valid source | empty destination, or empty source that is not a layout transition | — |
| `layout_continuity` | every image chain connects | a chain breaks | no image barriers |
| `generation_consistency` | one generation per resource id | same id, two generations | no identities |
| `boundary_order` | acquire → submit → present in order | out of order | fewer than two boundaries observed |

Overall status is `FAIL` if any rule fails, else `UNKNOWN` if any rule is
unknown, else `PASS`. **A normal capture therefore reports `UNKNOWN`**, not
`PASS`: `submit_state` cannot be `PASS` without a fence, and this path never
adds one. Read the per-rule findings, not just the overall status.

Compatibility: an engine without the method returns
`UNKNOWN: bridge_method_unavailable`; an unrecognized `schema_version`
returns `UNKNOWN: unsupported_schema`; a disabled channel returns
`UNKNOWN: sync_trace_channel_disabled`.

Device regression (R10): `python tools/hzb-acceptance/run_r10.py --frames 900`
exercises three independent proofs on a finite-frame session — (A) paging one
`capture_id` with a small `limit` and checking every page stays bound to the same
immutable capture/schema/frame state with a monotonically advancing cursor;
(B) letting the 8-slot ring wrap under natural load and confirming an evicted id
returns `capture_expired` rather than silently swapping frames; (C) offline
old-schema degradation (schema 2 ⇒ `dependency_direction` UNKNOWN, unsupported
schema ⇒ fetch UNKNOWN). When paging by id, normalize the decimal-string
`capture_id` to an integer before passing it to the bridge. The long-lease
writing-first skip is covered by the CPU tests `TestSyncTrace` /
`TestDebugBridgeLifecycle`; the bridge read lease is released per request. See
`doc/resource-sync-debugbridge-migration-plan.md` §5.1 for the recorded matrix.
The R10 PASS is a *protocol-behavior* proof, not GPU causality; in the W10 E3
four-state ledger (`doc/resource-sync-range-model.md` §11) it is "scenario-passed",
while zero-misculled / performance / cross-frame WAR remain "unproven".

## Camera contract

The engine contract is Vulkan RH, Z-up, ZO `[0,1]`, `m00 > 0`, and `m11 < 0` for the default positive-height viewport.

Do not mix OpenGL depth conventions or negative-Y viewport assumptions into fixes.

## Dump interpretation

- A depth capture with an unexpectedly large cleared ratio indicates low scene coverage or incorrect depth state.
- A color capture with `byte_count == 0` is a failed or unavailable capture, not a valid black frame.
- Buffer capture is only meaningful after `FrameDebugger::CollectPending()` is called by the application/engine frame loop.

## Tool failure handling

If the MCP reports `ULRE bridge unavailable`, verify:

1. `ULRE_DEBUG.toml` contains `debugbridge = true`.
2. The engine process is running and its Vulkan device is initialized.
3. No stale engine process is holding the named pipe.

## Advanced quantitative diagnosis

Use fixed numeric tools before looking at any image attachment.

1. Call `set_debug_view` to request `world_normal`, `shading_normal`, `base_color`, `surface`, `emissive`, `uv0`, `meshlet`, `geometry_id`, `cull_identity`, or the optional `world_position` RGBA32F view. `meshlet` uses the 256-color palette keyed by Meshlet descriptor row and requires offline `GLTFConvert --meshlet` assets; direct (non-Meshlet) geometry falls back to the same hue plus a 1px checkerboard, so the marker answers "this geometry has no meshlet data". `geometry_id` is the pure identity view: both pipeline paths color by the same `geometry_id`, so use it to ask "which geometry is this" and `meshlet` to ask "did it go through the meshlet path". On screen the modes are bound to `Alt+digit` (see `doc/debug-analysis-and-view-modes.md`); `emissive` has no hotkey because only `tex_emissive` feeds it. `cull_identity` captures an unculled opaque-meshlet baseline as raw `rgba32u`: channels are entity index, entity generation, absolute Part row, and absolute Meshlet descriptor row; alpha-test/transparent batches and unsupported integer attachment formats are unavailable.
2. Poll `get_debug_view` until `mode` equals the request; an `error` means the pass did not succeed. Note `last_error`: request-mode is one-shot, so after a failed frame the state may already fall back to `off` and the current `error` field is cleared — `last_error` is sticky until the next successful apply and carries the real reason (e.g. `identity_format_unavailable`). Use it to tell "request was reset by design" apart from "format/material variant unsupported"; an empty scene or unsupported reference stays UNKNOWN, never PASS. For `cull_identity`, this applied state also arms the next frame's gather bypass; request the capture after it is applied. Capture its `target_id`, then set `off` when finished. The process-wide status is for the most recently handled world, not a world selector.
3. `get_camera_matrices` returns the latest snapshot, not necessarily the capture's camera or frame; do not use it to reconstruct an older capture.
4. Prefer `analyze_capture` with the capture's `metadata_path` so format, row pitch,
   color space, frame/camera context and Debug View alpha mask come from the manifest:
   - `analyze_luminance` for exposure, dead pixels, and NaN/Inf;
   - `analyze_normals` for length error, zero normals, and Z-axis distribution;
   - `analyze_surface` for roughness, metallic, and AO distributions.
5. If the raw capture is a depth RT:
   - `analyze_depth` for cleared/invalid coverage and depth histogram;
   - `reconstruct_world_pos` for sampled world-position bounds.
   `cull_identity` color captures use `rgba32u` (four little-endian uint32 channels) and no color-space or alpha-mask semantics; decode its `channel_semantics` from the manifest rather than running color analyzers.
6. HZB mip-chain (P2-2) validation:
   - `list_capture_buffers` must show `GPUCullSystem.HZBDepth` (registered only when DebugBridge is on).
   - The chain is a plain `float` SSBO laid out mip0..mipN with `ceil-half` sizes; at 1280×720 it is 4,915,376 bytes, so read it in chunks with `capture_buffer` (limit is 4 MiB per request, 4-byte aligned).
   - The dispatch runs **only** on frames that have a queued readback request, using the last completed main depth texture. Capture the main-view depth in the same window and compare per mip against `HZBDiagnosticOracle` (engine convention is reversed-Z ⇒ conservative reduction is `min`).
   - Production Hi-Z occlusion culling stays off: `GPUCullSystem::hzb_culling_enabled_` is `false`, which keeps `addr_hzb_depth`/`hzb_mip_count` out of `WorldAddresses` even when the diagnostic buffer exists.
6. Call `compare_captures` for repeated captures or shader regression. It requires compatible
   formats, dimensions, viewport and camera; because scene identity is missing and device
   identity is not checked, set `allow_unverified_context: true` only when that limitation is acceptable.
   - MAE/RMSE/PSNR are computed over all RGB channel samples in the intersection of valid masks;
     `channel_metrics` also reports each channel separately.
   - `threshold` is in normalized encoded-channel units; a pixel changes only when any RGB
     channel's absolute error is strictly greater than it.
   - SSIM uses non-overlapping 8×8 windows (partial edge windows allowed), population variance,
     per-channel SSIM averaged equally, then weighted by each window's valid pixel count.
     It is an encoded-channel similarity measure, not a perceptual metric.
   - `changed_regions` uses 4-connectivity, analyzes up to 262,144 pixels and returns at most
     the largest 64 areas. Above the component-analysis limit, only that metric is unavailable.
   - `mask.coverage_changed_pixels` reports the symmetric difference separately; it is not
     folded into image-error metrics. Heatmap coverage changes are white (255).
   - Read `algorithm_parameters`, `input_capture_ids`, sample counts and `limitations` alongside
     scores. PSNR infinity is represented by `psnr: null` and `psnr_infinite: true`.
   - `compare_frames` is the legacy raw-file interface; provide width, height, format and row
     pitch when applicable. The PGM heatmap is evidence, not a baseline verdict.
7. For Position RT verification, select `world_position`, capture `color_depth` from that debug target in one request, then call `analyze_capture` with `operation: "world_position_rt"` and `operation: "position_crosscheck"` (the latter also takes the paired depth manifest as `depth_metadata_path`). Read the measured near/middle/far error bands; they are descriptive and have no fixed physical tolerance.
8. Call `analyze_shadow_semantics` for shadow interpretation. Mark `is_shadow_map_depth: true` only for an actual shadow-map depth capture: non-clear ratio is caster projection coverage, not screen shadow. Screen-space shadow ratio remains unavailable without a real same-frame receiver shadow factor/mask; cascade, PCF and bias assumptions are reported only when captured.

## Quantitative decision tree

- **World normal length-error ratio > 5%**: investigate the encoded channel and valid-pixel mask. The current view normalizes its output and cannot establish whether the source was normalized.
- **Zero-normal ratio elevated**: investigate missing Normal semantics or invalid values, while excluding background pixels.
- **Negative-Z/positive-Z distribution is wrong for the known surface**: investigate the encoded
  coordinate space only when the expected surface orientation is known. The statistic is not a
  front/back-facing test; that requires an actual per-pixel view direction.
- **Roughness or metallic concentrated at 0 or 1**: compare with the authored material; either endpoint can be intentional and endpoint ratios are descriptive, not failures.
- **Underexposed/overexposed ratio is isolated to a region**: inspect shadow, AO, emissive, and light parameters for that region.
- **Depth effective ratio is near 0**: inspect geometry coverage and the depth pass; the metric excludes the conventional clear value.
- **Depth effective ratio is near 1**: inspect expected scene coverage; a full-depth image is not necessarily an error.
- **MAE/RMSE rises after a code change with a low changed-ratio**: suspect anti-aliasing, one-pixel offset, or sparse hot pixels.
- **MAE/RMSE rises with high changed-ratio across geometry**: suspect camera, projection, transform, or pipeline-state drift.
- **Heatmap follows a mesh silhouette**: suspect transform, culling, or normal/camera-space math.

## World-position reconstruction

World position is reconstructed from same-frame depth plus `inverse_vp`; an opt-in RGBA32F Position RT can be captured alongside depth and cross-checked. A paired alpha mask identifies pixels produced by supported geometry. Position RT is unavailable if the device cannot create and read back the format or if camera/material conditions are unsupported.

The Vulkan RH ZO convention is mandatory:

`u = (px + 0.5 - viewport.x) / viewport.width; v = (py + 0.5 - viewport.y) / viewport.height`

`ndc = (2u - 1, 2v - 1, (depth - min_depth) / (max_depth - min_depth), 1)`

`world = inverse_vp * ndc`, then divide by `w`.

Use capture metadata, not the latest camera snapshot. Matrices are column-major; the coordinate contract is Vulkan RH, Z-up, ZO, with a positive-height viewport. Clear-depth filtering applies when no mask proves the pixel contains geometry; homogeneous `w` must be finite and nonzero. Position RT reports absolute world-space XYZ in IEEE-754 binary32 with alpha mask; current transforms do not enable camera-relative offsets. Report measured error only—no fixed physical precision claim.

Debug View accepts GPU-driven StandardOpaque triangle batches with PBRSurface rows, Normal and TexCoord, and standard- or reversed-Z active cameras. Model-template Shading Groups use their retained material rows and vertex formats. Pure Sky-domain batches are excluded; other unsupported scene batches still fail explicitly. `meshlet` requires offline `GLTFConvert --meshlet` data and colors the global meshlet descriptor row through the 256-color palette. Alpha test uses the main material's opacity texture, row alpha, vertex/instance alpha and cutoff; a vertex color stream must be bound and use VF_V4F. Dither, blending, and custom vertex/surface/sampler/defines are unsupported. On Intel Arc 140T, same-frame probes found matching alpha but differing dither thresholds between shader contexts. An experimental precise calculation changed main-frame coverage, so it is not a safe replacement; the exact compiler/driver operation responsible remains unproven. `world_normal` is the interpolated vertex normal, not necessarily a face normal; `shading_normal` includes StandardOpaque's normal map and derivative TBN. Capture metadata records their distinct sources. Base color excludes vertex color; emissive is the sampled texture; UV uses its fractional part. RGBA8 attribute values are clipped/quantized and are not HDR.

The enabled pass waits for device idle before reusing its attachments; do not use its timings as production performance measurements. Disabling releases the target and attachments, while existing manager caches retain shader/pipeline/render-pass objects until their normal teardown.

## Pass-boundary buffer snapshots

`ulre.buffer_snapshot_group.v1` captures GPU buffer bytes at a named Vulkan **Pass**
boundary, recorded as `vkCmdCopyBuffer` into dedicated staging **inside the same command
buffer** and published only after that submission's completion evidence. This is distinct
from the legacy independent readback (`capture_buffer`) and from
`GPUCullSystem::PublishDiagnosticCaptures()`, which stamped the current frame during command
recording — neither proves the bytes came from a specific boundary.

**Phase ≠ Pass.** An ECS `PhaseSlice` is an execution interval, not a physical Vulkan pass;
several slices may record into one dynamic-rendering instance. Snapshots bind only to wired
Pass boundaries reported by `list_snapshot_points` (pass name, before/after support,
compute/graphics type, scheduler/independent source). A listed boundary is wired capability,
not a promise the pass runs in a future frame. A cross-boundary group is **not** a
cross-queue atomic snapshot: each member belongs to its own point and submission.

**Lifecycle tools** (64-bit ids are decimal strings):

1. `list_capture_buffers({})` — real resource ids/generations/sizes/usage, with `transfer_src`
   and `unavailable_reason` per buffer.
2. `list_snapshot_points({"world_id": <id>})` — wired boundaries and budget limits.
3. `request_buffer_snapshots({schema, world_id, frames:{selector:"next",count}, points[],
   buffers[], timeout_ms})` — synchronous validation only; a returned `request_id` means
   **queued**, not recorded or submitted. Invalid plans are rejected whole, never truncated.
4. `get_snapshot_status({"snapshot_id": <id>})` — poll until a terminal state
   (succeeded/partial/failed/cancelled); reports per-member identity/state/error and, once
   published, the `manifest_path`. Member file names appear only after that member publishes.
5. `release_snapshot({"snapshot_id": <id>})` — deletes only that request's files; on an
   in-flight request cancels it (`cancelled=true`).

**Failure semantics.** Acceptance ≠ completion. Member rejection reasons are explicit:
`resource_generation_changed` (buffer reallocated), `transfer_src_missing` (no
`VK_BUFFER_USAGE_TRANSFER_SRC_BIT`), `buffer_unavailable` (owner reason), `range_invalid`.
Unknown/expired ids report `unknown_request`/`capture_expired`, never a fallback result. Only
resources that truly support transfer are registered; the engine never covertly rebuilds a
live resource or adds global SSBO usage to enable capture.

**Sync perturbation — `instrumented: true`.** The inserted memory/execution dependencies and
extra copies can mask an existing data race or change frame timing. Treat every snapshot run
as instrumented: label results `instrumented: true` and compare against a non-capturing run
before concluding a flicker/transform bug is fixed. Do not use instrumented timings as
production performance numbers. CPU-mapped source writes still obey the resource's host
flush/lifetime/submission sync; a CPU-side call does not prove the GPU-visible version.

**TRANSFER_SRC convergence.** Debug-only `?SRC` usage is already correctly gated; the
pre-existing global `CreateSSBO` SRC flag is required by the existing readback path and is
kept. This feature introduces **no new global SRC expansion** — registration is per-resource
opt-in via the P0 capability table.

**Offline raw decode/compare** (no running engine; reads the published manifest and member
files on disk):

- `decode_buffer_snapshot({manifest_path, index, view, offset, count, endian})` — generic raw
  views `hex`/`uint32`/`float32`/`mat4` (16 floats per matrix, column-major raw order). `count`
  defaults to the remainder capped at 256 KiB (`truncated=true` when more remains); page
  larger members with offset/count. Validates view alignment, endianness (little/big) and
  range. An unrecognized schema forces raw hex only (`no_schema_raw_only`) — the tool never
  infers semantic struct meaning.
- `compare_buffer_snapshots({manifest_a, index_a, manifest_b, index_b, view, offset, count,
  endian, tolerance})` — requires the same schema, source `resource_id`, layout version
  (`resource_generation`), byte range (offset/size) and length; pass/boundary/frame/epoch may
  differ (the comparison axis, e.g. A-write vs B-overwrite, or two passes writing different
  markers). hex/uint32 compare exactly; float32/mat4 by absolute `tolerance`. Reports `equal`,
  `diff_count` and up to 256 diffs with both identities. Incomparable inputs return an explicit
  error (`source_mismatch`/`layout_version_mismatch`/`range_mismatch`/`length_mismatch`/
  `schema_mismatch`), never a false equality.

## BasicLitMeshes MCP sequence

Start `BasicLitMeshes` with `debugbridge = true` in an isolated `ULRE_DEBUG.toml`;
the default is off. The following are tool names and argument objects, not raw pipe
JSON-RPC envelopes. Do not copy IDs from another run.

1. `list_capture_targets({})`; confirm the engine is ready.
2. `set_debug_view({"mode":"world_position"})`, then poll `get_debug_view({})`
   until the requested mode and a nonzero `target_id` appear. Stop on `error`.
3. `capture_frame({"target_id": <target_id>, "attachment":"color_depth"})`.
   Poll `get_capture_status({"request_id": <request_id>})` for this exact ID until
   `succeeded`, `failed`, or `cancelled`; a timeout is not success.
4. On success, use the color and depth `metadata_path` values from `captures`:
   `analyze_capture({"metadata_path": <color_path>, "operation":"world_position_rt"})`
   and `analyze_capture({"metadata_path": <color_path>, "operation":"position_crosscheck",
   "depth_metadata_path": <depth_path>, "sample_step":8})`.
5. `release_capture({"request_id": <request_id>})`, then
   `set_debug_view({"mode":"off"})` and poll `get_debug_view({})` until the
   target is gone. Release any other completed request separately.

For two compatible color captures, `compare_captures` needs
`metadata_path_a`, `metadata_path_b`, and `allow_unverified_context: true`;
this opt-in explicitly admits that scene and device identity are not verified.
It is **not** a golden-baseline acceptance verdict. For the fixed
`RenderDiagnosticsFixture`, use `tools\ulre-mcp-server\render_regression.py`
with `create`, `update`, or `compare`; see `doc\debug-analysis-and-view-modes.md`
for commands and provenance rules. Missing coverage must not be reported as a
pass. The ordinary fixture does not exercise alpha-test scenes, and a receiver
shadow factor is unavailable. The fixture's
`--mode shadow_caster` captures its explicitly managed CSM depth map;
`--inject-fault shadow_caster` checks caster coverage, not screen shadowing.
