# 渲染资源持有关系清单（R0-1 实测）

本文是「ResourceHandle 全链路生命周期整改」的**范围真源**。每一行都必须映射到
`doc/resource-handle-migration-plan.md` 的某一步，或明确标为「合法拥有 / 短借用」。

结论来自当前分支 `feat/resource-handle-infrastructure` 的代码实测（起点提交
`54af7e561`），不引用历史报告。

---

## 0. 分类口径

| 分类 | 含义 | 处理 |
| :--- | :--- | :--- |
| **O 拥有** | 持有者负责销毁；生命周期与持有者一致 | 保留拥有语义；若需要跨帧引用，对外发句柄 |
| **L 长期观察** | 非拥有引用，跨帧存活 | **必须**改为 `ResourceHandle` + 持久依赖 |
| **B 短借用** | 只在一次调用/一次录制内有效 | 允许临时 `T*`；必须有租约或作用域证据 |
| **G GPU 索引** | SSBO/描述符里的紧凑索引 | 保留紧凑格式；发布边界持有 CPU 依赖，物理复用受完成证据约束 |
| **I 内部** | 管理器内部互相引用，生命周期由构造/析构顺序保证 | 保留；但解析入口不得经由已销毁的 owner |

「L」是本次整改的主战场。「G」不是「可以把 64 位句柄塞进 shader」的理由。

---

## 1. 组件层（`inc/hgl/ecs/components`）

| 位置 | 字段 | 类别 | 所有者 | 现状风险 |
| :--- | :--- | :--- | :--- | :--- |
| `Sprite2DComponent.h` | `texture_handle` | 已迁移 | `TextureAssetTable` | 同步端在解析成功前已写 `synced_generation`，失败不重试 |
| `GeometryData.h:61` | `inline_asset` | **L 回退** | 调用方/注册表混合 | 查不到注册表时静默存裸指针，绕过失效判断 |
| `GeometryData.h` | `primitive_handle` | 已迁移 | `PrimitiveAssetRegistry` | 仅此字段受保护；材质配方仍走裸指针分支 |
| `ModelRefComponent.h:35` | `asset` | **L** | `ModelAssetRegistry` | 异步装配跨帧持有 |
| `ModelRefComponent.h:36` | `policy` | B | 调用方 | 策略对象，非资源 |
| `GPUModelRefComponent.h:69` | `custom_data_index` | **G 裸行号** | `InstanceCustomData` 池 | 同槽复用后串实体数据；rh7-custom-retire 已补世界私有的 `InstanceCustomDataRowTable`（持租约 + 带提交凭据的有界退休，r4-correction §78），但组件字段仍是裸写入口，启用点未接线前该表恒空 |
| `GPUModelRefComponent.h` | `legacy_template_id` | **L 回退** | `ModelTemplatePool` | 句柄解析失败仍返回旧行号 |
| `TextComponent.h:50` | `font_source` | **L** | 字体管理器 | 字体释放后仍绘制；无句柄 |
| `Transform2DComponent.h:33-35` | `parent_entity` / `first_child` / `next_sibling` | I | ECS | 实体关系，不属资源句柄范围 |
| `GPUInstancedModelBatchComponent.h:40` | `device_matrices` | **O/B** | 组件 | 独立分配的 GPU 缓冲，销毁路径需与设备关闭对齐 |
| `CameraComponent.h:85,102` | `viewport_info` / `world_owner` | B | 帧级 | 帧内借用，不得跨帧缓存 |

---

## 2. 渲染核心与批处理（`inc/hgl/ecs/core/render`）

| 位置 | 字段 | 类别 | 所有者 | 现状风险 |
| :--- | :--- | :--- | :--- | :--- |
| `MaterialBatch.h:57` | `depth_prepass_pipeline` | **L** | `RenderPass` | 管线重建后悬空 |
| `MaterialBatch.h:61-62` | `device` / `buffer_manager` | I | `GraphicsContext` | 管理器指针，关闭顺序约束 |
| `MaterialBatch.h:67-77` | `icb_mesh_tasks` / `icb_count_buffer` / `mesh_draw_params_buffer` / `l2w_index_buffer` / `material_data_index_rows_buffer` | **L/G** | 世界 GPU 资源 | 跨帧持有；缓冲重建与行号复用无版本 |
| `MaterialBatch.h:119` | `transform_buffer` | **L** | `TransformSystem` | 注释已承认「系统销毁后失效」 |
| `MaterialBatch.h:123-124` | `renderer` / `depth_prepass_renderer` | I | 管线 | 由批持有还是世界持有需统一 |
| `MaterialBatch.h:60` | `items`（`RenderItem*`） | B | 本帧 | 列表内的项若跨批存活需核对 |
| `ModelTemplateRenderItem.h:28` | `pipeline` | **L** | `RenderPass` | 缓存值 |
| `ModelTemplateRenderItem.h:30` | `cached_pass` | **L** | `RenderPassManager` | 通道销毁后无法自证 |
| `ShaderProgramPipelineKey.h:38-41` | `shader_program` / `pipeline` / `depth_prepass_pipeline` / `depth_prepass_program` | **L** | 程序/管线缓存 | 以裸地址作排序/相等键；同址重建会误合批 |
| `RenderFrameCache.h:27` | `cameraInfo` | B | 帧 | 帧内 |
| `PrimitiveRenderItem.h:36` | `context` | I | ECS | 反向引用，需关闭顺序约束 |
| `FixedPathConfig.h:202` | `texture` | **L**（帧内声明为借用） | `TextureManager` | 注释写「本帧真实存在」，需证明不跨帧 |
| `TargetPassRequest.h:45,58,88` | `target` / `camera` / `shadow_reference_camera` | B | 帧请求 | 请求跨帧排队时变为 L |

