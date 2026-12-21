# F7 In-Flight Workload Smoke

`TestProfileF7Fixture flight` renders three consecutive frames through the real
offscreen dynamic-mesh pipeline with `TargetPassRequest::wait_for_fence = false`
on the in-flight requests, so no per-frame `WaitIdle`/`WaitFence` is inserted by
the fixture path. While those frames are outstanding it republishes one mesh
and removes another, then waits for the target fence, renders one drain frame,
and verifies the replacement and removal converge.

This is a bounded correctness smoke, not a measurement of queue depth: the test
does not assert a minimum number of concurrently executing GPU submissions.
Formal in-flight depth, retirement convergence and timing evidence remain part
of the F7 measurement protocol.
