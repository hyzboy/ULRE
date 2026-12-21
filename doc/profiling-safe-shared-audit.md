# Safe Shared-Close Evidence Audit

This trace records the shutdown-to-release evidence path for shared buffer
holders and the cases that must keep resources alive.

## Shutdown Trace

`DynamicMeshRenderPipeline::Shutdown()` follows this sequence:

1. Mark the pipeline closing and refuse new draw admission.
2. Close use admission for every live version; failure sets
   `shutdown_deferred_` and returns without releasing anything.
3. Require proven GPU idle; failure keeps all resources for retry.
4. In normal close mode, require every version's evidence to be retired; a
   holder, recording command, or unresolved submission keeps the version alive.
5. Only after the evidence checks pass, destroy version resources, clear
   records/retirement lists/pools, release owned rows, and release the material.

## Required Cases

- Shared holder: one set releases and unregisters while another still holds the
  same identity; `Forget` must refuse removal until the last holder is gone.
- Unsubmitted recording: a recorded-but-unsubmitted command keeps the version
  non-retired on normal close; retrying without settling the recording stays
  deferred.
- Resubmission: after a retryable close failure, new use admission remains
  closed; retry proceeds only from still-valid evidence and never resurrects a
  released version.
- Unresolved GPU work: failed idle proof retains resources and keeps the close
  retryable.
- Index failure: unavailable/closed index or failed close recording retains
  resources rather than deleting them without evidence.
- Partial initialization: versions that never became composite are never
  passed to terminal reclaim; missing release paths keep cleanup deferred.
- Retry and actual removal: after every blocker clears, a subsequent Shutdown
  removes entries, clears closed/coverage state, and leaves no residual records.

## Existing Contract Coverage

- `TestUseEvidenceCore` I1/I7 verifies close-admission wait, timeout budget and
  retry success after leases are released.
- `TestUseEvidenceCore` R3-S1 verifies shared holders block `Forget`, idempotent
  repeated `Forget`, and clean re-registration after the last holder leaves.
- `TestProfileResourceUse` and `TestCrossResourceFaultInjection` verify
  registration/failure paths do not silently drop evidence.
