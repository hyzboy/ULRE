# Unified Profiling P9 CPU Recorder/Formatting Microbenchmark (Local)

`TestProfileCostLocal` is a CPU-only recorder and string-formatting
microbenchmark, not an end-to-end renderer cost comparison. It runs a
deterministic CPU workload under five local variants using the production
reusable `ProfileFrameRecorder` (reset per frame): Off, CPU, CPU+Budget
(configured budget only), Detailed, and Format (periodic HGL string formatting
in the same loop). Samples: 5 alternating-order rounds x 300 frames after 30
warmup frames.

Local observations (single machine, same run):

- Off median: ~38.0 us
- CPU median: ~38.0 us
- CPU+Budget median: ~38.0 us
- Detailed median: ~39.0 us
- Format median: ~38.0 us (p95 ~41 us)

The measured overhead is below the local clock/scheduling noise for this
workload; no estimated cost is subtracted from measurements.

Explicitly out of scope here: GPU query execution, GPU submission/query
collection cost, actual swapchain present, and overlay rendering. `CPU+Budget`
only sets GPU budget fields; it does not issue Vulkan queries, and `Format`
only measures CPU string formatting, not presentation. For the formal 2%/1%
decision, F7 must use the larger controlled workloads, real GPU/present paths
and the 15-block ABBA raw sample protocol; if confidence intervals overlap or
could flip the threshold, the conclusion remains blocked as required.
