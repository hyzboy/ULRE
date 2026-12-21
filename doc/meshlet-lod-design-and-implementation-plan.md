# 层级 Cluster / Meshlet LOD 离线构建、渲染方案与实施计划

- **状态（2026-12-03）**：A/B 审查修复与已知退化接缝反例已落地；C1/C2、相机逐 group 选择、工作项生成与容量/帧槽口径、以及 §6.23 运行时阈值矩阵（W1–W7）已实机验收。C 的多 Part/材质/世界生产接线、D/E/F 尚未完成，实际渲染仍使用叶集合。完整放行状态见 §0.1、§0.10。
- **核心目标**：一个 Geometry 的不同区域在同一帧使用不同精度，近处细、远处粗。
- **构建原则**：Meshlet、分组、简化、层级、误差和加速结构全部由 GLTFConvert 离线生成。运行时只读资产、选择、剔除、压紧和绘制。
- **资产策略**：从 0 到 1，采用统一新格式，所有测试和生产资产重新离线转换；不设计历史格式读取、字段映射或版本回退。
- **方案定位**：层级 cluster 分组/DAG 的局部自适应 LOD；不再采用整个 Geometry 选唯一一级的方案，也不再按 Geometry+LOD 预分桶。

## 0. A/B 审查结论、修复方案与当前进度（2026-12-02）

本节保留审查与实施记录，供后续会话执行。**“代码已实现”与“整体验收完成”分别标记**：已有构建器、测试或 ABI 定义，不代表所有资产、局部 cut、混合边界及实际 GPU 渲染已经验收。

原审查基线：主仓 `3671a064c`、`e77c2255d`；GLTFConvert 子模块 `694d18d`。当前进度基线为主仓 `708c31016`、工具子模块 `bd6dd3a`。§0.3–§0.9 保留的是原问题与修复要求，完成记录见 §0.12。

### 0.1 当前进度与未通过的门禁

| 项目 | 已完成 | 尚需完成 |
|---|---|---|
| A 契约与参数 | **[x]** 构建器来源/许可、当前文件格式与 metadata ABI、CLI/GUI/core 入口，R5/R6/R7 修复 | **[ ]** 实际 GPU 接线中继续核对 ABI、资源身份及寿命 |
| B 离线构建/加载 | **[x]** R1 闭包裁剪和合法替代 oracle、R2 边界锁/边链检查、R3 全量描述符、R4 加载校验、R5 绕序；已知同位置退化三角形误报修复 | **[ ]** 更广泛真实资产的边链、混合 cut 与视觉验收；不能由样本通过推断任意输入都安全 |
| R7 资产 | **[x]** 使用中的 28 个 geometry 本机以 v3 仅叶格式重烘，三例叶路径图像自检通过 | **[ ]** 资产重建/获取可复现性、manifest 哈希和带粗层的最终资产，见 §0.12b 与 F |
| C1/C2 | **[x]** 六张只读共享表上传，候选/selected/visible ABI 与单测 | **[ ]** 生产消费链中的真实地址、生命周期和多世界验证 |
| C3 参考选择 | **[x]** CPU 统一阈值参考、GPU 私有缓冲探针；一个大模型五档统一阈值逐 ID 对拍；**相机逐 group 阈值 + 细化闭包 + 合法替代 oracle 对拍 + 共享池真实/非零基址 + 双 Geometry 批次 + 工作项生成核 + 逐实例 L2W + 生成链单次提交/容量上界/溢出作废/帧槽生命周期**（W1–W6，见 §0.12h、§0.12i 与契约 §4.2e–§4.2h）；**§6.23 运行时阈值矩阵 17 档 + terminal/`emax` 边界 + 远/近相机极值**（W7，见 §0.12j 与契约 §4.2i） | **[ ]** 多 Part/多材质/多世界与资源代际、满载容量与分段、非均匀缩放与剪切，然后进 D（C4 对拍已在 W7 收口） |
| D/E/F | **[ ]** 未完成 | 单-cluster 绘制、帧一致性、BVH、真实局部 LOD 图像与性能 |

默认 `--lod-boundary-check=error` 保留硬门禁；`warn` 可输出可能有裂缝的粗层，**不计入无裂缝验收**。完成标记不得仅依据断言数量、编译成功、球体覆盖冒烟或 `oracle=ok`。已知反例的修复不证明其它退化形态均已覆盖。

### 0.1a 阶段 C 生产接线基线（2026-12-03）

本次基线主仓 `4b9347354`；本机 GLTFConvert 子模块当前为 `7110aa8`，与主仓记录的子模块版本不同，子模块工作区亦有未跟踪内容。以下是接线事实与未通过的门禁，不代表生产选择或绘制已接入：

| 接口 | 当前事实 | 生产接线要求 |
|---|---|---|
| 候选 | `entity_gpu_cull.glsl::emit_bucket_instance` 在满足 `blk == 0`、Meshlet 模式等条件时，按 `inst_row`（Late 为 sector 相对行）写工作项；`values[0]` 是已写数量、`values[2]` 是容量，行号不保证按数量压紧 | 不能把前 `count` 行当完整候选；须处理稀疏行、桶及 Early/Late 两条流，证明候选完整与身份去重 |
| 实例变换 | `ModelExpansionArena` 为 Early、Late 和 Shadow 分别记录变换基行；Late 还有独立工作项流和实例 sector 偏移 | 以实际流的行号口径取 L2W，不能跨流复用同一基行；单独核对未展开实体的 `l2w_out` 引用 |
| 相机 | `CameraInfo` 有 `view`、`projection`、`znear` 等；探针参考参数已增加显式世界前向 | 生产接线须从同一世界、视图及帧的相机快照提供前向与投影 |
| 命令调度 | `WorldRenderRunner` 的单阶段及 two-phase 均由 `FramePassScheduler` 装配；后者在 Early/Late 剔除之间插入深度及 HZB 阶段 | 选择 dispatch 必须在 Dynamic Rendering 作用域外录制，依数据实际流向建立屏障；不假设 Early 候选覆盖 Late |
| 帧槽 | `ClusterCutProbe` 自建队列并等 fence；`ClusterWorkItemGen::StreamPrepare` 可覆写、扩容及释放槽内缓冲 | 生产调用方必须证明对应提交 fence 完成后才重用或释放；逻辑帧槽与目标提交槽不能未经核实直接等同 |
| 几何寿命 | `Geometry::~Geometry` 经 `ReleaseClusterTables` / `ReleaseRowRange` 和 `ReleaseID` 归还 Cluster 区间及 Geometry 行；此调用链未见与选择提交关联的延迟回收 | 接入前证明或补齐资源代际与在途提交完成后的回收，不能仅在选中行增加 generation 字段 |
| 范围 | W1–W7 是受控探针与回读对拍；当前 `meshlet.task` 绘制依赖叶 Meshlet 连续区间 | C 阶段仅建立受控生产选择链，默认关闭且不改变现有绘制；D 阶段再切换非连续 selected/visible 消费 |

阶段 C 的错误策略：生成、选择、分段或校验失败时整批标记无效并明确报告，不发布部分 selected，不自动重试或回退。`TestClusterUploadRows`、`TestClusterSelectionAbi`、`TestClusterReferenceCut` 的本机 Release 基线通过；这不替代生产帧接线验收。大模型探针默认资源仍依赖 `res` 内未跟踪资产，最终放行应补可复现资产。

**本轮 C0/C1 参数与契约基线已完成。** 选择三核已将原 128B push 字段迁至 BufferGen 生成的只读 `ClusterCutParams`，push 只传 8B 缓冲地址。`ClusterCutProbe` 使用批次私有参数缓冲并在 fence 完成后释放；原有 40 帧探针、三个 Cluster CPU 回归和 BufferGen 检查通过。生产世界/视图/帧槽所有权、空批、GPU 批次状态与 finalize 尚未实现，分别由本轮 C4–C6 落实，不属于此参数基线的验收范围。

**本轮 C2 相机判据已完成。** CPU、GPU 与离线 oracle 使用显式相机前向和视空间深度；新增偏轴、近平面相切及两侧、斜向旋转、阈值相等、投影尺度与非法方向测试，GPU 边界用例不通过余量筛选。生产相机快照仍待 C5。

**本轮 C3 仿射判据已完成（参考与探针口径）。** 使用带舍入余量的 Frobenius 范数，支持非均匀缩放、剪切和反射；拒绝非有限、非仿射和退化/病态矩阵。CPU 覆盖矩阵采样及极值，GPU 合成用例覆盖非均匀缩放、剪切、反射及大尺度；旧绘制路径未改动。

**C4-A 已通过；C4-B/C 生产接线仍未放行。** `SwapchainRenderTarget::NextFrame` 等待当前提交槽的 fence，而 `Submit` 在 present 后推进 `current_slot`，因此提交后再调用 `GetQueue()` 会得到下一槽而不是刚提交的队列。C4-A 已用不可变 token 取代这条重采样路径；C4-B 的生产录制/WorldRenderRunner 接线与 C4-C 的 Geometry 退休事务仍未完成，验证通过前不接生产选择。

**C4-A 已完成（不可变提交凭据）。** 新增 `GpuSubmissionToken`（queue instance / device generation / submit serial / fence index / submitted），由 `DeviceQueue::Submit()` 在 `vkQueueSubmit2` 成功瞬间写入；失败/参数非法/device lost 不产生有效 token。`IsSubmissionComplete(token)` / `WaitSubmissionComplete(token,timeout)` 对四元身份逐项校验；`IRenderTarget` 保存最近一次真实 queue-submit token，present 失败/交换链重建/`current_slot` 前进不改写。`ClusterWorkItemGen::StreamSubmit/StreamTryRetire` 已改为只认 token，不再在提交后采样 `GetSubmitCount/GetLastSubmittedFenceIndex`。真机探针输出 `submission evidence: two-slot fence reuse + immutable token verified`，并覆盖错 queue/device/fence/serial 的拒绝。仍需在 C4-B 中把该 token 接到生产 `RenderCmdBuffer`。

**C4 探针帧槽进展（未放行生产）。** `ClusterWorkItemGen` 对专用、单次提交的命令缓冲跟踪 Prepare、录制、提交和完成状态：录制或在途时拒绝复用和释放；取消会重置未提交的命令缓冲，退役须核对原队列身份及真实提交 fence，并重置已完成的命令缓冲。`StreamRun` 和独立 `Run` 等待超时时保留自有队列及缓冲，允许之后用有限等待恢复。`ClusterCutProbe` 同样保留超时提交的私有资源，提供 `HasPending` / `WaitPending`；生成链恢复时必须传入原生成器，并以提交队列身份验证槽。实机探针通过 timeline 信号量验证普通批次、生成链以及生成器的超时保护和恢复。此机制不支持生产 RT 的外部提交或跨队列消费者。

**C4-B/C 当前进展。** C4-B 已落地**契约层** `ClusterSelectionSlot`：状态机 `Idle→Prepared→Recording→Recorded→Submitted→Complete/Invalid`、`WorstCaseSelectedCapacity/WorstCaseNfWords`、派发/帧槽/参数一致性校验、`ApplyFinalize`（overflow / diag 非零 / 非 Ready 整批作废）。它不拥有 queue/cmd/context/registry/Geometry，也不会 submit/reset 外部命令缓冲。**仍缺**：三核录制封装、`WorldRenderRunner`/`FramePassScheduler` 接线、GPU 可见 finalize 消费与 C4-B 真机集成测试。C4-C 已在 `GraphicsContext::Shutdown` 加设备 quiesce（成功或 device lost 才回收 Geometry/全局池；其它失败保留共享资源并报错），`RefreshClusterGeometryBaseRow` 写失败现在使注册失败；**仍缺**池区间/基址行/ID 的延迟退休事务、候选 generation 与热卸载拒绝。

**仍未解决的关闭与共享资源门禁：** 探针等待失败后调用方必须保持 GraphicsContext、共享池和原生成器存活，直到显式恢复；`Shutdown` 拒绝关闭不等于能阻止外部上下文销毁，若对象在未恢复时析构，保留资源仍会泄漏。device lost 或重置失败也不能凭超时推断完成。

### 0.1b C4 拆分：提交凭据、生产选择槽与 Geometry 生命周期

**结论。** C4 反复不通过的根因不是单一 fence bug，而是把三种所有权不同的对象塞进了同一个状态机：
探针自建队列、生产 `RenderTarget` 的外部提交、设备级 Geometry 共享行。三者的所有者、提交点、完成证明和
销毁顺序都不同，继续在 `ClusterWorkItemGen`/`ClusterCutProbe` 内增加 timeout、reset 或 queue retention
只能提高探针完整度，不能证明生产帧闭环。

因此 C4 必须拆成三个可独立提交、独立验收的子阶段。依赖关系固定为：

```text
C4-A 提交凭据 ──┬──> C4-B 生产选择槽
                └──> C4-C Geometry 关闭/退休语义

C4-A + C4-B + C4-C 全部通过 ──> C5 生产候选/相机/L2W 快照 ──> D 绘制
```

#### C4 现有失败边界

1. **提交凭据的采样时点不稳定。** `SwapchainRenderTarget::Submit()` 在 queue submit 成功并 present 后推进
   `current_slot`；返回后再调用 `GetQueue()` 可能拿到下一槽，而不是本次提交槽。当前分别读取
   queue identity、`submit_count` 和 fence slot 不能形成“本次提交”的原子证据。
2. **生产命令缓冲不是选择器的对象。** 生产 `VkCommandBuffer` 归 `RenderTarget/RenderSystemCore`，可能同时
   包含多个 pass 和多个世界资源。`ClusterWorkItemGen` 不得提交、等待、reset 或删除生产 command buffer。
3. **逻辑帧号不是 GPU 完成域。** `HGL_FRAME_SLOT_TOTAL`、swapchain slot、offscreen RT slot、world frame
   serial 不是同一概念；单调逻辑帧号不能证明不同 queue 上的共享 Geometry 读取已经完成。
4. **Geometry 释放必须原子覆盖 ID、base row 和 range。** 当前 `Geometry::~Geometry()` 会归还
   Meshlet/Cluster range、geometry ID，并清 `ClusterGeometryBaseRow`。只延迟 range 回收而立即清 base row
   或释放 ID，旧 ID 仍可能在 GPU 路径上被复用；selected 行增加 generation 不能保护已解出的 BDA/range。
5. **探针恢复不等于生产关闭恢复。** 探针可保留私有 queue/buffer 等有限重试；`Shutdown()` 返回 false
   不能阻止外部销毁 `GraphicsContext`。device lost、command reset 失败和 queue 销毁必须各有确定终态。

#### C4-A：不可变提交凭据

新增统一值类型 `GpuSubmissionToken`（最终命名可在实现时确认），必须至少包含：

```text
queue handle + queue instance identity
device generation
submit serial
fence index
submitted flag
```

规则固定为：

- token 在 `DeviceQueue::Submit()` 成功返回瞬间由该 queue 原子生成；提交失败、参数非法、device lost
  均不产生有效 token。
- `IRenderTarget` 保存本次 queue submit 的 token；`Present()` 失败或交换链重建不得改写已经成功的 queue token。
- token 必须跨 `current_slot` 前进保持稳定，禁止调用方再次 `GetQueue()` 后自行组合字段。
- 统一提供 `IsSubmissionComplete(token)` 与有限超时的 `WaitSubmissionComplete(token, timeout)`。
- queue instance、device generation、serial 与 fence index 的任一不匹配均返回 invalid/false，不猜测完成。
- device lost 后 token 不能被当作普通 timeout；由关闭路径按终态策略处理。

**C4-A 纯状态测试**：单 fence；双 fence；环槽轮转前/后；错 queue instance；错 device generation；错
fence；serial 为 0、未来值、过期值；submit 失败；present 失败但 queue submit 成功；swapchain 推进槽后读取
旧 token；device lost 拒绝新提交。

**C4-A 真机测试**：有限帧两槽 Vulkan 探针，提交后故意推进目标槽，再通过 token 等待已提交槽；不能依赖
`WaitIdle()` 取得 PASS，也不能只跑自建 probe queue。

#### C4-B：生产选择流只录制、不提交

生产选择流只拥有候选/发射表、计数、NF、selected、selection header、diagnostics、`ClusterCutParams`
等本次选择缓冲。它**不得**拥有生产 `DeviceQueue`、`VkCommandBuffer`、`GraphicsContext`、global registry
或 Geometry range/ID。

生产 API 固定按以下阶段拆开：

```text
Prepare(world, view, slot, candidate snapshot)
    -> Record(existing RenderCmdBuffer)
    -> RenderTarget submits the whole frame
    -> BindSubmission(GpuSubmissionToken)
    -> TryRetire / next Prepare
```

状态机固定为：

```text
Idle -> Prepared -> Recording -> Submitted -> Complete
               \-> Cancelled -> Idle
Submitted / Complete 之前不得覆盖、扩容、释放本槽可写缓冲
```

约束：

- `Prepare` 必须确认前一 token 已 Complete；`Submitted` 未完成时拒绝 Prepare、扩容与释放。
- `Record` 只向既有 command buffer 发命令和 barrier；禁止 submit/reset 外部 command buffer。
- 录制失败只允许取消未提交批次；不自动重试，不提交半批。
- queue submit 失败时整批标记 Failed；已录制命令不视为有效，跨帧状态也不得发布。
- 空候选是合法空结果。
- overflow、candidate rejected、非法地址、capacity mismatch、diag 非零均使整批 Invalid。
- CPU 回读仅用于诊断，不可冒充 GPU finalize；消费者必须检查有效状态。
- 现有 `StreamSubmit`/`owned_queue`/生产路径 command reset 若不能严格只留在 probe，则必须从生产 API 删除。

