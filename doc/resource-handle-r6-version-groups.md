# R6-F 版本组登记准入与候选资格矩阵

状态：**旧未认证合组入口已封堵；复合资源版本试点尚未放行**。本文件记录
`r6-group-contract`、`r6-group-holds`、`r6-range-block`、`r6-version-groups`
与 F0/F1/F2 修订后的边界；旧「合组已可用于生产」的结论不再成立。

## 1. 已确认的安全边界

- `ResourceVersionGroup::Seal` 只校验本地清单（非空、无重复、无自引用），
  不能证明所有权、全局唯一或成员独占。
- `ResourceUseSet::AddGroupUse` 与 `ResourceVersionGroup::Hold` 已改为在任何
  槽位/事务/索引副作用之前返回 `Rejected / version-group-unauthenticated`，
  并清空输出租约。Seal 成功、同一集合、无索引、成员无索引均不是豁免。
- 普通 `AddUse` 仍逐项登记、逐项闭入与查询；Range/Block 保持双身份双登记。
- 运行时失败禁止从复合模式降级为逐项模式；模式只能在版本发布前确定。

## 2. 候选资格矩阵（f2-matrix）

「一起销毁」不等于「同生共退」：前者只说明 Close/Shutdown 会遍历同一批资源，
后者还要求成员在发布后不可独立释放、重绑、覆写或换绑所有者，且非托管内存
没有逃逸到其他所有者。

| 候选 | 是否一起销毁 | 是否满足同生共退 | 关键 blocker / 边界 | 结论 |
| :-- | :-- | :-- | :-- | :-- |
| `DynamicMeshRenderPipeline::Version` | 是：五成员由版本共同 Close/Forget/Destroy | **待证明（f2-ownership）** | 版本含 `position_vab/color_vab/ibo/command_buffer/task_buffer`；共享 `draw_count_buffer_` 与行号不得并入。需证明 BufferOwner 独占、上传完成、无裸地址/业务层独立管理权逃逸、`*slot = version` 不发生浅复制双回收、回池换代不发旧凭据 | 唯一试点候选，未通过证明不得接入 |
| `GPUCullSystem` 输出（`CullOutput`） | 是：`Shutdown()` 统一 `retire_buffer` 循环 | 否（按阶段/帧槽复用） | 输出按 Early/Late、主/阴影、历史与帧槽划分；同一物理/逻辑输出在帧槽间复用，版本边界不是单一线性寿命。R5 又使空结果按代际发布、meshlet 链按需跳过 | 不迁移；仅评估 |
| `InstanceRenderPipeline` 材质/实例页（`FrameInstanceMaterialPage`） | 是：批次重建/关闭遍历释放 | 否（按需页与帧槽） | `material_rows_slots` 按 pass kind 按需生成并复用；存在 `WriteDeviceBuffer` 按需写入、批次纹理份额与帧槽重绑定；R5 `PassRequiresMaterialRows` 只决定是否生成 | 不迁移；仅评估 |
| `BufferRangePool` Range/Block | 底层 Block 最后销毁 | 否（Range 可独立退休） | 同一 Block 可被多个 Range 复用；RangeA 释放后 RangeB 仍可独立绑定，Block 必须等全部 Range 收敛后才销毁；每次绑定同时登记 Range 与 Block 两个身份 | 保持双身份双登记，不可合组 |

## 3. Range / Block 独立证明（保留）

`BufferRangePool` 保持 Range 逻辑身份 + Block 物理身份双登记（见
`src/Vulkan/buffer/BufferRangePool.cpp`），`TestBufferRangePoolGPU` 覆盖：

- 同 Block 两个 Range 共享同一物理身份、但逻辑 Range 身份不同；
- 非对齐子范围、零长度、越界起点、超长尺寸的 BDA/描述符绑定全部拒绝且不写出地址；
- Range 关闭准入后立即拒绝新 BDA/描述符绑定；
- RangeA 退休并回收后，同 Block 内 RangeB 仍可独立绑定且描述符偏移正确；
- RangeA 释放与 RangeB 复用不重建 Block（`block_creations==1`）；
- 全部子范围关闭且用途收敛后范围表清空；随后 `Shutdown(false)` 在**不依赖
  `proof_all=true`** 的情况下按用途证据成功关闭并销毁底层 Block。

## 4. F0/F1 反例与回归