---

## 3. 支撑层（`inc/hgl/ecs/support`）

### 3.1 材质

| 位置 | 字段 | 类别 | 所有者 | 现状风险 |
| :--- | :--- | :--- | :--- | :--- |
| `MaterialRuntimePipelineTable.h:76-78` | `pass` / `pipeline` / `program` | **L** | pass / 缓存 | 句柄存在但仍用裸 `pass` 解析；pass 已死即 UAF |
| `MaterialRuntimePipelineTable.h:91-93` | `depth_prepass_pipeline` / `depth_prepass_program` | **L** | 同上 | 空值回退主管线 |
| `MaterialRuntimeTable.h:308` | `render_data` | I | 世界 | 关闭顺序 |
| `MaterialVariantTable.h:152` | `program` | **L** | `ShaderProgramManager` | 程序键内嵌指针 |
| `MaterialAuthoringSideTable.h:66` | `asset` | **L** | 数据块注册表 | 授权态直接持资产裸指针 |
| `ModelTemplateMaterialTable.h:58` | `vertex_format` | **L** | 几何资产 | 注释已写「retained geometry」但无强依赖 |
| `ModelTemplateMaterialTable.h:109` | `render_data` | I | 世界 | — |
| `ModelTemplateMaterialTable.h:111-112` | `retired_bindings` / `bindings` | **O/L** | 本表 | 模板键为裸 `uint32_t` |
| `ModelTemplateBuilder.h:61` | `geometry` | B | 构建期 | 构建期间持有 |
| `MaterialRuntimeTable.h`（行） | `data_index_row` / 纹理配置行 | **G** | 行池 | 行号复用无版本 |

### 3.2 文本与线框

| 位置 | 字段 | 类别 | 所有者 | 现状风险 |
| :--- | :--- | :--- | :--- | :--- |
| `TextRenderPipeline.h:48,111` | `font_source` | **L** | 字体管理器 | 字体释放后旧管道仍绘制 |
| `TextRenderPipeline.h:73-75` | `tile_font` / `material` / `pipeline` | **L** | 字体/缓存 | 重建后无失效感知 |
| `TextRenderPipeline.h:80` | `pipeline_render_pass` | **L** | `RenderPassManager` | 同上 |
| `TextRenderPipeline.h:90-96` | `mesh_draw_params` / `char_info_buffer` / `char_style_buffer` / `char_instance_buffer` | **O/L** | 本管道 | 缓冲重建与设备关闭 |
| `TextRenderPipeline.h:127` | `frame_texts`（`TextComponent*`） | B | 本帧 | 池活跃集视图，不跨帧 |
| `TextRenderPipeline.h:121-136` | `world` / `render_context` / `frame_graphics_context` / `frame_material_manager` / `frame_render_pass` / `frame_device` / `frame_render_target` | B（前缀 `frame_`） | 帧 | 命名已声明帧内；需测试证明不逃逸 |
| `SimpleLineRenderPipeline.h:73-77` | `device_` / `material_` / `pipeline_` / `pipeline_render_pass_` | **L** | 管理器 | 同上 |
| `SimpleLineRenderPipeline.h:90-94` | `geometry` / `data_buffer` / `draw_range` / `material` / `mesh_draw_params` | **O/L** | 本管道 | 几何与区间身份 |
| `SimpleLineRenderPipeline.h:116,122-123` | `current_line_buffer_` / `bound_transform_buffer_` / `bound_transform_data_buffer_` | **L** | 系统 | 注释承认系统销毁失效 |
| `LineRenderPipeline.h:69-97,121-128` | 同上（非 Simple 版本） | **L/O** | 同上 | 同上 |
| `LineBufferCommon.h:86-88` | `geometry` / `data_buffer` / `draw_range` | **L** | 缓冲 | 行身份 |

### 3.3 GPU 与剔除