首版 C4-B 只接单世界、主视图、单条主提交，默认关闭：

1. 同一帧快照取得候选、CameraInfo 和 L2W，不跨 Early/Late 流复用基行。
2. 候选不是连续前 `count` 行时，必须先压紧或按真实 sparse map 解析，不能截断。
3. 在 Dynamic Rendering 外录制 `gen -> NF -> closure -> cut` 及明确 buffer barrier。
4. 由原 RenderTarget 提交整个 command buffer。
5. 提交成功后绑定 C4-A token；下一次复用槽前必须证明 Complete。

C4-B 验收前不得接 Early/Late 双流、Shadow、BVH、多世界或 D 的 selected 绘制。

#### C4-C：Geometry 生命周期与关闭顺序

当前 `GeometryAssetRegistry` 是设备级资源且只提供整表 `Clear()`，没有运行时单 Geometry 卸载。为避免发明
尚未存在的热卸载系统，C4 首版采用保守语义：

- 生产选择开启期间禁止运行时销毁、替换或热重载已发布 Geometry。
- Geometry 的 pool ranges、base row、geometry ID 与 `GraphicsContext` 生命周期对齐。
- `GraphicsContext::Shutdown()` 在 `geometry_asset_registry_.Clear()` 前完成设备 quiesce。
- `WaitIdleResult() == VK_SUCCESS` 才允许释放 global SSBO pools。
- `VK_ERROR_DEVICE_LOST` 表示设备不再会执行命令，允许进入一次性终态清理。
- 其他 WaitIdle 失败不得继续释放共享 registry，必须明确报告。

若后续增加单资产卸载，必须以一个退休事务处理，不得分步立即执行：

```text
停止新候选引用
    -> 收集所有可能引用该 Geometry 的 queue tokens
    -> 所有 token Complete
    -> 清空 ClusterGeometryBaseRow 并提交
    -> 释放 Cluster / Meshlet ranges
    -> 最后释放 geometry ID
```

任一步失败必须保留旧区间，不复用任何 ID/range。generation 仅用于阻止新 candidate 错配；它不能替代 token
完成证明，也不能保护旧 BDA 已在 GPU 命令中被解出。

#### C4 测试矩阵与通过条件

| 范围 | 必测项 |
|---|---|
| token | 单槽/双槽、环轮转、错 queue/device/fence/serial、提交失败、present 失败、槽前进、device lost |
| 选择槽 | 空候选、满载、溢出、重复 Prepare、录制失败、提交失败、完成前复用、diag 非零、整批作废 |
| 所有权 | 选择器不创建/删除 queue、不 reset 生产 cmd、RenderTarget 保持提交所有权 |
| 生产接线 | 单世界主视图、默认关闭与开启、真实 command buffer、提交后 GPU cut 与 CPU reference 逐 ID 一致 |
| 关闭 | 正常 shutdown、在途提交 shutdown、device lost shutdown、WaitIdle 失败、pool 未就绪 |
| Geometry | base row 不提前清空；正常 quiesce 后统一回收；热卸载未实现时拒绝运行时替换 |
| 回归 | W1–W7、三个 Cluster CPU 测试、BufferGen、shader gate、现有叶路径有限帧图像摘要 |

所有 GPU 探针必须设置有限帧数和有限 timeout。超时后必须检查 queue/device 状态并显式恢复或终止，
禁止无界启动、无界等待或用 `WaitIdle()` 掩盖 token 设计错误。

**C4 放行条件。**

- C4-A 未通过时，不开始生产选择器接线。
- 仍需 `GetQueue()` 重采样本次提交时，C4-A 不得标绿。
- 选择器仍 submit/reset 生产 command buffer 时，C4-B 不得标绿。
- Geometry 尚无 quiesce/关闭门禁时，C4-C 不得标绿。
- 只有 C4-A/C4-B/C4-C 全部通过，才允许从探针转入 C5；其中 probe private queue 单独通过不算生产放行。

### 0.2 修复范围、依据与执行顺序

| 任务 | 优先级 | 核心目标 | 前置依赖 |
|---|---|---|---|
| R1 | P1 | 完整替代集合裁剪与拓扑 oracle，消除缺面及漏报 | 无；首先完成替代关系定义 |
| R2 | P1 | 保护开放边界、跨 primitive 公共边及边链分段 | 无；可与 R1 独立实施 |
| R3 | P2 | 保存全量可绘制 cluster 描述符，叶发布与全量资产分离 | 无；冻结布局前须吸收 R1 的关系契约 |
| R4 | P2 | 严格区间划分、哨兵/flags/bounds 与源叶内容校验 | R3 的最终数据布局 |
| R5 | P2 | 三角形多重集比较保留绕序 | 无；结果供 R4 复用 |
| R6 | P2 | GUI 临时禁用不改变用户 LOD 配置 | 无 |
| R7 | P2 | 统一当前格式、重转换使用资产、删除 v1 回退 | R1/R2/R3/R4/R5 的资产正确性门禁 |

R1–R7 的对应修复代码已落地，提交与验证范围见 §0.12；此表和 §0.3–§0.9 是历史问题及修复要求，不表示所有总体验收已结束。继续执行的优先顺序见 §0.12b。**修订构建契约、参数语义及工作项定义属于实现的一部分，不另设一个长期双契约。**

以下代码行号均为审查基线定位，后续编辑以符号名为准。工具相对路径的根为 `src/Tools/GLTFConvert/`。

### 0.3 R1：完整替代集合裁剪与真正的拓扑 oracle

**问题与证据。** `lod/ClusterLodBuild.cpp:257` 的回调独立拒收新组，而一个细组的粗输出可能分散在多个新组。`FinalizeGroups` 只依据“尚有任一粗 cluster 引用此组”判定可替代，不能证明其输出完整。`lod/ClusterLodOracle.cpp:126` 又用包围球猜测 cluster 覆盖，零命中回退可能掩盖缺失。

已验证的窄范围反例：96×96 网格，`z=(x<48 ? 0.02 : 1)*sin(0.71*x)*cos(0.91*y)`，目标分组数 8、误差阈值 `0.00546071865`。原生 vendor 构建按当前回调条件裁剪后，出现生产组粗输出保留 2 个、丢弃 3 个；投影覆盖面积从 9216 降到 8330，采样有 878 个未覆盖点，oracle 仍报告零空洞。**该证据覆盖 vendor 构建与 oracle，尚未证明完整 `BuildClusterDag -> ExportGeometry -> Loader` 链也接受同一资产；修复前必须先补该端到端回归。**

**R1.1 定义关系，不把 DAG 改成猜测的父树。**

对每个 group g 明确维护：

```text
M(g) = g 的全部细表示成员 cluster
R(g) = 本次完整简化输出中 refined_group == g 的全部粗 cluster
```

`M(g)` 与 `R(g)` 是共同替代关系；R(g) 的成员可以归属于多个更粗 owner group。一个粗 cluster 不必是某个细 cluster 的唯一父节点。构建时保留**裁剪前**的完整输出注册表，记录生产组、所有输出 ID、输出所属组、是否成功简化与停止原因；不能在输出已经丢失后仅扫描剩余引用反推完整性。

**R1.2 先得到完整候选关系，再按闭包裁剪。**

1. 不使用回调的负返回值作为“只丢本组但继续正常构建”的过滤手段。回调返回值会被 vendor 写入后续 `refined`；仅合法注册 ID 才能参与后续关系。若调整 vendor 的停止接口，应使用显式状态，不复用文件中 `-1` 的叶哨兵。
2. 收集足够完整的候选组和输出批次，再根据误差/深度决定拒绝哪些**粗表示 owner group**。如需提前终止构建，应在完整输出批次边界停止，不能收下一半；仍须设置离线构建的深度/资源/耗时上界。
3. 对某生产组 g，若 R(g) 有任一成员将被删除，则撤销其全部粗输出；对依赖被删成员构建出的更粗组，撤销整个该组及其后续替代输出。
4. 被撤销组若同时含其它生产组的输出，再对这些生产组执行同样的完整输出撤销。通过显式关系表运行工作队列直至闭包稳定；不能只扫一遍或只检查引用数量非零。
5. 原始叶成员永远保留。失去全部合法粗替代的细组标记 terminal；只有完整保留 R(g) 时才允许 g 为非 terminal。保守闭包可能使邻接区域提前停滞，这是允许的质量优先结果，必须记录原因与影响范围。
6. 闭包稳定后再压紧 ID、重写 owner/refined/member/leaf 引用、重算最大深度和统计；检查无悬空 ID、无非叶负哨兵、无残留被撤销输出。`tri_lowest` 与 `tri_cut` 必须由最终合法表示计算。

该策略是首版正确性方案，不是承诺最优压缩。若后续希望保留更多粗层，应重新对保留区域构建合法的组及完整替代，而不是放宽完整性要求。

**R1.3 oracle 使用合法替代操作验证 cut。**

1. 删除“根据球心选择父 cluster”“无命中取任一候选最大覆盖”的成功回退。球体仅用于空间 bounds、误差投影及诊断，不证明表面替代。
2. 参考 oracle 从完整原始叶集合开始，以显式 M(g)/R(g) 执行替代：只有 M(g) 全部处于活动表示、R(g) 完整且替代决策允许时，才能原子地移除 M(g)、加入 R(g)。用稳定 cluster ID 集合检查重复移除、重复加入、非法缺失成员。
3. 统一阈值扫描结果须与合法替代 oracle 的最终集合相等。相机逐组判断也须比较**精确 ID 集合**，不以总三角形数相同代替覆盖等价。
4. 对当前 flat 选择公式，必须处理逐组空间阈值造成的链上反转：先计算原始 `needs_finer`，沿生产组到消费组向粗端传播细化要求，使任一生产组要求细化时相关消费组也不被替代；terminal 恒为 true。再生成 cut 并与替代 oracle 对拍。记录传播导致的额外细化，但不能仅作为 report-only 指标忽略。
5. 不接受“任意 DAG 上自顶向下遍历天然覆盖”的假设。若改用其它选择算法，先明确多对多替代与共享成员的处理，再证明与同一参考 cut 等价。
6. 完整性首先由构建前后输出注册表证明；几何近似质量和裂缝另以 R2 及表面用例验证。不能要求粗层三角形多重集与源完全相等，也不能把合法拓扑替代自动等同于无裂缝。

**验收。** 小型可手查 DAG 必须包含“一生产组输出分属两 owner”“两个生产组共同进入一个 owner”“部分输出超误差”“depth 裁剪”“局部停滞”。缺失任意必要输出时构建/校验明确失败或保守退回该区域合法细表示。上面的起伏网格必须跑通完整转换及加载链；对叶/粗/混合 cut 做表面覆盖采样与投影对照。对于浮点采样误差使用明确容差，但任何拓扑缺失不得被容差或诊断回退吞掉。

### 0.4 R2：开放边界、跨 primitive 接缝与边链保护

**问题。** `lod/ClusterLodBuild.cpp:703` 的源顶点锁为空；vendor 的跨组共享顶点保护和属性 seam 保护不能替代独立 primitive 的开放边界保护。已复现单组起伏网格简化后公共边删除 8 个顶点，细边与粗边插值出现约 0.00452 的偏差。

**首版采用保守的开放边锁定，不以压缩率换接缝。**

1. 在原始源三角形上构建边关联信息，识别开放边、非流形边以及 primitive/材质/属性断口。原始索引须先通过有限位置、范围和绕序校验。
2. 每个 primitive 的全部开放边端点都建立源顶点锁；即使尚不知道邻侧 primitive，也保持这条边的原始位置与分段。非流形和无法可靠判断的边保守锁定并报告，不自动焊接。
3. 跨 primitive 公共边优先按源拓扑/共享 accessor 与明确的源顶点身份关联。不同属性的重复顶点保留各自属性身份，但共享边链不得独立删点。不能仅按空间距离将相近薄片或不同物体焊在一起；无可靠身份时，分别锁定全部开放边即可作为首版安全策略。
4. 将源锁映射到 vendor 需要的 `vertex_lock`，并保持所有深度都使用同一原始共享顶点身份。核对启用的边界锁选项；`SimplifyLockBorder` 可作为附加保护，但不能只在第一层锁一次。
5. 同时保留组外边界、UV seam、硬法线、材质断口保护。禁止 sloppy 回退绕过这些锁；若 permissive 路径被保留，须证明其属性保护与源边锁同时生效，否则禁用。
6. 每次简化后抽取边界链，对拍端点、经过的源顶点序列、连接关系与分段，不能只比较最终点坐标。不得出现细边节点落在粗长边中间而未共享分段的 T-junction。
7. 锁边导致目标三角形数无法达到时，保留合法结果并输出受限原因；strict target 模式按既有目标契约失败，不解除锁。

> **已实现（R2 后续，2026-12-02）**：第 6 条落成 contract §6.24 的构建期对拍
> `lod::VerifyBoundaryChains`——每个非 terminal 组的粗表示必须完整保留其成员里出现过的全部被锁源边，
> 键按 position remap 的规范顶点对（离散身份，不是坐标近似；同位置属性接缝双顶点之间的退化边不参与）。
> 报告输出 `bopen=`（被锁源边数）与 `bchain=`（覆盖到的非 terminal 组数），任何缺失直接失败并报
> `[ClusterLOD 6.24] group #g`。实测：32×32 开放网格 `bopen=128 bchain=4`、闭合立方体两者皆 0、
> `Roof_Tower_RoundTiles` `bchain=1`、`Roof_RoundTiles_8x14` `bchain=2`（均为 0 缺失）。
> 第 7 条（锁导致目标三角数不足）沿用既有 `target=miss` + `note=target_over`，未解除锁。

**验收。** 两相邻 primitive 的不同材质/UV/硬边、平面与起伏公共边、单组开放网格、薄片/断开区域、非流形输入分别覆盖。至少枚举公共边两侧“细/粗、粗/细、不同粗深度”，边链必须一致；相近但不连接的薄片不能被误焊。CPU 阶段先完成边链和几何对拍，C/D 接入后补斜视角接缝放大图与深度图，不能提前标记 GPU 验收完成。

### 0.5 R3：完整 cluster 描述符与叶发布分离

**问题。** `GeometryLoader.cpp:940–990` 仅为叶 cluster 保存 descriptor；`ClusterGeometryData` 不保存粗 cluster 的 vertex/triangle offset、count 和 bounds 引用。即使 CPU metadata 仍在，原始粗描述符在函数返回时已经丢失，不能供 C 直接上传全量可绘制表。

1. 在 Geometry 自持的完整 cluster 数据中增加全量 `MeshletDescriptorRow`，其索引与 metadata/全量 bounds 对齐，并使用明确的 Geometry-local offset。由文件记录一次性转换，不用 metadata 猜测计数或重新切分几何。
2. 若文件允许独立 bounds_index，则加载时规范化成 descriptor/meta/bounds 平行索引；否则文件契约直接要求 bounds_index 等于 cluster ID，并严格验证。不能一条路径使用 `fbounds[i]`、另一条路径使用 `fbounds[c.bounds_index]` 而未约定差异。
3. 完整资产数据与当前渲染发布集合分开：阶段 B 仍可只发布叶 descriptor，但 leaf ID 到完整 descriptor 的映射必须显式保留，不能把 leaf 发布行号当成稳定 cluster ID。
4. 全量 descriptor、顶点映射、三角形、bounds、group/member/leaf 表均有明确生命周期。B 阶段已有全量顶点/三角形上传，不能误称其 CPU 副本仍存在；C 必须明确复用既有 GPU 区间还是重上传，不同时形成不一致的两份几何池。
5. 本修复的最简单选择是保留完成 C 所需的 Geometry-local 全量描述符与必要 CPU 数据，直到其全量 GPU 发布成功；释放 CPU 数组必须发生在对应数据已上传且不再供 CPU oracle/重试使用之后。上传失败保留可重试状态。
6. 更新 `IsValid/Clear/SetMeshletData/GetClusterData` 的完整性检查与所有权注释；所有数组数量、descriptor 范围和稳定 ID 可对拍。多实例只引用同一个 Geometry，不复制全量表。
7. 同步修订工作项职责：已有 48B `ClusterWorkItem` 的范围/计数字段可承担候选 PartInstance 输入，但不是最终“一个 cluster 一行”的压紧输出。最终 Selected/Visible 项须有实例引用和明确 descriptor/cluster ID；先冻结各自 ABI，再由 C/D 消费。

**验收。** 使用有多个粗层且 leaf ID 不连续的资产：Loader 返回后可访问每个粗 cluster 的真实 offset/count；叶发布/上传后全量身份映射仍可恢复；加载、上传失败重试和销毁无悬空引用；同 Geometry 多实例不增加共享表数量。本项不要求 B 提前实现 GPU LOD 选择。

### 0.6 R4：严格文件校验与源叶内容对拍

**问题。** `GeometryLoader.cpp:750–754,875–878` 只验证数量和，不能证明区间不重不漏。实际调用抽取的 `ReadClusterData` 时，重叠 group 区间、重叠顶点/三角形区间、`refined=-2` 和未定义 header flag 均被接受。

