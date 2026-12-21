# Unified Profiling P9 Stress Verification

Executed against the current branch with Release binaries:

- Profiling label suite: **24/24 passed**.
- `TestResourceLifecycleCoreDynamic`: passed (capacity, preallocation/faults,
  closing/forget interleave, high-scale, recycle, concurrency).
- `TestUseEvidenceCore`: passed in ~6.5s (small-budget close timeouts, wrap and
  retry semantics, concurrent query/mutation interleaving, snapshot/fault
  injection, no residual entries/closed/coverage/set-ref state).

Covered stress dimensions:

| Dimension | Evidence |
|---|---|
| Small budgets | Recorder budget tests and resource close-timeout tests |
| Counter/wrap boundaries | Frame key/serial and metric capacity tests |
| Slow readers | Independent cursor eviction/gap tests and reader restart tests |
| Start/stop and reset | Profile policy/reset, cursor detach/reattach, control shutdown retry |
| Multi-threaded use | Query/mutation interleaving and concurrent retirement probes |
| Fault/exception paths | Recorder/merge/query fault injection and allocation failures |
| Drain and reuse | Access/query drain, retained-resource retry, recycle cycles |
| Residency cleanup | Final assertions require zero residual entries and references |

No failure or skipped test was reported in these runs.
