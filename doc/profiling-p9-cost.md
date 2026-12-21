# Unified Profiling P9 Cost Comparison (Local)

`TestProfileCostLocal` runs a deterministic CPU workload under five local
variants using the production `ProfileRecorder`: Off, CPU, CPU+GPU budget,
Detailed, and presentation formatting. Samples: 5 alternating-order rounds x
300 frames after 30 warmup frames.

Local observations (single machine, same run):

- Off median: ~38.0 us
- CPU median: ~38.0 us
- CPU+GPU budget median: ~38.0 us
- Detailed median: ~39.0 us
- Presentation median: ~38.0 us (p95 ~41 us)

The measured overhead is below the local clock/scheduling noise for this
workload; no estimated cost is subtracted from measurements. For the formal
2%/1% decision, F7 must use the larger controlled workloads and the 15-block
ABBA raw sample protocol; if confidence intervals overlap or could flip the
threshold, the conclusion remains blocked as required.

GPU query execution cost is not included in this synthetic local run and must
be covered by F7 device workloads.