1. 固化哪些表必须拼满、哪些只是范围提示。当前组成员、cluster vertex/triangle 池若要求完整划分，导出器、工具校验器和 Loader 必须同时验证；不能在契约里声明强制、实现却只比较求和。
2. 对要求完整划分的区间按起点排序，以 64 位 cursor 扫描：每段起点必须等于 cursor，再推进长度，最终 cursor 必须等于总量；同时拒绝重叠、空洞、零长和溢出。检查实际成员归属与 group 的连续区间一致。若决定取消 `cluster_first/limit` 提示，应从当前契约和未来消费者一起删除，不能让 D 读取未经验证的提示。
3. `refined` 只接受精确的 `-1` 或合法非负 ID，禁止任何负数都归为叶。所有 header/record/group flags 的未定义位及 reserved 字段必须为 0；terminal 与 `FLT_MAX` 成对检查，非 terminal 不允许 `FLT_MAX/Inf/NaN`。
4. 验证实际消费的 bounds：center/radius、cone apex/axis/cutoff 的有限性与约定范围，bounds_index 的映射，以及 Geometry 的保守整体 bounds。先验证输入有限性再派生 extent/容差，不能让溢出或无限容差使包含检查恒通过。
5. 将源索引读取/解码移到叶内容校验可用的位置，或者先独立读取已验证的原始索引，再进行 cluster 发布。以 R5 的有向三角形多重集规则，对拍叶集合与基础 `indices`；不能继续因读取顺序而将加载侧降级为计数相等。
6. 在所有计数、段长、地址和乘法上使用 64 位中间量；在转为 HGL 容器 `int` 长度前验证上界。先校验文件段尺寸和声明，再分配；所有拒绝包含文件、段、规则与记录 ID。
7. 完整 DAG 关系校验使用 R1 的契约，覆盖成员划分、深度、owner/refined、terminal、叶列表和可达性。Loader 结构校验不能代替离线完整输出与几何质量验证，两者都要保留。
8. 每种畸形文件都走真实 MiniPack/加载流程，验证拒绝发生在资源发布前；失败清空未发布对象并释放已分配资源，不留下部分有效 Geometry。

> **第 5 条已实现（R4 后续，2026-12-02）**：`GeometryLoader.cpp::VerifyLeafContent` 在 cluster 段读完后、
> 建 `GeometryData` **之前**独立读取 `indices` 段，把叶 cluster 三角形还原成 Geometry 顶点索引，
> 按 R5 的保留绕序规则与源索引做**多重集精确比较**（不再退化为计数相等），失败即 `[ClusterLOD 6.15]`；
> `check/verify_meshlets.py` 的叶子覆盖断言同步从 `sorted()` 改为循环旋转最小编码（此前与 R5 自相矛盾）。
> 三个示例（DamagedHelmet / FlightHelmet / Chessboard）在带该校验的新加载器上逐像素通过。

**验收。** 对合法文件逐一注入：区间重叠/空洞、叶同数但重复源三角形、非法哨兵、未知 flag、非零 reserved、非 terminal 最大误差、无效 bounds/索引、截断、偏移溢出。每例必须明确失败，原合法文件及禁 Meshlet 的当前格式 Direct 资产必须成功。现有抽取函数反例保留为快速定位工具，但不能代替真实加载器回归。

### 0.7 R5：保留绕序的三角形多重集

`lod/ClusterLodValidate.cpp:372` 对三个索引排序会把反向三角形误认为相同。改为在 `(a,b,c)`、`(b,c,a)`、`(c,a,b)` 三个**循环旋转**中选择字典序最小者作为 key，绝不加入反向排列。

源索引与叶解码结果使用同一规范化，比较 key 与出现次数；保留重复三角形的多重集语义。材质/primitive 身份若在同一次比较中混合，也必须进入 key 或分开比较；strip/fan 的归一化绕序沿用现有拓扑规则。退化三角形按工具现有显式处理政策统一，不能借此吞掉非退化反向面。

**验收。** 循环旋转通过、交换两个不同顶点失败；同三角形出现两次须匹配两次；同数量“删一面、复制另一面”失败；strip/fan 和非 indexed 输入仍正确。该规则同时供工具与 Loader 使用，遵循 HGL 集合/日志规范，不额外手写哈希。

### 0.8 R6：GUI 配置与临时交互状态分离

`gui/src/MainWindow.cpp:546` 将“转换中不可操作”误当成“LOD 配置不成立”，调用 `SetControlsEnabled(false)` 后取消勾选。

1. 将两类状态拆开：用户请求的持久配置，以及根据 busy/build_meshlets 推导的控件交互可用性。临时 busy 只调用 enable/disable，不写 checked/value。
2. 开始一批转换前一次性快照完整 ConvertOptions；本批所有任务使用该快照。完成、失败、取消只恢复可用性，不重置用户参数。
3. `--no-meshlet` 与 cluster LOD 冲突由同一核心校验明确报错。GUI 若提供主动关闭 Meshlet 的交互处理，应显式提示并由用户动作更新配置，不能在忙碌状态刷新中静默修正。
4. 保留 GUI 到 Worker 到核心的全部 LOD 字段；控件恢复后按当前用户配置重新推导可用性。使深度 0 与 CLI/API 一致：原计划定义为仅叶，不是自动无限深度。需要“自动”时使用单独明确模式，不复用 0。
5. 核对 reduction/error/目标的实际允许范围、默认值、帮助及报告；允许依据上游停止条件缩小 reduction 范围，但三端必须说明同一限制。当前“自动误差”偏离原计划的显式质量约束，必须在契约中写清近似误差与自动保留全部层的区别，不能默认为已验证质量预算。

**验收。** 连续两批转换、首批失败后重试、取消后重试均保持 LOD 勾选和数值；逐字段比较 GUI/CLI/API 的有效参数与结果。临时禁用/恢复不产生配置改变信号；冲突仍由核心明确拒绝。

### 0.9 R7：统一当前资产格式，不保留旧格式回退

`GeometryLoader.cpp:1021–1047` 接受 v1 并忽略旧 Meshlet 段，已使现有 Helmet 资产退回 Direct；`--no-meshlet` 的新导出又仍使用 v1。这同时违背统一新格式目标与“阶段 B 零渲染行为变化”的声明。**解决方向不是恢复旧 Meshlet 读取，而是统一新格式并迁移使用资产。**

1. 修订 `GeometryHeader` 的当前契约，明确基础几何与 cluster 数据的声明方式。所有新导出，包括 `--no-meshlet`、非三角形及无 cluster 的合法几何，都使用同一当前格式版本。
2. 声明有 cluster 数据时要求八段完整并通过 R4；声明无 cluster 时合法使用基础顶点/原始索引 Direct 路径，禁止运行时补建。未声明却出现 cluster 段、声明有但缺段均拒绝。不能对所有当前版本 Triangles 无条件要求非空 cluster 八段。
3. 完成 R1–R5 后，先在 staging 重转换实际使用的资产并验证，再切换资源引用。保留 DamagedHelmet 手工 ORM 重打包产物及对应材质语义，不能让迁移覆盖它们。
4. 没有源文件的旧资产明确标记为不可迁移/待补源，必要时从默认示例与测试依赖中移除或换成有源的当前资产；不得为这些例外恢复 v1/Direct 自动回退，也不得无提示跳过仍被使用的资源。
5. 资产引用切换后，Loader 只接受当前版本；旧版明确报错并提示重新转换，删除旧段识别、旧字段映射和 v1 回退。同步更新 build-contract 的历史格式例外、迁移记录、工具帮助与测试数据。
6. 重跑已有 Meshlet 示例，确认当前格式叶发布仍使用 Meshlet 通道、GeometryID/MeshletID 诊断和材质正确；禁 Meshlet 与无 mesh shader 的 Direct 使用当前资产原始索引，不借用旧资产路径。
7. 正确性修复可能改变叶重排、剔除 bounds 或输出顺序，因此不要承诺逐字节/屏幕摘要零变化。golden 只有在真实渲染结果已检查后才更新，不能只刷新差异使门禁变绿。

**验收。** 当前格式 Meshlet/leaf-only/无 Meshlet/其它支持拓扑分别成功；v1、未知版本、声明与段不一致分别失败。默认被使用资产全部已迁移或明确解除依赖；Helmet 未静默退回 Direct。运行时构建入口清理仍在 D，但此次 Loader 不得增加任何实时切分回退。

### 0.10 修复后的放行条件与记录要求

- **[x] A/B 已有基线放行以开展 C**：审查修复已落地，已有离线回归及叶渲染验证；这是按当前测试范围放行，不代表真实混合 LOD 图像和所有资产已验收。
- **[x] C1/C2 与统一阈值探针**：共享表和 ABI 已落地，私有缓冲探针五档阈值逐 ID 对拍；它不证明相机或生产共享池路径正确。
- **[ ] C 整体放行**：逐实例/视图/group 的相机参考 cut 与合法替代 oracle 精确对拍，真实共享池非零偏移、多实例、容量/溢出与生命周期验证通过。
- **[ ] D/E/F 放行**：仍按原阶段验证真实 GPU 混合精度、帧一致性、加速等价及图像/性能。B 的 CPU 通过不替代这些验证。

每项修复记录起止时间、涉及提交、输入/参数、命令、结果、反例是否闭合和剩余阻塞；耗时较长的实施按可验证阶段推进。GPU 示例始终预设有限帧数/超时/自退出，超时终止具体进程。下面原计划保持总体目标；出现旧“当前实现”描述时，以本节状态及修订后的构建契约为准，不能将审查前基线当作最新完成情况。

#### 0.10a 放行状态（2026-12-02 的阶段性记录）

以下保留当时的基线验收记录，不覆盖 §0.1、§0.12b 的当前未完成事项。

| 门禁 | 状态 | 证据 |
|---|---|---|
| **A 放行** | **满足** | R6 配置持久性（`2683b43f9`）、R7 单一当前版本 + 双向声明校验（`9872ec7d1`/子模块 `b9a6983`）、CLI/GUI/核心同一套 `ValidateClusterLodOptions` |
| **B 基线** | **可开展 C** | R1 闭包与替代 oracle、R2 开放边锁与边链对拍、R3 全量描述符、R4 加载校验、R5 绕序；随后发现并修复同位置退化三角形误报（见 §0.12b），真实混合 LOD 图像验收仍待 D/F |
| R7 图像验收 | **满足** | 三例判据帧统一到第 40 帧后 `HDHSELF`/`FHFSELF`/`CBSELF` 全部逐像素 PASS（§0.12a，`42ac21bdd`） |
| **C 入口** | **已进入** | C1/C2 和统一阈值私有探针已实现；相机选择及共享池接线尚待 §0.12b |
| **D/E/F** | **未开始** | 依原阶段验证 GPU 混合精度、帧一致性、加速等价与图像/性能 |

回归现状（本机 Debug / AMD RX 6700 XT）：
`GLTFConvertClusterLodCheck` 297 断言 0 失败；`verify_meshlets.py` 全绿
（`lod_build`、`lod_coverage`、`lod_trim`、`lod_depthcap`、`lod_replacement_closure`、
`lod_boundary_lock open=128 closed=0 bchain=4`）；三个示例自检全 PASS。
真实资产抽检（MedievalVillage 6 件，`--cluster-lod --lod-max-depth=auto --lod-error=auto`）全部转换成功，
`bchain` 覆盖 0/1/2 个非 terminal 组且 0 缺失。

### 0.11 决策记录（本会话复核，2026-12-02）

本节逐条复核 §0.3–§0.9 的证据后再决定是否采纳。**结论：R1–R7 全部接受**；当时的放行状态为"未通过"，
后续完成情况以 §0.10a 为准（A/B 已满足）。

复核方式为逐条对照代码，下列每行都给出复核时确认的事实（不看断言数量）：

| 项 | 复核确认的事实 | 决策 |
|---|---|---|
| R1 | `ClusterLodBuild.cpp:257` 回调按组独立返回 `kDiscardedGroup`；`FinalizeGroups:411` 仅以"是否仍有 cluster 引用该组"判定 terminal；`ClusterLodOracle.cpp:126` `CountCoverage` 用包围球心猜父、`hits==0` 时退化为"任一父"且只计入歧义 | **接受，P1**。实现顺序按 §R1.2：误差裁剪从 vendor 回调**后移到构建后闭包**，回调恒返回合法组 id，彻底不使用 `-2` 作为过滤返回值 |
| R2 | `ClusterLodBuild.cpp:703` `mesh.vertex_lock = nullptr`，仅有属性分量 protect mask，无开放边源锁 | **接受，P1**。首版按保守开放边锁定，不以压缩率换接缝 |
| R3 | `GeometryLoader.cpp:940-990` 只为 `cluster_leaf_ids` 生成 descriptor/bounds，粗 cluster 的 vertex/triangle offset 与 count 在函数返回时丢失 | **接受，P2**。这是 C 阶段上传全量表的硬前置 |
| R4 | `GeometryLoader.cpp:750-754` 只比较 `vertex_sum/triangle_sum` 总量；`refined_group < 0` 一律当叶，故 `-2` 被接受为叶 | **接受，P2**，依赖 R3 的最终布局 |
| R5 | `ClusterLodValidate.cpp:372` 对三索引 `std::sort`，反向三角形被判为相同 | **接受，P2，最先做**（最小且是 R4 比较规则的基础） |
| R6 | 触发点是 `MainWindow.cpp:543-551` `UpdateLodControlsEnabled()`：忙碌时 `available=false` 会把用户的 `m_chkClusterLod` **静默取消勾选**（非 `SetControlsEnabled` 直接写 checked） | **接受，P2**。修法同评审：持久配置与控件可用性分离 |
| R7 | `GeometryLoader.cpp:1021-1047` 忽略 v1 的 `meshlet*` 段且只告警 ⇒ 现状 `DamagedHelmet`/`FlightHelmet` 已失去 Meshlet 通道、退回 Direct | **接受，P2，最后做**。同时**撤回**此前"阶段 B 零渲染行为变化"的说法：该说法只对 v2 资产成立 |

**对本会话先前结论的更正（自行作废，不对外沿用）：**

1. "B 已完成、267 项断言全过"**不成立**。断言覆盖的是格式与结构，未覆盖 R1 的完整替代、R2 的边链、R4 的坏文件族；数量与编译通过都不是验收依据。
2. "v1 legacy 资产照常加载"表述错误。几何能加载，但 Meshlet 通道被丢弃，这本身就是渲染行为变化；R7 完成前该偏离必须在文档里显式承认，不能算作等价。

**参数与语义决策（R6 相关，三端一致）：**

- CLI 以本文 §5.1 为准：`--lod-max-depth`。现实现中的 `--lod-depth` **重命名**为 `--lod-max-depth`，不保留别名与兼容层；深度 0 = 仅叶。
- `--lod-error` 在启用粗层时**必须显式给出正有限值**；"自动保留全部层"改为独立显式模式 `--lod-error=auto`，并在契约中写明它不构成已验证的质量预算，不得作为默认。
- `--lod-reduction` 的允许范围由上游停止条件决定，但 CLI/GUI/核心必须校验同一范围并给出同一报错。

**修订后的执行顺序（依赖明确，不并行开工 R1 以外的 P1）：**

1. **R5**（绕序多重集）——最小，先落地，避免后续 R4 沿用错误比较规则。
2. **R1**（完整替代 + 闭包裁剪 + oracle 改 M(g)/R(g) 原子替代）——P1，必须先补 §0.3 起伏网格反例的**端到端**回归（Build → Export → Loader）。
3. **R2**（开放边锁 + 边链对拍）——P1，可与 R1 独立推进，但同样先补反例回归。
4. **R3**（全量可绘制描述符与叶发布分离）→ 冻结布局。
5. **R4**（严格区间/哨兵/bounds/源叶内容校验）——依赖 R3 布局。
6. **R6**（GUI 配置持久性）——独立，可随时插入。
7. **R7**（统一当前格式、重转换使用资产、删除 v1 回退）——依赖 R1–R5 的资产正确性门禁。

每项完成必须在本文 §0.1 与 §0.10 勾选对应行，并在 `doc/meshlet-lod-build-contract.md` 同步修订；不得以"已冻结"为由保留审查结论指出的错误。

### 0.12 剩余任务（已完成项只留指针）