| 位置 | 字段 | 类别 | 所有者 | 现状风险 |
| :--- | :--- | :--- | :--- | :--- |
| `GPUCullSystem.h:564-565` | `compute_pipeline_` / `hzb_compute_pipeline_` | **L** | 程序管理器 | 计算管线重建 |
| `GPUCullSystem.h:568-575,582,608-625` | 十余个 `DeviceBuffer*` / `Texture2D*` | **O/L** | 本系统 | 自建资源与借用混在一处 |
| `GPUCullSystem.h:594,597` | `batch_tag_cpu_` / `batch_counter_cpu_` | **O** | 映射指针 | 映射失效与设备重建 |
| `GPUCullSystem.h:647` | `cull_queue_` | **L** | 设备 | 队列重建 |
| `GPUCullSystem.h:625` | `scheduled_hzb_depth_` | **L** | 纹理管理器 | 历史深度纹理 |
| `ClusterWorkItemGen.h:217-230` | `queue` / `candidate` / `emitted` / `count` | **L** | 世界 GPU | 计算任务持缓冲 |
| `ClusterWorkItemGen.h:242` | `owned_queue` | **O** | 本类 | 拥有队列 |
| `ClusterWorkItemGen.h:255` | `pipeline_` | **L** | 程序管理器 | 计算管线 |
| `ClusterCutProbe.h:253-262,307-310` | 多个 `DeviceBuffer*` / `ComputePipeline*` | **L/O** | 探针 | 诊断路径同样不得悬空 |
| `PartHistoryVisibilityBuffer.h:132` | `device_` | I | 设备 | 历史缓冲跨帧 |
| `VisibilityDataStorage.h:32-33` | `core_context` / `transform_storage` | I | ECS | 关闭顺序 |

### 3.4 世界与装配

| 位置 | 字段 | 类别 | 所有者 | 现状风险 |
| :--- | :--- | :--- | :--- | :--- |
| `WorldGPUResources.h:41-68` | `environment` / `entity_render_state` / `render_data` / 各 `StructView` / `DeviceBuffer` | I/O | 世界 | 世界关闭顺序 |
| `WorldRenderEnvironment.h:22-25` | `gpu_device` / `render_target` / `graphics_context` / `render_context` | I | 外部 | 环境对象不得比它们活得久 |
| `WorldRenderData.h:44-47` | `environment` / `render_runner` / `world_identity` | I | 世界 | — |
| `WorldRenderRunner.h:50,58,202-214` | `context` / `current_render_cmd` / `target` / `options` / `user_data` / `uses` | B/I | 帧 | 帧内命令 |
| `StaticMeshModelInstance.h:62` | `material_rows`（`GlobalSSBOBinding*`） | **L** | 全局 SSBO | 绑定表重建 |
| `FramePassScheduler.h:132,175` | `texture` / `render_target` | **L** | 帧调度 | 调度计划跨帧缓存时升级为 L |
| `MaterialBatchPlanCache.h:58` | `render_pass`（`const void*`） | **L** | pass | 以 `void*` 抹掉类型，无法被编译器保护 |
| `PipelineMaterialRenderer.h:69-76` | `material` / `pipeline` / `cmd_buf` / `cur_owner_batch` | **L/B** | 管线/帧 | 录制期引用 |
| `assembly/ModelAssemblyStage.h:65` | `user` | B | 调用方 | 异步阶段需票据 |

---

## 4. 资产管理层（`inc/hgl/scene/asset`）

| 位置 | 字段 | 类别 | 所有者 | 现状风险 |
| :--- | :--- | :--- | :--- | :--- |
| `PrimitiveAsset.h:24` | `material_recipe` | **L** | 配方注册表 / 内联 | 与 `recipe_handle` 并存，二者可不同步 |
| `PrimitiveAsset.h:71,74` | `geometry_` / `geometry_asset_` | **L** | 几何注册表 | 双重身份入口，均无代际 |
| `PrimitiveAsset.h:77` | `variants_` | B | 构造期 | 外部提供数组 |
| `GeometryAsset.h:66-68,78` | `registry` / `device` / `buffer_manager` / `geometry` | I/O | 自己 | `geometry` 是 Resident 载荷，身份需与资产分离 |
| `GeometryAssetRegistry.h:47-50,69` | `device` / `buffer_manager` / `shared_creater` / `retire_clock_queue` | I | 上下文 | 关闭顺序 |
| `GeometryAssetRegistry.h:71` | `assets`（`GeometryAsset*`） | O | 自己 | 句柄表的拥有容器 |
| `GeometryRetirement.h:158-160` | `asset` / `geometry` / `pool` | **O/I** | 退休记录 | 载荷移交后的所有权 |
| `TextureAsset.h:60-61` | `tex_manager` / `texture` | I/O | 自己 | `texture` 是载荷 |
| `ModelAsset.h:130,151,293-296` | `registry` / `notify_user` / `device` / `geometry_manager` / `assets` | I/O | 自己 | 观察 + 拥有混合 |
| `MaterialDataBlockObject.h` | `handle` + `share` | 已迁移 | 数据块注册表 | c52b：外壳持 `MaterialDataHandle` + 一份份额；载荷按次解析，指针不外存 |
| `EnvironmentAssetObject.h` | `handle` + `share` | 已迁移 | 环境注册表 | c52b：同上（`EnvironmentHandle` + `ResourceHolderShare<EnvironmentTag>`） |
| `GeometryAssetObject.h:45` | `asset` | **L** | 几何注册表 | 同上；几何侧尚无 `ResourceHolderRegistry`（退休走 `CredentialRetireBook` + 借用），份额化留给 c43b/c45 |
| `MaterialDataReferenceSetResolve.h:13` | `asset` | B | 解析期 | — |
| `MaterialAsyncLoadLane.h:94-103` / `MaterialAsyncCompile.h:194-206` | `pool` / `compiler` / `io_manager` / `dedup_recipes` / `dedup_blocks` / `owner` | I | 上下文 | 异步完成回调跨帧 |

