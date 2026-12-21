# Unified Profiling P9 Gate Review

Candidate branch: `feature/unified-profiling-execution`.

Evidence checklist for the same candidate:

- P6 module integration and attribution audit: `doc/profiling-p6-audit.md`
- P8 overlay/bridge/MCP/read-only reader chain: implemented and tested
- Safety proofs and shared-holder convergence: terminal proof tests, version
  group tests, and dynamic-mesh joint acceptance passed
- Local cost comparison: `doc/profiling-p9-cost.md`
- Stress regression: `doc/profiling-p9-stress.md`
- Device verification: `doc/profiling-p9-device.md`
- Build matrix: `doc/profiling-p9-build-matrix.md`
- Final regression: `doc/profiling-p9-regress.md`

All P0-P9 prerequisite tasks are recorded done in SQL before F7. No production
composite mode entry is opened by this gate. The F7 fixture modes
(`peritem`, `composite`, `stable`, `rebuild`, `reuse`, `flight`) are bounded
correctness smokes only; they do not constitute formal 15-block ABBA
measurement evidence. F7 remains responsible for the formal measurements, raw
evidence retention and independent raw-stream recomputation; if required GPU,
workload, sample, or device evidence is insufficient, F7 measurement must block
rather than extrapolate.
