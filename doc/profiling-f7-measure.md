# F7 Measurement Result (Local Smoke)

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