---

## 5. 图模块层（`inc/hgl/scene/module`）

| 位置 | 字段 | 类别 | 所有者 | 现状风险 |
| :--- | :--- | :--- | :--- | :--- |
| `TextureManager.h:27-29` | `texture_queue` / `texture_cmd_buf` / `upload_queue` | O | 自己 | 设备关闭顺序 |
| `TextureManager.h:52` | `texture` | B | 上传任务 | 上传期间借用 |
| `TextureAssetTable.h:36,38` | `owner` / `assets` | I/O | 自己 | 表持拥有容器 + 槽表 |
| `ShaderProgramLinkCache.h:14` | `programs`（`ShaderProgram*`） | O | 自己 | 程序缓存 |
| `ShaderStageModuleCache.h:14` | `modules` | O | 自己 | 模块缓存 |
| `RenderPassManager.h:10` | `RenderPassList` | O | 自己 | 通道表 |
| `RenderTargetManager.h:29,49-59` | `manager` / `tex_manager` / `rp_manager` / `target_observer` / `rt` | I/O | 自己 | 目标与观察者 |
| `SwapchainModule.h:14-20` | `tex_manager` / `rt_manager` / `rp_manager` / `target_observer` / `sc_render_pass` / `sc_render_target` | I/O | 自己 | 交换链重建 |
| `GlobalSSBOBufferRegistry.h:73,77,126-127,164,169` | `cpu_base` / `buffer` / 全局地址表 / `model_template_slots` / `model_template_slot_store` | I/O | 自己 | 模板槽表 + 未受管堆数组 |
| `GpuUploadTask.h:84-107` | `staging_buffer` / `fence` / `target_texture` / `tci` / `target_buffer` / `user_data` | **L/O** | 任务 | 目标由资产方持有，任务不销毁 |
| `GpuUploadQueue.h:34-55,148` | `device_` / 两条队列与命令缓冲 / 环形缓冲 / `upload_lane_` / 完成任务 | O | 自己 | 多队列提交 |
| `UploadTaskScheduler.h:29-33,221-242` | 队列与 `all_tasks` | O | 自己 | 任务池 |
| `TextureLoadCommitter.h:37` | `tex_manager` | I | 上下文 | — |
| `MaterialTextureReferencePool.h:26` | `cpu_row`（`void*`） | **G** | 行池 | 以 `void*` 抹掉类型 |
| `EnvironmentManager.h:62` | `ambient_env_ubo`（`StructView*`） | O | 自己 | — |
| `SSBOBufferRegistry.h:20,33` | `buffer` / `null_row_buffer` | O | 自己 | — |

---

## 6. GPU 长期表与行池

| 载体 | 内容 | 类别 | 现状风险 |
| :--- | :--- | :--- | :--- |
| `GlobalSSBOType::ModelTemplatePool` | 模板行（含 `part_offset` / `part_count` / LOD 与阴影代理 id） | **G** | 代理 id 与部件区间是裸行号 |
| `GlobalSSBOType::ModelPartPool` | 部件行（含 `geometry_id`） | **G** | 几何身份烘进 VRAM，无强引用 |
| `MeshDrawParams` | per-draw 参数 | **G** | 行号复用（ABA） |
| `MaterialDataRows` | 材质数据行 | **G** | `data_index_row` 维度 |
| `InstanceCustomData` | 实例自定义数据 | **G** | 组件持裸 `custom_data_index` |
| `MaterialTextureReferencePool` | 纹理引用行 | **G** | 与 bindless 槽绑定 |
| `ClusterWorkItem.h:19-20` | `geometry_id` / `cluster_first` | **G** | cluster 区间首行 |
| `ModelPartRow` | `geometry_id` | **G** | 部件指向旧几何 |
| `ActiveRowPool` | 行号空间 + `last_touch_serials` | **G** | 已有触碰记账，但 `+3` 类启发式不是完成证明 |
| bindless 描述符槽（`BindlessTextureManager`，`kMax=8192`） | GPU `tex_handle` | **G** | 卸载依赖 `current_frame` 宽限，非完成证据 |
| `SyncResourceRegistry` | 同步描述身份 | 独立域 | 与 ResourceHandle 需显式映射，不是完成证明 |

---

## 7. 使用端（提交与录制）

| 位置 | 事实 | 对整改的含义 |
| :--- | :--- | :--- |
| `VKQueue.h:198-202` | `SubmitDetailed` 返回 `SubmitResult`（含 token） | 提交点是 token 的唯一合法来源 |
| `VKRenderTargetData.cpp:83-145` | `FrameSubmission` 预留在驱动前；提交成功后才 `CommitSubmitted` | 复用此三阶段，不另造状态机 |
| `VKSubmissionTracker.h` | `SubmissionEvidence` 租约 + `QueryToken` + 关闭阻塞报告 | 作为完成证明与关闭仲裁的真源 |
| `VKFrameSubmission.h:47,48,49` | 单事务 48 引用 / 4 依赖 / 4 消费者上限 | 资产级使用集合不能塞进固定数组 |
| `AssetAdmissionGate` / `IDeviceCloseContributor` | 关闭准入与贡献者 | 资源域关闭接入此处 |
| `FrameProfiler` | 固定时间/计数槽 | 资源指标走独立账本，不塞进固定槽 |

