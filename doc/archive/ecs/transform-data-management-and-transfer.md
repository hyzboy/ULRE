# ECS Transform 数据管理与传递技术分析

> **⚠ 2026-10-14 文卫生订正（B3）**：`TransformComponent` 随 T2-c 整删（变换 = 平铺行 + `TransformAccessor`）⇒ 文中 §3.1 标题与若干句按**历史口径**读；§6.1/§6.2 已于同批订正到现行机制（L2W 行号归变换侧算式 + GPU 剔除写 per-batch 表）。
> 现行权威：`doc/ecs-layer-architecture-and-frame-flow.md`（ECS 层主档；§2.1 对象模型 / §5 组件面）＋ `doc/visibility-authority-chain.md`（可见性）＋ `doc/backlog.md` §2（逐条落地记录）。

## 1. 分析范围与目标

本文面向当前 ULRE ECS 实现，分析 Transform 数据从 CPU 侧生成、管理、更新，到 GPU 侧绑定与着色器读取的完整链路。

重点回答三个问题：

1. Transform 数据存在哪里、由谁管理。
2. 何时更新，如何区分静态与动态对象。
3. 如何把矩阵与索引传到渲染管线并在 shader 中使用。

---

## 2. 总体架构

当前体系采用了“组件接口 + SOA 存储 + 分组上传”的分层设计：

- 接口层：`TransformComponent`
  - 对外提供 OOP 风格 API（SetLocalPosition/Rotation/Scale 等）。
- 存储层：`TransformDataStorage`
  - 用 SOA 保存 position/rotation/scale/worldMatrix/mobility 等连续数组。
- 分组层：`ECSContext`
  - 分开维护 static 与 movable 的 Transform 列表。
- 更新层：`TransformSystem`
  - Tick 阶段更新矩阵，Render 前提交上传。
- 传输层：`TransformAssignmentBuffer`
  - 维护 LocalToWorld UBO/SSBO + ring 区段，支持脏区间写入。
- 取数层：`PrimitiveBatchPipeline` / `LineRenderPipeline`
  - 绑定 LocalToWorld 缓冲。**L2W 行号**由变换侧算式给出（渲染项**不再**携带副本 —— A5 2026-10-14 删）。

---

## 3. 数据归属与生命周期

## 3.1 TransformComponent 与共享存储

`TransformComponent` 在构造时会从 `TransformDataStorage` 申请一个 `HandleID`。

- 逻辑数据（position/rotation/scale/worldMatrix）放在共享 SOA 中。
- 组件只保留 `storageHandle` 与少量状态（如 `matrixDirty`、`mobility`、parent/child）。
- `SetLocalPosition/Rotation/Scale` 会写入 SOA，并走内部变更记账 `MarkLocalChanged`（版本 +1、累积掩码、并逐行 bump 子/孙的 WorldMatrix）。（2026-10-11 订正：原文写作 `MarkDirty` ——那个"只标脏不 bump 版本"的口子已在 ECS §3-① 删除。）

这种设计把高频批处理数据集中到连续内存，减少了 AOS 布局带来的缓存抖动。

## 3.2 ECSContext 的 static/movable 分离

`ECSContext` 维护两组弱引用列表：

- `static_transforms`
- `movable_transforms`

注册逻辑要点：

- 组件 attach 后由 Context 注册到对应列表。
- mobility 变更会触发迁移（static <-> movable）。
- 首次出现 Transform 组件时，Context 会自动确保 `TransformSystem` 存在并启用。

因此，更新系统不需要每帧遍历全量实体，而是直接遍历已分组的 Transform 集合。

---

## 4. 更新路径（CPU）

## 4.1 脏标记与版本门控

`TransformComponent::MarkDirty` 会：  **（2026-10-11 订正：`TransformComponent` 已随 T2-c 整删——变换 = 平铺行 + `TransformAccessor`；同一记账现由 `TransformAccessor::MarkLocalChanged` → `TransformDataStorage::TouchChange/SetDirty` 承担，本文下两行描述的语义仍然成立。）**

- 置 `matrixDirty=true`
- 写入 change mask（Position/Rotation/Scale/Parent/WorldMatrix/Mobility 等）
- 递增版本号（在系统侧用于去重判断）

`TransformSystem::ShouldUpdateTransform` 的判定是三段式：

1. 组件必须 dirty。
2. change mask 必须命中 update_mask。
3. 版本号必须与 `last_seen_version` 不同。

这避免了同一版本在同帧或跨阶段重复计算。

## 4.2 Tick 阶段：动态优先

`TransformSystem::Update` 主要处理 movable 列表：

