# rh4-reference-gate：R0 盘点矩阵逐行映射审计

状态：**通过**（2026-07-29）。本文档是 `rh4-reference-gate` 的退出证据：
对 `doc/resource-handle-inventory.md`（R0 基线，commit 54af7e561）§1–§6 的
每一个持有点，给出其当前状态与 **handle / 合法拥有 / 短借用** 三类之一的证据归属；
§6 行池项显式关联 R5 任务；扫描结论以真实销毁/同址重建测试为支撑。

## 0. 判定口径

| 记号 | 含义 | 判定标准 |
| :-- | :-- | :-- |
| **H** | 已句柄化 | 字段本体是类型化句柄（`*Handle`/`ResourceBorrow`/scene 句柄表项） |
| **O** | 合法拥有 | 裸指针但处于明确拥有域（registry 载荷 / 系统自持池），销毁路径唯一且受审计 |
| **B** | 短借用 | 裸指针但作用域可证不跨危险窗口（帧内、录制期、构建期、任务内） |
| **I** | 结构内部依赖 | 装配/注册关系，不属于跨域资源引用，不在句柄化范围 |
| **V** | 保留决议 | R0 标 L 的字段按设计保留裸形态，但已加**身份核对/代际校验**并由契约测试钉住 |
| **G→r5.x** | 行池/槽位 | 类别 G，显式关联承接的 R5/R6 任务（见 §F 表） |

依据链：每个节点关闭时均落了 `scripts/ci/evidence/<节点>.json`（含可复跑测试条目），
本文档引用节点名即引用该证据文件；抽查以当前 HEAD 代码为准（本审计日重验）。

## A. §1 组件层

| 持有点（inventory 行） | R0 类 | 当前判定 | 证据 |
| :-- | :-- | :-- | :-- |
| `Sprite2DComponent.texture` | L | **H** | rh4-sprite-texture：`texture_handle`；`TestTextureHandleLifecycle` |
| `GeometryData.inline_asset` | L回退 | **V** | §23.10 决议：内联工厂自持 + 与 borrow 互斥 + 审计计数（GeometryData.h:58-63/:125-160 现状核实）；`TestInlineCallerBindingContract`、rh4-inline-callers→`TestPrimitiveHandleLifecycle` |
| `GeometryData.primitive_handle` | H | **H** | R0 即句柄；rh4-primitive-consumers 回归 |
| `ModelRefComponent.asset` | L | **H** | rh4-model-owner §31：`ModelAssetHandle asset_handle`（ModelRefComponent.h:38 现状核实，registry 拥有载荷）；`TestModelAssetOwnership` |
| `ModelRefComponent.policy` | O-L | **O** | 策略载荷归 registry/组件自持，同上 |
| `GPUModelRefComponent.custom_data_index` | G | **G→rh5-custom-data**（done） | §45 租约+公共校验；`TestGlobalSSBORowRange` |
| `GPUModelRefComponent.legacy_template_id` | L回退 | **G→rh5-template-links**（done） | 权威字段 `template_handle`（H）；裸行号仅 `LegacyOnly()` 语义（GPUModelRefComponent.h:33/:77 现状核实），注册表就绪后旧行号失效；`TestTemplateLinkFallback` |
| `TextComponent.font_source` | L | **V/B** | 契约 `doc/resource-handle-fontsource-contract.md` D1/D2：FontSource 非槽资源、聚合体持 `FontHandle[]`+缓存借用；组件裸指针=非拥有视图；`TestFontSourceOwnership`（rh4-font-owner / rh4-text-font） |
| `Transform2DPosition/Size/RectComponent` | I | **I** | 非资源引用 |
| `GPUInstancedModelBatchComponent.device_matrices` | L | **O** | buffer 族受管（registry 唯一注册点 + retire 路径）；rh4-buffer-family-device-consumers→`TestBufferHandleLifecycle`/`TestBufferRetireGPU`/`TestSubmissionEvidenceGPU` |
| `CameraComponent.viewport_info/world_owner` | L | **B** | 帧内有效；不跨帧持有由 `TestFrameSubmission` 佐证 |