---

## 8. 已在正确方向上的参照实现

| 参照 | 为什么可参照 |
| :--- | :--- |
| `PrimitiveRenderItem` | 已用 `EntityID` + `TransformAccessor` + `MaterialRuntimeRowID`，证明可行 |
| `SyncResourceRegistry` | 已有 `(index, generation, device_generation)` 三元组语义；新句柄必须与之一致而不另造 |
| `GpuSubmissionToken` / `SubmissionTracker` | 已有不可变凭据 + 三态查询 + 租约 |
| `ActiveRowPool::last_touch_serials` | 已有「取 max、归属变更归零、0 退回永不回收」的安全方向 |
| `EntityHandle` 代际 | 已有代际语义先例 |

---

## 9. 合法保留清单（必须有证据）

| 保留项 | 证据要求 |
| :--- | :--- |
| `GraphicsContext*` / `VulkanDevice*` / 各 Manager 指针 | 由关闭顺序与 `IDeviceCloseContributor` 保证；不得作为资源身份 |
| `Transform2DComponent` 的实体链 | 实体身份走 `EntityID`，与资源无关 |
| `RenderItem` 的本帧列表、`frame_*` 前缀字段 | 帧内借用；测试证明不跨帧 |
| `VkBuffer` / `VkImage` / BDA 地址 | 只在持有租约的调用内使用；不存回组件/缓存 |
| GPU row 的 `uint32` 索引 | 由有效句柄在发布边界导出，并持有依赖闭包 |
| `*_cpu_` 映射指针 | 生命周期与缓冲一致；设备重建即失效 |

---

## 10. 映射到执行步骤

| 范围 | 步骤 |
| :--- | :--- |
| 组件层纹理/图元/几何 | rh4-texture-owner、rh4-sprite-texture、rh4-primitive-consumers |
| 组件层模型/字体 | rh4-model-owner、rh4-model-streaming、rh4-font-owner、rh4-text-font |
| 配方与材质 | rh4-recipe-owner、rh4-recipe-consumers、rh4-material-textures、rh5-material-runtime |
| 程序/管线/通道 | rh4-shader-program、rh4-graphics-pipeline、rh4-render-pass、rh4-compute-pipeline |
| 批次/键/行 | rh4-batches-keys、rh5-template-links、rh5-material-runtime |
| 缓冲/采样器/目标 | rh4-buffer-refs、rh4-sampler-refs、rh4-target-owner、rh4-target-consumers |
| 世界/环境/装配 | rh4-level-refs、rh4-environment-refs |
| GPU 行与区间 | rh5-range-allocations、rh5-custom-data、rh5-bindless-slots、rh5-cull-history、rh5-wire-contract |
| 使用端覆盖 | rh6-main-draw … rh6-coverage-gate |
| 物理回收 | rh7-* 共 16 步 |

新增遗漏时，先补独立任务与依赖，不得直接并入既有步骤以掩盖范围缺口。

---

## 11. 资源类型级闭环矩阵（rh0-inventory 复核补全）

§1–§9 是「字段级」清单；本节的判据是**每种资源是否已能回答四个问题**：谁拥有、
谁长期持有、全部释放入口在哪、由什么使用证据推迟物理回收。缺任一项即视为该类型
未闭环，对应行必须指向承接任务，不能因为已有 handle 字段就标完成。

「释放入口」一列按实际代码枚举，包含 `Clear/ReleaseAll/Release/Destroy/
Unregister/Retire/RefRelease/析构` 与**替换/回滚路径**；只写一个主入口不算枚举完。

> **rh0-inventory 补全记录**：本表此前在 Texture、MaterialRuntime 与
> 「替换/回滚」处标有「未枚举」。现已逐条回到源码补全，并在缺口列写明
> 「枚举完成 ≠ 闭环完成」（见 §11.2）。