已完成并提交（不再逐项跟踪，证据见提交信息与 `doc/meshlet-lod-build-contract.md`）：
R5 绕序多重集（`133a88785` / 子模块 `359a417`，275 断言 0 失败）、
R6 GUI 配置持久性与深度/误差三态（`2683b43f9` / 子模块 `057a139`）、
R1.1+R1.2 完整替代闭包（回调不再按组丢弃、构建期自证「粗输出要么全留要么全撤」、
深度上限改为 `depth >= limit`、撤销后压紧池与全部引用）、
R1.3 合法替代 oracle（删除球心猜父，活动集必须与选择规则逐 ID 相等，报告 `dup`/`mism`）、
R1.4 端到端覆盖回归（多对多替代用例 + 最粗 cut 球覆盖冒烟与敏感性校验，283 断言 0 失败）、
R2 开放边/非流形边源顶点锁（`locked=` 报告；32×32 开放网格锁 128 个顶点、闭合立方体锁 0）、
R3 全量可绘制描述符（`ClusterGeometryData::descriptors` 与 metas/bounds 同序、`bounds_index == cluster id`；
加载期自检「叶发布行必须映射回全量表的同一 cluster」，契约 §6.21a）、
R4 严格文件校验（`refined` 只接受 `-1`/合法 id、顶点与三角形池按覆盖位图逐元素拼满、
成员表与 group cluster 区间同样严格划分、全部 cluster bounds 先验有限；契约 §6.2/§6.8）、
R7 统一格式与资产迁移（`GeometryHeader.version` 恒为 3 + `flags` bit0 声明 cluster 段；
loader 只接受 v3 并双向校验声明/段；28 个 geometry 全部重烘并记录于契约 §9.4）、
R7 图像验收（三例判据帧统一到第 40 帧后 `HDHSELF`/`FHFSELF`/`CBSELF` 全部 PASS，见 §0.12a）、
R2 后续边界链对拍（契约 §6.24：`VerifyBoundaryChains` 按位置规范顶点对逐组对拍被锁源边，
报告 `bopen=`/`bchain=`；32×32 开放网格 `bopen=128 bchain=4`、闭合立方体两者皆 0、
`Roof_Tower_RoundTiles` `bchain=1`、`Roof_RoundTiles_8x14` `bchain=2`，均 0 缺失）、
R4 后续加载侧叶内容对拍（`GeometryLoader.cpp::VerifyLeafContent`：发布前独立读 `indices`，
按 R5 保留绕序做多重集精确比较，失败即 `[ClusterLOD 6.15]`；Python 校验器的叶子覆盖断言同步修正为
循环旋转最小编码；三例画面在新加载器上逐像素通过）、
6.13 膨胀判据修正（组球只补一份 `eps`；大模型报的 `超出 0.0312687` 就是「需要补 74.9233、
旧判据 74.9233 ≤ 74.892 + eps 而跳过」；`a655790`/`dcb42a12f`，299 断言）。

### 0.12b 接下来的工作（2026-12-02 第二次整理，按建议执行顺序）

**① 立即做：低风险加固（各 1 个提交，不改变现有产物）**

| 序 | 项 | 做什么 | 完成判据 |
|---|---|---|---|
| 1 | **已做边级对拍与可选加固** | §6.24 检查被保护源边，现有样本 `bmiss=0`；可选三角形级锁定覆盖已识别的第三角点折叠风险。未单独实现所有被锁顶点存活断言，不能据此声称所有失效路径已穷尽 | 见下「已完成」；真实资产持续使用严格检查 |
| 2 | ~~**退化三角形可见化**~~ **已完成** | `deg > 0` 时追加一行 `[ClusterLOD.warn] mesh#<i> degenerate_triangles=<n>（…建议在 DCC 侧清理）`（`gltf/convert/CreateGeometry.cpp`），前缀与报告行区分；`--drop-degenerate-triangles` **决定不做**：剔除会改三角形计数与既有 golden，且清理属资产侧责任（契约 §7 已记录该决定） | 实测 `Roof_Tower_RoundTiles` 的 mesh#0(`deg=9`)/mesh#2(`deg=11`) 各出一行，`deg=0` 的 mesh 不出 |

**① 已完成（2026-12-02）**

| 项 | 结果 |
|---|---|
| **边界链加固按需开关** | 新增 `--lod-boundary-lock=edges\|triangles`（默认 `edges`）+ GUI 选项。`triangles` 对含被锁边的三角形三个角点全锁，以保守应对第三角点折叠；仍须通过 §6.24 对拍，不能视为所有情况的数学证明。实测代价：160×160 网格 `tri_lowest 160→386`、`locked 136→256`、`levels 5→4`，`Roof_RoundTiles_8x14` mesh#1 `3152→4149`；故不默认开启。严格模式失败时可尝试加固并重新检查，不能将 `warn` 视为无裂缝验收 |
| **bmiss 基线实测** | 默认 `edges` 模式下 `grid`/`torus`/`seam_grid`/`Roof_RoundTiles_8x14`/`Roof_Tower_RoundTiles`/`Wall_Plaster_Door_Flat`/`Prop_Wagon` 全部 `bmiss=0`（此前误把 `bchain`(=覆盖到的组数) 读成失败数） |

### 0.12c 阶段 C1 完成记录（2026-12-02）

| 项 | 结果 |
|---|---|
| 六个 cluster 池 | `ClusterMetaPool` / `ClusterDescriptorPool` / `ClusterBoundsPool` / `ClusterGroupPool` / `ClusterMemberPool` / `ClusterLeafIdPool`，行号 = 稳定 cluster/group ID；地址进 `GlobalAddresses::addr_cluster_*`（设备级全局，已登记 `kAddressOwnershipTable`）；单槽步长 128 → 192（结构 168B） |
| 上传与自证 | `VKGeometry::UploadClusterTables`：纯变换 `BuildClusterUploadDescriptors`（`bounds_index != 行号` 与区间越界两条硬拒）→ 六表整段写 → **回读 `memcmp` 逐字段对拍** + 叶下标升序；任一失败即回滚六区间并返回 false，CPU 数组不回收 ⇒ 可重试 |
| 单测 | 新增 `TestClusterUploadRows`（9 断言：正例重映射、bounds_index 错位、顶点越界、三角形越界、空表） |
| 无回归证据 | 三例 GUI 自检判据帧摘要不变：`HDHSELF 0x93FE048E22AEAFB8`、`FHFSELF 0x64581532AE1A0E6B`、`CBSELF 0x0C85065FA52E007D`；FlightHelmet 六个 GeometryBlob 各打一条「Cluster 全量表已上传」 |
| 代码生成 | `buffer_gen.py` 之前就因 `ClusterMetaRow/ClusterGroupRow/ClusterMemberRow/ClusterWorkItem` 未登记而**整体报错**；本次一并登记（含 C2 的 `ClusterWorkItem` 行镜像），生成 4 个新 GLSL 行文件 |
| shader 门 | `S.global-addresses-field-ownership` 补登记（曾失败）；`DH.domain-backend-equivalence` 的 10 个 golden 只差 `spv_bytes`（结构增大 48B ⇒ 每个 shader +476B），已按 `.actual` 更新该行。**仍红（与本轮无关，属 cull-diagnostic 工作线）**：`W.world-addresses-field-ownership`（`addr_cull_diagnostic` 未登记）、`PM.compute-release-cache`（反射 push-constant 120 vs `CullPushConstants` 128） |

### 0.12d 阶段 C2 完成记录（2026-12-02）

| 项 | 结果 |
|---|---|
| 三张冻结表 | `ClusterSelectedRow` / `ClusterVisibleRow`（16B，四字段同构）+ `ClusterSelectionHeader`（32B：counts/overflow/stage）；`ClusterWorkItem` 48B 保持不变，把 `reserved` 换成 `descriptor_first`（Selected 行唯一合法映射 `descriptor_row = descriptor_first + cluster_index`） |
| 语义冻结 | 每行带实例引用（`instance_row`/`part_row`）+ **两个显式 ID**（`cluster_index` 稳定 ID、`descriptor_row` 绝对池行）；`flags` 只认 `HasLod`，未知位拒绝；追加满即置 `kClusterOverflow*` 且不部分写；`visible_count > selected_count` 亦视为写坏；`stage` 单调 Idle→CutDone→VisibleDone→Ready，溢出批次停在 `VisibleDone`、不得提交 |
| 纯函数与单测 | `inc/hgl/scene/geo/ClusterSelectionBuilder.h`（`BuildClusterWorkItem` / `CheckClusterItemMapping` / `AppendClusterSelected` / `AppendClusterVisible` / `FinalizeClusterSelectionHeader`）；`TestClusterSelectionAbi` 33 断言（布局 6 + WorkItem 六拒 + 映射三反例 + 追加/溢出/收敛） |
| 无回归 | 只新增类型与纯函数，未接入任何上传/绘制路径 ⇒ 三例 GUI 自检仍为 `0x93FE048E22AEAFB8` / `0x64581532AE1A0E6B` / `0x0C85065FA52E007D` |
| 代码生成 | `ClusterSelectedRow` / `ClusterVisibleRow` / `ClusterSelectionHeader` 登记进 `buffer_gen.toml`，生成三个 GLSL 镜像（C3 的 compute 直接用） |

### 0.12e 阶段 C3a 完成记录（2026-12-02）

| 项 | 结果 |
|---|---|
| 规则实现 | `ClusterReferenceCut`：`selected(x) ⇔ groups[owner].error > T ∧ (refined == none ∨ groups[refined].error <= T)`，与 contract §4 / §6.18 同一口径 |
| 全有或全无 | 两遍实现：先计数，容量不足**一行不写**并清零统计（初版写成「边写边判」，被单元测试抓出并修掉） |
| 确定性 | 输出按 **cluster ID 升序**；`descriptor_row = descriptor_first + cluster_index`（复用 C2 的映射断言） |
| 自证 | `VerifyClusterReferenceCut`：判据 + 升序无重复 + 映射正确；C3b 的 GPU 结果直接套用同一套判据 |
| 单测 | `TestClusterReferenceCut`：合成三级 DAG（5 / 10 / FLT_MAX）→ `T<5` 选叶 200 tri、`5≤T<10` 选中间层 60 tri、`T≥10` 选最粗层 20 tri；阈值梯度单调不增；容量 1 时失败且 `rows[0]` 未被改写；三条自证反例 |
| 后续 | **C3b 的统一阈值探针已完成**（§0.12g）；相机逐组选择与远/近对拍仍未完成 |

### 0.12f 全量测试基线（2026-12-02，`ctest --test-dir build -C Debug`）

本构建树只编译了部分测试目标，未编译的 192 项显示 `Not Run`（不是失败）。**实际可运行且失败 5 项，
全部与本轮改动无关**：

| 测试 | 失败原因 | 归因 |
|---|---|---|
| `TestTextureArraySpec` / `TestPbrGridDataBlock` | 读 `example/Material/PBRSpheres.cpp` —— 该示例已被改名（现为 `PBRMatrix.cpp`/`PBRAdvanced.cpp`） | 既有漂移 |
| `TestCSMIncrementalPass` | Test 27：`example/Culling/CullAcceptanceFixture.cpp` 仍提到组件类型名（A7c 要求 0 命中） | 既有漂移 |
| `TestGlobalSSBORowRange` | 源码文本契约（`ActiveRowPool.cpp` 的 `ReleaseRun(first, done)` / `created[i] != ...` 等 token）与实际实现漂移 | 既有漂移 |
| `GPUModelChessboardStress` | 要求 P2/P3/P4 快路径报表，而本树 `ULRE_ENABLE_PROFILING:BOOL=OFF` ⇒ `FrameProfiler::SampleCount()` 恒 0 ⇒ 报表不打印 | 构建配置 |

本轮新增/相关的目标全绿：`TestClusterUploadRows`、`TestClusterSelectionAbi`、`TestClusterReferenceCut`、
`ShaderResourceSchemaRegressionGate`（9 个子项）、`GLTFConvertClusterLodCheck`（299 断言）与
`verify_meshlets.py`（全部用例）。

### 0.12g C3b-2 完成记录（2026-12-02）

| 项 | 结果 |
|---|---|
| 载体 | 新建 `example/Geometry/ClusterCutProbe`（按用户指定），默认资产 = `res/model/nordic_forest_rock_small_xjijbgx_raw.ModelAsset`（25161 cluster / 748 group / 深度 12），`CUTPROBE_GEO` 可覆盖 |
| kernel | `ShaderLibrary/module/cluster/cluster_cut.comp`：`local_size_x=64`，push 56B（6×u64+2×u32），表布局全用 BufferGen 生成的 `*BufferRef` 镜像 |
| 探针 | `ClusterCutProbe`：探针私有 `CPUVisible`+BDA 缓冲、一次提交 + fence 等待 + map 回读；不进 `WorldAddresses`（与绘制解耦） |
| 实测 | 5 档阈值（0.5/2/8/32/128）全部 `equal=1`、`missing=extra=desc=0`；三角形数单调 999999 → 999999 → 944313 → 108647 → 54405；`[CUTPROBE] PASS` |
| 范围 | 五档是同一资产的统一标量阈值；CPU 与 GPU 对拍同一 flat 规则，探针自行上传私有 metadata/group 缓冲，未读 C1 全局池、未覆盖非零 group 基址，也未验证相机驱动的合法替代或画面 |
| 踩坑（已修，子提交 `2e3a6a555`） | 描述符行没有 `cluster_descriptor_row.glsl`（复用 `MeshletDescriptorRow`）；buffer_reference 类型名是 `<Name>BufferRef`；push block 必须用 GLSL `uint`；buffer_reference 变量不能加 `const` |
| 运行方式 | 直接跑 `ClusterCutProbe.exe`（`CUTPROBE_FRAMES` 控退出帧）；未注册 CTest（需真实设备 + 窗口，与 `GPUModelChessboardStress` 同约束） |

**② 收尾决策（一次性，改约 300 条 manifest 条目）**

| 序 | 项 | 待定 |
|---|---|---|
| 3 | **manifest 内容哈希写回** | `AssetManifestTool --check-only res` 现报「新增 1（vulkan_logo `.model`）+ 299 条内容变更」。需先定：`.geometry/.model/.Tex2D` 不在版本库时哈希是否仍要写、`built_at` 是否入库（避免每次重烘产生噪声 diff） |
| 4 | **loader 侧 6.13 一致性** | `ReadClusterData` 已按文件数据执行 §6.13 slack 校验；无需重复搬运同一判据。后续可用边界容差畸形文件验证构建侧和加载侧计算口径一致 |

**③ 阶段 C：GPU 共享表与参考选择（A/B 已放行，前置齐备）**

| 序 | 项 | 前置 | 完成判据 |
|---|---|---|---|
| C1 | ~~全量 cluster 描述符上传~~ **已完成** | 见下 | 上传表与加载期 `descriptors` 逐字段一致（回读 `memcmp`）；失败回滚且 CPU 数组不回收 ⇒ 可重试；`ClusterDescriptorPool` 指向同一段顶点/三角形池 ⇒ 无第二份几何池 |
| C2 | ~~冻结 `ClusterWorkItem` / Selected / Visible ABI~~ **已完成** | C1 | `ClusterWorkItem`(48B, `reserved`→`descriptor_first`) + `ClusterSelectedRow`/`ClusterVisibleRow`(16B) + `ClusterSelectionHeader`(32B)；`TestClusterSelectionAbi` 33 断言钉住布局、映射与溢出语义 |
| C3 | **[ ] 相机驱动参考 cut** | C1 + C2 + R1.3 oracle | 按实例/group 投影误差和细化闭包；GPU 与独立合法替代 oracle 的精确 ID 集合对拍，相机远/近、近裁剪面和混合深度通过 |
| C3a | ~~参考 cut（CPU 侧，对拍基线）~~ **已完成** | C1 + C2 | `ClusterReferenceCut`：唯一选择规则的 CPU 实现 + 两遍「全有或全无」+ ID 升序 + 自证；`TestClusterReferenceCut` 钉住三级 DAG 的阈值切换、映射、容量与单调性 |
| C3b-1 | ~~GPU 对拍口径~~ **已完成** | C3a | `CompareClusterCutSets`：按 (instance,part,cluster) 建键、两侧排序后集合对拍（不看追加顺序）、另报 `descriptor_mismatch`；单测覆盖逆序判等/缺失/多余/描述符不等/空集 |
| C3b-2 | **[x] 私有探针 compute 接线**（实机 PASS） | C3b-1 | 一个 nordic rock 资产 5 档统一阈值 `equal=1`；不等于 C3 的相机或生产路径验收 |
| C4 | ~~参考 cut 对拍扩展~~ **[x] 已完成（W7，实机全绿）** | C3 | 对 §6.23 阈值边界及相机逐组结果与独立合法替代 oracle 按 ID 比较；缺失、重复、terminal 和 `T=error_used` 均覆盖。运行时侧不落 `error_used`（§3.1），以其等价物 `emax` 承担同一判据，见契约 §4.2i / §6.23 与本文 §0.12j |

**当前 C 的执行顺序与验收：**

1. ~~**[ ] C3 相机选择**~~ **[x] 已完成（W1，CPU+GPU 同式；W2 补合法替代规则）**：先补 CPU 相机参考：逐实例/group 将局部误差与保守变换上界、相机距离、投影和屏幕预算结合；透视/正交分别处理，近平面相交只细化受影响的 group。沿消费关系传播细化要求，以显式 M(g)/R(g) 合法替代 oracle 检查完整 cut；统一阈值与相机阈值不能混称。判据真源见契约 §4.2e / §4.2f。
2. **[x] C3 GPU 相机选择**：实现与 CPU 相同的 group 判定与闭包，按稳定 ID 对拍完整选择集；覆盖终止组、多对多替代、链反转、近远同一 Geometry 混合深度、相机进入模型、视角/分辨率均已完成（W1/W2）。**C3 仿射判据已完成**：逐实例 L2W 使用线性 3×3 的 Frobenius 范数保守上界（支持非均匀缩放、剪切与反射），CPU/GPU 合成用例覆盖；生产相机与 L2W 快照属 C5。固定阈值探针保留为基础回归。
3. ~~**[ ] 共享池接线**~~ **[x] 已完成（W3 真实基址 / W4 两个 Geometry 的非零不同偏移）**：选择器消费 C1 的设备级共享表而不是探针私有副本。明确 meta 的 owner/refined 是 Geometry-local ID；访问 group 表时叠加 `group_first`，同时正确应用 cluster/descriptor/member 等各表基址及溢出检查。用至少两个 Geometry 的非零、不同偏移对拍，不能仅测全零基址。见 §4.2f+。
4. **[ ] 实例与世界（部分：W5 已用真实候选压实 + 逐实例 L2W）**：从实际候选 PartInstance 构造工作项（已做，`ClusterWorkItemGen`，§4.2g）；同一 Geometry 两实例独立选择且共享只读资产（已做）。**剩余：多 Part、多材质、多世界及资源代际/回收。** selected/header 等可写状态属于世界/视图/帧槽，不能放入全局共享资产表。
5. **[x] 容量与同步（W3/W5 覆盖空集合、刚好满、溢出整批作废、回读后未写区哨兵自证；W6 覆盖生成链单次提交、最坏容量、派发上限与帧槽寿命）**：**剩余：满载容量与多批分段**（`kStreamSlots` 与 `kMaxCandidates` 内的真实规模、分批提交的失败回滚/重试与在途资源寿命）。溢出可观察且整批不提交的口径已冻结（契约 §4.2h）。
6. ~~**[ ] C4 完整对拍**~~ **[x] 已完成（W2 交付 M(g)/R(g) 合法替代规则与 50 组随机扫描；W7 把 §6.23 阈值矩阵原样搬到真机）**：覆盖 §6.23 的阈值边界、`error_used` 的运行时等价物 `emax`、全叶/最粗、terminal 集、混合 cut 与远/近相机两点；以独立合法替代结果和稳定 ID 为准，不以三角形总数、flat 公式自证或包围球覆盖冒烟代替（契约 §4.2i、本文 §0.12j）。C 的**对拍类判据**到此闭环；**C 整体仍不勾选**——剩余是第 2/4/5 项的生产接线（非均匀缩放与剪切、多 Part/材质/世界与资源代际、满载分段），按「C 后暂停」不自行转入 D。

