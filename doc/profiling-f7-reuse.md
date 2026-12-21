# F7 Reuse Workload Verification

`TestProfileF7Fixture <mode> reuse` republishes a fixed 3072-index dynamic mesh
slot for six consecutive frames, renders each frame, and verifies drawable/sync
state, fixed index count, and monotonic logical revision increments in both
PerItem and Composite modes. Executed locally with exit 0 for both modes.