| 资源类型 | 拥有方 | 长期持有点 | 全部释放入口（实测） | 使用/提交队列 | 现有测试 | 缺口与承接 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| Geometry | `GeometryAssetRegistry` | `PrimitiveAsset.geometry*`、`GeometryData`、模板/部件几何引用 | `Clear()`（`src\SceneGraph\asset\GeometryAssetRegistry.cpp:438`）、析构→`Clear()`（`:34`）、延迟退休 `retiring.DeleteSwap`（`:371`）、`assets.DeleteSwap` 失败回滚（`:309`）；均受 `RetireAllowed` 门禁（`:270,:442`） | 几何退休队列（`retire_clock_queue`）、帧提交 | `TestGeometryRetirement`（3 项源码文本契约既有失败）、`TestPrimitiveHandleLifecycle`、`TestHotUnloadStressGPU` | 模板依赖未建模**已由 rh7-geometry-retire 闭合**（`template.geometry` 边 + 身份失效单点同点摘边，见 §73）；`Clear()` 整体拒绝而非逐资源 Blocked 仍未闭环；承接 rh4-geometry-owner、rh4-primitive-consumers |
| Texture | `TextureAssetTable` | `Sprite2DComponent.texture_handle`、材质纹理引用、bindless 槽、图集 | `ReleaseAll()`（`inc\hgl\graph\module\TextureAssetTable.h:69`、`src\SceneGraph\module\TextureAssetTable.cpp:13`）→ `slot_map.InvalidateAll()` + 逐资产 `Release()`/`delete`（`:33`）；`assets.Clear()`（`:29`）；析构 `slot_map.CloseDomain()`（头文件 `:54`）；创建失败回滚 `delete asset`（`:116`、`:166`、`:221`、`:263`，均在 `RegisterAsset` 之前）；底层纹理释放 `TextureManager::Release(Texture*)`、`Clear(TextureCreateInfo*)`（`inc\hgl\graph\module\TextureManager.h:147,159`）。**实测无逐资产摘除/替换入口**：本表只增不减，因此「重载同 URI」并不替换旧句柄，而是新的 `TextureAsset` 或命中旧条目；该语义本身是迁移缺口 | 上传队列、bindless descriptor、帧提交 | `TestTextureHandleLifecycle`、`TestTextureArraySpec`（既有失败）、`TestHotUnloadStressGPU` | 逻辑资产与 GPU image 版本未分离；无逐资产退役入口；承接 rh4-texture-owner、rh5-bindless-slots、rh7-texture-retire |
| Primitive | `PrimitiveAssetRegistry` | 模板内容、`GeometryData`、模型装配 | `Clear()`（`PrimitiveAssetRegistry.h:148`、`.cpp:253`）、析构→`Clear()`（`:36`）、`entries.Clear()`（`:267`）、`RetireAllowed`（`:257`） | 模板/绘制集合 | `TestPrimitiveHandleLifecycle` | 错域拒绝已由 WD1 用例闭环；内联工厂按 §23.10 决议保持自持（不入表），89 处调用点审计无越权内联，`TestInlineCallerBindingContract` 钉死口径；承接 rh4-primitive-consumers（消费面迁移） |
| MaterialRecipe | `MaterialRecipeRegistry` | `PrimitiveVariant`、`StaticMeshModelInstance`、材质快照 | `Clear()`（`inc\hgl\mtl\MaterialRecipeRegistry.h:210`）、`files.Clear()`（`:215`）、失败记录摘除；**异步在途结果回写未收束** | 异步材质车道、帧提交 | `TestMaterialRecipeHandleLifecycle`、`TestMaterialRecipeFile`、`TestMaterialRecipeInheritance`、`TestMaterialAsyncCompiler`、`TestMaterialAsyncLoadLane` | `Clear` 与在途解析次序未验证；承接 rh4-recipe-owner、rh4-recipe-consumers |
| ModelTemplate / 部件行 | `GlobalSSBOBufferRegistry` + `ModelTemplateManager` | `GPUModelRefComponent.legacy_template_id`、`RenderItem`、材质绑定表 | 唯一退休入口 `RetireModelTemplate`（`inc\hgl\graph\asset\ModelTemplateManager.h:86`，owner 必填）→ `RetireModelTemplateDeferred`（`src\SceneGraph\asset\ModelTemplateManager.cpp:264`，退休即失效身份）；失败回滚 `ReleaseID`（`:75,:177,:188,:219`）；`model_template_slots.Release`（`inc\hgl\graph\module\GlobalSSBOBufferRegistry.h:244`）；每帧有界泵 `ModelTemplateMaterialTable::CollectRetiredTemplates`（`src\ecs\support\material\ModelTemplateMaterialTable.cpp:250`，调用点 `src\ecs\systems\render\collect\RenderCollectSystem.cpp:355`）；关闭期 `CollectRetiredRowPools`（`src\SceneGraph\module\GlobalSSBOBufferRegistry.cpp:727` 门禁） | 行池退休 + 帧提交 | `TestModelTemplateHandleLifecycle`、`TestTemplateBindingIdentity`、`TestRetirementCredentialClock`、`TestGlobalSSBORowRange`、`TestDeferredRetirementGPU`、`TestHotUnloadStressGPU` | 裸行号回退仍在；`+3` 提交序号宽限已按 `GetGraphicsSubmitSerial` 接线，回收只认 `GetProvenCompletedSerial` 水位线（rh7-template-retire）；原 `UnregisterModelTemplate` 永久 pin 通道无调用者，已删除；承接 rh5-template-owner、rh5-template-links |
| ShaderProgram | `ShaderProgramManager` | 管线缓存、`ShaderProgramPipelineKey`、`MaterialVariantTable` | 身份表 `shader_program_slots`（`inc\hgl\graph\module\ShaderProgramManager.h:66-68`）+ `shader_program_retirement_`（`:72`）+ `shader_program_retire_ring_`（`:73`）；入表 `RegisterShaderProgram`（`:137`）、命中借还 `AcquireCachedShaderProgram`（`:94-115`）、归还型 `Release(ShaderProgram*)`（`:188-211`）、带凭据退役 `RetireShaderProgram`（`src\SceneGraph\module\ShaderProgramManager.cpp:674-727`）、有界泵 `:729-732`、挂起计数 `:734-737`、停机排空 `:739-746`；停机 `Release()`（`.cpp:255-290`）先 `DiscardAll` 再 `TryCloseAndTakeAlive`，被占即 fail-closed 报警不删 | 创建期链接 + 帧提交（环 `cpu_only=false`，退役需提交凭据；**每帧泵未接线**） | `TestMaterialVariantTable`、`TestPipelineHandleLifecycle`、`TestShaderProgramOwnership`（SP-6 源码契约 34 项 + SP-8 行为回归 25 项） | 以裸地址作缓存键**已由 rh7-program-retire 闭合**（`AutoIdObjectManager`/`ShaderProgramID` 整体移除，身份改 `GenerationalSlotMap`，见 §79）；对外仍返裸指针（`RenderItem::GetShaderProgram()`），`VKShaderProgram.h:8,:76` 的 STL `unordered_set` 违规未触碰；生产退役点待后续渲染生命周期节点；承接 rh4-shader-program、rh7-compute-retire、rh7-graphics-retire |
| RenderPass | `RenderPassManager` | `VKRenderPass` 缓存、`MaterialBatch.depth_prepass_pipeline`、`frame_render_pass` | `Release()`（`inc\hgl\graph\module\RenderPassManager.h:17,:35`） | 帧提交 | `TestPipelineHandleLifecycle` | 解析依赖存活 pass；承接 rh4-render-pass、rh7-pass-retire |
| Graphics/Compute Pipeline | 管线缓存（随 pass/program 存续） | `MaterialRuntimePipelineTable`、批次键 | 随 `RenderPassManager::Release`/`ShaderProgramManager::Destroy` 级联；**无独立身份与独立销毁入口** | 帧提交 | `TestPipelineHandleLifecycle` | 主/深度/阴影/计算四条创建路径未统一；承接 rh4-graphics-pipeline、rh4-compute-pipeline、rh7-graphics-retire |
| Buffer | `BufferManager` | `MaterialBatch` 的 ICB/参数/L2W 缓冲、`GPUCullSystem` DeviceBuffer、`TransformSystem.transform_buffer` | `Release(BufferOwner*)`（`inc\hgl\graph\module\BufferManager.h:39`）、`ClearAllBuffers()`（`:72`）、`Release()`（`:76`）；行池 `ReleaseRowRange`（`GlobalSSBOBufferRegistry.h:407`）、`GlobalSSBORowRangeLease`（`:623-671`，析构/幂等 `Release`） | 上传队列、间接绘制、帧提交、读回 | `TestGlobalSSBORowRange`、`TestBufferSnapshotQueue` | 无跨帧版本；BDA/映射指针逃逸；**试点资源**，承接 rhp-buffer-*、rh4-buffer-refs、rh7-buffer-retire |
| Sampler | `SamplerManager` | bindless 预设集合 | `Release(Sampler*)`（`SamplerManager.h:24`）、`Release()`（`:26`）、`rm_samplers.Clear()`（`:29`） | bindless descriptor | `TestBindlessSlotAllocator` | 重建期间在飞描述符未保活；承接 rh4-sampler-refs、rh7-sampler-retire |
| RenderTarget / 附件 | `RenderTargetManager` | `WorldRenderEnvironment.render_target`、FBO 缓存、捕获请求 | `Destroy(IRenderTarget*)`（`RenderTargetManager.h:151`）、`Release()`（`:160`）、析构兜底（`:93`，注释承认「防止无人调用 Release」） | swapchain present、离屏、读回 | `TestCaptureGroup`、`TestDebugViewLifecycle`、`TestCSMIncrementalPass` | resize/关闭与在飞读回未对账；承接 rh4-target-owner、rh4-target-consumers、rh7-target-retire |
| Font | 进程级 `FontStorage` 缓存（`FontDataSourceManage.cpp:7`）+ `FontSource`（`FontSource.h:160-186`） | `TextComponent.font_source`、`TextRenderPipeline`、`TextLayoutEngine`（`:29`） | `~FontSource`（`FontSource.h:161`）、`Remove`（`:186`）、引用计数 `RefAcquire/RefRelease`（`:90-91`，键为 `void*`，`ref_object` `:73`）；**未找到缓存中 `FontDataSource` 的销毁点** | 文本构建、图集上传 | `TestMonoBitmapFontSource`、`TestTextRectLayout` | 无句柄、无 owner 关闭；销毁点缺失属未核实风险；承接 rh4-font-owner、rh4-text-font、rh7-font-retire |
| MaterialRuntime / 授权行 | `MaterialRuntimeTable` / `GlobalSSBOBufferRegistry` 行池 | 材质数据块、变体行 | `Release(id)`（`src\ecs\support\material\MaterialRuntimeTable.cpp:170`，refcount 归零 → `RecycleRow`，`:185`）；`DestroySlot(owner)`（`:318`，释放 slot 行 + 摘除每 pass 管线缓存）；`Clear()`（`:337`，逐活行 `RetireRowTextureConfiguration`（`:341`）后清空，`:351` 兜底收割到期行）；`DetachOwned` 的 CoW 分裂对源行 `Release`（`:235`）；`RecycleRow`（`:92`）内退休纹理配置行（`:96`）并保留世代；`CollectRetiredTextureConfigurations`（`:66-90`）按 `GetProvenCompletedSerial()` 水位线收割，由 `RenderCollectSystem.cpp:356-359` 每帧驱动。行池侧 `ReleaseID`/`ReleaseRowRange` | 帧提交、SSBO 行 | `TestMaterialRuntimeTable`、`TestMaterialDataReferenceSet` | refcount 归零 ≠ GPU 可复用；行身份仍是裸 `uint32` + 世代，无域/设备隔离；`Get` 不校验世代（复用后陈旧 ID 静默换主，现状契约，Test 8 钉死）；bindless 句柄归属已唯一化（`BindlessHandleOwnership`，见 r4-correction §67）；到期行收割已落每帧有界泵（rh7-material-runtime-retire 已完成，r4-correction §76），证据通道（`RetireByEvidence`/`Note…Referenced`）刻意未接线，裸行号 + 世代的透传 ABA 与按提交记账移交 rh7-unpin-gate；全局 SSBO 内容行池（材质数据块行等）已落每帧有界退休泵，只认 `GetProvenCompletedSerial()` 水位（rh7-material-data-retire 已完成，r4-correction §77）；`InstanceCustomDataPool` 已补定点所有权台账与带提交凭据的有界退休，被拒退休退回租约并必然摘账（rh7-custom-retire 已完成，r4-correction §78） |