## B. §2 渲染核心与批次

| 持有点 | R0 类 | 当前判定 | 证据 |
| :-- | :-- | :-- | :-- |
| `MaterialBatch.pipeline` / `vertex_input` / `depth_prepass_pipeline` | L/G | **V** | pass 拥有管线（I），批次键携带管线代际身份：`PipelineHandle`+`IsPipelineCurrent` 重放前逐键核对（MaterialBatch.h:58 现状核实为非拥有注记）；rh4-batches-keys §58、rh4-graphics-pipeline §44；`TestBatchPlanKeys`/`TestPipelineHandleLifecycle`/`TestRenderPassOwnership` |
| `MaterialBatch.renderer/depth_prepass_renderer` | O-L | **I** | 设备级装配 |
| `icb` / `mesh_draw_params` / `indirect_args` | G-L | **G→rh6**（upload/readback done；main-draw/shadow 待） | buffer 族本体已受管（rh4-buffer-family-indirect→`TestBufferHandleLifecycle`/`TestBufferRetireGPU`）；行池身份归 r5/r6 |
| `transform_buffer` | L | **O/B** | TransformSystem 拥有，消费者借用；closure set §17（rh4-buffer-consumer-audit 等 4 节点；`TestBufferHandleLifecycle`） |
| `items`（RenderItem*） | L | **B** | 帧池，批次构建期借用；`TestBatchPlanKeys` |
| `ModelTemplateRenderItem.pipeline/cached_pass` | L | **V** | 通道代际身份校验（rh4-render-pass §40；MaterialBatchPlanCache.h:58-63 现状核实：canonical 为本帧 `const RenderPass*`）；`TestRenderPassOwnership` |
| `ShaderProgramPipelineKey.shader_program/pipeline/depth_prepass_pipeline` | L | **V** | 裸地址保留为排序键，同址重建误命中由伴随 `PipelineHandle`（同文件 :59-108 现状核实）关闭；rh4-shader-program §32；`TestShaderProgramOwnership` |
| `RenderFrameCache.cameraInfo` | O-L | **B** | 帧级缓存随帧失效；`TestFrameSubmission` |
| `PrimitiveRenderItem.context` | O | **I** | registry 载荷直连 |
| `FixedPathConfig.texture` | L | **B** | 非拥有「本帧真实存在的纹理」（FixedPathConfig.h:202 注释现状核实；:252 使用校验）；`TestTextureHandleLifecycle` |

## C. §3 支撑层

### C.1 材质 / 模板

| 持有点 | R0 类 | 当前判定 | 证据 |
| :-- | :-- | :-- | :-- |
| `MaterialRuntimePipelineTable` pass/pipeline/program | L | **V/H** | 句柄化+身份核对（§44/§58）；`TestBatchPlanKeys`、`TestPipelineHandleLifecycle` |
| `MaterialVariantTable.program` | L | **H** | rh4-shader-program；`TestMaterialVariantTable` |
| `MaterialAuthoringSideTable.asset` | L | **O/I** | authoring registry 载荷 |
| `ModelTemplateMaterialTable` material/vertex_format/geometry | L | **V** | 模板绑定按身份核对（rh5-template-owner §64）；`TestTemplateBindingIdentity` |
| `retired_bindings` / `bindings` | O/G | **O** | 表自持+代际核对；`TestDeferredRetirementQueue` |
| `MaterialRuntimeTable.data_index_row` | G | **G→rh5-material-runtime**（done）+ **G→rh5-bindless-slots**（done） | §67 归属唯一；`TestMaterialRuntimeTable`/`TestBindlessHandleOwnership`/`TestBindlessSlotAllocator` |
| `ModelTemplateBuilder` geometry/material | L | **B** | 构建期借用 |

### C.2 文本

