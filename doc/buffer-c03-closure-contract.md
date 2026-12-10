# Buffer C03 闭入、用途证据与关闭契约（第三轮）

历史分析见 `doc/buffer-managed-lifecycle-repair-handoff.md`（不改写）；身份定义见
`doc/resource-identity-contract.md`。

> **阅读方式（重要）**：本文第 1–7 节是**设计目标**，不是当前实现已达成的结论。
> 实现与目标的偏差集中在第 8 节，只有第 8 节为「仍开放」的条目才有资格作为
> 结论引用。任何一节都不得仅凭本文文字或测试通过数断言某项缺陷已闭合。
> 本文曾把 G8「锁序与索引寿命」记为已关闭、把几何池记为已受保护、把兼容入口
> 记为已全面 fail-closed、把静默期记为不会提前释放；这些断言均**已撤回**，
> 详见第 8 节。

## 1. 权威分工

| 事实 | 唯一权威 | 不承担 |
|---|---|---|
| 托管身份、份额、退休意图、依赖闭入 | `BufferLifecycleBook` + `ResourceDependencyGraph` | 不判 GPU 完成，不销毁载荷 |
| 单个命令单元的用途 | `ResourceUseSet` | 不产生提交序号，不决定物理销毁 |
| 提交与完成证明 | `DeviceQueue::SubmitDetailed` + `SubmissionTracker` + `GpuSubmissionToken` | 不解释资源语义 |
| 物理退休与载荷销毁 | `BufferRetireRing`（`ResourceRetirementRing`） | 不检查份额/依赖/用途，由调用方保证 |
| 按本体身份聚合用途 | `ResourceUseIndex`（只读索引） | 不复制 token、不推进状态、不新增第二权威 |

`FrameSubmission` 仍是帧事务的权威；`ResourceUseEvidence`、`BindTransaction`
**当前不是生产权威**，不得据其宣称闭环。

## 2. 身份

- 托管身份：`BufferHandle`（`BufferTag` 槽表域）。
- 本体身份：`BufferOwner::GetResourceIdentity()`（`BufferObjectTag` 域）。
- 两者只能建立**单向映射**（托管 → 本体），禁止强转、截断或由管理句柄推导本体身份。
- 载荷无本体身份 ⇒ 用途索引判 `Unknown`，不得回退到「没有用途」。

## 3. 闭入（accept = closure）

`BufferLifecycleBook::RequestRetirement()` 的受理语义：

1. 置 `closing`：`CanAcquireShare()` 立刻为假，新份额不可发行。
2. 同一调用内尝试 `ClaimClosing` 领取图关闭票据；成功则记录 serial。
3. 票据失败（容量/权威/图关闭）**不撤销受理**：`Pump()` 后续重试，责任保留。
4. `Bind()` 安装图闭入探针（`ProbeClosing`）：任何 `closing` 身份立刻拒绝新依赖边，
   **不依赖票据是否分配成功**。探针在图的串行化边界内调用，无锁无分配。
5. `BeginClose()` 对所有仍为 Live 的记录执行同样两步。

已有份额可以归还；最后一份归还只推进**已有**退休请求，不自动退休。
`FinishClosing` 失败时记录不得删除（否则准入永久关闭）。

## 4. 用途证据判定

`ResourceUseIndex::Query()` 汇合所有登记集合，取最保守结论：

| 结论 | 条件 | 允许免静默退休 |
|---|---|---|
| `Unindexed` | 无登记项且未声明覆盖完整；或全部集合已不持有 | 否 |
| `Empty` | 无登记项且覆盖已声明完整 | 是（还要求真实 token） |
| `Pending` | 有在飞提交、录制/已录制、**仍可能再次提交**、或未证明用途 | 否 |
| `Complete` | 相关集合都无在飞工作且不再接受新提交 | 是（还要求覆盖完整 + 真实 token） |
| `Unknown` | 冻结、隔离、未证明、**登记漏账**、快照溢出 | 否 |

要点：