### 11.1 释放入口分类汇总

| 类别 | 实例 | 风险 |
| :--- | :--- | :--- |
| 整表清空 | `GeometryAssetRegistry::Clear`、`PrimitiveAssetRegistry::Clear`、`TextureAssetTable::ReleaseAll`、`MaterialRecipeRegistry::Clear` | 无逐资源 Blocked，只能整体拒绝或整体销毁 |
| 单个释放 | `BufferManager::Release`、`SamplerManager::Release`、`ShaderProgramManager::Release/Destroy`、`RenderTargetManager::Destroy` | 调用方能否拿到返回值、失败是否无副作用不统一 |
| 延迟退休 | 几何 retiring 队列、`ResourceRetirementRing`、`DeferredRetirementQueue` | 与借用组合存在所有权冲突（见 `doc\resource-handle-reaudit.md`） |
| 析构兜底 | `GeometryAssetRegistry`、`PrimitiveAssetRegistry`、`RenderTargetManager` | 析构无法返回 Blocked；顺序靠调用方 |
| 引用计数 | `FontDataSource::RefAcquire/RefRelease`、材质行 refcount | 键为裸 `void*`，无代际，无法识别同址复用 |
| 替换/回滚 | **已逐类枚举**：Geometry `assets.DeleteSwap`（`src\SceneGraph\asset\GeometryAssetRegistry.cpp:309`）；Primitive `entries` 失败回滚；Texture 仅「登记前 `delete asset`」回滚（`TextureAssetTable.cpp:116,166,221,263`），**无逐资产替换入口**；MaterialRecipe 失败记录摘除；MaterialRuntime `DetachOwned` CoW 释放源行（`:235`）、refcount 归零 `RecycleRow`（`:92`）；RenderTarget `Destroy` 失败路径；Font `RefRelease` 归零 | 只有几何/图元有登记后的显式回滚；纹理缺逐资产替换/退役入口，属迁移缺口（rh4-texture-owner）；材质行 CoW 有释放且 bindless 句柄归属唯一化封堵占位误退休（rh5-material-runtime 已完成，r4-correction §67），到期行收割已改为每帧有界泵且只认 `GetProvenCompletedSerial()`（rh7-material-runtime-retire 已完成，r4-correction §76），但「占位先毁+槽已复用」残留 ABA、按提交记账的证据通道仍缺（移交 rh7-unpin-gate）；材质数据块内容行已改走每帧有界退休泵（rh7-material-data-retire 已完成，r4-correction §77） |

### 11.2 结论

- 12 类资源中，**没有一类**同时具备「唯一拥有、完整释放入口枚举、使用证据、真实
  回收验收」四项；只有 Buffer 被选为试点，原因正是它拥有方最少、可用 copy/readback
  判定。
- 释放入口已按实际代码逐类枚举完毕（含 `Clear/ReleaseAll/Release/Destroy/
  Unregister/Retire/RefRelease/析构/替换与失败回滚`）。**枚举完成不等于闭环完成**：
  Texture 没有逐资产替换/退役入口、MaterialRuntime 行仍是无域隔离的裸 `uint32`，
  这些都是迁移任务要消除的缺口，而不是「已确认安全」。
- 字体与材质运行行的销毁点属**未核实**，不是「已确认安全」；对应任务必须先补
  调查再迁移，不得以「没有找到删除点」当作无需处理。
- 本矩阵是 rh4/r5/r7 各项的覆盖基线；任何新增持有点必须回到本表补行，否则
  `rh4-reference-gate` 判未覆盖。
