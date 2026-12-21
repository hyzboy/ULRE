# F7 Measurement Status

## Approved F7-v2 formal run (2026-12-21, `f7-approved-v2`)

After explicit user approval of the split-channel protocol, `TestProfileF7Measure`
was rerun in **main performance channel** on the same AMD Radeon RX 6700 XT /
Vulkan 8388961, Release, 1920x1080, frame-rate limit 0, seed 20261221:

```text
--channel main --load <load> --blocks 15 --warmup 30 --samples 300
--width 1920 --height 1080 --output-dir build/f7-formal-v2/main
```

Main channel uses `ProfileLevel::Off`, telemetry off, validation off, and no
manual GPU wait (`req.wait_for_fence=false`; flight replacements use fresh
stable mesh IDs without `target->WaitFence()`). Natural command-slot
backpressure remains inside the timer; warmup, end-of-segment drain/close,
readback and reporting remain outside it. Each of the four loads finished
exit=0 with exactly 15 valid ABBA blocks, 18,000 v2 raw samples (9,000/mode),
`raw_complete=true`, `require_telemetry=false`/Missing as expected, and
independent raw recomputation succeeded. All four comparisons are **Fail**:
median/P95 improvements are below 2% and the mean 95% CIs overlap in every load.

| Load | Main baseline med/p95/p99 (ns) | Main candidate med/p95/p99 (ns) | Median impr. | P95 impr. | P99 regression | CI non-overlap | Conclusion |
| -- | --: | --: | --: | --: | --: | -- | -- |
| stable | 4,228,000 / 4,964,000 / 5,363,190 | 4,186,500 / 4,936,000 / 5,339,010 | 0.982% | 0.564% | -0.451% | false | Fail |
| rebuild | 4,090,000 / 4,604,000 / 4,901,020 | 4,085,000 / 4,622,000 / 4,918,040 | 0.122% | -0.391% | 0.347% | false | Fail |
| reuse | 4,088,000 / 4,610,000 / 4,891,000 | 4,057,000 / 4,599,050 / 4,869,010 | 0.758% | 0.238% | -0.450% | false | Fail |
| flight | 4,015,000 / 4,582,000 / 4,847,000 | 3,993,000 / 4,557,000 / 4,844,020 | 0.548% | 0.546% | -0.061% | false | Fail |

Equivalence/validation channel (`--channel equivalence`, same 1920x1080,
15 blocks, 30 warmup, 300 samples, Benchmark profiling + telemetry enabled +
Vulkan validation enabled, separate output `build/f7-formal-v2/equivalence`):
all four loads exit=0 with 60 segments (15 ABBA blocks), 18,000 raw samples,
`required=true`, `telemetry_state=Complete`, `tx_present_frames=0` (no global
timer transaction fallback), and `f7_<load>_equivalence.json` has
`match=true`. Per block A/A, B/B, A/B comparisons matched for sample draw
records, draw groups, shared-use requests, and final color/depth FNV1a64
hashes/dimensions; flight nonblocking runs preserved retirement in-flight
evidence (e.g. `max_pending_retirement=1`) while matching workload and output.
Validation logs had zero VUID/error lines; the controlled invalid-buffer probe
still reports callbacks=1, errors 0→2, detected=true; `--validation-fault`
exits 1 with `reason=segment-failed` and publishes no report. Main-channel logs
still contain 120 duplicated error-level `Shutdown 推迟` lines per load during
normal teardown, converging through the bounded pump (`cleanup_failed=false`);
this remains logged operational evidence, not a clean-log claim. Local
evidence artifacts are `build/f7-formal-v2/` (not committed).

**F8 decision: Fail.** Production DynamicMesh remains `PerItem`, Composite is
closed; no F8 benefit is claimed. The historical v1 section below is retained
only as pre-review diagnostic context and is not mixed with v2 statistics.

## Historical 15-block ABBA run (2026-12-21, pre-review; not formal acceptance)

> **Review correction:** This run was collected before the F7 review fixes. It
> is retained as diagnostic evidence only, not as a formal protocol pass. The
> original driver manually requested GPU fence waits, used the old un-gated
> telemetry path, and its raw v1 stream did not record environment metadata,
> segment begin/end or global ABBA order. The frozen protocol change is awaiting
> explicit approval; no new formal F8 conclusion is claimed here.

`TestProfileF7Measure` is a standalone Release executable (not a CTest timeout
gate) invoked once per workload on AMD Radeon RX 6700 XT / Vulkan 8388961 at
1920x1080, frame-rate limit 0, seed 20261221, ProfileLevel::Benchmark:

```text
TestProfileF7Measure --load <stable|rebuild|reuse|flight>
  --blocks 15 --warmup 30 --samples 300 --output-dir build/f7-evidence
```