- **可重提交**：可重提交集合在**所有者确认禁止后续提交、并完成 reset/discard**
  之前，一律不得判为「已无后续用途」。仅 `BeginClosing()` 只关闭了提交入口，
  既有用途仍由所有者持有，不足以恢复 `Complete`。提交全部完成 ≠ 以后不会再提交。
  当前实现的偏差见 8.1。
- **漏账**：`Register()` 失败（容量/分配）会把该身份记入 `unproven`，查询返回
  `Unknown` 且禁止再声明完整覆盖；漏账键表溢出 ⇒ 全局保守。
- **覆盖回收**：退休成功后 `Forget()` 同时摘除登记项与覆盖声明；`Forget()` 是
  覆盖表不随身份换代耗尽的唯一途径。
- 单帧 token **只**用于承载推迟队列，不能证明其他命令单元/队列已完成。

## 5. 退休执行顺序（`BufferManager::ExecuteRetireThunk`）

1. 仍有在世份额 ⇒ 等待。
2. 身份已不可解析 ⇒ 交给退休环按 stale 处理。
3. 无静默证明：要求 `Complete`/`Empty` + 覆盖完整 + 当帧真实 token。
4. 已证明静默：仍拒绝 `Unknown`，以及任何**未经所有者确认没收**的用途——
   含在飞提交、录制/已录制、仍可重提交。设备静默只说明此刻无 GPU 工作，
   不能替代命令所有者对「以后不再提交」的确认。
5. 退休成功 ⇒ `Forget(本体身份)`。

未接线路径（索引为空、本体身份不可映射）没有登记证据，只能由静默承载；这是
**过渡边界**，必须由关闭报告的滞留计数暴露，不能表述为已闭环。

## 6. 分阶段关闭（`GraphicsContext::Close`）

1. `StopAdmissions`：上下文与各资产树关闭新建；`StopProducers` 停异步生产源。
2. **录制普查**：`UseSetAuditRecording/Recorded` 非零 ⇒ `Blocked`，不进入静默点。
   设备层明确不代持有者确认丢弃，`vkDeviceWaitIdle` 也不能证明以后不再提交。
3. `CloseResolveRecorded` → `CloseDrainSubmitted` → `CloseQuiesce`：逐个检查返回值，
   任一失败即**不得**由后续采样推翻，直接 `Blocked` 并保留协调器。当前实现只记
   日志的行为见 8.2。
4. 凭据簿逐条经 **`ReleaseIBO/ReleaseVAB/ReleaseDeviceBuffer`** 交接（统一准入），
   `Released` 或 `Accepted` 才摘条；`Failed` 保留并告警。禁止用 `Clear()` 冒充交接。
   `RejectedStale` 只有在**确认该身份已由别处完成失效**时才算责任结束；错类型、
   外域、受理失败等同样返回 stale 的路径不得据此摘条或清空。当前偏差见 8.4。
5. 几何池：仅当 `GeometryAssetRegistry::GetRetainedCount()==0` 时才
   `GeometryManager::Release()`；仍有保留项时保留池与协调器并如实阻塞。
   所有释放入口都受同一判据约束，不存在第二条无条件释放路径。当前偏差见 8.3。
6. `BeginClose()` → 有界泵 Buffer 退休 → 对账；残留 ⇒ `Blocked`、可重试。
7. 设备丢失走独立语义，不伪装成静默成功。

## 7. 线程与锁序

- 固定锁序：`ResourceUseSet::state_lock` → `ResourceUseIndex::lock`。
- 不得持有任一锁调用 Vulkan 或驱动。
- 查询在索引锁内对每个快照集合取**查询引用**，释放索引锁后才取集合锁；集合析构
  （`~ResourceUseSet`）先在不持集合锁的状态下 `DetachSetAndWait()`：摘除登记并
  等待引用归零。序列化只覆盖「快照对象寿命」，**不覆盖**「快照取出后是否又产生
  新用途」；后者需要与登记/退休共享同一闭入边界才能证明。未证明项见 8.5。