| 持有点 | R0 类 | 当前判定 | 证据 |
| :-- | :-- | :-- | :-- |
| `TextRenderPipeline` font_source/tile_font | L | **V** | 缓存借用决议（fontsource 契约 D2；TextRenderPipeline.h:48/:73/:111 现状核实）；`TestFontSourceOwnership` |
| pipeline_render_pass/frame_render_pass/viewport 等 | L | **B** | `frame_*` 前缀即帧内有效约定（TextRenderPipeline.h:80/:131 现状核实）；`TestTextRectLayout` |
| `TextRenderPipeline.buffers` | O-L | **O** | 管道自持，关闭排空（§49 deferred-drain）；`TestDeferredRetirementGPU` |

### C.3 GPU 剔除

| 持有点 | R0 类 | 当前判定 | 证据 |
| :-- | :-- | :-- | :-- |
| `GPUCullSystem` buffers | O-L | **O** | 系统自持 + 消费者闭集（§17）；`TestBufferHandleLifecycle` |
| `queue_items`（ClusterWorkItem*） | G-L | **G→rh5-cull-history**（pending）+ rh6-compute | 区间身份归 cull-history；见 §F |
| `dispatch` | O | **I** | compute 装配 |
| `geometry_id`/`material_id` 裸行号 | G | **G→rh5-cull-history**（pending） | 见 §F |
| `ClusterWorkItemGen` queue/pipeline | L | **B** + **G→rh6-compute**（pending） | 录制窗口借用；dispatch 登记归 compute 节点 |
| FramePassScheduler borrow | I | **B** | 帧内借用 |
| `PartHistoryVisibilityBuffer` row_start/count | G | **G→rh5-cull-history**（pending） | 见 §F |
| `VisibilityDataStorage` 行池 | G-L | **G→rh5-cull-history**（pending） | 见 §F |

### C.4 世界 / 装配 / 调度

| 持有点 | R0 类 | 当前判定 | 证据 |
| :-- | :-- | :-- | :-- |
| `WorldGPUResources` | O | **O** | world 自持 + 关闭顺序（rhp-deferred-drain）；`TestDeferredRetirementGPU` |
| `WorldRenderEnvironment` manager/program/pass | L | **V** | 只持身份、本帧解析核对（rh4-environment-refs §59）；`TestEnvironmentRefs` |
| `WorldRenderData` entity 代数 | I | **I** | 结构内部；快照审计归 rh8-reference-snapshot |
| `WorldRenderRunner` camera/pass/framebuffer | L | **B** | 本帧解析（§54 消费端分类 125 处：跨帧持有→句柄，帧内→即时解析）；`TestTargetConsumers` |
| `StaticMeshModelInstance.material_rows` 等 `GlobalSSBOBinding*` | L | **V** | 模板绑定按身份核对（§64；StaticMeshModelInstance.h:62 现状核实为 `const GlobalSSBOBinding*`+核对）；`TestTemplateBindingIdentity` |
| `FramePassScheduler` render_target/texture | L | **B** | 帧计划期借用，退役时解析（§54）；`TestTargetConsumers` |
| `MaterialBatchPlanCache.render_pass` | O-L→G | **V** | 键携身份+重放校验（MaterialBatchPlanCache.h:58-112 现状核实）；`TestBatchPlanKeys` |
| `PipelineMaterialRenderer` pass/program 等 | L | **B** | 录制期解析（§54 闭集） |
| `ModelAssemblyStage.user` | O | **I** | 装配票据 |

## D. §4 资产管理层

