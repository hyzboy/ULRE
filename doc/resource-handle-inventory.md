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
| `GPUModelRefComponent.h:69` | `custom_data_index` | **G 裸行号** | `InstanceCustomData` 池 | 同槽复用后串实体数据 |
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

## 4. 资产管理层（`inc/hgl/graph/asset`）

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
| `MaterialDataBlockObject.h:35` | `asset` | **L** | 数据块注册表 | 对象持资产裸指针 |
| `EnvironmentAssetObject.h:30` | `asset` | **L** | 环境注册表 | 同上 |
| `GeometryAssetObject.h:45` | `asset` | **L** | 几何注册表 | 同上 |
| `MaterialDataReferenceSetResolve.h:13` | `asset` | B | 解析期 | — |
| `MaterialAsyncLoadLane.h:94-103` / `MaterialAsyncCompile.h:194-206` | `pool` / `compiler` / `io_manager` / `dedup_recipes` / `dedup_blocks` / `owner` | I | 上下文 | 异步完成回调跨帧 |

---

## 5. 图模块层（`inc/hgl/graph/module`）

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