- 图闭入探针在 `ResourceDependencyGraph::serial` 内调用，必须无锁、无分配、只读；
  `BufferLifecycleBook` 由拥有者线程写。

## 8. 实现与目标的偏差（开放项）

以下各项均已按当前源码复核。未标「已闭合」者不得计入完成。

### 8.1 用途/收据判据（目标见 §4、§5）

**状态：已修复（`62604732f`，红灯 `249498b2e`）。** 下文为修复前的偏差记录。

- `src/Vulkan/VKResourceUseSet.cpp:732` `QueryUseEvidence()` 的
  `accepting_submits = resubmittable && !closing && ... && !pending_reservation.IsValid()`。
  已有**提交预留**时该值为假，索引会停止把「仍可重提交」计为 `Pending`，
  与目标相反。
- 同一函数只依据 `closing` 推导，`BeginClosing()` 之后、所有者尚未
  `ConfirmReset/ConfirmDiscard` 时集合已可被索引与退休侧判为 `Complete`
  （`src/Vulkan/ResourceUseIndex.cpp` 汇合逻辑），违反 §4「确认没收后才恢复」。
- `src/SceneGraph/module/BufferManager.cpp:263` 静默分支以
  「仅剩可重提交能力」为由继续退休，只排除 `live_submits/recording/unproven`，
  绕开 §5 第 4 条。
- 现行 `src/ecs/tests/TestBufferC03Evidence.cpp` C3 断言
  `BeginClosing()` 后即为 `Complete`，与目标契约相反；C3 还在退休后经载荷指针
  取身份，需确认载荷寿命。

### 8.2 关闭阶段闸门（目标见 §6 第 3 条）

**状态：已修复（`c336031c4`，用例 `6d76384c2`）。** 三阶段失败改为直接 `Blocked`；
录制/已录制普查移到设备判定之前；ECS `Context.cpp` 同步修复。
仍未覆盖：设备阶段失败的注入用例（无设备环境无法构造），由
`TestMultiWorldCloseGPU` 间接覆盖。

`src/SceneGraph/render/GraphicsContext.cpp:1021-1037` 对
`CloseResolveRecorded` / `CloseDrainSubmitted` / `CloseQuiesce` 的失败只输出日志，
随后无条件重新 `SampleRetireVerdict()` 并可能置 `retire_open`。阶段失败没有被
传播为终止条件，因此不能声称「失败即 Blocked」。

### 8.3 几何池保活（目标见 §6 第 5 条）

**状态：已修复（`e030ec31c`）。** 保留项判据不再被 `ready_` 标志短路，
保留项 > 0 时直接 `Blocked`；删除重复的无条件 `Release()`。
仍未覆盖：保留项 > 0 时关闭的专门用例（需真实几何对象），由
`TestGeometryRetireGPU` / `TestMultiWorldCloseGPU` 间接覆盖。

- `GraphicsContext.cpp:1169-1173` 在 `Clear()` 后把
  `geometry_asset_registry_ready_` 置 false；`GraphicsContext.cpp:1249-1251`
  又以该标志决定 `geometry_retained`，得到 0，使保留项判据失效。
- `GraphicsContext.cpp:1253-1254` 之后还有一处**无条件**
  `geometry_manager->Release()`（`1268-1269`），不受保留项约束。
- `GeometryAssetRegistry::Clear()` 明确可能把仍被借用的载荷转入
  `RetainDeferredAsset` 保留（`src/SceneGraph/asset/GeometryAssetRegistry.cpp:714`），
  因此上述释放存在裸池指针悬垂风险。

### 8.4 凭据簿交接（目标见 §6 第 4 条）

**状态：已修复（`2ccc771ff` 关闭阻塞、`4f3f8aacd` 返回语义，红灯 `9dd203491`）。**
残留请求不再整体 `Clear()`；`RejectedStale` 只表示身份已死。

- `GraphicsContext.cpp:1322-1333` 对残留请求只 `GLogError` 后
  `credential_retire_book_.Clear()`，仍是整体清空。
