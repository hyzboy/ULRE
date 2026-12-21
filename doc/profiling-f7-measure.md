# F7 Measurement Status

## Formal ABBA run with per-frame telemetry (2026-12-21)

`TestProfileF7Measure` is a standalone Release executable (not a CTest timeout
gate) invoked once per workload on AMD Radeon RX 6700 XT / Vulkan 8388961 at
1920x1080, frame-rate limit 0, seed 20261221, ProfileLevel::Benchmark:

```text
TestProfileF7Measure --load <stable|rebuild|reuse|flight>
  --blocks 15 --warmup 30 --samples 300 --output-dir build/f7-evidence
```

Each workload produced 15 complete ABBA blocks (60 segments, 30 warmup frames +
300 sample frames each), 18,000 raw `S` samples (9,000 per mode) and exit 0.
Each `S` line now carries the original 7 base tokens plus 14 telemetry tokens:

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
`BenchmarkReportFileSink`. Total raw samples across the four loads: 72,000
(21.6 million telemetry field values at 18,000 frames/load). Logs contain no
VUID/validation errors and no warnings. Pipeline shutdown at segment end defers
once and converges through the bounded retry pump (`cleanup_failed=false`).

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
- `use_active_slots` max/median: 84→20 each frame; `index_registers` per frame
  129→65 (stable); `tx_refs_active` 2→2.
- Index operations (rebuild/reuse): queries 5→11, forgets 5→1 per frame. Shared
  resource use requests stay separate at 48→48 per normal frame (45 in flight
  transition frames), 432,000 total per load (423,000 for flight) in both modes.
- Memory: private max 510.7–511.5 MB and peak working set max 146.6–147.5 MB,
  with no mode-level reduction; these are process-level observations, not
  per-version GPU bytes.

Artifacts are local build outputs only (not committed):
`build/f7-evidence/f7_<load>_raw.txt` and `f7_<load>_report.json`.

**Gate status: all four formal comparisons Fail** (median or P95 improvement
below 2%, and CIs overlap in all loads), so production remains `PerItem` and
Composite stays closed. The frozen F7/F8 gate also still requires independent
shared-buffer close/terminal-proof review and exact workload/output equivalence
checks between modes; this driver currently asserts frame telemetry validity and
non-zero draw/shared work, not pixel-level equivalence, and no F8 benefit is
claimed.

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