| 持有点 | R0 类 | 当前判定 | 证据 |
| :-- | :-- | :-- | :-- |
| `PrimitiveAsset.geometry_asset` | O-L | **I** | registry 直连载荷；唯一注册点（§22） |
| `PrimitiveAsset.material_recipe`（裸） | L | **V** | 双字段并存 + 借用合同（rh4-recipe-consumers §55）；`TestRecipeConsumers` |
| `PrimitiveAsset.geometry_` / `geometry_asset_` | L | **V** | Resident 载荷决议（§22/§23.6 观察字段处置）；`TestPrimitiveHandleLifecycle` |
| `GeometryAsset.data_` / `GeometryRegistry` 条目 | O | **O** | rh4-geometry-owner；`TestGeometryAssetOwnership`/`TestGeometryRetirement` |
| `GeometryRetirement.geometry_` | O-L | **O** | 唯一退役路径（rh4-decouple-retirement §18）；`TestGeometryRetirement` |
| `TextureAsset.data_` / `TextureRegistry` 条目 | O | **O** | rh4-texture-owner；`TestTextureHandleLifecycle` |
| `ModelAsset.data_` | O | **O** | rh4-model-owner；`TestModelAsset` |
| `ModelAsset.default_material_` | L | **V** | recipe 句柄化+借用（§55）；`TestRecipeConsumers` |
| `Geometry/Texture/Model/MaterialRecipeAssetObject.asset` | L | **I** | registry 条目的文件视图，载荷直连（§22 唯一注册点） |
| `MaterialAsyncLoadLane` task.material/texture | L | **B** | 任务内持有+终态回调（§28 T4）；`TestMaterialAsyncCompiler`/`TestMaterialAsyncLoadLane` |
| `GpuUploadTask/AsyncTextureTask/GpuUploadQueue` 任务体 | O-L | **O** | 上传池自持+终态记账（§28 T4）；`TestUploadTaskScheduler` |
| `TextureManager.texture_entries` | O | **O** | 域内所有 |
| `RenderTargetManager` pass/swapchain | L | **V** | 本帧通道解析（§54）；`TestTargetConsumers` |
| `SwapchainModule.render_targets` | O | **O** | 交换链重建由 r6/r7 时序保证 |
| `GlobalSSBOBufferRegistry.rows`（含模板槽表） | O/G | **O** + **G→rh5-custom-data**/**rh5-range-allocations**（均 done） | `TestGlobalSSBORowRange`/`TestRowRangeAllocationGPU` |
| `SSBOBufferRegistry.buffer/null_row_buffer` | O | **O** | 域内所有 |
| `EnvironmentManager.material_sets` | O | **O** | 域内所有 |
| `MaterialTextureReferencePool.cpu_row` | G-L | **G→rh5-bindless-slots**（done） | `TestBindlessSlotAllocator` |

## E. §5 图模块层

R0 判定的 O/I（manager 自持缓存、装配直连）在 R4 期间**未发生任何新增裸指针跨域长期持有**；
逐行复核结论：`ShaderProgramLinkCache/ShaderStageModuleCache/RenderPassManager` 等程序·通道缓存
归各自 Manager 拥有域（O，与 D 表同构）；`GpuUploadQueue/UploadTaskScheduler/TextureLoadCommitter`
见 D 表任务行（O/B）；`MaterialTextureReferencePool.cpu_row` 见 §F；
`TextureManager/RenderTargetManager/SwapchainModule` 行见 B/D 表对应条目。
测试回归由 `rh4-primitive-consumers` 的 27 项全量清单承载（含 `TestAssetDependencyGraph`、
`TestResourceDependencyGraph`、`TestSlotMapCapacity`、`TestRetirement*` 四件套）。

## F. §6 行池 ↔ R5 任务显式关联（退出条件硬项）

| 行池载体 | 承接任务 | 状态 | 证据测试 |
| :-- | :-- | :-- | :-- |
| `GlobalSSBOType::ModelTemplatePool`（part_offset/count、代理 id） | rh5-template-links / rh5-template-owner | done | `TestTemplateLinkFallback`、`TestTemplateBindingIdentity` |
| `GlobalSSBOType::ModelPartPool`（geometry_id） | rh5-cull-history | **pending** | 区间→代际身份归 cull-history |
| `MeshDrawParams` 行号复用（ABA） | rh5-cull-history（区间身份）+ rh6-main-draw/model-indirect（提交登记） | pending | `TestSubmissionEvidenceGPU`（既有提交证据基线） |
| `MaterialDataRows`（data_index_row 维度） | rh5-material-runtime | done | `TestMaterialRuntimeTable` |
| `InstanceCustomData`（custom_data_index） | rh5-custom-data | done | `TestGlobalSSBORowRange` |
| `MaterialTextureReferencePool` 纹理引用行 | rh5-bindless-slots | done | `TestBindlessSlotAllocator`、`TestBindlessHandleOwnership` |
| `ClusterWorkItem.geometry_id/cluster_first` | rh5-cull-history | **pending** | 同上 |
| `ModelPartRow.geometry_id` | rh5-cull-history | **pending** | 同上 |
| `ActiveRowPool`（+3 启发式） | rh5-range-allocations | done | `TestRowRangeAllocationGPU`（行号复用+触碰记账） |
| bindless 描述符槽（current_frame 宽限） | rh5-bindless-slots | done | `TestBindlessSlotAllocator` |
| `SyncResourceRegistry` | 独立域：与 ResourceHandle 显式映射归 rh5-wire-contract | pending | — |

## G. 真实销毁 / 同址重建测试清单（扫描的测试佐证）

| 资源类型 | 测试（含销毁/重建/ABA 场景） |
| :-- | :-- |
| Buffer | `TestBufferHandleLifecycle`、`TestBufferRetireGPU` |
| Texture | `TestTextureHandleLifecycle`、`TestHotUnloadStressGPU` |
| Geometry | `TestGeometryAssetOwnership`、`TestGeometryRetirement` |
| Primitive | `TestPrimitiveHandleLifecycle`、`TestInlineCallerBindingContract` |
| Model | `TestModelAssetOwnership`、`TestModelAutoInstantiate` |
| Template | `TestModelTemplateHandleLifecycle`、`TestTemplateBindingIdentity`、`TestTemplateLinkFallback` |
| Font | `TestFontSourceOwnership` |
| Recipe | `TestMaterialRecipeHandleLifecycle`、`TestRecipeConsumers` |
| Program/Pipeline | `TestShaderProgramOwnership`、`TestPipelineHandleLifecycle` |
| RenderPass / Target | `TestRenderPassOwnership`、`TestTargetConsumers` |
| Sampler | `TestSamplerOwnership` |
| 行范围 / bindless 槽 | `TestGlobalSSBORowRange`、`TestRowRangeAllocationGPU`、`TestBindlessSlotAllocator`、`TestMaterialRuntimeTable`、`TestBindlessHandleOwnership` |
| 弱引用重绑 | `TestSmartWeakRebind` |
| 退役队列 / 事务 | `TestDeferredRetirementQueue`、`TestRetirementCredentialClock`、`TestRetirementReservation`、`TestRetirementTransaction`、`TestDeferredRetirementGPU` |
| 借用合同 | `TestResourceBorrow`、`TestResourceHandleCore`、`TestResourceDomainResolve` |

## H. 遗漏类型核对（退出条件：遗漏类型先补独立任务）

`resource-handle-inventory.md` §11 的 12 类资源闭环矩阵（Geometry / Primitive / Texture /
Model / Recipe / Program / Pipeline / Pass / Sampler / Font / RenderTarget / Buffer）
全部已映射到 rh4/rh5/rh6 已关闭或已排期任务；本次逐行审计未发现矩阵外的新增长期持有类型。
**结论：无需新增独立任务。**

## I. 残留声明

1. **G3 不在此关闭**：本 gate 只裁决「覆盖性」。全量 choke 覆盖判定在
   `rh6-coverage-gate`，仍须等待 R5 剩余节点（cull-history、wire-contract）与 R6 全部完成。
2. `inline_asset` 与 `legacy_template_id` 两处保留均由契约测试钉死语义（V 类），
   不构成未映射持有点。
3. inventory 行号随代码演进漂移，本审计以「文件+字段名」为准重新定位，全部经 HEAD 现状核实。
4. 行池 pending 项（ModelPartPool/MeshDrawParams/ClusterWorkItem/ModelPartRow/SyncResourceRegistry）
   的 R5 关联已在 §F 表显式列出，关闭责任在对应 rh5 节点。

## 结论

R0 盘点矩阵 §1–§6 全部持有点已逐行映射至 H/O/B/I/V/G→r5 六类之一并给出证据指针；
行池与 R5 任务显式关联（§F）；销毁/同址重建测试清单（§G）支撑扫描结论；
无遗漏类型（§H）。`rh4-reference-gate` 退出条件满足。