- `GraphicsContext.cpp:163-175`（及 VAB/DeviceBuffer 同构分支）把
  `RejectedStale` 一律视为身份已死并摘条；但
  `BufferManager.cpp:564-565`（外域）、`603-614`（错类型/受理失败）也返回
  `RejectedStale`，该等价关系不成立。

### 8.5 索引寿命与 TOCTOU（原 G8，撤回「已关闭」）

**状态：部分修复（`5289d89d0` 重绑定/Forget，`3847214be` 探针快照）。**
已闭合：重绑定必须摘旧索引、`Forget` 不得回收仍被持有的身份、探针不再与
`entries` 共享可变内存。
**仍开放**：查询快照只保证「对象寿命」，不保证「快照取出后不再产生新用途」；
快照与登记/退休之间仍无统一闭入边界。该项需要把「登记用途」与「受理退休」
纳入同一序列化点，属于 `p3-fix-index` 的剩余部分，未完成。

- 查询引用只保证快照集合在查询期间不被析构，**不保证**快照取出后不再产生
  新用途；登记、退休、查询之间没有统一闭入边界。
- `DetachSetAndWait()` 在集合析构内调用，需要证明「对象析构已开始后仍有查询
  进入成员函数」这一窗口不存在（`src/Vulkan/ResourceUseIndex.cpp:230`、
  `src/Vulkan/VKResourceUseSet.cpp:134-137`）。
- `ResourceUseIndex::Forget()` 在 `RetiredPendingUses`（载荷仍被 CPU 借用扣留）
  时也会被调用（`BufferManager.cpp:251-253`），需证明此时摘除覆盖不会让
  仍在进行的用途失去记账。
- `BindUseIndex()`（`VKResourceUseSet.cpp:719`）可在已有登记时重绑定，
  旧索引不会被告知；`set_refs` 归零项不回收，处理不当会持续增长。

### 8.6 兼容入口（目标见 §5、§6）

**状态：已修复（`59f7bdb5a`，红灯 `5ebc9c245`）。** 旧入口与带凭据兼容路径
在 `Pending`/`Unknown`/无索引/身份不可解析时一律 fail-closed。

- `BufferManager.cpp:400-433` `LegacyRelease()` 对索引只拒绝 `Unknown`，
  `Pending` 仍可经静默放行。
- `BufferManager.cpp:560-599` 带凭据兼容路径在索引缺失、`InspectPayload` 非
  `Ok`、或本体身份不可用时，不会因「无法证明无用途」拒绝，仍可能直达
  `RetireDetailed`。

### 8.7 闭入探针的线程前提

**状态：已修复（`3847214be`，用例 `84608fb7a`）。** 探针改读独立闭入快照，
锁序 `graph.serial → closing_lock`，写路径不持 `closing_lock` 取 `serial`；
快照上限溢出时 fail-closed。注意：并发用例只验证受理后的最终结论，
「不存在数据竞争」由独立同步边界证明，而非压测通过。

`BufferLifecycleBook::ProbeClosing()`（`inc/hgl/graph/core/BufferLifecycleBook.h`）
读取 `entries` 时不做同步，依赖「由拥有者线程写」的未验证前提；而
`ResourceDependencyGraph` 的串行锁在图的边界内。必须核实全部
`RequestRetirement` / `BeginClose` 调用方是否都在同一线程，否则受理与探针
之间存在数据竞争。

### 8.8 生产 C03（G9）

**状态：未完成（阻塞）。** 见第 10 节的审计结果与最小可行顺序。

### 8.9 测试与流程欠账

**状态：已处理可处理部分。** 新增用例覆盖 8.1–8.7 的确定性缺陷；并发缺陷按
「可控交错优先、无法复现如实记录」处理。仍有：设备阶段失败注入、几何保留项
关闭、快照后新用途 TOCTOU 三类缺专门用例。

- 本轮测试对 `BufferOwner` 载荷使用 `new`/`delete`，与生产同一所有权交接
  （`inc/hgl/vk/VKDevice.h:292`、`ShaderProgramManager.cpp:706` 等）一致；
  这是既有所有权契约，不在本轮改为池分配，但不得扩散到非载荷对象。
