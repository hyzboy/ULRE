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