Each workload produced 15 complete ABBA blocks (60 segments, 30 warmup frames +
300 sample frames each), 18,000 raw `S` samples (9,000 per mode) and exit 0.
The historical v1 `S` line carried the original 7 base tokens plus 14 telemetry tokens.
The current v2 stream adds explicit environment/protocol metadata, `B`/`E` segment
events, and per-sample telemetry state/flags/count; legacy v1 is read-only and is
rejected when `require_telemetry` is set. Historical v1 field layout:

```text
S <variant> <block> <ordinal> <frame_index> <wall_ns> <sample_state>
  <cpu_ns> <gpu_ns> <memory_bytes> <peak_memory_bytes>
  <build_ns> <register_use_ns> <record_ns> <retire_ns>
  <tx_refs_active> <use_active_slots> <index_registers> <index_queries> <index_forgets>
  <shared_use_requests>
```

`VerifyBenchmarkReport` independently reopens each raw file and verifies both
the wall-time summaries/comparison and the recomputed per-mode telemetry
totals/maxes (frames=9,000 each); reports are valid JSON and are written by
`BenchmarkReportFileSink`. Total raw samples across the four loads: 72,000,
with 14 telemetry fields per sample = **1,008,000 telemetry field values**
(72,000 × 14), not 21.6 million. Historical logs showed zero VUID matches, but
each load contains 120 duplicated error-level `Shutdown 推迟` log records; the
bounded retry pump converged (`cleanup_failed=false`). That is not a terminal
safety proof. The log only enumerates `VK_LAYER_KHRONOS_validation`; it does not
prove the layer was enabled or captured errors during the run.

| Load | Baseline median / p95 / p99 (ns) | Candidate median / p95 / p99 (ns) | Median improv. | P95 improv. | P99 regression | CI non-overlap | Conclusion |
| -- | --: | --: | --: | --: | --: | -- | -- |
| stable | 4,194,000 / 5,066,000 / 5,541,010 | 4,155,000 / 5,031,000 / 5,532,010 | 0.930% | 0.691% | -0.162% | false | Fail |
| rebuild | 4,321,000 / 5,351,100 / 6,942,410 | 4,317,000 / 5,409,050 / 6,852,590 | 0.093% | -1.083% | -1.294% | false | Fail |
| reuse | 4,420,000 / 5,563,050 / 8,543,300 | 4,391,000 / 5,343,000 / 6,809,030 | 0.656% | 3.956% | -20.300% | false | Fail |
| flight | 4,303,000 / 8,077,050 / 8,755,050 | 4,261,500 / 8,032,000 / 8,676,020 | 0.964% | 0.558% | -0.868% | false | Fail |

Mean-of-round-means 95% CI (ns): stable baseline 4,270,949 [4,219,156, 4,322,742]
vs candidate 4,239,296 [4,183,699, 4,294,892]; rebuild 4,446,710 [4,361,807,
4,531,612] vs 4,465,303 [4,378,412, 4,552,195]; reuse 4,600,756 [4,507,767,
4,693,745] vs 4,513,810 [4,447,686, 4,579,935]; flight 4,300,016 [4,235,417,
4,364,614] vs 4,274,137 [4,225,770, 4,322,504].

Per-component medians (baseline → candidate, ns unless noted) from the retained
raw samples show where the mode difference is and is not hidden by wall time:

- `register_use_ns`: stable 76,000→42,000; rebuild 79,000→46,000; reuse
  87,000→49,000; flight 80,000→44,000 (consistent reduction).
- `record_ns`: stable 152,000→153,000; rebuild 160,000→166,000; reuse
  173,000→179,000; flight 159,000→161,000 (slight regression).
- `build_ns`: stable 1,000→1,000; rebuild 41,000→48,000; reuse 43,000→50,000;
  flight 32,000→35,000 (Composite regression).
- `retire_ns`: stable 0→0; rebuild 5,000→5,000; reuse 5,000→6,000; flight
  0→0 (p95 1,000–13,000; 1 µs profile clock resolution).
- `gpu_ns`: medians ~3.29–3.33 ms in both modes, within ~0.1%.
- `use_active_slots` max/median: 84→20 in the sampled command-buffer snapshot;
  `index_registers` per frame 129→65 (stable); historical `tx_refs_active` 2→2
  came from the global `TxAuditRefs()` fallback when no frame transaction was
  bound, so it is not a per-frame DynamicMesh transaction count. Current code
  records that field only when a frame transaction is present and reports
  `tx_present_frames` separately.
- Index operations (rebuild/reuse): queries 5→11, forgets 5→1 per frame. Shared
  resource use requests stay separate at 48→48 per normal frame (45 in flight
  transition frames), 432,000 total per load (423,000 for flight) in both modes.
- Memory fields are **process private bytes** and **process historical peak
  working set**, not per-mode GPU memory: maxima were about 510.7–511.5 MB and
  146.6–147.5 MB with no mode-level reduction.
- `register_calls` / `forget_calls` are now documented as all public entry
  attempts (including rejected/deduplicated/no-op paths); `forgotten` counts
  actual identity deletion by `Forget*`. Current telemetry is disabled by
  default and enabled explicitly before pipeline initialization for diagnostic
  runs; `GetReport()` lock/traversal is skipped while disabled.

