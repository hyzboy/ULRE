# Unified Profiling P9 Device Verification

The R7 acceptance run executed on the local Vulkan device with all required
groups passing:

- `gpu_timing` (real GPU query timing evidence)
- `visual` (offscreen/visual readback scenarios)
- `recovery` (submission completion, retirement, multi-frame offscreen/multiview)
- `dynamic_mesh` (per-item/composite device paths)

Query profiling contracts are covered by the profiling label suite:
`TestQueryCapabilities`, `TestQueryBudget`, `TestQueryScope`,
`TestQueryStateMachine`. They verify timestamp validity/period/wrap, query
partition ranges, submission-token scope isolation, cancelled/unsubmitted
recording, deferred retirement, partial results, and restart behavior.

Frame keys and attribution are validated by `TestProfilePipeline`,
`TestRenderProfileDispatch`, and the dynamic/view/multiview recovery scenarios;
query token ownership and retirement are validated by `TestBufferC03Evidence`,
`TestBufferLifecycleAdmission`, and the buffer retire device test.

No device-missing block occurred in this run.