- 默认 `updateMovable=true`。
- 仅遍历 `world->GetMovableTransforms()`。
- 命中条件时调用 `UpdateIfDirty()`，随后 `MarkTransformSeen()`。

静态对象不在每帧 Tick 全量更新，只有在提交阶段检测到需要更新时才递归处理。

## 4.3 静态对象的按需刷新

`SubmitTransformUpdates()` 内先做静态检查：

- 扫描 static 列表，若有命中 `ShouldUpdateTransform` 的对象，则触发 `UpdateStaticDirty()`。
- `UpdateStaticDirty()` 支持父子递归顺序，确保 parent 脏时 child 不会先算。

这使 static 对象具备“几乎不动就不算，动了就全链正确刷新”的行为。

---

## 5. 提交与上传路径（CPU -> GPU）

## 5.1 Handle 顺序与索引表重建

`SubmitTransformUpdates()` 会先保存上一帧 handle 序列，再 `RefreshHandleOrder()`：

- 生成 `static_handles` / `dynamic_handles`
- 生成 `static_index_map` / `dynamic_index_map`

若静态布局变化或静态数量变化，则置 `static_dirty=true`，触发静态全量重写。

## 5.2 Ring 帧段与容量管理

`TransformAssignmentBuffer` 使用 `RingBufferWrapper` 管理动态区，关键点：

- 逻辑槽位 0 是恒等矩阵（identity）。
- 静态对象从槽位 1 开始连续排布。
- 动态对象写入当前帧 ring segment，起始为 `dynamic_base`。

`EnsureCapacity(static_count, dynamic_count)` 会按

- `static_count + 1 + ring(dynamic_count)`

估算总需求并扩容 UBO/SSBO。

## 5.3 脏区间写入策略

提交阶段会构建 dirty index 列表并上传：

- static：
  - `static_dirty=true` 时全量索引；否则按变更筛选。
  - 通过 `WriteStaticDirtyIndices` 合并连续区间，减少 map/unmap 与 flush 次数。
- dynamic：
  - 当前实现 `dynamic_force_full = (dynamic_count > 0)`。
  - 即动态对象每帧会完整写入当前 ring 段，保证 in-flight 各帧数据隔离正确。

最后更新 `last_static_count` / `last_dynamic_count`，并清理 static_dirty 状态。

---

## 6. 渲染侧消费路径

## 6.1 L2W 行号归谁算（2026-10-14 订正）

算式仍在：static `1 + slot` / dynamic `GetDynamicBaseIndex() + slot`（`+1` 对应槽位 0 恒为单位矩阵），
但**写者归变换侧**（`TransformSystem.h:57,70-71` 与其写入路径）；接管路径（形态 B）由 **GPU 剔除**
把行号写进 per-batch `l2w_index` 表（`ShaderLibrary/ecs/entity_gpu_cull.glsl:253,390`，消费点见 `:146-147`）。

**已删**（A5，2026-10-14）：`PrimitiveBatchPipeline::AssignTransformIndices` 与渲染项上的行号字段
—— 那是同一算式在渲染项上的**第二份副本**：`WriteBatchIndexRows`（批 D 删）与它的读取点（CPU 绘制路径，
T4c4 删）消失后，该字段**只写不读**（实测：把赋值改成常量，示例帧摘要逐位不变 ⇒ 确认不是承重路径）。
该管线步骤本身也在同批删除：它只调 `EnsureTransformBuffer()` + `RefreshHandleOrder()`，而这两步的**唯一执行者**是
`TransformSystem::SubmitTransformUpdates()`（`src/ecs/render/vulkan/ContextRender.cpp:839`，由 Test 42 的 M8 针钉住"必须在
collect/派发之前"）—— 管线里那份是**重复调用**（实测注掉它，示例帧摘要逐位不变）。


## 6.2 L2W 行号如何进着色器（2026-10-14 订正）

**图元路径**没有"每 item 写 TransformID 顶点属性"这一步（随 CPU 绘制路径消失）：行号在 **GPU 剔除**里
按实体行 `entity.row[Transform]` 算出并写进 per-batch `l2w_index` 表（`entity_gpu_cull.glsl:253,390`），
发射体经 `ResolveTransformID(iid) → LocalToWorldIndexRef(pc.l2w_index).values[iid] → l2w.mats[行号]` 取矩阵。

**line 路径**另有自己的一份：`LineRenderPipeline::LineBuffer::AddSegment(..., transform_index)`
（`src/ecs/support/line/LineRenderPipeline.cpp:218,249-250`，写 `VK_FORMAT_R32_UINT` 顶点属性 `VF_V1U`），
其行号由该管线自己的 `dynamic_base / slot` 算式给出（`:533,580`）—— 与图元路径互不相干。

