# Unified Profiling P6 Module Audit

This audit records the real production entry points connected to the unified
render profiling runtime and the attribution boundary for each module.

## Common Rules

- `RenderProfileScope` records only when the thread-local `RenderProfileRuntime`
  is active for a sealed/begun frame; disabled profiling records nothing and
  does not allocate a sample.
- Duration scopes use `Element.*` metrics; workload metrics use `Work.*`.
- Nested scopes inherit the current frame/key through the thread-local runtime.
- GPU query ownership remains in `VKQueryProfiler`; CPU module scopes must not
  issue or duplicate GPU timestamp queries.
- An empty/zero-visible path records no fabricated draw count; zero-valued
  counters, when emitted, are real observations of zero work.

## Module Map

| Module | Real entry | Stage(s) | Work counters |
|---|---|---|---|
| Dispatch/frame | `WorldRenderRunner`, `FramePassScheduler::ExecutePass` | `SystemUpdate`, `SystemRender`, `PassExecute` | frame/pass dispatch |
| Animation | `SkeletalAnimationSystem::Update` | `Element.Update` | `Work.Instances`, `Work.Bones` |
| Physics | `JoltPhysicsSystem::Update` | `Element.Update`, `Element.Execute` | `Work.Instances`, `Work.SubSteps` |
| GUI/Text | `TextRenderPipeline` collect/build/render | `Element.Collect`, `Element.Build`, `Element.Record` | font batches, characters |
| Instance | `InstanceRenderPipeline::RunBuild`, `RenderManaged` | `Element.Build`, `Element.Execute` | batches, instances |
| Particle | `ParticleRenderPipeline::Render` | `Element.Record` | capacity, draw submissions |
| Billboard | `ImpostorBillboardBatch::UpdateViewInternal` | `Element.Update` | instances, billboard rows |
| Buffer upload | `RenderBufferUploadSystem::Update` | `Element.Upload` | uploaded buffers, `Work.Bytes` |
| Texture | `TextureStreamingSystem` prepare/commit/finish | `Element.Collect`, `Element.Upload`, `Element.Publish` | commit count |
| Material | `PipelineMaterialRenderer::Render`, `ProcIndirectRender` | `Element.Bind`, `Element.Record` | streams, draw commands |
| Cull/HZB | `GPUCullSystem` scheduled cull and HZB reduction | `Element.Cull`, `Element.Build` | dispatches, HZB levels |
| Shadow | `MainLightShadowSystem::RenderMainLightShadowPass` | `Element.Record` | total/enabled cascades |
| Static mesh | `StaticMeshModelInstance::BuildTemplate` | `Element.Build` | parts, meshlets |
| Dynamic mesh | `DynamicMeshRenderPipeline` create/build/render | `Element.Build`, `Element.Batch`, `Element.Execute` | dirty records, draw commands, groups |

## Combination Attribution

- `FrameKey` is issued once by the managed world frame; nested `RenderTo` and
  secondary views inherit the same frame key and are attributed via
  `view`/`pass_instance`, not by re-keying.
- Counter and duration metrics use separate builtin IDs; shared draw paths
  (for example static mesh common material rendering) are attributed to the
  material/record span and are not re-counted as a second draw by the static
  template build span.
- CPU spans and GPU query spans remain separate `SpanDomain` values; waiting
  time is recorded only by `Element.Wait` and is not converted into GPU time.
- Disabled/no-active-runtime paths produce no spans. Multi-world combinations
  are separated by frame key/source attribution and merged only by explicit
  frame merge rules.