Artifacts are local build outputs only (not committed):
`build/f7-evidence/f7_<load>_raw.txt` and `f7_<load>_report.json`.

**Historical result status:** all four comparisons were below the frozen F8
gate and are not a valid basis for accepting the protocol as measured; reuse
P95 improved 3.956% but its median improved only 0.656%, P99 regressed 20.3%,
and CIs overlapped. Production remains `PerItem` and Composite stays closed.
Independent shared-buffer close/terminal-proof review and exact workload/output
equivalence remain required; no F8 benefit is claimed.

## Current v2 smoke validation

After the review fixes, a bounded 320×240 stable smoke (`--blocks 1 --warmup 1
--samples 2`) produced 8 raw samples in `build/f7-smoke-v2/`, verified by the
independent report recomputation. It enables telemetry explicitly before
pipeline initialization, records `tx_present_frames=0` (no fallback to global
counts), records process memory under explicit field names, and uses raw v2
metadata/B/E lifecycle records. This is a smoke check only, not a formal F7
measurement or F8 result.

A bounded 640×360 diagnostic cost check (`stable`, 3 blocks, 10 warmup, 60
samples, two alternating runs each) measured telemetry ON/OFF with the same
driver and no statistical claim: baseline medians were 1,053,000/1,039,000 ns
OFF vs 1,054,000/1,078,000 ns ON; candidate medians were
1,029,000/1,023,000 ns OFF vs 1,039,000/1,040,000 ns ON. This is only a
sanity observation (run order, thermal state and small sample count are not
controlled for F8); it does not replace the approved protocol re-run. Raw
telemetry in OFF runs is explicitly Missing with `require_telemetry=false`;
ON runs use `telemetry_state=Complete` and record `tx_present_frames=0`.

### Validation and shared-buffer safety evidence (non-formal diagnostics)

- `TestProfileF7Measure --load stable --validation-probe` injected one controlled
  invalid `vkCreateBuffer` (size 0). A debug callback was actually registered
  (`callbacks=1`), error count changed `0 -> 2`, `detected=true`, the controlled
  call returned `vk_result=0`, and device close reached terminal success.
- `TestProfileF7Measure --load stable --blocks 1 --warmup 1 --samples 2 --width 320
  --height 240 --validation` completed exit 0 with `validation_errors=0` and raw/report
  verification (validation is a separate correctness channel; it is not mixed into
  the diagnostic cost numbers).
- `--validation-fault` injected the controlled validation error during a sampled
  segment: process exit 1, `reason=segment-failed`, and no report file was published.
  Validation errors therefore invalidate the segment instead of merely logging.
- Shared-buffer audit found and fixed a safety gap: `Shutdown` previously did not
  close the three shared identities (`draw_count_buffer_`, `identity_l2w_`,
  `identity_l2w_index_`) nor verify their retirement before `Forget`/destroy. It now
  closes admission for all shared identities, requires the same fully-covered
  Empty/Complete evidence (no held/recording/resubmittable/live submits/unproven)
  for normal and terminal paths, verifies `Forget -> Unindexed` before destroying
  payloads, and keeps resources + defers shutdown on any failure. Per-item versions
  still refuse terminal force-reclaim; composite force-reclaim exists only under
  explicit device quiesce/device-lost proof. This is a local code audit with
  `TestDynamicMeshGPU`/`TestDynamicMeshContract` passing; formal independent F8
  acceptance remains pending.

The approved protocol change, four-load per-segment workload/output equivalence
evidence, and formal re-measurement remain pending.

## Earlier bounded smoke

The local machine executed the real GPU fixture smokes for all four workloads
(stable, rebuild, reuse, flight) in both PerItem and Composite modes. All
correctness smokes passed.

Formal measurement evidence required by the frozen protocol (15 ABBA blocks per
load, 30 warmup + 300 samples per segment, 9000 samples per mode per load, 72000
total CPU/GPU/slot/transaction/index/memory/shared telemetry samples with raw
stream retention and independent recomputation) is not available from these
bounded smokes.

Per the measurement gate, insufficient sample and raw-evidence coverage blocks
any 2%/1% improvement conclusion. No estimated overhead is subtracted.

`VerifyBenchmarkReport` now opens `raw_stream_path` and independently
recomputes both summaries (mean/median/p95/p99/min/max/round-mean 95% CI) and
the comparison from the raw records instead of trusting stored summary fields.
The canonical text stream is `ULREBENCH 1 <run_id> <frames_per_segment>
<abba_blocks> <scenario>` followed by `S <variant> <block> <ordinal>
<frame_index> <duration_ns> <sample_state>` records; the report rejects
missing, truncated, tampered or mismatched streams. This format is exercised
by `TestProfileBenchmarkReport`; the formal F7 raw artifact still has to be
produced by real device runs and is not claimed by this smoke.
