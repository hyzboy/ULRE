# F7 Measurement Status

## Formal ABBA wall-time run (2026-12-21, wall-only)

`TestProfileF7Measure` was added as a standalone Release executable (not a CTest
gated test) and invoked once per workload on AMD Radeon RX 6700 XT / Vulkan
8388961 at 1920x1080, frame-rate limit 0, seed 20261221, ProfileLevel::Benchmark:

```text
TestProfileF7Measure --load <stable|rebuild|reuse|flight>
  --blocks 15 --warmup 30 --samples 300 --output-dir build/f7-evidence
```

Each workload produced 15 complete ABBA blocks (60 segments, 30 warmup frames +
300 sample frames each), 18,000 raw `S` samples (9,000 per mode) and an exit code
of 0. `VerifyBenchmarkReport` independently reopened each raw file and matched
the stored summaries and comparison. Total raw wall-time samples across the four
loads: 72,000. Logs contained no VUID/validation errors and no warnings.
Per-segment pipeline shutdown deferred once and converged through the bounded
retry pump (`cleanup_failed=false`), with 120 retry/convergence log records per
load.

| Load | Baseline median / p95 / p99 (ns) | Candidate median / p95 / p99 (ns) | Median improv. | P95 improv. | P99 regression | CI non-overlap | Conclusion |
| -- | --: | --: | --: | --: | --: | -- | -- |
| stable | 4,292,000 / 5,533,000 / 8,647,150 | 4,252,000 / 5,442,050 / 7,847,200 | 0.932% | 1.644% | -9.251% | false | Fail |
| rebuild | 4,220,000 / 5,289,000 / 7,523,020 | 4,209,000 / 5,426,150 / 8,224,330 | 0.261% | -2.593% | 9.322% | false | Fail |
| reuse | 4,360,000 / 5,323,000 / 6,448,080 | 4,327,000 / 5,338,050 / 6,335,060 | 0.757% | -0.283% | -1.753% | false | Fail |
| flight | 4,248,000 / 8,156,000 / 8,754,090 | 4,215,000 / 8,146,000 / 8,838,070 | 0.777% | 0.123% | 0.959% | false | Fail |

Artifacts are local build outputs only (not committed):
`build/f7-evidence/f7_<load>_raw.txt` and `f7_<load>_report.json`.

**Gate status: still incomplete for F7/F8.** These are wall-time-only samples.
The raw `S` record and driver do not yet capture the frozen protocol's per-frame
CPU/GPU timestamps, build/record/retire component timings, actual use slots,
transaction references, index register/query/forget counts, memory peak, or
shared-resource (`draw_count_buffer_` etc.) accounting, nor an independent
telemetry recomputation. The driver also does not yet assert per-segment
workload/output equivalence beyond the existing bounded fixture smokes. All four
formal comparisons already fail the frozen 2%/1%/CI thresholds, so production
remains `PerItem` and Composite stays closed; no F8 conclusion is claimed.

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