- C11 曾在 `Join()` 超时后仍析构线程对象；已改为超时失败后补一次无限等待，
  保留失败证据且避免在线程运行时析构。
- `TestLifecycleOrderInvariants` 是源码字符串断言，只能作护栏，不是行为证据。
- 历史提交把测试与修复混在同一次提交，未满足「先红灯、每任务独立提交」；
  该历史不改写，仅如实记录。

## 9. 入口清单

> 下表的「准入/证据」列描述**目标**语义；实现偏差见第 8 节，尤其是
> `LegacyRelease`、带凭据兼容路径与关闭期凭据簿兑现三行。

| 入口 | 位置 | 准入/证据 |
|---|---|---|
| `CreateVAB` / `CreateIBO` / `CreateDeviceBuffer` / `RegisterDeviceBuffer` | `src/SceneGraph/module/BufferManager.cpp` | 发布前 `buffer_lifecycle->Reserve/Register`；失败不交付句柄 |
| `AcquireBufferShare` | 同上 | `CanAcquireShare` + 撤销无请求的 pending return |
| `ReleaseIBO/VAB/DeviceBuffer` | 同上 | 域校验 → 载荷类型 → 统一 `RequestBufferRetirement` |
| `RetireIBO/VAB/DeviceBuffer`（带凭据） | 同上 | 受理 → 执行器按 §5 判据 |
| `LegacyRelease` | 同上 | 要求静默 + 生命周期已绑定 + 无依赖 + 索引非 `Unknown` |
| `PumpBufferRetirement` | 同上 | 生命周期簿 → 退休环 |
| `DispatchCredentialRetires` | `src/SceneGraph/render/GraphicsContext.cpp` | 真实 token；`RetirementAccepted` 视为已接管并摘簿 |
| 关闭期凭据簿兑现 | 同上 | 统一 `ReleaseXXX`，非直连退休环 |
| 用途登记 | `ResourceUseSet::AddUse/AddUseWithDeps` | 录制前登记；失败不落部分状态 |
| 提交绑定 | `DeviceQueue::SubmitDetailed` → `UseSetSubmitGroup` | 驱动后按真实三态 Commit/Cancel/Unknown |
| 完成回报 | `ResourceUseSet::ReportCompletion` | 未知/迟到回报不得释放用途 |

## 10. 生产用途接线现状（审计结果 2026-12-10）

### 已登记的路径（有生产调用点，另有 GPU 用例）

| 用途 | 入口 | 用例 |
|---|---|---|
| 上传拷贝（源 Read + 目标 Write，带依赖） | `GpuUploadQueue.cpp:1360/1373` `RecordResourceUse` / `WithDeps` | `TestBufferUploadUsesGPU` |
| compute / cull（17 处句柄入口） | `GPUCullSystem.cpp:1281/2434-2455`、`ClusterCutProbe.cpp`、`ClusterWorkItemGen.cpp` → `RecordComputeUse` | `TestComputeUsesGPU` |
| 间接绘制（ICB Read） | `PipelineMaterialRenderer.cpp:230` → `RecordIndirectDrawUse` | `TestMainDrawUsesGPU` |
| 影子/渲染附件（纹理身份） | `ShadowPassUse.cpp` → `RecordShadowAttachmentUse` | `TestShadowUsesGPU`、`TestOffscreenUsesGPU` |

### 未登记的路径（因此**不得**声明覆盖完整）

1. **几何绘制使用的 IBO/VAB。** 绘制参数行由 `VKGeometry.cpp:903-929` 直接把
   `VkBuffer` 设备地址写进 `MeshDrawParams`，着色器按 BDA 内联寻址；该命令单元
   的用途集合里没有这两个缓冲。指令发出点（`PipelineMaterialRenderer`）只看到
   批次与 ICB，看不到批次触及的几何句柄。
2. **IBO 已有可证明的映射**：`Geometry::GetIBOHandle()` 存在
   （`VKGeometry.cpp:773`，`GeometryDataBuffer.h:37`）。