**[ ] 探针资源可复现性**：当前默认 Nordic Rock 源及输出在 `res` 子模块是未跟踪内容，不能假定新检出存在。为验收选择可追溯、可重建或已明确发布的资产；不擅自提交、删除用户已有未跟踪数据。

**④ P3：明确「现在不做」（R8，设计见 §0.13）**

| 项 | 触发条件 |
|---|---|
| 资产多根搜索（`--asset-path`、按绝对路径报告命中、缺失纹理硬失败） | 需要转换「贴图分散在 `glTF/` 与 `Textures/`」的 kit 时 |
| 导出资产来源 meta（`<Asset>.source.toml`） | 阶段 F 资产重转换与可追溯性需求出现时；依赖上一项 |
| 输出依赖布局规范化 | 先定「资产名 = 逻辑 id、路径只是查找提示」的规范 |

**⑤ 工程卫生（随时可做）**

- 分支 `feat/cluster-lod-phase-ab` 与两个子模块**均未推送**。
- `res` 子模块有**不属于本轮**的未提交变动（`model/color_teapot_spheres.{gltf,glb,bin}` 删除已暂存 + 一批新模型/贴图未跟踪），需确认归属。
- `build/CMakeCache.txt` 的 `USE_STATIC_CRT` 必须为 `OFF`（否则 `GLTFConvert` 在 Loading model 处 mismatched-free 崩溃，见 GLTFConvert/CMakeLists.txt 的警告）。

**已解决（保留结论，不再排期）**

- ~~R2 加固：粗层丢失被锁顶点~~：根因是**零面积三角形**（任两角点同位置）在简化前被 meshopt 剔除，只被它引用的边随之消失 ⇒ 6.24 误报。构建器在建边表/加锁与逐 cluster 记录两处跳过退化三角形，报告 `deg=`；复现件（`deg=240`）与新回归 `lod_degenerate_seam`（`deg=30`）均通过（子 `0b1fc9f` / 主 `cdc63c4ff`）。`--lod-boundary-check=warn` 保留为通用逃生口。

### 0.12h C3-W1…W5 完成记录（2026-12-03，判据真源在契约 §4.2e–§4.2g）

| 步 | 内容 | 验证 |
|---|---|---|
| W1 | 相机驱动逐 group 选择（CPU 参考 + GPU 同式）与细化闭包 | 5 档相机 + 闭包扫描逐 ID 相等；`[CUTPROBE] PASS` |
| W2 | 合法替代 cut 规则（M(g)/R(g)）对拍与 `ClusterCameraDecisionMargin` 可比性门槛 | 50 组随机参数扫描通过；两侧差异被 float/double 门槛约束 |
| W3 | 选择器改读 C1 设备级共享池（真实非零基址）、多实例、容量与溢出 | `TestClusterSelectionAbi` / `TestClusterReferenceCut` / `TestClusterUploadRows` 全绿 |
| W4 | 两个 Geometry、非零且不同偏移的批次对拍（§4.2f+） | 混合深度 4 实例批次 `equal=1` |
| W5 | `ClusterWorkItemGen` 候选压实核 + `ClusterGeometryBasePool`（一号双表）+ 逐实例 L2W 接入判定式（§4.2g） | 见下表 |

**W5 要点（避免执行走偏的三条硬口径）**

| 口径 | 内容 |
|---|---|
| 发射顺序不可依赖 | 生成核用 `atomicAdd` 抢槽，行序跨 invocation 无序 ⇒ **GPU/CPU 对拍按身份 `(instance_row, part_row)` 配对逐字节比较**，禁止按行号比；生产消费者同样只能用集合 |
| 跳过 ≠ 拒绝 | 「几何无 DAG」是正常跳过（leaf-only 旧路径），不计 `rejected`；自带基址、`geometry_id` 越界、`HasDag` 却计数为 0 才是 `rejected` |
| L2W 使用 Frobenius 仿射上界（C3 已更新） | 世界球心 = M·(center,1)，误差/半径乘线性 3×3 的 Frobenius 范数（含 `1+2^-20` 舍入余量）；支持非均匀缩放、剪切与反射；非有限/非仿射/退化矩阵或行越界 ⇒ 计入 `diag[2]` 并保守置真；`mode_flags.bit1=0` 时逐位退回 C3-2 统一缩放基线 |

**W5 实测**（本机 AMD RX 6700 XT / Vulkan 1.4，`ClusterCutProbe`，`CUTPROBE_FRAMES=40`）：
生成核三子用例 `clean/reject/ovf` 全部 `mismatch=0 dirty_tail=0` 且计数与 CPU oracle 相等；
L2W 用例 `equal=1 total=21022 distinct=4`、交换行内容后命中数互换、`margin=1.884e-04`，
`foreign/dup/diag/ovf` 全 0；W1–W4 既有输出逐字不变。完整日志行见契约 §4.2g。

运行方式：exe **必须从仓库根目录启动**（`asset_mount.toml` / `res` 按 CWD 解析，否则框架初始化失败且无输出）。

### 0.12i C3-W6 完成记录（2026-12-03，判据真源在契约 §4.2h）

W6 = 计划项「容量与同步」：**把 §4.2g 的生成核与 §4.2f 的三核接成一次真实提交**，并把提交前
拿不到存活行数所引出的容量、门控、溢出与帧槽寿命口径全部写死。

| 内容 | 口径 |
|---|---|
| 单次提交链 | `gen → barrier → NF → 闭包 → cut → 回读` 录进同一条命令缓冲；`StreamPrepare/Query/Record/Readback/Run/Release` 六个入口，按 `frame_index % kStreamSlots` 取槽 |
| push 128B | 新增 `addr_wi_count` 后为 10×u64 + 12×u32 = 128B，**正好是 `maxPushConstantSize` 规范下限，零余量**；`static_assert` 与 `kProbePushBytes` 同步钉死。阶段 D 必须把这批地址迁到逐帧 SSBO |
| 计数门控 | 三核共用 `ClusterWorkItemLive()`：存活 ⇔ `wi_index < count`；`addr_wi_count == 0` ⇒ 门控关闭 ⇔ 与 W5 宿主直喂路径逐位相同（基线实测一字不变） |
| 容量上界 | `WorstCaseSelectedCapacity` / `WorstCaseNfWords`：uint64 累乘，回绕或 > `0xFFFFFFFF` ⇒ 返回 `false` 拒绝提交；派发网格与帧槽号、申请容量全部在**提交前**核对 |
| 溢出 | 先占位后判容量 ⇒ 宿主提交前不可知；回读后 `gen_overflow`/`gen_rejected` 非 0 ⇒ **整批作废**（`ok=0 equal=0` + 错误文案），统计原样返回 |
| 帧槽寿命 | 每槽自带候选表/发射表/计数表/命令缓冲，按槽常驻，**禁止进 `GlobalAddresses`**（192B 槽只剩 16B，且会破坏只读资产边界） |

**实测**（本机 AMD RX 6700 XT / Vulkan 1.4，`CUTPROBE_FRAMES=40`）：`chain-exact`（容量=项数）与
宿主直喂逐工作项命中数相等；`chain-spare`（容量 6 > 存活 4）证明哨兵行确被门控跳过；`chain-ovf`
（容量 3 < 候选 4）整批作废且 `n3=0`、`total` 少 1996、`foreign/dup/diag` 仍全 0 —— 即**结果自洽性抓不到
溢出，必须由 `gen_overflow` 显式作废**；`chain-neg` 两类非法参数提交前拒绝；`slot` 两帧槽互不串写。
**负对照**：临时把 `addr_wi_count` 置 0 后 `chain-spare` 立即 `diag=1538` 报越界索引（改动已还原并复跑全绿）。
CPU 侧 `TestClusterSelectionAbi` 新增 12 字行宽、`kStreamSlots == HGL_FRAME_SLOT_TOTAL`、7 例
`WorstCaseSelectedCapacity` 与 3 例 `WorstCaseNfWords`；W1–W5 全部既有输出逐字不变。

**遗留（不在 W6 范围）**：满载规模与多批分段、非均匀缩放/剪切；C4 完整对拍已由 W7 收口（§0.12j）。

### 0.12j C4-W7 完成记录（2026-12-03，判据真源在契约 §6.23 第 23 条）

W7 = 计划项 C4：**把 §6.23 的阈值矩阵原样搬到真实硬件**（GPU 三核 + CPU 参考 + §6.18 合法替代自证）。
实现落在 `example/Geometry/ClusterCutProbe/ClusterCutProbe.cpp::RunThresholdMatrixCase`，与工具侧
`src/Tools/GLTFConvert/lod/ClusterLodOracle.cpp` **不共用代码**，两侧只在「逐 ID 集合、覆盖界、单调性、
terminal 边界」上互相印证。

| 内容 | 口径 |
|---|---|
| 阈值集合 | `{0}` ∪ 每个非 terminal 层 `derr[d]` 的 `{×0.999, ×1.000, ×1.001}` ∪ `{emax 三件}` ∪ `{FLT_MAX*0.5}`，升序去重（实测 **17 档**）；`depth_err` 与 `emax` 由**运行时表独立重算**（`groups[].error_ext.x` 在非 terminal 组上的有限最大值，与 `ClusterLodBuild` 同式），不读离线统计 |
| `error_used` 的运行时形态 | 文件不落 `error_used`（§3.1 无该字段）⇒ 等价物取 **`emax`**。由 §6.12：`T >= emax` ⇒ 全部非 terminal 组 ¬NF ⇒ cut 恰为 terminal 成员集，故 `T == emax` 与 `T == FLT_MAX*0.5` 两档都断言 `tri == tri_lowest`；`T == error_used ⇒ tri == tri_budget` 的等式仍只在构建侧成立，不由运行时自证 |
| 覆盖界不自证 | `tri_leaf` / `tri_lowest` 从 `leaf_ids` 与 terminal 组的 `members` × `descriptors[].packed_counts` 独立求和，逐档要求与 `ClusterCutStats` 自报值相等，同时钉 `tri_lowest <= tri <= tri_leaf` |
| 每档判据 | `equal=1` 且 `missing/extra/descriptor_mismatch=0`；`cpu_valid` 且 `hole_leaves/duplicate_leaves/substitute_mismatches=0`；`closure_flips=0`（统一阈值天然满足 §6.22 的前缀形状）；`tri` 随 `T` 单调不增 |
| 矩阵自身有效性 | 至少一次严格下降（`strict > 0`），否则判「阈值集对该资产无判定力」直接 FAIL；`T == 0` 且无零误差组 ⇒ 恰为全叶集 |
| 相机两点 | 与离线同常量：`rmax = max(sqrt(center²) + radius) = 102.6517`；far = `eye.z = rmax*100, pixel_threshold = 1e6`，near = `eye.z = rmax*0.05, pixel_threshold = 1`。断言逐 ID 相等、合法替代自证、`gpu_diag_illegal=0`、`gpu_closure_flips == closure_flips`、`decision_margin >= 1e-4`、`far.tri <= near.tri` 且 `far.tri == tri_lowest` |

**实测**（本机 AMD RX 6700 XT / Vulkan 1.4，`nordic_forest_rock_small_xjijbgx_raw`：cluster 25161 /
group 748 / 叶 10950 / 深度 12，`CUTPROBE_FRAMES=40`；逐档原始行见契约 §4.2i）：

| 档 | `T` | selected / tri | 结论 |
|---|---|---|---|
| 全叶 | 0 | 10950 / 999999 | 恰 `== tri_leaf` |
| 五层边界三件组 | 19.719 … 47.530 | 3618/291403 → 991/61327 | 逐档 `equal=1`，同层三件构成平台为正确结果 |
| 最深跃变 | 350.572 / 350.923 / 351.274 | 607/33575 → 164/9204 → 164/9204 | `emax = 350.923096` 与最深一层完全重合（去重不新增档位） |
| terminal | 1.70141e+38 | 164 / 9204 | 恰 `== tri_lowest`（§6.19 运行时侧） |
| 相机 far | rmax×100，pixel 1e6 | 164 / 9204 | 恰等于 terminal cut，选中比例 9/1000，margin 1.000e+00 |
| 相机 near | rmax×0.05，pixel 1 | 10950 / 999999 | 恰等于全叶集，1000/1000，margin 1.000e+00 |

`17 档全绿 strict=10`，`hole/dup/mism/flips` 全 0，末尾 `[CUTPROBE] PASS`；W1–W6 的既有输出行（5 档阈值、
相机 5 例、`l2w`、`gen-*`、`chain-*`、`slot`、`uniform-batch`）**数值逐字不变**。矩阵是一次性的
（`probe_done_` 门控只跑一轮），19 个额外用例把 `avg_ms` 从 9.144 抬到 12.190。

**回归门**：全量 Release 构建后跑两批 ctest —— cluster/cull/geometry 相关 21 项（唯一失败是既有漂移
`TestGlobalSSBORowRange`，§0.12f 已记录，与本轮无关）与 asset/model/material 相关 39 项（全绿）。
图像无回归：`[HDHSELF]`、`[FHFSELF]`、`[CBSELF]` 三例 **PASS**；Release 档只钉尺寸/格式/distinct 下限
（像素 FNV 锚定值仅 Debug 成立，见 §14 第 8 条），实测 `0xAD087604E3DDC859` / `0x71789343BD7A6467` /
`0xA47965F90CCB5D6D` 记录备查。

**全量 Release ctest 基线**（282 项，W7 收尾时复跑一次）：11 项报错。逐项归因后只有「W5 自己的
门禁缺口」是真回归，已在 `1b70adb2e` 单独修掉；其余 8 项全是既有基线问题，与 C1–C4 无关。

- **已修（W5 遗漏）**：`shader_resource_schema_regression_gate` 的 #268 / #270 / #274 ——
  `addr_cluster_geometry_base_pool` 未登记进 `kAddressOwnershipTable`（归属唯一真源），且 10 份
  domain-backend 金标的 `spv_bytes` 未随 64 位成员入结构刷新（统一 +84B，与 C1 当时的口径一致）。
  修复后门禁 9 个用例全绿。
- **既有文本契约漂移**（§0.12f 已记录）：`TestCSMIncrementalPass`、`TestGlobalSSBORowRange`、
  `TestPbrGridDataBlock`、`TestTextureArraySpec`。
- **构建配置门控**：`GPUModelChessboardStress` 需 `ULRE_ENABLE_PROFILING=ON`（本机缓存 OFF ⇒ 采样恒 0）；
  `TestSyncShadowContrast` / `TestSyncFallback` 报 `***Not Run`，因二者的
  `hgl::graph::BuildSyncContrast` 只在 `ULRE_ENABLE_DEBUG_BRIDGE=ON` 时才编入 `ULRE.Vulkan`，
  本机 Release 缓存为 OFF ⇒ 链接失败，属配置门控未覆盖，非代码缺陷。
- **测量口径**：`BidirectionalMapStressTest` 的 `***Timeout` 是我给 ctest 设的 `--timeout 120` 误伤。

**C 阶段状态**：对拍类判据（C1–C4）闭环。计划项 2/4/5 仍留生产接线（非均匀缩放与剪切、多 Part/多材质/
多世界与资源代际、满载容量与分段派发），按「C 后暂停」的约定**不自行转入 D**。探针默认资产仍是 `res`
子模块内未跟踪内容（§0.12b「探针资源可复现性」未结）。

### 0.12a R7 验收实测（2026-12-02，本机 AMD RX 6700 XT / Vulkan 1.4）