共同点：shader 只拿到一个 32 位 ID，用该 ID 索引 LocalToWorld 表（表地址见 6.3，经 `pc_root` 下发）；
16 位方案（`HGL_TRANSFORM_ID_U32` 宏与 `RenderAssignDef.h` 的 `#if/#else` 分支）已整体删除，无条件 32 位。
这与"ID 走 Instance Rate、真实数据走全局表"的既定口径一致。


## 6.3 LocalToWorld 表的 GPU 取数（BDA，无描述符绑定）

描述符路径已整体退场：**没有** LocalToWorld 的描述符集/binding，也没有 `RenderDescriptorBindingSystem`
（该类 2026-09-08 改名 `RenderSceneUBOSystem`，只剩场景 UBO 数据流与资源注册职责）与
`BindTransform(material)`（`src/ecs/support/line/LineRenderPipeline.cpp:846` 只留了“不再 BindTransform 到
描述符 set”的历史注记）。

当前链路：

1. `TransformAssignmentBuffer` 持有 L2W 矩阵表与 L2W 索引表（identity + static + dynamic ring）；
2. 渲染侧每 MaterialBatch（等同批次）在 draw 前调用 `graph::PushRootAddresses`（`inc/hgl/scene/RootAddressPush.h`），
   把表设备地址塞进 `RootAddresses` push constant（**现 80B**；文档历史上的 72B/56B 均已过期）：
   - `pc_root.addr_l2w` ← L2W 矩阵表（`Matrix4f` 数组，stride 64B）
   - `pc_root.addr_l2w_index` ← L2W 索引表（`uint32` 数组）
3. shader 侧声明 `layout(buffer_reference, scalar, buffer_reference_align=16) buffer LocalToWorldDataRef`
   （`ShaderLibrary/common/l2w_ssbo.glsl`），用 `LocalToWorldDataRef(pc_root.addr_l2w).mats[TransformID]` 取矩阵。

因此 draw 时 shader 直接从显存解引用当前帧的 L2W 表——不需要描述符更新，也不存在“材质描述符集持有数据源”这一步。

---

## 7. 以时钟示例验证链路

`example/Transform/ClockUse.cpp` 能完整体现该设计：

- 12 个刻度：`Mobility::Static`，初始化后不做每帧逻辑更新。
- 3 根指针：`Mobility::Movable`，每帧根据系统时间旋转（`SetLocalRotation` 内部完成版本 bump 与脏标记）。（原文档此处写作"并 `MarkDirty()`" —— 该 API 已于 2026-10-11 §3-1 选项① 删除，调用点同步移除。）
- Tick 中调用 `TransformSystem::Update(delta_time)`，只更新 movable。
- Render 前由系统统一 `SubmitTransformUpdates()` 上传到共享 LocalToWorld 缓冲。

结果是：

- static 的上传成本接近初始化一次。
- dynamic 每帧稳定写 ring 当前段，不与其他 in-flight 帧冲突。

---

## 8. 与 FacingTransform 的协同

`FacingTransformSystem` 在 `TickPostCamera` 阶段改写旋转（LookAt/Billboard 等）。

它本质上仍通过 `TransformComponent::SetLocalRotation` 进入同一条脏标记与提交链路，
不会破坏 TransformSystem 的统一上传路径。

这说明当前架构支持“多个系统写 Transform，单系统集中提交”的模型。

---

## 9. 当前方案的优势与代价

优势：

1. SOA + 分组列表，CPU 侧遍历与缓存命中率更友好。
2. static/movable 分离，避免静态对象无意义每帧更新。
3. 通过版本门控与 change mask，减少重复计算。
4. 动态 ring 段保障多帧并行下的数据一致性。
5. TransformID + BDA 表（地址经 `pc_root` 下发）适合大批量实例，无 per-draw 描述符。

代价与注意点：

1. 动态对象当前是“每帧全量写当前段”，在超大动态规模下带宽压力较高。
2. 索引依赖 handle 顺序映射，layout 变化会引起批量重写。
3. `TransformID` 已无条件收敛为 32 位（R32_UINT），16 位时代的溢出保护/规模上限不再适用。

---

## 10. 结论

当前 ECS Transform 通道已经形成闭环：

- 数据存储统一于 `TransformDataStorage`。
- 更新策略由 `TransformSystem` 集中控制（movable 高频、static 按需）。
- 上传由 `TransformAssignmentBuffer` 以“identity + static + dynamic ring”组织。
- 渲染侧通过 TransformID + `pc_root.addr_l2w`（buffer_reference）完成矩阵取数，无描述符绑定。

该体系兼顾了可维护性（组件接口清晰）与性能基础（SOA、分组、脏区间、ring），
是后续做更激进合批与实例化渲染的可靠底座。
