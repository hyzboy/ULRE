# Host exit arbitration (H13)

Host shutdown follows the existing ordered arbitration:

1. stop admissions in `GraphicsContext` and dependent asset domains;
2. stop world producers and prevent further world publication (C12 refuses a
   handoff once a world is `Stopping`/`Closed`; C11 exposes close evidence
   read-only);
3. check IO/borrow/submission evidence before retiring the device domain;
4. run the device close path only when evidence is sufficient; otherwise return
   `Blocked` without destroying held resources;
5. treat repeated calls after `Closed`/`DeviceLostFinalized` as terminal and
   do not replay destruction.

Evidence: `TestEcsCloseStateMachine`, `TestAppFrameworkClose`,
`TestBareRenderCloseGPU`, `TestMultiWorldCloseGPU`,
`TestResourceRetirementDrain`, and `TestAssetResidencyBoard` passed, covering
normal close, Blocked evidence/retry, repeated calls, subscription retirement and
device-lost finalization without forced destruction.
