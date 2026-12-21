# F7 In-Flight Workload Smoke

`TestProfileF7Fixture <mode> flight` renders six consecutive frames through the
real offscreen dynamic-mesh pipeline without inserting a per-frame WaitIdle,
keeping GPU work in flight while checking all 16 meshes remain drawable, synced,
and at revision 1. Executed locally with exit 0 for both PerItem and Composite
modes. Formal in-flight depth and retirement convergence remain subject to F7
measurement evidence.
