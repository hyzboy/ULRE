# Final delivery summary (M16)

> 后续 V01–V10 的验收缺口修复、独立提交和复验结果见
> [`followup-acceptance.md`](followup-acceptance.md)；本页保留 M16 交付当时的记录。

## Isolated single-package rollback validation

A detached git worktree was created at `afae4ff42` outside the user checkout
(`E:\ULRE-m16-rollback`) with local submodule copies/junctions for isolated
build verification. The user branch was not modified.

- First candidate D12 (`bbac969f7`) conflicted while reverting its appended
  architecture note because later tasks edited the same document; the revert
  was aborted and recorded as a note-merge conflict, not a code conflict.
- The selected independent package C12 (`cd43709f1`) was reverted in the
  isolated worktree. The only source merge conflict was the adjacent manifest
  line in `cmake/module_manifests.cmake`; the isolated copy kept later task
  entries and removed only the reverted `WorldRenderSyncView.h` entry.
- Because the isolated copy lives at a different directory depth, its
  `src/ecs/CMakeLists.txt` cross-submodule test source paths were adjusted
  only inside the isolated copy to point at its copied `CMMath`/`CMCoreType`.
- The reverted isolated copy configured and built `SimpleCube` and
  `TestDefaultSystemAssembly` successfully; `TestDefaultSystemAssembly`
  passed (1/1), and bounded `SimpleCube` (`SC_FRAMES=8`) exited 0 with device
  close `status=Closed` and AppFramework arbitration `status=0`.
- The isolated worktree, temporary build directory and build trees were removed;
  the repository working tree has only the pre-existing untracked `res` and
  `src/Tools/TexConv`.

## Final module graph

Verified by `scripts/check_module_boundaries.py` and `module_boundary_check` in
the clean matrix:

| Target | Responsibility / boundary |
|---|---|
| `CMCore` family | Base containers, math/hash/IO/platform; no engine domain coupling |
| `ULRE.Render.Contracts` | Device-neutral render contracts/planning types |
| `ULRE.Render.CullDiagnostics` | Pure cull diagnostics/HZB oracle/history gate; links base only, no Vulkan/ECS/DebugBridge |
| `ULRE.Scene.Core` | Scene/asset data-side contracts, format/spec types |
| `ULRE.Asset.Data` | Device-independent asset formats, parsers, model/primitive/geometry/material specs; no Vulkan/ECS/GraphicsContext |
| `ULRE.Asset.Runtime` | Shared read service / request runtime |
| `ULRE.World.Core` | Headless world spatial/transform/input slice; no render/device dependency |
| `ULRE.World.Physics` | Optional Jolt implementation; only built/selected when `ULRE_ENABLE_JOLT=ON` |
| `ULRE.ECS.Core` | Entity/component/system core; only pure CPU residual domains; no Scene/Vulkan/Jolt/Work |
| `ULRE.ECS.Render` | Device-neutral ECS render facts/planning/presentation contracts; `EcsRenderPlanningAdapter` is explicit ECS mask adapter |
| `ULRE.ECS.Render.Vulkan` | Vulkan execution, adapters, collection/batching/runtime tables |
| `ULRE.Scene.Vulkan` | GraphicsContext/device modules, registries, upload/retirement domains |
| `ULRE.Work` | Window/frame host startup; no WorldAssembly/Physics/Jolt link edge |
| `ULRE.WorldAssembly` | LevelLoader/SimpleScene/Gizmo/OffscreenWorld assembly; consumes ECS/Scene, no Work reverse edge |
| `ULRE.ShaderProgramBuild` | Optional generator; absent entirely when `ULRE_ENABLE_SHADER_PROGRAM_BUILD=OFF` |
| `ULRE.ShaderRuntimeContract`, `ULRE.ShaderMaterialData`, `ULRE.ShaderCompiler`, `ULRE.Render.Vulkan`, `ULRE.Render.DebugBridge`, `ULRE.InlineGeometry`, `ULRE.Debug` | Contract/data/compiler/execution/debug/inline helpers per existing manifests |

Old forwarders and the `ULRE.Scene.Assets` alias are removed; the transition
registry is empty and forbidden reverse edges are enforced by
`cmake/module_declaration_rules.json` and the module boundary checker.

## Version and format compatibility

No persistent asset format/version was changed in this work. The compatibility
table in `doc/architecture/asset-format-compatibility.md` remains authoritative:
MDL4 model package, `ASUM` v1, material data-block binary v1, schema-based
material data reference/texture configuration, level schema 1, environment
schemas 1..2 with normalization, geometry/primitive schema 1, texture-array
schema 2. Old readers and unknown-version rejection paths were not removed or
weakened; A03/A14/M10 format and GPU consumer evidence was retained.

## Commit index for this execution segment

Execution packages and commits (oldest to newest; evidence-only packages have no
repository commit where noted):

- R31 `412995ee6`; R32 `a90f529f9`; R33 `ac982060d`; R34 `966c685cc`
- A10 `82f7d5ab4`; A11 `8dddd295c`; A12–A14 evidence-only; A16 `2bf3bee26`; A17 evidence-only
- C10 `5290e89ea`; C12 `cd43709f1`; C11 `984cb2ab5`; C13 `ca365d87a`; C14 evidence-only
- M10 `b05630afd`; D10 `af21fad1f`; D11 `624789c70`; D12 `bbac969f7`
- O10 `3be7dcdbf`; O11 `57176eafd`; O12 `ba32cc5a7`; S10 `5bd8b5412`; S11 `d7050ddf9`
- G10 `ef29e9200`; G11 `845beda62`; G12 `171a43f9c`
- H10 `8e28be006`; H11 `e9b23b779`; H12 `4a183ede3`; H13 `7d83f4abd`
- M11 `a51653a6c`; M12 `004f32e7f`; M13 `3657fcbf7`; M14 `8de22567c`; M15 `afae4ff42`

## Differences and remaining limitations

- R32 removed the public `MaterialData::data_resource` field; `GizmoUsage` was
  migrated to `GetDataResourceBinding()` (H11). `MaterialDataResourceDeclaration`
  is the new authoring declaration type.
- M14 added the missing `VertexNodeConfigResolver.h` include in
  `src/Tools/ShaderTooling/GateMaterialization.cpp`, restoring the gate build
  needed by release-form verification.
- M13 moved the ECS mask conversion into `EcsRenderPlanningAdapter.h` and
  updated the CSM source-contract path to the canonical planning header.
- Pre-existing/remaining evidence gaps are recorded, not hidden:
  - `TestCSMIncrementalPass` fails at the existing sampler source contract
    (`ClampToEdge` spelling in `SamplerPreset.cpp`); not weakened.
  - `TestLineShapeGenerator` has existing LSG-41 RetroCamera outline assertion
    failures.
  - `TestShadowUsesGPU` reports one global Vulkan validation failure from its
    injected WSI present-failure path; shadow selection checks themselves pass.
  - `TestGPUModelExpansionAggregation` source contract was updated to inspect
    extracted `BatchPlanning.h`; semantic capacity assertions were retained.
  - Release `GPUInstanceStaticParticles` still exits 1 with the baseline
    default-zero selfcheck expectation despite matching baseline digest and
    clean close; its expected digest configuration needs a separate fix.
  - `LoadModelMeshletPipelineCheck` remains unverified because no converted
    model fixture is present; recovery requires a valid GLTF input and
    regenerated converter/model output.
  - Release pixel digests are informational (not pinned by design); Debug CSM
    baseline and Release runs are recorded separately in
    `release-runtime-acceptance.md` and `example-runtime-baseline.md`.