3. **VAB 没有可用的本体身份映射**：`VertexDataManager` 只保存 `VAB** vab`
   （`VertexDataManager.h:58`），而 `BufferManager::CreateVAB` 在登记后只返回
   `VAB*`（`BufferManager.cpp:13-35`），句柄没有回传给分配器。因此写地址的
   位置拿不到 VAB 的 `BufferHandle`，无法按本体身份登记用途。
4. 线条、文本同样走「把地址写进行」的路径（`SimpleLineRenderPipeline.cpp:676-687`、
   `LineRenderPipeline.cpp:732-742`、`TextRenderPipeline.cpp:1000-1007`），
   它们的缓冲由其自身管线持有，同样没有把句柄带到命令单元。
5. 回读与其他绕过 `RecordResourceUse*` 的辅助命令缓冲未逐一接线。

### 结论与后续

生产上目前没有任何 Buffer 满足「覆盖完整」，带凭据的免静默退休不可达；退休
实际上只在设备静默点发生。这是**功能未完成**，不是可接受的设计取舍。

要闭合这一项，最小可行顺序是：

1. 让 VAB 的所有权句柄回传到分配侧（`VertexDataManager` 增加与 `vab[]` 同序的
   `BufferHandle` 列），或让 `BufferManager::CreateVAB` 返回句柄；
2. 在几何绘制指令的发出点建立「本批次 → 几何 → IBO/VAB 句柄」的可证明映射；
3. 在发出 `vkCmdDraw*` 前逐句柄 `RecordResourceUse(Read)`，失败即拒绝绘制；
4. 只有当某类资源的**全部**使用路径都接线后，才成对
   `DeclareFullUseCoverage`/`Forget`；
5. 用真实 GPU 用例证明一条路径可以免静默退休（`p3-test-production`）。

本会话未完成 1–5：1 需要改动顶点分配器的所有权交接，2 需要改动绘制批次的
几何可见性，均超出可在无视觉回归验证下安全落地的范围。因此
`p3-test-production` 与 `p3-fix-wiring` 记为**阻塞**，不得计入完成，
也不得为了让门禁变绿而提前声明覆盖。

## 11. 开放项汇总（唯一可作为结论的清单）

| # | 项 | 状态 | 证据 / 提交 |
|---|---|---|---|
| 1 | 用途/收据判据（8.1） | 已修复 | `62604732f`；红灯 `249498b2e` |
| 2 | 重绑定与 `Forget` 回收（8.5） | 已修复 | `5289d89d0`；红灯 `493546fc5` |
| 3 | 闭入探针同步边界（8.7） | 已修复 | `3847214be`；用例 `84608fb7a` |
| 4 | 兼容入口与返回语义（8.6） | 已修复 | `59f7bdb5a`；红灯 `5ebc9c245` |
| 5 | 关闭阶段闸门（8.2） | 已修复 | `c336031c4`；用例 `6d76384c2` |
| 6 | 凭据簿交接（8.4） | 已修复 | `2ccc771ff`、`4f3f8aacd`；红灯 `9dd203491` |
| 7 | 几何池保活（8.3） | 已修复 | `e030ec31c` |
| 8 | 索引快照后新用途的 TOCTOU（8.5） | **开放** | 需与登记共享同一序列化点 |
| 9 | 生产用途接线与覆盖声明（第 10 节） | **阻塞** | 见第 10 节最小可行顺序 |
| 10 | 共享设备其他上下文继续提交未覆盖 | **开放** | 缺真实设备并发用例 |
| 11 | 设备阶段失败注入 / 几何保留项关闭用例 | **开放** | 无设备环境无法构造，GPU 套件仅间接覆盖 |

「未闭合」不等于「已发生故障」。本表只声明证据充分性，不宣称已观察到具体崩溃；
第 8/9 项不得因门禁变绿而改成闭合。

Windows 并行构建曾出现 `ULRE.Vulkan.lib` 损坏；改用 `/m:1` 只是规避，根因未归因，
不作为任何结论的依据。