F0 在当前旧入口上实测并记录了以下问题：

- 成员已声明完整覆盖、仅由组持有：`Query(成员)` 为 `Empty`，真实
  `BufferManager` 静默泵动销毁成员 A（`TestBufferC03Evidence` F0 断言失败）；
- 同组键不同成员清单可在两个集合分别登记成功；成员已有完整覆盖或独立用途时
  仍可建立组持有；组持有阻止成员独立释放但身份查询看不到组；
- 同事务不同 holder 下，组键 G 写与成员 A 读双向均未被判冲突
  （`TestFrameSubmission` F0 断言失败）。

F1 后的回归固定为：

- `TestResourceVersionGroup`：未认证 `Hold`/`AddGroupUse` 在无索引、有索引/事务、
  参数不完整时均拒绝，租约/槽位/组保护/索引/事务引用零残留；普通 `AddUse`、
  闭入拒绝、独立释放、覆盖回收与普通 secondary 合并保持原语义；
- `TestBufferC03Evidence`：旧组拒绝后，普通缓冲按既有证据规则退休且恰好销毁一次；
- `TestFrameSubmission`：未认证合组拒绝且普通同键 Read∩Read/读写拒绝对照不变。

旧的「16 成员合组收益」断言已移除：入口被拒后不存在可计入的生产收益，
100% 安全性来自未开放该路径，而不是性能门槛。

## 5. 后续准入条件

只有 F2 所有权证明、F3 管理侧真实版本身份与权限、F4 生命周期核心、F5 状态/
故障/并发验证全部通过，才允许在 F6 为 DynamicMesh 接入唯一受控试点。试点需在
发布前选定模式，Proof 不足时保持逐项默认并记录阻塞，不得放宽标准。

当前进度：F3 的管理侧核心（`ResourceVersionAuthority`：槽位代际身份、不可伪造
凭据、成员封存、认证读取、关闭/收敛回收）与 F4 的发布/撤回/事务绑定/Secondary/
重试回收核心已实现；DynamicMesh 的 `Version` 已改为 move-only，消除
`*slot = version` 浅复制。F5 核心验证已加入 `TestResourceVersionGroup`
（192 项通过）：多集合共享读取、非法写/成员独立访问拒绝、未提交/持有阻止回收、
发布覆盖失败重试、关闭失败重试、索引登记失败回滚、并发登记与关闭线性化、
旧代际凭据重放拒绝。**F6 DynamicMesh 生产接线、F7 端到端测量/回归与 F8 交付
尚未实施；生产仍全部走逐项登记，未开放复合模式。**

F6 首批接线（`320fe550f`）：DynamicMesh 已加入发布前 `VersionUseMode`（默认
`PerItem`，已初始化/已有版本后拒绝切换）及复合版本的创建、认证读取、关闭/回收
分支；默认逐项模式的 `TestDynamicMeshGPU` 仍为 396 项检查/2 项既有 `RenderTo`
失败，与接线前一致。复合模式的 CPU/GPU 专用验证、回池/关闭故障场景与 F7/F8
尚未完成，不能据此宣称试点通过。

## 6. DynamicMesh 五成员所有权审计（f2-ownership）

审计对象：`src/ecs/support/dynamic/DynamicMeshRenderPipeline.cpp` 中
`Version` 的 `position_vab`、`color_vab`、`ibo`、`command_buffer`、`task_buffer`。