| 项 | 结果 | 证据 |
|---|---|---|
| 28 个 geometry 结构 | **PASS** | 全部 `version 3`、`flags 1`、`max_depth 0`、`cluster_count == leaf_count`，§6 全规则通过 |
| 加载器接受（运行时） | **PASS** | 示例日志逐 mesh 打印「已载入 Cluster DAG …（cluster N, group N, 叶 N, 深度 0）」，6 个 FlightHelmet mesh 与 1 个 DamagedHelmet 全部通过严格校验 |
| `GLTF_DamagedHelmet` 画面 | **PASS（逐像素）** | `[HDHSELF] PASS`，`fnv1a64=0x93FE048E22AEAFB8` 与内联旧基线**完全一致** |
| `GLTF_FlightHelmet` 画面 | **PASS（逐像素）** | `[FHFSELF] PASS`，`fnv1a64=0x64581532AE1A0E6B`（判据帧由第 8 帧后移到第 40 帧，见下） |
| `GPUModelChessboard` 画面 | **PASS（逐像素）** | `[CBSELF] PASS`，`fnv1a64=0x0C85065FA52E007D`（判据帧由第 8 帧后移到第 40 帧，见下） |
| 三例同一构建复跑 | **PASS** | 两个示例各跑两次独立进程，稳态摘要同值；`FRAMEDIGEST_PERFRAME=40` 逐帧同值 |

对两个 FAIL 的进一步观察（用于判断能否归因于 R7）：

- `GLTF_FlightHelmet` 用 `FRAMEDIGEST_PERFRAME` 逐帧取样（钩子在第 8 帧装入 ⇒ 流的第 1 行
  对应**实际第 8 帧**）：实际第 8–9 帧为 `0x0B243B37B8510D05`（luma 0.7240，纹理尚未全部驻留），
  实际第 10 帧起稳定在 `0x64581532AE1A0E6B`（luma 0.7093）并持续到第 199 帧不变。
  ⇒ 自检捕获到的是**纹理未驻留的画面**。
- `GPUModelChessboard` 用同一口径逐帧取样：第 8 帧起到第 47 帧**逐帧摘要完全相同**，
  无驻留问题；差异来自基线常量本身陈旧（`97e302aef` 时期记录，早于本轮任何改动）。
- 两项 FAIL 的基线常量都是 `08da95b8f`/`97e302aef` 时期记录的，早于本轮任何改动；
  `GLTF_DamagedHelmet` 的常量同样出自 `08da95b8f` 却逐像素通过。
- 6 个 FlightHelmet geometry 的顶点/索引计数与 v1 相同、`indices` 逐字节相同，
  因此渲染差异不可能来自几何内容。

**处置（2026-12-02，用户肉眼确认两例画面正确后执行）**：

1. 判据帧由第 8 帧后移到**第 40 帧**，与 `GLTF_DamagedHelmet` 同口径（该例本就因
   「4 张 2K 贴图约 20 帧才全部 Resident」取第 40 帧）。`FlightHelmet`/`Chessboard`
   此前仍是第 8 帧口径，是这两个自检长期脆弱（而非本轮回归）的根因。
2. 新基线**不是盲重录**：先证明稳态性再落常量——各例跑两次独立进程摘要同值，
   `FRAMEDIGEST_PERFRAME` 在 40 帧内逐帧同值，几何等价性由 `indices` 逐字节相同兜底，
   最后由用户肉眼验收画面正确。旧常量保留在注释里供追溯。

**结论**：R7 的**格式、加载与图像**三部分验收通过，28 个 geometry + 运行时严格校验 +
三例画面逐像素基线（第 40 帧口径）全部通过，范围仅为 v3 **叶路径**。R2 边界链对拍和 R4 加载侧内容对拍随后已实现；粗层局部 LOD 图像与接缝验收仍待 D/F。

### 0.13 后续需求：资产搜索路径与来源 meta（R8+，**现在不做**）

> 记录时间 2026-12-02。优先级 P3：不阻塞 A/B 放行，但必须在 R7 的图像验收与阶段 F
> （带真实 DAG/纹理的重烘）之前落地，否则第三方资产包无法稳定复现。

#### 0.13.1 现状（已核对的实际证据）

1. **转换器没有资产搜索路径**：`GLTFConvert` 按 glTF 文件所在目录解析 image URI
   （`gltf/import/GLTFImportImages.cpp` 用 URI 相对路径直接打开），没有 `--texture-path` /
   `--search-path` 之类的多根查找，也没有「缺失纹理明确报错」的闸门。
2. **真实资产包的纹理是分散的**。以 `G:\itch.io\quaternius\Medieval Village MegaKit[Standard]` 为例：
   - `glTF/` 有 22 个 png，`Textures/` 有 26 个 png；
   - 本工程用到的 11 个引用纹理**全部**存在于 `glTF/`；
   - 只有 9 个在 `Textures/` 里另有副本；`T_MetalOrnaments_BaseColor.png` 与
     `T_MetalOrnaments_Roughness.png` **只在 `glTF/`**，`Textures/` 里没有。
   - 本次 MedievalVillage 迁移的 staging 只从 `Textures/` 复制，因此漏了这两个；
     因为用了 `--no-images`、且没有随资产发布材质产物，当前 res 资产**不受影响**，
     但阶段 F 一旦导出纹理就会缺图 —— 这正是需要多根搜索的实例。
3. **导出资产没有来源信息**：现有 `.toml` 只有材质语义
   （`*.recipe.toml`、`*.material_data.toml`），不记录源文件路径、转换器版本、转换参数、源哈希或时间；
   `res/.asset_manifest.toml` 只有 `id/path/file/size/mtime`，没有内容哈希，也没有来源字段。
   结果是「这个 `.geometry` 是从哪个 glTF、用什么参数烘焙出来的」只能靠人工记忆与文档。

#### 0.13.2 需求

1. **多根资产搜索**（转换器）
   - 新增显式搜索路径参数（例如 `--asset-path=<dir>` 可重复），查找顺序：glTF 同目录 →
     依次给出的搜索根；同名命中多份时取第一个并输出 `note=dup:<name>` 级别的提示。
   - **缺失纹理必须是明确错误**（可 `--allow-missing-assets` 显式降级为警告），
     不允许静默产出缺图资产。
   - 报告里列出每个资产的「解析到的绝对路径」，便于复现与审计。
2. **目录整理（可选，需先定规范）**
   - 输出包里把外部依赖收敛到规范位置（例如 `textures/`），并同步改写 recipe 中的资产名；
   - 必须先明确「资产名是逻辑名、路径只是查找提示」这一约定，避免同资产多份副本。
3. **导出资产的来源 meta**（每资产一份）
   - 新增 `<Asset>.source.toml`（与 `*.recipe.toml` 并列、不参与材质解析），至少包含：
     `source`（源文件绝对路径或相对于资产根的路径）、`source_hash`（内容哈希）、
     `converter`（名称+版本）、`options`（本次转换的完整参数）、`built_at`（时间）、
     `tool_chain`（meshoptimizer/上游版本）、`notes`（例如「保留手工 ORM 重打包」）。
   - 与 `.asset_manifest.toml` 的关系：manifest 仍是**包级**索引（id/size/mtime/可选哈希），
     `source.toml` 是**单资产**烘焙来源；两者不重复记录同一信息。
   - 该 meta 必须能被 `AssetManifestTool` 与运行期忽略（不进入材质/几何解析路径）。

#### 0.13.3 触发条件与顺序

- 在 **R7 图像验收**（重跑 `HDH_SELFCHECK` 等）之前完成「多根搜索 + 缺失即报错」，否则
  MedievalVillage 类资产无法重烘纹理。
- 在 **阶段 F（资产重烘/端到端验收）** 之前完成来源 meta 与目录规范。
- 三者都不得改变现有 ABI：`source.toml` 是新文件，`GeometryHeader`/cluster 段不动。

放行条件仍按 §0.10；C/D/E/F 在 A/B 放行前不启动。

## 1. 需求与范围

### 1.1 必须实现

1. 超大 Geometry 可同时显示近端细 Meshlet、远端粗 Meshlet，中间区域依误差逐步过渡。
2. 多实例共享同一份 Geometry cluster 层级，但根据各自变换和视图产生不同选择集合。
3. 同一模型实例仍只有必要的根实体和 Transform；模型 Part 和 Meshlet 层级是资源数据，不创建 ECS Meshlet 子树。
4. 每个可绘制表面区域选择一个有效表示：不得同时画替代关系中的细、粗版本，也不得漏掉两者。
5. 混合精度必须控制边界裂缝、T-junction、重复覆盖和简化引起的材质/法线/UV 问题。
6. GLTFConvert 支持可选层级深度、局部简化比例、误差约束和三角形目标；CLI、GUI、核心接口的语义相同。
7. 主帧深度、Early/Late、最终颜色和普通 DebugView 使用同一帧的局部 LOD 选择结果。
8. 每个队列、输出列表和间接命令都有容量与溢出处理，不靠静默截断维持画面。

### 1.2 初版边界

- 支持静态三角形 Geometry；strip/fan 在转换中归一为三角形。其他拓扑不进入 cluster LOD。
- 蒙皮、Morph 和运行时变形不在初版范围，不能声称静态 bounds/误差对它们有效。
- 初版所有 cluster 数据常驻 GPU；暂不做虚拟几何、按页流送、 GPU 简化或跨帧渐变。
- 默认不开放任意 sloppy/permissive 简化，不为提高压缩率牺牲边界正确性。
- 已有整模型代理是单独机制，不作为局部 LOD 的载体，也不将代理级号当作 cluster 深度。
- 功能关闭或要求最高精度时，绘制同一新资产中的原始叶 Meshlet 集，而不是读取另一套历史格式。
- 程序化几何继续使用 Direct 路径；无 Meshlet 不在运行时补建。设备/材质不能使用 mesh shader 时，使用新资产的原始索引 Direct 绘制，初版不支持 Direct 局部 LOD。

## 2. 当前实现基础与参考

| 文件/模块 | 当前基础与需要改造的部分 |
|---|---|
| `src/Tools/GLTFConvert/gltf/convert/CreateGeometry.cpp`、`lod/` | 已实现离线构建、R1 裁剪/oracle、R2 边界锁/对拍和 R5 绕序；更广泛真实混合 LOD 接缝验证待 D/F。 |
| `src/Tools/GLTFConvert/lod/clusterlod.h` | **已 vendor 接入离线工具**；来源/API/许可已核对。空间 BVH 尚未接入当前资产与渲染器。 |
| `src/Tools/GLTFConvert/pure/ClusterLod.h`、`pure/Meshlet.h`、`export/ExportGeometry.cpp` | 已实现 cluster schema/八段及 R7 当前 v3 格式统一。 |
| `src/Scene/geo/GeometryLoader.cpp`、`VKGeometry.cpp` | 已实现 DAG CPU 加载、严格校验、叶发布和 C1 全量 GPU 共享表上传；实际选择和绘制尚未消费全量表。 |
| `ShaderLibrary/module/cluster/cluster_cut.comp`、`example/Geometry/ClusterCutProbe` | 已实现私有缓冲统一阈值 GPU 探针；相机选择、全局表偏移和 ECS 接入待 C。 |
| `inc/hgl/scene/ssbo/ModelTemplateRows.h` | Part 引用 Geometry；原单范围字段不再能表达自适应选择，应更新消费契约。 |
| `ShaderLibrary/module/descriptor/ecs/entity_gpu_cull.glsl` | 目前生成 Part 实例范围和按桶间接命令；改为生成候选实例、局部选择及压紧结果。 |
| `ShaderLibrary/topology/meshlet.task`、`meshlet_64.mesh` | 当前工作项描述连续范围；改为消费压紧的“实例+单个 Meshlet”列表。 |
| `src/Scene/geo/GeometryCreater.cpp` | 存在运行时 Meshlet 构建入口；必须迁移，生产运行时不再依赖构建器。 |

Niagara 的整网格 LOD 可以参考误差投影、Meshlet 解码和剔除方式，但不能满足局部混合精度。`clusterlod.h` 更接近此需求：它使用 group 的简化误差判断替代关系，不是对每个 Meshlet 独立挑一个版本。

该文件是 meshoptimizer 的参考代码，来源/API/许可已在 A.1 核对并记录于构建契约；裁剪、参数和边界修复已有基线验证，真实混合 LOD 验收仍待后续阶段。其 `clodBuildHierarchy` 输出是**按 DAG 深度分开的 BVH 森林**，不是一个可直接递归取代全部子节点的单根 LOD 树。

## 3. 基本概念与正确性不变量

### 3.1 数据对象

- **Geometry**：资产身份、顶点属性、原始三角形和整体 bounds。
- **Cluster / Meshlet**：可直接绘制的三角形集合，遵循 64 顶点、124 三角形等 ULRE 当前 shader 契约。
- **Group**：若干相邻 cluster 的简化单元，保存“该组被更粗表示替代时”的共同误差和区域 bounds。
- **Refined group**：某个粗 cluster 由哪个细组简化产生；原始 cluster 没有 refined group。
- **DAG depth**：离线构建深度，只是诊断和构建上限，不是整个 Geometry 的运行时级号。
- **选择集合 / cut**：某实例当前视图下采用的全部细粗 cluster。它可以横跨多个深度。
- **空间 BVH**：加速查找可能需要绘制的组；与表达细粗替代关系的 DAG 分开存储。

### 3.2 为什么不能按 Meshlet 独立距离选级

一组细 Meshlet 简化后可能重新切成多个粗 Meshlet，数量和边界均变化。两者通常不是一对一父子，简单“每个 Meshlet 选最近一级”无法保证覆盖完整。

必须按**组的共同替代条件**接受或拒绝其细表示，同时让由该组产生的粗 cluster 使用相同判定。此处“替代”指相同表面区域的不同近似，不要求简化前后的顶点/三角形完全相同。

### 3.3 必须维持的不变量

1. 原始叶 cluster 对源三角形恰好一次覆盖，保留绕序和材质归属。
2. 一个 group 的细集合和其生成的粗集合之间有明确关系；所有关系 ID、成员区间、边界和误差可校验。
3. 每个实例/视图对同一 group 计算一次相同的误差判定，细粗两侧不可使用不一致的包围体或阈值。
4. 组级 cut 不重复、不缺失；随后才允许按可见性剔除其 cluster。不要把“不可见”与“被粗表示替代”混为一谈。
5. 终止简化的区域必须仍可被选中，不能因没有更粗节点而消失。
6. 同一 Geometry 的多个实例使用共享 DAG，但选择、可见性、变换和历史独立。

## 4. 总体数据流与所有权

```text
GLTF/GLB primitive
  -> 校验静态三角形、属性与边界
  -> 原始叶 Meshlet
  -> 邻接分组 -> 锁定组外边界 -> 组内简化 -> 重新切分粗 Meshlet
  -> 反复分组/简化 -> group DAG + 累计误差 + 停止标记
  -> 可选空间 BVH 森林
  -> 统一 Geometry MiniPack
  -> Loader 完整校验 -> 设备级共享 cluster/group/descriptor 数据
  -> ECS 候选 Part 实例
  -> GPU group 判定 -> 混合深度 cut -> 压紧 selected meshlets
  -> 分输出流进行可见性剔除 -> 压紧 visible meshlets
  -> 生成间接命令 -> Mesh shader
```

设备/Geometry 拥有只读资产池；世界拥有实例、变换、相机、帧槽和选择结果。选择项不复制顶点或 Meshlet，只引用全局资源行和实例行。

静态 Geometry 可以在不同世界共享，只读资产表不允许写入相机或实例状态。销毁/热重载须等待引用的 GPU 帧结束再释放资源；选择列表必须包含可验证的资源/实例身份，不能引用已复用的池行。

## 5. GLTFConvert 可配置构建

### 5.1 建议参数

以下是目标接口；R6 已对齐深度 0 和显式自动误差的三端语义（见 §0.11 与构建契约）。参数默认不构建粗层，显式启用层级 LOD；即使不生成粗层，也输出同一新格式的合法叶集合。

| 参数 | 语义 |
|---|---|
| `--cluster-lod` | 开启层级构建，与 `--no-meshlet` 冲突时显式失败。 |
| `--lod-max-depth=N\|auto` | 最多 N 次细到粗构建；0 表示仅叶 Meshlet，`auto` 表示无显式深度上限。不同区域可提前停止。 |
| `--lod-reduction=R` | 每次 group 简化目标为当前组的 R 倍三角形，当前允许 `0<R<0.8`；默认 0.5，上限与构建器停滞条件有关。 |
| `--lod-error=E\|auto` | E 是正有限的局部空间近似误差预算，不是屏幕像素数；启用粗层时必须显式提供 E 或 `auto`。`auto` 不裁剪粗层，不代表已验证的质量预算。 |
| `--lod-group-size=G` | 邻接分组的目标 cluster 数；不是严格最大值，应同时限制构建器允许的实际组上界。建议以参考实现默认值起步。 |
| `--lod-target-triangles=T` | 可选，每个 Geometry 的**最粗完整表示**目标总三角形数；不是每个局部组都简化到 T，也不是运行时混合 cut 的固定预算。 |
| `--lod-min-triangles=M` | 局部组继续简化的下限；不能把小组全部删掉。 |
| `--lod-strict-target` | 请求的整体三角形目标无法满足时让转换失败；未开启时明确报告实际结果和限制原因。 |

`--lod-target-triangles` 是停止/预算目标，`--lod-error`、边界和属性保护是硬约束；不能为满足 T 自动放弃这些保护。目标须通过实际**最粗有效 cut**的三角形总数计算，而非简单相加所有最大深度 cluster。

若提供按深度比例序列，语义只能是“第 d 次简化的组内比例”，不能沿用旧文档中相对整个 LOD 0 的逐级目标列表。初版优先单一 reduction，避免无必要的参数组合。

