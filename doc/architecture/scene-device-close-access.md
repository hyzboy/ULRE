# Scene device close access (C11)

`SceneDeviceCloseAccess` splits read-only close-facing views into three facets:

- `SceneResidencyCloseAccess`: the existing residency board;
- `SceneFrameResourceCloseAccess`: existing texture, global SSBO and buffer
  lifecycle services;
- `SceneCloseEvidenceAccess`: a value snapshot of the current close report,
  admission state and refused admission/retirement counters.

The view owns no resources and exposes no close, clear, retire or admission
method. `GraphicsContext` remains the only close coordinator and sole owner of
`Close()`. Existing `Close()` evidence gates still return `Blocked` when real
borrows are outstanding or submission completion is unproven; retries reuse the
same coordinator and terminal close remains idempotent.