| 检查项 | 结论 | 代码证据 / 边界 |
| :-- | :-- | :-- |
| 成员创建归属 | 通过（受控） | `CreateVersion` 内由 `device_->CreateVertexAttribBuffer`、`CreateIndexBuffer`、`CreateSSBO`、`CreateINBO` 独占创建；策略均为 `CPUVisible`、共享模式 `Exclusive`，不进入业务侧句柄表 |
| 上传/写入完成 | 通过 | VAB/IBO 通过 `TypedArrayView::Write/WriteData` 同步写入；command/task 通过 `Map` 直接写入后 `Unmap`；不存在异步上传队列完成窗口。创建期间 `DeclareVersionUseCoverage` 最后一步才声明覆盖，失败路径 `discard()` 回收池与行号 |
| 载荷不可换绑 | 通过 | `BufferOwner::BindObjectHandle` 仅允许一次绑定；`BufferObjectRegistry::RegisterBufferObjectIdentity` 绑定失败会撤销登记，拒绝异值重绑 |
| 生命周期别名 | 通过（受约束） | 业务层不暴露五个指针；`GlobalSSBOBufferRegistry` 的 `row_id` 只保存参数/BDA/包围盒，行号不并入版本，且只在版本全部成员用途收敛后归还；共享 `draw_count_buffer_` 是管线级资源，不并入版本 |
| 回池边界 | 通过（需新身份） | `RecycleVersionResources` 仅在 `PumpRetiredVersions` 确认 `VersionUseIsRetired` 后执行；池上限 8，超限直接销毁；同一 `BufferOwner` 从池复用时会保持旧载荷身份，因此复合版本身份必须按版本新签发且旧凭据不可重放 |
| 所有权转移纪律 | 待 F4 修正 | `CreateVersion` 末段存在 `*slot = version` 浅复制；当前局部 `Version` 析构为空，无即时双重回收，但必须在 F4 改为明确移动/移交，避免后续加析构后双重回收 |
| 共享资源排除 | 通过 | `draw_count_buffer_`、`identity_l2w_*`、`row_id` 行号与命令中的 `geometry_id` 不并入版本；版本内读取仅覆盖五个成员 |

资格结论：**五项可作为试点候选，但 F3 必须签发真实版本键与凭据，F4 必须消除浅复制并实现
模式在发布前固定、失败不降级的生命周期核心；未通过 F3/F4/F5 前不得接入生产。**

## 7. 逐项基线（f0-baseline）

- `TestDynamicMeshContract`（Release，纯 CPU）：41 项全部通过；当前只覆盖
  `DynamicMeshData` 的格式、校验、原子发布与合并，不覆盖管线版本生命周期。
- `TestDynamicMeshGPU`（Release，真机）：396 项检查，**2 项既有失败**
  （`[DynamicMeshGPU] RenderTo 失败`），在启用试点前按基线债务单独跟踪，不作为
  新路径通过的证据。
- 版本构造与回收路径：`CreateVersion` → `DeclareVersionUseCoverage` → `Render`
  逐成员登记读取 → `ScheduleVersionRetirement` → `PumpRetiredVersions`
  (`VersionUseIsRetired`) → `RecycleVersionResources`；`Shutdown` 存在终态
  `terminal_close_proof` 豁免路径，F6 必须保持普通关闭仍走用途证据检查。

## 8. 试点性能对照方法（f7-method，冻结）

在 F6 接线完成前冻结以下 A/B 协议，不得在看到结果后改负载或口径：

- **构建与设备**：同一 Release 构建、同一设备/驱动、同一分辨率与帧率上限；
  两模式由同一受控开关在发布前选择，交替按 ABBA 顺序运行，避免温升/缓存偏置。
- **固定负载**：
  1. 稳定绘制：16 个动态网格，每个 3072 索引（16 组），连续 300 帧；
  2. 频繁重建：每帧重建 1/16 的网格，连续 300 帧；
  3. 回池复用：固定容量循环替换，覆盖池满与对象复用，连续 300 帧；
  4. 多帧在飞：3 帧提交在飞时执行替换、删除、关闭重试。
- **预热与样本**：每轮 30 帧预热丢弃，取 30 轮×300 帧原始样本；失败或验证层
  报错即整轮作废并记录原因。
- **统计口径**：每轮先算帧级耗时，再报告所有轮次原始样本、样本量、中位数、
  P95、P99 与最小值/最大值；同时报告均值的 95% 置信区间。
- **分项计时**（不可合并掩盖回退）：构建（CreateVersion/覆盖声明）、录制
  （Render 用途登记/事务冲突检查）、退休泵动（含闭入/查询/回收）、内存峰值、
  实际用途槽、事务引用数、索引登记/查询/Forget 次数、GPU timestamp；
  `draw_count_buffer_` 等共享资源单列，不折算为版本身节省。
- **判据**：仅当正确性/并发/故障全部通过，且目标负载的中位数与 P95 均较逐项
  基线改善至少 2%、P99 不回退超过 1%、两模式置信区间不重叠时，才在 F8 建议
  启用；任一项不满足或出现回退，保留逐项默认，不扩大范围。GPU 时间不可用、
  样本不足或设备异常一律记为阻塞，不以 CPU 微基准替代。