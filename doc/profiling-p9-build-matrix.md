# Unified Profiling P9 Build Matrix

Verified after the profiling integration and safety fixes:

| Variant | Configuration | Verified target |
|---|---|---|
| Enabled + Bridge | `ULRE_ENABLE_PROFILING=ON`, `ULRE_ENABLE_DEBUG_BRIDGE=ON` | `ULRE.ECS.Core`, `ULRE.ECS.Render`, `ULRE.Vulkan` |
| Profiling without Bridge | `ULRE_ENABLE_PROFILING=ON`, `ULRE_ENABLE_DEBUG_BRIDGE=OFF` | `ULRE.ECS.Core` reconfigured and built |
| Profiling disabled | `ULRE_ENABLE_PROFILING=OFF`, `ULRE_ENABLE_DEBUG_BRIDGE=ON` | `ULRE.ECS.Core` built in fresh `build-off` |

The disabled configuration compiles with the profiling option macro set to zero;
no profiling runtime is required by the core path, and legacy FrameProfiler /
SystemProfiler interfaces remain available behind their existing guards.

Validated regression checks include:

- `TestProfileSafeTerminal`
- `TestResourceVersionGroup`
- `TestDynamicMeshContract`
- Profiling label tests and `TestDebugBridgeLifecycle`

The R7 acceptance script now includes the dynamic-mesh and buffer-range-pool GPU
groups for combined regression runs.
