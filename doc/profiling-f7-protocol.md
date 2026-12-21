# F7 Approved Experiment Protocol (`f7-approved-v2`)

Approved by the user on 2026-12-21 after the F7 review. This revision replaces
the protocol used by the historical v1 run; v1 raw/report data remain diagnostic
only and are never mixed with v2 formal statistics. `TestProfileF7Protocol`
continues to verify the shared ABBA/failure rules.

## Frozen Environment (all channels)

- Release build, same device/driver for all segments of one run; device,
  driver, build, resolution, and protocol metadata are recorded in raw v2 and
  must recompute independently.
- Resolution 1920x1080, frame-rate limit off (0), seed 20261221, immutable
  four loads: `stable` (16 dynamic meshes × 3072 indices), `rebuild` (republish
  1/16 each frame), `reuse` (fixed-capacity pool reuse), `flight` (replace and
  remove while earlier frames remain in flight).
- 15 ABBA blocks per load; each block is `A,B,B,A` (PerItem vs Composite).
- Each segment: 30 warmup frames + 300 sample frames. `max_failed_blocks=0`
  for formal runs; a failed segment/block invalidates the run. Failed attempts
  and raw evidence are retained; complete ABBA replenishment is supported by
  the runner within an explicitly configured retry allowance but is not used
  silently in formal v2 runs.

## Approved channels

### 1. Main performance channel (F8 wall-time gate)

- Production configuration: `ProfileLevel::Off`, DynamicMesh frame telemetry
  off, Vulkan validation off. Command:
  `--channel main --load <load> --blocks 15 --warmup 30 --samples 300
   --width 1920 --height 1080 --output-dir <dir>`.
- Main metric: monotonic wall time from before the load's frame work (including
  that frame's republish/remove operations) through `RenderTo` returning,
  including submission and natural command-slot backpressure (`BeginRender`
  waiting for its own slot fence). **No manual GPU wait is inserted in the
  sampled frame**: no `req.wait_for_fence=true`, explicit `WaitFence()`,
  `WaitIdle`, readback, or equivalent inside the timer. Natural backpressure is
  included and never subtracted.
- Warmup frames, end-of-segment drain/close, readbacks, reporting, and any
  extra work are outside the per-frame timer and accounted separately.
- Missing per-frame telemetry is expected and recorded as `telemetry_state=
  Missing` with `require_telemetry=false`; main runs do not claim telemetry was
  collected. The independent raw v2 verifier recomputes wall-time summaries and
  comparison.

### 2. Diagnostic channel (explanation, not F8 wall gate)

- `--channel diagnostic`: same build/device/loads/blocks/samples; installs
  `ProfileLevel::Benchmark` (256 CPU spans, 64 GPU spans, 256 values, pending 4,
  history 8) and explicitly enables DynamicMesh frame telemetry; validation
  off. Raw v2 samples require `telemetry_state=Complete`; CPU/GPU component
  timings, use slots, index, shared requests, and process memory are separate
  explanatory evidence.
- Diagnostic wall times include profiling/telemetry overhead and are not used
  for the F8 wall-time gate. The final diagnostic GPU query is published by an
  end-of-segment fence-waited drain frame outside sample timing.

### 3. Correctness / validation / equivalence channel

- `--channel equivalence` (or explicit `--validation`): installs validation
  callback instrumentation, `ProfileLevel::Benchmark`, and telemetry; records
  validation errors and fails a segment/run on any validation error. A
  controlled invalid `vkCreateBuffer(size=0)` probe must be detected
  (`--validation-probe`); a `--validation-fault` injection must fail the
  segment without publishing a report.
- Equivalence: after sample frames, outside per-frame timing, wait the target
  fence and read back final color and depth bytes; hash both with FNV1a64 and
  compare per ABBA block across A and B (and A/A, B/B repeats): sample draw
  records, draw groups, shared resource use requests, color/depth hash and
  dimensions must match. Flight additionally preserves in-flight retirement
  evidence (`max_pending_retirement > 0` observed in smoke) and workload sums.
  Results are written to `f7_<load>_equivalence.json`; mismatch fails exit.
  This channel is correctness evidence only, never a performance gate.

## Flight nonblocking rule

The flight workload removes manual fence waits. Replacement creates a fresh
logical mesh ID and publishes it for the next build; removed/old versions
remain alive until resource-use/retirement evidence proves completion. If a
future test proves safe replacement requires an explicit wait, first refactor
independent versions/resource capacity to make it nonblocking; alternatively
report completion latency as a separate metric or defer the load, never count
manual waiting as natural backpressure.

## Failure and acceptance rules

- Any Prepare/Run/Drain/Teardown failure, missing required evidence, invalid
  validation count, raw ordering/truncation, or equivalence mismatch invalidates
  the segment/run; raw failure is retained and no successful report is written.
- F8 benefit criteria remain unchanged: for target loads, median and P95
  improvement each ≥ 2%, P99 regression ≤ 1%, and mean-of-round-means 95% CIs
  non-overlapping, together with passing correctness, concurrency, failure,
  and shared-resource/terminal-proof gates.
- `BenchmarkEnvironment.version=2` identifies this approved gate revision.
  Results from different protocol versions or channels are not pooled.
