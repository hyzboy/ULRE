# Device execution handoff across worlds (C13)

Each `ECSContext` keeps its existing `WorldRenderPipelineRegistry`, private
`WorldRenderRunner` and frame order. Device execution continues through the
existing target binding and `RenderTo`/managed-frame entry points; C12's
single read-only `WorldRenderSyncHandoff` is the only world-state handoff used
before collection. No second device execution state or cross-world pipeline
cache was introduced.

Existing multi-world and offscreen tests verify the handoff boundaries:

- `TestMultiWorldCloseGPU`: two worlds on one device share execution/close
  coordination; closing one world does not invalidate the other, and closing a
  world after its target/pipeline retirement remains idempotent.
- `TestMultiWindowOffscreenGPU` and `TestOffscreenColorOnlyGPU`: offscreen
  target switching preserves per-world frame ordering and color-only passes.
- `TestWorldAssemblyOffscreenConsumer`: world assembly keeps its non-owning
  offscreen consumer boundary without a second device/IO owner.
- `TestModelStreamingSystem` (from A16) covers a shared model read when one
  world exits while another continues.

No repository code change was required in this task; the commit records the
verified seam and acceptance evidence.
