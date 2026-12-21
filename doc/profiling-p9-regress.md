# Unified Profiling P9 Final Regression

Executed after merging the profiling and safety changes:

- `scripts/ci/run-r7-acceptance.ps1 -BuildDir build -Config Release`:
  required groups all PASS:
  - core: 10 tests
  - cpu_perf: 1 test
  - gpu_timing: 1 test
  - visual: 3 tests
  - recovery: 3 tests
  - dynamic_mesh: 2 tests
  - known_debt: 4 tests recorded separately
  - `acceptance_exit=0`
- Profiling label suite: **24/24 passed**.

Evidence summary is generated at `build/r7-evidence/summary.json`.
