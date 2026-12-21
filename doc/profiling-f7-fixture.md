# F7 Local Fixture Smoke

`TestProfileF7Fixture <mode>` reuses the real offscreen world +
`DynamicMeshRenderPipeline` fixture. Modes: `peritem`, `composite`, `stable`,
`rebuild`, `reuse` and `flight`; the use mode is selected before pipeline
initialization. The base check publishes a five-part merged dynamic mesh,
renders a real device frame, verifies active/drawable/sync state and 15 drawn
indices, and checks unified frame-store CPU/GPU source publication when
profiling is compiled.

Bounded load modes add 16 x 3072-index meshes and exercise: stable rendering
(6 frames), full 16-mesh rebuild rotation, 32-cycle fixed-slot reuse with pool
and buffer-creation checks, and the in-flight replacement/removal smoke. All
modes shut the pipeline down explicitly and verify convergence; local runs pass
with no `VUID-vkDestroyDevice-device-05137` validation errors and no leaked
buffers. Creation-failure paths skip pipeline access and only destroy an
actually created offscreen host.

The fixture is only a bounded correctness smoke; formal 15-block ABBA sampling,
raw evidence collection and exact workload/output equivalence are handled by
the F7 measure tasks rather than asserted here.
