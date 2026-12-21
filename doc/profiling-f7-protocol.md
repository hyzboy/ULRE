# F7 Frozen Experiment Protocol

Verified by `TestProfileF7Protocol`.

## Frozen Environment

- Build configuration: Release
- Same device and driver for all segments in one run
- Resolution: 1920x1080
- Frame-rate limit: off (0)
- Random seed: 20261221
- Profiling policy: Benchmark level with bounded CPU/GPU span, value, pending
  and history budgets; same metric filter across variants
- Environment metadata (build/device/driver/resolution) must be nonempty/valid;
  invalid environments are rejected before any segment starts.

## Sampling

- 15 ABBA blocks per load; each block is `A, B, B, A`.
- Every segment: 30 warmup frames + 300 sample frames.
- Main metric: monotonic wall time from before the load's frame work through
  submission and required retirement of that frame; natural backpressure is
  included, no manual GPU wait is inserted.
- Warmup, extra readbacks, report writing, and end-of-segment drain are
  accounted separately.

## Failure/Invalidation Rules

- Validation-layer errors and failed segments invalidate the whole segment;
  raw failure is retained.
- No failed segment is silently discarded; failed blocks must be replenished
  as full ABBA blocks within the frozen retry limit.
- Missing required GPU/workload/sample/device evidence blocks measurement.
- No estimated cost is subtracted from measured wall time.