```powershell
# 拟议命令，不代表当前 CLI 支持
GLTFConvert --meshlet --cluster-lod --lod-max-depth=6 --lod-reduction=0.5 --lod-error=0.02 model.glb out
GLTFConvert --meshlet --cluster-lod --lod-max-depth=8 --lod-reduction=0.6 --lod-error=0.01 --lod-target-triangles=10000 --lod-strict-target model.glb out
```

### 5.2 CLI、GUI、核心接口

1. 核心层统一校验有限值、范围、互斥、整数溢出和不支持的输入，不让 CLI/GUI 各写一套判断。
2. GUI 展示层级开启、最大深度、比例、局部误差、分组目标和可选总三角形目标；清楚标明“深度上限”而不是“实际 N 级”。
3. 日志/报告记录每个 Geometry：源三角形、叶 Meshlet、实际深度范围、各深度 cluster/group 数、停止组数和原因、最大误差、最粗 cut 数量、资产字节数和目标达成情况。
4. 相同输入和参数应生成确定的组顺序、ID 与报告，便于复现和缓存。并行算法若影响顺序，应规范稳定编号。
5. 新接口直接定义明确的参数结构与调用契约，并同步更新 CLI/GUI；不因历史工具接口增加兼容层。结构大小/版本仍可用于验证当前调用契约，不用于读取旧布局。
6. `config_file` 当前有 TexConv 用途，不将其静默解释为 LOD 参数；若增加构建配置文件，明确格式、优先级和缺失值处理。
7. 不支持的资产或未达到目标须报告；有效但无法进一步简化的区域可正常终止，损坏输入不能用“仅叶集合”掩盖。

## 6. 离线层级算法与接缝

### 6.1 构建步骤

1. 保留原始索引和共享顶点属性；按现有转换规则归一三角形，校验位置、索引、绕序和属性。
2. 构建叶 Meshlet 和邻接。组内 cluster 同材质/同 Geometry，不跨不兼容材质边界简化。
3. 依据邻接优先、空间局部性辅助的规则分组。只按空间距离合组可能连接互不相邻的薄片，应验证分组行为。
4. 汇集一个 group 的三角形，识别组外边界、开放边界、UV seam、硬边和需要锁定的顶点/边。
5. 对组进行 attribute-aware 简化，再将简化结果重新切成粗 Meshlet；写入其 refined group 引用。
6. 将生成的粗 cluster 继续分组并构建下一层，直到深度/误差/三角形目标或无法有效简化。
7. 明确标记停滞组和 terminal group，保证它们的有效表示不会在 runtime cut 中丢失。
8. 保存 DAG 关系和组级累计误差，再生成独立的空间 BVH。先验证完整 group/cluster 选择正确，再增加 BVH 加速。

推荐复用 `clusterlod.h` 的组关系和选择契约。其内部可能提供比率、属性权重、fallback 等配置，应显式设置本项目需要的值，不照搬未核对的默认值。离线代码采用仓库允许的库和规范，遵循第三方许可证，不将参考代码改造成运行时构建器。

### 6.2 共享顶点和边界保护

- 初版采用保持原顶点引用的简化，避免修改共享位置/属性；不使用会就地改变公共顶点的更新型简化 API。
- 细粗边界必须在拓扑上保持一致，不能只保证边界顶点坐标相同：边的分段不匹配仍会产生 T-junction。
- 简化 group 的外边界应锁定其连接和分段；下一层 regroup 后，原来的内部边界可在新组内重新简化，外部接缝仍受保护。
- 同一源表面的可替代组必须保持一致边界。独立 primitive 之间需要共享边界识别或保持各自边界，不因重复位置就跨 UV/材质 seam 焊接。
- 每个 group 的细粗结果需检查边界边链、开放边数量及对应位置；实际 GPU 混合 cut 必须做接缝验收。
- 不能用裙边、深度偏移或随机抖动掩盖算法裂缝；若采用这些方法应另立明确设计，初版不使用。

### 6.3 误差与 bounds

逐层简化从当前细组产生粗集合，误差相对已经近似的输入，因此不能直接使用本次 `result_error` 作为相对原始表面的全部误差。

- 按选用构建器的契约存储**累计组误差**及其覆盖区域。若采用“前层上界+本次上界”等保守合并，必须确认输入误差的单位和可组合性；算法近似指标不得宣称严格几何上界。
- group 的替代误差是 cut 判定真源；cluster 自身的 bounds 主要用于可见性剔除。`clodCluster.bounds.error` 不保证沿 DAG 单调，不可直接代替 group 的选择误差。
- 同一个 group 的细粗判定必须引用同一个 error sphere。空间 BVH 节点的误差 bounds 需包住后代可能的需求，而不是简单取任意 cluster 的半径和误差。
- terminal 的“不可继续替代”用显式 flags 表达。若参考实现以 `FLT_MAX` 作 terminal 标记，导出时转换为标志，避免当作普通浮点误差传播。
- 叶 Meshlet 原始误差为零；实际误差必须有限非负，bounds 有效；NaN/Inf 不作为停滞标记。
- 各 coarse Meshlet 重新计算自己的球、AABB/锥体；粗剔除 Geometry/Part bounds 覆盖所有有效表示。

## 7. 统一资产格式

### 7.1 建议条目

新 Geometry MiniPack 可使用以下统一结构；所有深度存于同一组 cluster 数组，不额外保存一份历史 Meshlet 数据。

```text
GeometryHeader / vertices / attributes / indices   # 原始 Geometry 数据
cluster_header                                  # 格式、大小、计数、flags
cluster_meshlets                                 # 所有可绘制 cluster 描述符
cluster_vertices                                # 共享顶点映射
cluster_triangles                               # 局部三角形
cluster_bounds                                  # 每个 cluster 的可见性 bounds
cluster_groups                                  # 组深度、误差 sphere、terminal 标志
cluster_members                                 # 每组 cluster ID 列表
cluster_links                                   # 每 cluster 的 owner/refined 关系，或并入描述符
cluster_leaf_ids                                # 原始表面的叶 Meshlet 集
cluster_bvh_nodes / cluster_bvh_roots            # 可选加速结构及森林根
```

文件版本、magic、字节序、元素宽度、字段偏移、ID 哨兵和对齐必须在实施第一阶段固定。文件与 GPU ABI 可以不同，但转换必须明确；不能直接按 C++ 编译器 padding 写文件。

### 7.2 建议语义

| 对象 | 必要信息 |
|---|---|
| Geometry cluster header | cluster/group/member/leaf/root 数、最大深度、格式标志。 |
| Cluster | Meshlet 解码范围、bounds 引用、owner group、refined group 或无引用哨兵、局部资产 cluster ID。 |
| Group | 成员起点/数量、depth、替代 error sphere、terminal 标志。 |
| Leaf 集 | 可重复验证的原始细表示，禁用 LOD 时使用。 |
| BVH node | 保守 bounds/error、children 范围或 group ID、类型 flags。 |

字段应尽量通过现有 descriptor 的资源格式机制接入，不未经设计挤占 DGF/其他 decoder 标志。GPU 侧新增独立 metadata 表是允许的，不强求原描述符 16 字节容纳全部层级信息。

### 7.3 校验与发布

1. 当前版本条目完整；未知格式、错尺寸、缺字段直接拒绝，不走任何历史读取路径。
2. 所有加法/乘法/区间、索引、ID、成员关系、深度和 DAG 无环性校验后才发布。
3. cluster 的顶点数/三角形数满足 shader 上限，局部三角形索引有效，顶点映射指向本 Geometry。
4. group 成员及 owner/refined 关系符合构建器契约；叶集对源三角形完整覆盖，terminal 区域仍有有效 cut。
5. 空 Geometry、孤立组、无法简化区域均有明确合法/非法定义；不能靠零 ID 猜测。
6. 所有池分配和上传全成功后发布 Geometry 资源；失败回滚、报告路径及原因。
7. 文件 offset 转全局池 offset 时只重定位一次，使用 64 位中间运算防溢出。
8. 所有使用此功能的资产重新转换；加载器对不符合当前契约的资产明确提示重新转换。

## 8. GPU 局部选择

### 8.1 屏幕误差

对每个 Part 实例和每个 group 的 error sphere，使用 `root_L2W × part.local_matrix` 变换：

```text
s = mat3(part_L2W) 的范数上界
e_world = group_error_local * s
r_world = group_radius_local * s
depth = dot(group_center_world - camera_position, camera_forward)
d = depth - r_world
if d <= near_distance + float_rounding_guard: needs_finer = true
pixel_error ≈ e_world * abs(projection[1][1]) * viewport_height / (2*d)
```

正交相机去掉距离分母。保持 Vulkan RH/ZO/Z-up、正高度 viewport 的投影约定；m11 取绝对值。含剪切时选 Frobenius 范数等有证明的缩放上界，不能把最大轴长误称为严格上界。

相机在 error sphere 内或 sphere 穿越近裁剪面时，保守判为需要细化；判断是**针对局部 group**，不能因相机进入整个巨大 Geometry 就把全模型强制成最细。

目标建议 1 像素，可通过当前渲染配置调整；这是投影误差估计，不能承诺所有视角和材质严格满足像素偏差。无效矩阵、相机或 bounds 明确报错并阻止不可靠选择；正常的近裁剪面情况不是错误。
> 近裁剪保守判定使用视空间深度而非径向距离，并为 float 舍入留保守余量。
> 离线 oracle 与运行时实现的共同口径见构建契约 §4.2e。GPU 侧把 `|proj11| * viewport_height * 0.5`
> 以 16.16 定点写进 `ClusterWorkItem.view_error_scale`，正交经 `kClusterWorkItemFlagOrtho` 走无分母分支。

**阶段 C 的闭包范围（2026-12-03 决定）**：CPU 参考实现与 GPU kernel **都**在逐组相机判定之后执行
向粗侧的单调闭包，再套用 §8.2 的 flat 选择规则，并跑 §6.18 的合法替代审计。闭包算子单调且只增不减，
其最小不动点唯一，因此「工作表法」与「按 depth 逐层扫描法」结果逐位相同 —— 两侧可用不同实现互相印证。
统一阈值路径下闭包恒为 no-op（`flips == 0`），这本身是一条断言。阶段 D 的层次遍历是否可省去闭包，
须在 D 用对拍单独确认，不在 C 提前假定。

### 8.2 cut 判定

先计算每个实例/group 的 `needs_finer`，terminal group 恒为 true。采用参考 group 契约时，cluster 被选择的条件为：

```text
needs_finer[owner_group]
    && (refined_group 不存在 || !needs_finer[refined_group])
```

含义是：当前组不能再被更粗表示替代，同时该 cluster 所替代的更细组已经允许使用粗表示；原始叶没有 refined group。

**该公式以 group 构建契约为前提**：必须验证误差与覆盖关系使其形成有效 cut。不能对任意自建 DAG 填两个 ID 后就认为上述公式天然无裂缝、无重复。

相机逐组空间阈值可能破坏链上判定的单调性；实际生成 cut 前须按 §0.3 沿消费关系传播必要的细化要求，并与显式 M(g)/R(g) 合法替代 oracle 对拍。禁止使用包围球猜测 cluster 父关系或把链反转修补仅作为报告指标。

初版先实现全组/cluster 扫描的 CPU oracle 与 GPU 参考选择。此路径清晰但最坏工作量为实例数乘资产层级规模；它是正确性基准，不应作为超大模型的最终性能承诺。

### 8.3 加速选择

参考实现的 per-depth BVH 森林可以跳过整段不需要的 group；叶节点仍执行上述 cluster 判定。BVH 遍历不改变 cut 定义；被跳过子树必须由保守 bounds/error 证明可跳过。

GPU 使用有界队列或固定栈遍历，明确最大深度、队列容量、每节点工作量及 continuation。多根森林全部进入候选，不只处理最粗层根。防重复 enqueue，不把空间 BVH 当作细粗父子关系。

优化结果必须与全扫描 oracle 等价。先实现后者再加 BVH，避免同时调试构建、选择与遍历三个问题。

## 9. 压紧列表、绘制与容量

### 9.1 两层输出

1. `PartInstance`：一次可见候选 Part 的实体 generation、Geometry、Part 身份、变换/材质/自定义数据引用。
2. `SelectedCluster`：该帧该视图选中的 cluster 与 PartInstance 引用，可跨多个 depth。
3. `VisibleCluster`：从选中集合经过对应 pass 的可见性测试得到的压紧输出。

逻辑选择与可见性列表分开，防止 HZB 改变细粗替代关系。已被实体/Part 粗剔除的实例无需生成选择，但其保守 bounds 必须覆盖所有表示。

原 `MeshletWorkItem` 的“实例+连续范围”契约不适合可变、非连续的混合深度集合。定义新的单-cluster 工作项，至少包含 `instance_row`、全局 `descriptor_row`、Geometry/Part 的稳定身份引用；depth/refined 信息可从共享 metadata 读取，不复制几何。

### 9.2 批次和间接命令

- 不再使用 `(Geometry, LOD)` 分桶。保留按 pass、材质管线、Shading Group、拓扑/decoder 兼容性的批组织，在批内压紧单-cluster 项。
- 每个 mesh workgroup 绘制列表中的一个 Meshlet，通过工作项获取 Geometry 顶点、变换和材质。一个批可以有多个 Geometry 和不同实例，但 shader 必须逐项使用正确资源，不能继续假设 `gl_DrawID` 唯一决定几何。
- 初版优先 **compute 选择/剔除/压紧 + 直接 Mesh dispatch**，Mesh shader 读 visible 列表；复用现有解码与写出逻辑，移除这条路径对原 Task 连续范围 payload 的依赖。
- 原 Task 的 frustum/cone/HZB 与诊断能力需迁移/抽取到 compute 消费链，不可因改派发而删除已有剔除能力。以后是否保留 Task 作列表消费优化，可另测，不作为首版必要双路径。
- compute finalize 单写者根据压紧计数生成命令，mesh shader 对尾组和空列表显式判界；不能让多个实例覆盖同一个 `groupCountX`。
- Vulkan dispatch 数量必须满足设备各维度和总工作组限制；超限用有界分段命令和显式列表 base，验证空批、尾段、间接 count 上限。
- 原 draw root 的每批常量与新的逐项数据职责要重新界定，材质实例索引、地址、阴影状态不能串用。Direct 批走其原有契约，不混入新列表命令。

### 9.3 分配与溢出

精确计数+前缀和或有界原子 append 均可，但容量必须覆盖实际最大 cut 和可见输出。不能按“平均每实例只选几个 Meshlet”估算。

初版可使用保守上界 `候选实例数 × 该 Geometry 所有 cluster 数`，但会较大；更紧的上界须离线/CPU 验证。叶数量不是未经证明的任意 cut 最大数量。

逐帧 selection queue、group 判定位、selected/visible 列表、计数和间接命令均有容量、overflow 和完成状态。发生溢出时，不提交该批截断结果：报告并使用明确可验证的失败策略；是否重新分配重跑在实际执行流程中设计，不能留半幅正常图。

所有缓冲属于世界/帧槽/视图或输出流，多个世界和在途帧不可复用可写区域。

## 10. 深度、HZB、阴影与调试

### 10.1 一帧一次选择

在各主视图阶段开始前确定当前帧 cut，冻结 Geometry 资源、选择参数和相关变换快照。EarlyDepth、LateDepth、最终颜色和普通 DebugView 引用同一 cut，不能分别重新选出不同三角形。

两阶段剔除可以改变 Early/Late 的可见性结果，但不可重新简化或变更 cut。Early 已绘制项、Late 待测试项、最终颜色项的集合和去重必须成体系设计；MainLate 不能丢掉已判定但 Early 未画的候选。

### 10.2 历史

历史身份至少区分世界/视图、实体 generation、Part、Geometry 资源 generation 和 cluster ID。不同深度不是相同 cluster；不能把原 Part visible 位直接当作新 cluster 已可见。

初版 cut 变化或资源 generation 变化时，使受影响实例的 cluster 历史失效，按未确定可见性进行保守验证；不存在历史不等于不可见。跨帧迟滞暂不做，先验证阈值附近切换画面和双阶段正确性。

### 10.3 阴影

首版阴影使用原始叶集合或既有显式模型阴影代理，不把主相机 mixed cut 直接用于所有级联。必须接通该策略的实际 Mesh/Direct 消费链、帧槽和实例列表。

后续若实现阴影局部 LOD，按光源/级联投影独立选 cut，并设计接缝和投影误差；不擅自扩大初版范围。

### 10.4 DebugView

- GeometryID 在同 Geometry 的所有深度保持一致。
- MeshletID 对选中的 descriptor 着色，颜色随 cut 改变是预期。
- 建议增加 cluster depth / group 判定的诊断输出，用于证明同 Geometry 的近细远粗，而不是只看帧率。
- `CullIdentity` bypass 固定原始叶集并绕过原有空间剔除/LOD；说明这不是正常 mixed cut 图，身份解码包含必要 generation。
- 诊断开关关闭不影响新渲染功能，输出错误也不能伪装成功。

## 11. 运行时构建清理与资源发布

移除 `GeometryCreater::Create()` 自动 Meshlet 构建及生产运行时不再需要的 meshoptimizer 链接。依赖该路径的示例改为新格式离线资产或明确走 Direct；不得留下加载缺数据时自动切分的隐藏路径。

Geometry、Part、shader 构建请求、SSBO 地址、WorkItem、BufferGen 与 C++/GLSL 布局统一更新；旧单范围字段/生成镜像不为兼容而保留。资产发布和行池回收使用现有 GPU 在途生命周期机制，不同步地释放新 DAG 或 descriptor。

当前 GLTFConvert 是独立子模块，实施需分别管理工具与主仓库变更及资产重转换，不覆盖用户未提交内容。文件 ABI 规格在双方保持一致，遵循 HGL 与日志规范。

## 12. 分阶段实施计划

### A. 固化构建契约与参数

**状态：A 的契约和参数基线已完成；后续生产接线仍需对拍 ABI 与生命周期。**

1. [x] 读取并核对当前 `clusterlod.h`、meshoptimizer API 和许可证；确认组关系、停止语义及 BVH 森林结构。
2. [x] 定义当前资产 schema、共享表、候选/输出工作项及参数/统计口径；资源 generation 和实际消费链在 C/E 继续落实。
3. [x] 同步 CLI/GUI/核心接口和校验；R6 已处理 GUI 保持状态与深度/误差语义，R7 已删除旧格式回退。

**验收**：参数语义一致；零深度合法；误差和三角形目标冲突能定位；工具不提供历史格式回退。

### B. 离线 DAG 与 CPU oracle

**状态：离线基线与审查修复已实现，允许推进 C；真实资产混合 LOD 边界及画面仍待 D/F 验收。**

1. [x] 实现叶 Meshlet、邻接组、边界锁/对拍、简化粗 cluster 和近似误差；R1/R2 已知反例修复已落地，不宣称严格误差上界或普遍无裂缝。
2. [x] 实现当前格式导出/读取、加载侧校验及小型手工 DAG；R3/R4/R5/R7 修复已落地。
3. [x] 实现离线 CPU 全扫描 oracle、合法替代与裁剪回归；与生产 GPU 的相机 cut 对拍属于 C。

**基线验收**：叶集重建、坏文件拒绝、已有替代与边界回归通过；**剩余整体验收**：真实资产混合深度的细粗覆盖与接缝，由 C/D/F 补齐。

### C. GPU 共享表与参考选择

**状态：C1/C2、相机逐 group 选择、共享池真实/非零基址、工作项生成与容量/溢出/探针帧槽、§6.23 运行时阈值矩阵（W1–W7）已实机闭环；C4 生产提交凭据与资源所有权尚未通过，生产接线暂停。**

> 生命周期安全轮（S0–S5-A，本轮）：运行期单资产卸载/替换已改为 fail-closed（拒绝并计数，行号与对象都保留到关闭静默点）；「行号对外可见 ⇒ 几何已发布」由 `Geometry::GetPublishedGeometryID()` 变成结构性约束；提交凭据链（token 产生 → tracker 判定 → 事务绑定 → 选择槽退役）已由 `TestSubmissionEvidenceChain` 固定；对象寿命与池行 pin 已分开验证（含 Primitive 注册表先于几何注册表清空）；选择流接线前提已确认（compute pass 走既有 `FramePassScheduler::AddComputePass`，在 `BeginRendering` 之前录制）。**C4-B/C 仍未完成**：选择槽尚无生产实例，有界退休与热卸载都未实现，本轮不声称 R4 完成。
>
> 本机真实设备复验（AMD Radeon RX 6700 XT）：
> - `GPUDrivenCull` 生产路径 120 帧 + Khronos validation + 同步校验 **PASS**（无 hazard/VUID/SYNC-HAZARD）；复现命令见 `example/Culling/GPUCullSyncValidation.cmake`。该脚本原先缺少 `VK_LOADER_DEBUG`，在干净机器上会把「日志没打印」误报成「validation 未启用」，已在本轮修复。
> - `ClusterCutProbe` **PASS**：5 档阈值 + §6.23 十七档阈值矩阵 + 5 例相机档 + 批次/多基址/生成链（精确/富余/溢出/非法）与 CPU 参考逐 ID 相等；提交侧报告 `two-slot fence reuse + immutable token verified`。
> - 新增 `TestSubmissionEvidenceGPU`（41 项，真实设备）：token 产生、伪造凭据拒绝、fence 环复用（含 `SubmissionEvidence` 租约语义），以及驱动失败/不可判定/预留失败三个注入分支的 Failed/Unknown/NotSubmitted 分类与命中计数。
>
> 生产接线仍缺的**事实**（不是判断）：生产树中没有 cluster 候选来源（没有 part instance 表，只有探针内有），因此 S5-B 需要先建候选生产与选择缓冲 owner，才能把 `ClusterSelectionSlot` 实例化进 `WorldRenderRunner`。

1. [x] 上传共享 group/cluster 全量表，更新地址及 BufferGen 布局；W3 真实基址、W4 两个 Geometry 的非零不同偏移已对拍（§0.12h）。
2. [x] 生成实际 PartInstance（W5 `ClusterWorkItemGen` + 逐实例 LocalToWorld），GPU 按相机/group 全扫描判定、传播闭包并压紧 selected 集；W6 把 `gen → NF → 闭包 → cut → 回读` 接成一次探针提交（契约 §4.2h）。C4 拆分见 §0.1b。
3. [x] 相机及生产共享池路径与独立 CPU 合法替代 oracle 按稳定 ID 比较完整集合；§6.23 阈值矩阵（17 档）与远/近相机极值已在真实硬件全绿（W7，契约 §4.2i、本文 §0.12j）。
4. [x] C4-A：`DeviceQueue::Submit()` 成功时原子生成不可变 submission token，并由 RenderTarget 保存“最近一次真实 queue submit”。（真机 `submission evidence` 通过）
5. [ ] C4-B：生产选择流只 `Prepare/Record/BindSubmission/Retire`，不得创建 queue、提交或 reset 生产 command buffer。**契约层 `ClusterSelectionSlot` 已完成；三核录制封装与 WorldRenderRunner 接线未完成。** 本轮补证据：选择核可复用既有 `AddComputePass` 通道（compute 在 `BeginRendering` 之前录制并自行返回），`ClusterSelectionSlot` 不持有 queue/buffer/提交；但生产树中该槽**尚无实例化**，因此接线与真实 token 绑定仍未开始。
6. [ ] C4-C：完成 Geometry 全量资源的 quiesce/关闭门禁；未实现热卸载前禁止运行时替换已发布 Geometry。**Shutdown quiesce 与基址行写失败硬报错已完成；延迟退休事务、generation 与热卸载拒绝未完成。** 本轮把「延迟退休」明确**不做**：运行期一律 `ReleaseDeferred(UINT64_MAX)` 钉住，只有关闭静默点回收；对象寿命（注册表持有）与行号 pin 已分别验证。

**验收**：多个实例选择不同 cut，资产不复制；终止区域保留；近裁剪面仅影响相交局部区域；溢出可观察。**探针级已达成**（§0.12h–§0.12j）；**生产 C4 未达成**：选择流仍无生产实例与真实 token 绑定，Geometry 的延迟退休/行回收按本轮决定继续不做（保持 pin），因此 §0.1b 里依赖有界退休的条目仍不满足。C4 门禁见 §0.1b；满载分段、多 Part/材质/世界与真实绘制画面仍属 C5/D。下一阶段若要打开热卸载，必须先补齐对象寿命租约、录制租约与多提交证据（本轮 S3-B 因无生产 owner 已并入 S5-D）。

### D. 单-cluster 渲染链

**状态：未完成。**

1. [ ] 迁移可见性剔除到 compute 列表链，生成 visible 集和有界间接命令。
2. [ ] Mesh shader 逐项读取资源/实例/材质，删除该路径对连续范围及 Geometry+LOD 桶的依赖。
3. [ ] 接通阴影叶集合、DebugView、程序化 Direct 及运行时构建清理。

**验收**：同一巨型 Geometry 画面近细远粗，材质/变换正确；空列表与尾段安全；生产运行时无简化/切分入口。

### E. 帧一致性与 BVH 加速

**状态：未完成。**

1. [ ] 冻结当前帧 cut，接通 Early/Late、深度/颜色和历史失效。
2. [ ] 引入 per-depth BVH 森林/有界遍历，输出与全扫描 oracle 等价。
3. [ ] 验证队列、根列表、分段派发、multi-world 和资源 generation。

**验收**：HZB 开/关无漏画；cut 切换无陈旧历史误杀；加速只减工作量不改选择结果。

### F. 资产重转换与端到端验收

**状态：未完成；R7 已本机迁移使用中的仅叶资产，带粗层的最终资产与可复现发布仍待完成。**

1. [ ] 重转换用到的示例/测试资产，不保留双格式载入器。**使用资产的格式迁移前移至 R7**；本阶段复核最终渲染版本及资产全集。
2. [ ] 更新工具、资产、渲染、诊断文档，记录参数和实际构建报告。
3. [ ] 测量构建耗时、资源占用、选择/剔除耗时、选中/可见三角形和图像质量。

**验收**：下节必测用例通过；不以源码匹配、CPU oracle 或编译通过替代真实 GPU 画面验证。

## 13. 必测用例与通过条件

| 范围 | 必测内容 |
|---|---|
| 参数 | 深度 0/上限/越界、无效比例/误差、严格目标未达、Meshlet 开关冲突，GUI/CLI/API 等价。 |
| 构建 | 小网格、巨型网格、断开区域、薄片、不能继续简化的组、非均匀终止深度、原始叶完整重建。 |
| DAG/cut | 可手工枚举的多对多替代；terminal、共享 refined 关系、所有极端阈值；无重复、无未表示区域。 |
| 边界 | UV seam、硬边、材质接缝、开放边和相邻区域混合深度；边链/T-junction 检查及斜视角 GPU 截图。 |
| 文件 | 缺段、未知格式、无环/引用错误、截断、偏移溢出、非法 local index、NaN/Inf、无效 bounds 均明确失败。 |
| 局部选择 | 单个超大 Geometry 的近远两端同时细粗；相机进入模型整体 bounds 不使远端强制最细；透视/正交、FOV、分辨率、剪切/负缩放。 |
| 多实例 | 同 Geometry 两实例不同 cut，多 Part、多材质、多世界；共享资源行不随实例数增加。 |
| 加速 | BVH 全根、多个深度森林、队列满、深度上限；选择集合与全扫描 oracle 等价。 |
| 绘制 | 非连续 descriptors、多个 Geometry、空批、尾组、设备 dispatch 限制及分段；材质/变换/实例身份一致。 |
| 帧与历史 | cut 改变、HZB Early/Late、深度与颜色、实体复用、资源热重载；无重复补绘和陈旧遮挡。 |
| 功能开关 | 禁用 LOD 绘制叶集；CullIdentity 输出叶身份；阴影策略明确；无 mesh shader 的 Direct 使用原始索引。 |
| 离线-only | 运行时无构建调用/依赖；程序化几何不触发 Meshlet 构建；所有使用层级的资产来自 GLTFConvert。 |

**C4 收口后的覆盖状态（2026-12-03）**：`DAG/cut` 行的「所有极端阈值、terminal、无重复、无未表示区域」已由离线
oracle（§6.23）与运行时矩阵（契约 §4.2i）**两侧独立实现**覆盖；`局部选择` 行的近/远同一 Geometry 混合深度、
相机进入整体 bounds、透视与分辨率档已通过（§0.12h），**剪切/负缩放与非均匀缩放已由 C3 仿射判据与合成用例覆盖（生产 L2W 快照仍待 C5）**；`多实例` 行只覆盖了
同资产双实例与双 Geometry 批次（多 Part/多材质/多世界待生产接线）；`边界` 行的接缝对拍是构建期判据（§6.24），
其斜视角 GPU 截图与 `绘制`/`帧与历史`/`加速`/`功能开关` 行随 D/E 补齐。

GPU 图像验收至少保存近/中/远局部、接缝放大图、depth 可视化和叶集基准；统计每个区域的实际 selected/visible cluster 数。误差阈值是近似质量目标，报告中必须说明材质/轮廓误差，而非只给三角形减少比例。

所有 GPU 示例/探针预设有限帧数、超时、自退出条件；超时检查并终止对应进程。超过较长阶段的实施应记录阶段起止、命令、结果与阻塞，禁止无输出重复等待。

## 14. 主要风险与取舍

1. **组边界正确性优先于三角形目标**：边界保护导致部分组无法简化属于正常结果，不可强行破坏接缝。
2. **DAG 不是普通树**：必须遵循组共同判定，不使用简单逐 Meshlet 距离替换。
3. **累计误差是近似指标**：需核对构建器合并方式、属性权重和投影，不宣称严格视觉上界。
4. **列表内存随实例数增长**：只读层级共享不消除每实例选择/可见项，显存预算和最坏情况要计算。
5. **超大模型必须有加速选择**：全扫描先做基准，BVH 等价验证后才用于性能目标。
6. **compute+mesh 改造真实管线**：要迁移 Task 的剔除与诊断、材质/实例寻址和同步，不是只加一个 LOD shader。
7. **统一新格式和重转换**：不保留旧资产读取和旧单范围兼容字段；版本只用于验证当前 schema。
8. **Release 构建的图像基线只能钉尺寸/格式/distinct**：像素级 FNV 锚定值只在 Debug 成立（`[XXXSELF]` 的口径说明如此，实测 Release 摘要与 Debug 锚定值不同）。无回归判定以 `[XXXSELF] PASS` 为准并记录实测 `fnv1a64` 供后续 A/B，不得把 Release 的摘要漂移当作回归，也不得用 Debug 常量放行 Release。

## 15. AMD DGF（Dense Geometry Format）实施记录（2026-12-15）

- **定位**：DGF 作为 Standard Meshlet 之外的第二几何编码（`MESHLET_FORMAT_DGF=1`），全平台光栅主路径由 GLSL 460 软解 `decode_meshlet_dgf.glsl` 完成；`VK_AMDX_dense_geometry_format` 仅用于设备能力探测与未来 RT BLAS 加速钩子，不改变光栅路径，当前 RX 6700 XT（无扩展）正常运行。
- **SDK 迁移**：DGF-SDK v1.2.0（`d97e464`）迁至根仓库 `3rdpty/DGF-SDK` 子模块；GLTFConvert 直接编译 `DGFLib`/`DGFBaker` 静态库，避免其 external meshoptimizer target 重名。
- **离线烘焙**：`dgf/DgfClusterCodec` 强制 **1 Cluster = 1 个 128B DGF 块**；块硬上限 64V/64T，但前向缓冲位预算 768bit，离线 DGF 聚簇上限收紧为 **16V/16T** 防止 DGFBaker 按 SAH 拆多块。Geometry v5 + `cluster_header.format_version=3` + `flags bit0=DGF`；DGF 只写 `cluster_dgf_blocks`（禁止 `cluster_triangles`），`cluster_vertices` 改为全块解码顶点的几何属性映射表。
- **运行时数据面**：`DgfBlockRow`（128B）→ `GlobalSSBOType::ClusterDgfBlockPool`（ArenaRangePool 连续区间）；`ClusterGeometryBaseRow` 扩为 64B（`dgf_first` + `reserved[3]`，`flags bit1=DGF`）；`GlobalAddresses` 增 `addr_cluster_dgf_block_pool`（160B ≤ 单槽步长 192B）。
- **加载与上传**：`GeometryLoader` 升至 v5，读取 DGF 段并在常驻快速安全门校验互斥段、descriptor format/flag、块头计数一致、块头合法性与总三角形数；`VKGeometry` 全链路接入 DGF 池的申请/写入/回滚/Pin/退休释放。
- **GPU 软解**：`decode_meshlet_dgf.glsl` 移植 HLSL `DGFDecompression.hlsl`（头解析、`DgfControlScan`、`DgfExtractBits`、`DgfDemuxIndices`、`DgfGetVertex`）；`meshlet_64.mesh` 按 descriptor `geometry_format` 分派，DGF 顶点位置由块内解码覆盖、属性由 `cluster_vertices` 映射读取、拓扑由 `DgfGetTriangle_BitScan_Lane` 解码。注意 AMD 驱动对大型内联向量扫描代码敏感，`DgfScanIsFirstLane` 使用标量循环以降低寄存器/代码体积，已实测通过。
- **验证结论（本机 Release）**：`verify_meshlets.py` 含 DGF 用例通过；`LoadModel` 异步加载 DGF `ABeautifulGame` 进入 scene ready 并渲染；与 Standard 同帧对比，模型区域 94,795 像素中 80,711 像素有量化差异、82.6% 模型像素差异 ≤ 32/255（整帧最大 RGB 差 0.872，平均 0.0043），棋盘格/棋子拓扑与轮廓一致；同步/异步加载均无报错/设备丢失。核心单测 `TestGeometryRetirement`、`TestClusterSelectionAbi`、`TestClusterUploadRows`、`TestWireContractGPU`、`TestGPUModelTemplate`、`TestGeometryStagingUploadGPU`、`TestGlobalSSBORowRange`、`TestDgfCapability`、`ShaderResourceSchemaRegressionGate` 全部通过。
- **硬件能力日志**：`[DGF] extension=0 feature=0 usable=0 device=AMD Radeon RX 6700 XT`。未来 RT BLAS 接入点：扩展与 `denseGeometryFormat` 同时为真时，可用 `VK_BUFFER_USAGE_2_COMPRESSED_DATA_DGF1_BIT_AMDX` 创建 DGF 块缓冲，并构造 `VkAccelerationStructureDenseGeometryFormatTrianglesDataAMDX` 直接引用同一 128B 块区间；缺失时继续使用现有顶点/索引/软解路径，不阻塞光栅化。
