# Buffer C03 闭入、用途证据与关闭契约（第三轮）

历史分析见 `doc/buffer-managed-lifecycle-repair-handoff.md`（不改写）；身份定义见
`doc/resource-identity-contract.md`。

> **阅读方式（重要）**：本文第 1–7 节与第 12 节是**设计目标**，不是当前实现
> 已达成的结论。实现与目标的偏差集中在第 8 节，第 11 节是开放项清单。
> 任何一节都不得仅凭本文文字或测试通过数断言某项缺陷已闭合。
> 本文曾把 G8「锁序与索引寿命」记为已关闭、把几何池记为已受保护、把兼容入口
> 记为已全面 fail-closed、把静默期记为不会提前释放，也曾把生产接线写成外部
> 阻塞；这些断言均**已撤回**，详见第 8、11、12 节。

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
   日志的行为见 8.2。这三个阶段**只能**由「设备唯一关闭贡献者」的上下文自行驱动；
   设备仍被其它上下文共享时独立关闭直接 `Blocked`（§15.1）。
4. 凭据簿逐条经 **`ReleaseIBO/ReleaseVAB/ReleaseDeviceBuffer`** 交接（统一准入），
   `Released` 或 `Accepted` 才摘条；`Failed` 保留并告警。禁止用 `Clear()` 冒充交接。
   `RejectedStale` 只有在**确认该身份已由别处完成失效**时才算责任结束；错类型、
   外域、受理失败等同样返回 stale 的路径不得据此摘条或清空。当前偏差见 8.4。
5. 几何池：仅当 `GeometryAssetRegistry::GetRetainedCount()==0` 时才
   `GeometryManager::Release()`；仍有保留项时保留池与协调器并如实阻塞。
   所有释放入口都受同一判据约束，不存在第二条无条件释放路径。当前偏差见 8.3。
6. `BeginClose()` → 有界泵 Buffer 退休 → 对账；残留 ⇒ `Blocked`、可重试。
7. 设备层 `VulkanDevice::Close` 把 `DrainUseIndex` 放在 `RetireResources` /
   `CloseDomains` **之前**：排空失败 ⇒ 可重试 `Blocked`，且**零副作用**
   （一个资源都没退休、一个域都没清、依赖/tracker/VkDevice 都保留）。宿主
   在退休资源前通过 `VulkanDevice::PrepareCloseGate()` 先跑同一预检门，因此
   高层关闭同样满足该性质（§14.2）。
8. 设备丢失走独立语义，不伪装成静默成功；终态出口仍必须先排空 CPU 侧用途
   索引，未排空 ⇒ `Blocked` 并保留全部上下文（§14.3）。

## 7. 线程与锁序

- 固定锁序：`ResourceUseSet::state_lock` → `ResourceUseIndex::lock`。
- 不得持有任一锁调用 Vulkan 或驱动。
- 查询在索引锁内对每个快照集合取**查询引用**，释放索引锁后才取集合锁；集合析构
  （`~ResourceUseSet`）先在不持集合锁的状态下 `DetachSetAndWait()`：摘除登记并
  等待引用归零。序列化只覆盖「快照对象寿命」，**不覆盖**「快照取出后是否又产生
  新用途」；后者需要与登记/退休共享同一闭入边界才能证明。未证明项见 8.5。
- 图闭入探针在 `ResourceDependencyGraph::serial` 内调用，必须无锁、无分配、只读；
  它只读独立维护的闭入快照（`closing_refs`），**不触碰** `BufferLifecycleBook::entries`。
- `BufferLifecycleBook::entries` 的全部访问都在 `entries_lock` 内完成
  （`d0a3816cb`），`Visit`/`Pump` 的回调与执行器都在锁外调用。这只说明**该类
  内部**的同步，不说明其调用方所在线程合法，也不说明其他组件已同步。
- `ResourceHolderRegistry`（`inc/hgl/core/ResourceHolderRights.h`）的**槽表**仍然
  只在拥有者线程读写（不加锁）；跨线程析构走独立的交接邮箱：邮箱由 `cookie`
  持有、发行时按槽位预留，发布/收割共用 `handoff_lock`，注册表析构用
  `gate` 封住新发布并等待在飞发布退出。该锁**不进入**发行/归还热路径。
  `Acquire` / `Release` / `Count` / `WithdrawPendingReturn` /
  `ReapStalePendingReturns` 本身仍按拥有者线程契约调用。
- `BufferManager::share_gate` 只串行「份额发行」与「退休执行」两段，执行器用
  `TryLock` 以避免嵌套泵动自锁。它**不覆盖** `ResourceHolderShare::Release`、
  `Count`、`WithdrawPendingReturn`——这三者不取该锁。
- 已核实的生产调用面（第十一轮审计）：份额只在 `VKGeometryData.cpp` 的两处几何
  创建取得，归还在几何对象/份额析构中完成；`BufferManager::Release*` 的调用方为
  ECS 系统 `Tick`（`Context.cpp` 顺序循环，无并行系统）、`GraphicsContext` 关闭
  与各模块析构。资产/材质异步车道与 `GpuUploadQueue` 不持有 `BufferManager`，
  `MaterialAsyncLoadLane` 的工作线程只做 IO/解析、由调用线程泵提交，调试桥线程
  只操作调试捕获队列。据此，**当前生产路径的份额变更位于主线程**；这是调用路径
  证据，不是线程标识校验，也不排除工具/插件/后续代码越界。
- 暂定契约：注册表与生命周期簿的**变更**归拥有者线程，跨线程只允许
  `BufferLifecycleBook` 的只读询问。该契约需要可执行守卫（`p8-enforce-*`）；
  守卫落地前不得把它当成已保证的事实。
- 历史教训：早期头文件写「只在拥有者线程调用」，而 `C27`/`C28` 夹具曾在工作线程
  调用发行入口，实现又完全不加锁。夹具的跨线程调用属于**未支持的用法**，不能用它
  推出「生产份额发行来自任意线程」；也不能因为夹具改成串行就宣布线程问题已解决。

### 7.1 份额线程与寿命复核（p9-thread-audit，2026-12-11）

**发行面（已核对）**
- 生产只有两处：`VKGeometryData.cpp:323`（IBO）与 `:403`（VAB），都在几何创建路径。
- `BufferManager::AcquireBufferShare`（`BufferManager.cpp:744`）在 `share_gate`
  内做 `CanAcquireShare` → 撤销 pending → `Acquire` → 发行后复查。

**归还面（已核对，存在缺陷）**
- `VKGeometryData.cpp:293`：析构时按句柄归还装配期 VAB 份额，**丢弃返回值**。
- `VKGeometryData.cpp:336`：借用失败回滚归还 IBO 份额，**丢弃返回值**。
- `VKGeometryData.cpp:362`：`DestroyIBO` 只看 `HandoffDeferred`，未处理 `WrongThread`。
- 结论：这三处一旦在非拥有者线程析构，`ReleaseOnDestroy`/`Release` 返回
  `WrongThread`（`ResourceHolderRights.h:421-424`），随后份额对象本身被销毁，
  而注册表槽位仍是 `alive`：**责任既没有归还也没有交接**。槽位永久占用容量，
  且该身份的待退休记录永不建立。这是确定缺陷，不是理论风险。
- 触发前提（尚需生产证据）：几何/VDM 对象在非拥有者线程析构。当前生产调用面
  证据指向主线程，但没有运行时校验，且 `vdm` 共享池、模块析构顺序未被审计到
  线程级。守卫只把问题从「数据竞争」变成「静默丢责」，不能算安全。

**守卫绑定（已核对）**
- `BufferManager::SetBufferHolders`（`BufferManager.h:172-177`）在挂接时调用
  `EnableOwnerThreadGuard()`，绑定**首次调用线程**；返回值被忽略。
- 若 `SetBufferHolders` 在非渲染线程、或寄存器在份额发行前未挂接，绑定线程与
  实际合法调用者不一致，守卫会把正确调用判成越界。当前证据：`Context.cpp` 在
  主线程挂接，且 `TestGeometryRetireGPU` 全绿只能说明所覆盖场景一致。
- 线程身份复用：`owner_thread_id` 是线程 ID；线程结束后同 ID 可被新线程复用，
  守卫会把新线程当成拥有者。已知限制，需在契约中声明。

**未审计面**
- `ResourceRetirementDrain.h:205` 的 `HasPendingReturnRef` 由图探针跨线程调用，
  不属于 `BufferManager` 的守卫范围；字体等其他 `ResourceHolderRegistry` 使用方
  未启用守卫，其线程归属仍未审计。
- 结论：**撤回**「生产份额操作均已由守卫证明在主线程」。当前可声明的是
  「已知调用面指向主线程，守卫只在 BufferManager 挂接后对本注册表生效，且
  非拥有者线程的析构归还仍会丢责」。

### 7.1.1 基建复核更新（2026-12-11，`fix/buffer-lifecycle-infra`）

**守卫接线状态（第 16 轮复核，含一处前置结论的更正）**

- `BufferManager::SetBufferHolders` 在挂接时即调用
  `holders->EnableOwnerThreadGuard()`（`BufferManager.h:183-189`），因此
  **Buffer 注册表在生产中本来就是受守卫保护的**，孤儿交接路径可达。此前若记录
  「全仓仅测试启用守卫」属误判（搜索输出被截断所致），以本节为准。
  本轮在同一挂接点后增加显式断言与 `BO-38b` 契约，防止接线被静默回退；
  `GraphicsContext` 处的重复启用是幂等的（同线程返回 true），无副作用。
- **字体注册表此前确实未启用**：`FontDataSourceManage.cpp` 的
  `ResourceHolderRegistry<FontSourceTag>` 直到本轮才在 `BindDomainOnce()`
  挂接 `LastReturnHook` 处启用守卫。在此之前，异线程析构字体份额会直接修改
  槽表（数据竞争），异线程显式归还也拿不到 `WrongThread`。
- 启用后的统一语义（两个注册表一致）：拥有者线程照常发行/归还/计数；
  异线程**析构**只写交接邮箱（容量随份额预留），由拥有者 `DrainOrphans`
  收割；异线程**显式**归还返回 `WrongThread` 并保留份额与预留供重试。
  两个方向都是 fail-closed，因此启用不放宽任何安全性。
- 仍成立的两条限制：`owner_thread_id` 是线程 ID，线程结束后可能被复用
  （守卫会把新线程当成拥有者）；无 TSan 等真实并发诊断，并发安全只由
  确定性交错用例（C25/C27/C28/C29、R1、G1/G2、H7/H9/H10/H12）支撑。


- 归还调用点已不再是"丢弃返回值"：`VKGeometryData.cpp` 的 VAB 析构、
  IBO 借用回滚与 `DestroyIBO` 都读取了 `HolderReleaseStatus`，并对
  `WrongThread` / `HandoffDeferred` 保留句柄与责任。§7.1「归还面存在缺陷」的
  三条行号结论**已过时**，保留为历史记录。
- 但仍有两个**确定**问题：
  1. 析构路径的 `WrongThread` 只记录日志，随后由 `ResourceHolderShare` 析构
     转入孤儿环；责任是否保住取决于孤儿环容量（见 §7.2）。
  2. `orphan_pending` 是裸 `uint32`：`DrainOrphansOnOwner()` 与
     `OrphanPendingCount()` 在 `orphan_lock` 外读取，与非拥有者线程的写入并发
     可达（数据竞争）。
- 本阶段选定的替换方案：**发行时预留交接能力**。每份份额在 `Acquire` 时占用
  一个与槽位索引绑定的交接格子（由 `ResourceHolderCookie` 持有，容量与槽表
  同阶）；析构路径只发布该格子，不分配、不访问槽表。这样"孤儿环满"不再存在，
  `orphan_overflow` 不再是正常状态。

### 7.2 份额责任交接协议（p9-share-design）

**问题定性**：`WrongThread` 在显式归还时是安全的（份额还在、调用方可重试）；
在**析构**时不是——份额对象随之消失，拒绝等于永久丢责。因此析构路径必须
提供一条「即使本线程无权操作，也能把责任留在可被拥有者收回之处」的通道。

**选定方案：发行时预留交接格子 + 单次发布事务 + 显式收割（已实现）**

- 析构归还遇到 `WrongThread`：不碰槽表（无锁），把
  `(handle, serial, slot_index)` 写入**发行时已预留**的交接格子。格子与槽位
  索引一一对应、容量与槽表同阶，由独立 `Mutex` 保护，只在异常路径争用。
- **发布事务只允许一次**：`ReleaseOnDestroy()` 先 `BeginPublish()` 取得发布
  资格（保证注册表在调用期间不被析构），越界交接复用该资格
  （`PublishHandoffWhilePublished`），**不得再次 `BeginPublish()`**。否则注册表
  恰在两次准入之间封口时第二次会失败，而调用方已无法重试，份额被清空、责任
  丢失。注册表析构的 `SealForDestruction()` 会等待在飞发布退出，因此已进入
  发布的交接一定能把责任写完。
- 拥有者线程**显式**收割：`DrainOrphans()`（`Acquire` / `Release` /
  `WithdrawPendingReturn` / `ReapStalePendingReturns` / 帧边界与关闭泵）。
  按 `serial` 校验槽位后走正常归还逻辑（含 `last_return_hook`、
  `pending_return`、计数）；`serial` 不匹配 ⇒ 视为已处理，不重复减计。
- **只读查询不再隐式收割**：`Count` / `HasAny` / `LiveShareCount` /
  `HasPendingReturn` / `HasPendingReturnRef` 均为 `const`，不得经
  `const_cast` 改写槽表。存在未收割责任时它们返回保守结果
  （`UINT32_MAX` / `true`），由拥有者显式泵动收敛。`PendingReturnCount()`
  返回「已生效 + 待收割」的上界，避免收集端 `Reserve` 被 `UINT32_MAX` 误伤。
- 容量：交接格子不会「满」；`handoff_invariant_broken` 只表示内部不变量被
  破坏（格子越界/同一格被不同责任覆盖），出现即 fail-closed 并保留责任，
  **不再**用「环满清空份额」或永久保守位冒充诊断。
  - **历史记录（旧实现，已替换）**：固定 64 项孤儿环满时会清空份额并只置全局
    保守位，且没有任何清除路径，无法定位丢失的责任。
  - **当前实现（2026-12-11，`8d076bf0b`）**：改为发行时预留交接格子，容量与
    槽表同阶、析构路径不分配；`handoff_invariant_broken` 退化为内部不变量破坏
    的诊断位，出现即 fail-closed（拒绝新发行并保留全部已发行责任）。
- **注册表先销毁（第三轮修订）**：`cookie` 现在由份额持**强引用**，因此注册表
  析构后它仍存活到最后一个份额归还；封口后的晚到归还不写入槽表，而是直接进入
  进程级 `ResourceHolderOrphanLedger`。注册表析构时也会把「已归还但仍是
  `pending_return`」以及邮箱里未收割的格子转入同一台账。台账由拥有者线程/进程
  收尾显式 `Drain()` 消费，并作为 `ResourceDrainReport::abandoned_orphans` 暴露。
  因此「责任随注册表/cookie 消失」不再是可接受的泄漏边界：它可能永远无法再被
  退休，但绝不会静默蒸发（H14）。
- **台账不是退休（第五轮修订）**：
  - 宿主收尾（`DrainAllRegisteredOrphanLedgers(uint32&)`）**只报告、不消费**，
    并返回显式成功/不可判定；查询失败不得当成「没有责任」。关闭发现残留或
    无法判定时报告降级为非终态成功。记录保留到责任真的被履行。
  - `ResourceDrainReport::Clean()` 把本 owner 的 `abandoned_orphans` 也算作
    不干净。
  - `Record()` 按 `(owner, handle, serial)` 去重：封口扫描与封口后晚到归还是
    同一份义务，不得放大成两条。
  - `DrainFor()` 事务化：先复制并写给出参，失败时台账一字未改；删除只用原地
    移位，不再分配。
  - **预留所有权（第七轮修订）**：预留按**凭据**（`OrphanReservation`）唯一归属。
    发行取得凭据，只有对应责任能消费或归还；未知/重复凭据不会扣减其他 owner
    或身份的名额。非最后份额归还即归还自己的凭据；最后份额的凭据随责任
    **转移**给退休簿（`Entry::reservation`），簿真正移除记录时归还，簿先析构
    时由 `Record` 消费。受理本身不释放预留。发行前无法预留 ⇒ 拒绝发行。
    身份被 `Forget` 作废时，每个被作废槽位立刻归还自己的凭据。
    镜像交接容量按**全部槽位数**预留，多个身份同时待交接不共用一格。
    无凭据（零/未知）记录不得占用仍保留给其它责任的预留容量：否则凭据责任
    会溢出而丢失身份明细。`Drain()` 是进程收尾入口，同时清空预留。
  - **owner 事务化（第六轮修订）**：`ResourceRetireBook::Request` 先校验
    `user`/owner 再绑定；冲突返回 `RetireAcceptStatus::ContextConflict` 且不改
    任何字段、不转移预留。
- 线程身份复用：守卫基于线程 ID，新线程可能继承旧 ID 而通过校验。孤儿登记
  不改变这一限制，只能降低丢责概率；跨线程析构仍属契约外用法，需在文档声明。

**为何不选另外两条路**
- 全面加锁：注册表被设计为无锁热路径，加锁会把发行/归还串到同一锁上，且
  仍需解决「析构无重试机会」的语义问题——锁不提供责任归属。
- 只禁止跨线程析构：不可执行。析构由对象所有者触发，无法在编译期约束，也
  无法在运行期拒绝后仍保留责任（正是当前缺陷）。

**验收**：显式 `DrainOrphans()` 后 `Count(handle)` 必须归零或进入
`pending_return`；未泵动时只读查询必须保守；封口恰发生在析构交接期间时责任
不得丢失；一次析构交接只进入发布门一次（H9/H10/H12/H13）。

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

**状态：部分修复（`5289d89d0` 重绑定/Forget，`3847214be` 探针快照，
`16c918034` 闭入线性化点，`abce0bb66` 引用回收）。**

已闭合：

- 受理退休后以 `ResourceUseIndex::CloseIdentity` 在索引锁内关闭新用途准入，
  与 `Register` 共用同一把锁 ⇒ `Query` 的结论不再被新快照后的用途推翻；
  此后到达的用途被拒绝并回滚，或（若先于关闭登记）在 `Query` 中可见。
  关闭因容量不足未记录时 `CloseIdentity` 返回 false，只有该身份保持等待，
  不再出现「一次容量不足让全索引永久拒绝」（`4f1af6c63`，用例 C20）。
- 闭入表随 `Forget` 回收；`Register`/`IsIdentityClosed` 只看逐身份条目。
- 探针不再与 `entries` 共享可变内存。
- `set_refs` 零引用条目在查询结束时回收（`abce0bb66`，用例 C23）。
- `ResourceUseSet` 析构**已经**先摘 `use_index` 再 `DetachSetAndWait`，且在锁外
  等待（`VKResourceUseSet.cpp:109-137`），因此「析构前解绑」不再是缺口。

**仍开放**：无（索引外部寿命与重绑定交给租约协议，见 §12.5.1 与第 13 节）。
原「查询快照只保证对象寿命」的缺口已由两层补齐：重绑定在锁外
`DetachSetAndWait` 等旧索引引用归零（I6 用例），索引析构由访问租约 +
`CloseQueryAdmissionAndWait` 统一裁决（I1–I4 用例）。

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

**追加纠偏（`d0a3816cb`）：** 本节原先只纠正了探针，遗漏了同类问题的另一半——
`BufferLifecycleBook::entries` 的**查询路径**同样没有同步。该缺陷已由
`entries_lock` 修复（`C29` 为回归用例，`C27` 为当时的复现来源）。
需要澄清两件事：其一，`entries_lock` 只保证该类内部访问不越界，不保证调用方所在
线程合法；其二，`C27`/`C28` 的跨线程调用是夹具自行构造的**未支持用法**，不能作为
「生产份额发行来自任意线程」的证据。生产调用面见 §7，当前证据是主线程。
教训：只修「探针不读 entries」不等于「entries 的访问已经安全」。

`BufferLifecycleBook::ProbeClosing()`（`inc/hgl/graph/core/BufferLifecycleBook.h`）
读取 `entries` 时不做同步，依赖「由拥有者线程写」的未验证前提；而
`ResourceDependencyGraph` 的串行锁在图的边界内。必须核实全部
`RequestRetirement` / `BeginClose` 调用方是否都在同一线程，否则受理与探针
之间存在数据竞争。

### 8.8 生产 C03（G9）

**状态：未完成（阻塞）。** 见第 10 节的审计结果与最小可行顺序。

### 8.9 测试与流程欠账

**状态：部分修复，仍需 `p5-*` 收尾。** 新增用例覆盖 8.1–8.7 的确定性缺陷；
并发缺陷按「可控交错优先、无法复现如实记录」处理。仍缺：设备阶段失败注入、
几何保留项关闭、共享设备并发、生产用途接线四类专门用例（可由受控夹具构造，
不构成环境阻塞）。

- `BufferOwner` 载荷的裸 `new`/`delete` **仍未消除**，但已收敛：C03 与
  LifecycleRepair 两个夹具各自只有一个分配点（`NewPayload` /
  `NewLifecyclePayload`），分配口径与生产一致（生产由托管账本/模块 `delete`）。
  真正的消除需要给 `BufferOwner` 增加受管销毁钩子并同步改造
  `VKDevice::AdmitBufferPayload`、`BufferManager` 的失败回滚点与载荷账本，
  已登记为 `p5-fix-destroy-hook`；在此之前不得声称「已按规范使用受管所有权」。
- C11 的 `Join()` 超时后不再做无限等待：改为再给一次**有界** `StopAndJoin(10.0)`；
  两次有界等待都收不干净即判定为握手死锁并以失败结束，不再在线程运行时析构。
  子进程隔离加超时终止仍未实现，需要时按 `p5-test-hygiene` 的后续项补。
- `TestLifecycleOrderInvariants` 是源码字符串断言，只能作护栏，不是行为证据。
- 历史提交把测试与修复混在同一次提交，未满足「先红灯、每任务独立提交」；
  该历史不改写，仅如实记录。也**不能**据此声称每项缺陷都先取得了可观察红灯：
  探针、关闭闸门、几何池、凭据簿关闭等是先修后测或没有修复前红灯。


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
   批次与 ICB，看不到批次触及的几何句柄。**处理方式（第六轮确认）：装配期 CPU
   权益**，`ibo_share` 已有，VAB 份额已在 `776660338` 补齐；GPU-driven 路径
   无法逐命令枚举，不假装登记。
2. **IBO 有可证明的映射**：`Geometry::GetIBOHandle()`（`VKGeometry.cpp:773`）。
3. **VAB 有本体身份**：VAB 经 `BindHandle` 自带 `GetHandle()`/`GetObjectHandle()`
   （审计文档 §1），第三轮「VAB 没有身份映射」的断言不成立。
4. **线条几何走 device 直连，不是 VDM。**（第六轮更正）
   `LineBufferCommon.cpp:75` 调 `CreateGeometry(dev, ...)` 未传缓冲区管理器，
   `GeometryCreater.cpp:426-428` 因此选 `CreateGeometryData(device, ...)` →
   `GeometryDataPrivateBuffer`；VAB/IBO 由 `device->Create*` 创建，**没有**
   `BufferHandle`，既不能登记用途也拿不到份额。顺序必须是「先迁到
   `CreateGeometryData(bm, ...)`，再登记」。
5. **文本不消费 VAB。**（第六轮更正）`TextRenderPipeline.cpp:995-1008` 把
   `addr_position/uv/ntb/color/luminance/transform_id/size/index` 全部写成
   `GetNullRowAddress()`，字符数据走 b14/15/16。文本真正的自有缓冲
   （`char_info_buffer`、`char_style_buffer`、`char_instance_buffer`、
   `mesh_draw_params`、`material_instance_addresses_buffer`）由
   `device->CreateSSBO` 直接创建，**没有托管身份**；需迁移或显式标为未覆盖。
6. 回读与其他绕过 `RecordResourceUse*` 的辅助命令缓冲未逐一接线。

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
几何可见性。**第四轮已实证这两点都不是外部阻塞**：VAB 经 `BindHandle` 自带
`GetHandle()`/`GetObjectHandle()`（审计文档 §1），几何 BDA 路径按 §12.9 用装配期
份额承载即可，不需要逐命令枚举。第六轮再更正两点：线条几何是 device 直连
（`CreateGeometry(dev, ...)`，非 VDM），需先迁移托管创建；文本完全不消费 VAB，
其问题是自建 device SSBO。因此第 10 节的最小可行顺序改写为：

1. 几何装配期对被引用的 IBO/VAB 取得 `ResourceHolderShare<BufferTag>`
   （IBO 已有，VAB 见 `776660338`）；
2. 把线条几何迁到 `CreateGeometryData(bm, ...)`，迁移后才能在发命令前按已知
   VAB 逐条登记用途；文本缓冲按「迁移托管」或「显式未覆盖」二选一处理；
3. ICB 与模型数据登记被拒时放弃命令（已实现，`bd4fd74e0`）；
4. 全部 A 类路径接线且 B 类路径都有份额后，才成对声明/注销覆盖；
5. 真实 GPU 用例证明一条路径可免静默退休。

逐路径结论见 `doc/buffer-c03-wiring-audit.md`。
`p3-test-production` 与 `p3-fix-wiring` 不再是「环境阻塞」，而是尚未完成的
工程任务。

## 11. 开放项汇总（唯一可作为结论的清单）

> 第四轮进展（`0db058419`…`b721f3fb8`）：第 8 项（快照后新用途 TOCTOU）
> 已按第 12.2 节以索引锁为唯一线性化点闭合，新增 C18/C19 行为用例；第 9 项
> 的身份映射与「登记失败必须放弃命令」已落地一部分，**仍未完成生产覆盖声明**；
> 第 10/11 项仍缺专门用例。以下状态列凡标「已修复」仅指对应提交的代码行为
> 已被本轮用例覆盖，不表示整项 E2E 验收通过。

| # | 项 | 状态 | 证据 / 提交 |
|---|---|---|---|
| 1 | 用途/收据判据（8.1） | 已修复 | `62604732f`；红灯 `249498b2e` |
| 2 | 重绑定与 `Forget` 回收（8.5） | 已修复 | `5289d89d0`；本阶段补 I5/I6 解绑/在飞重绑定用例（租约 + 锁内读屏障） |
| 3 | 闭入探针同步边界（8.7） | 已修复 | `3847214be`；用例 `84608fb7a` |
| 4 | 兼容入口与返回语义（8.6） | 已修复 | `59f7bdb5a`；红灯 `5ebc9c245` |
| 5 | 关闭阶段闸门（8.2） | 已修复 | `c336031c4`；用例 `6d76384c2` |
| 6 | 凭据簿交接（8.4） | 已修复 | `2ccc771ff`、`4f3f8aacd`；红灯 `9dd203491` |
| 7 | 几何池保活（8.3） | 部分修复 | `e030ec31c`；`bd4fd74e0` 修掉「先解绑再判残留」 |
| 8 | 索引快照后新用途的 TOCTOU（8.5） | **已修复** | `16c918034`（`CloseIdentity` + 索引锁）；用例 C18/C19 |
| 9 | 生产用途接线与覆盖声明（第 10 节） | **开放** | 身份可得已实证；ICB/模型被拒已阻断；几何 BDA 仍未接线 |
| 10 | 共享设备其他上下文继续提交未覆盖 | **开放** | 缺真实设备并发用例 |
| 11 | 设备阶段失败注入 / 几何保留项关闭用例 | **开放** | 可由受控夹具构造，缺用例 |
| 12 | 份额责任交接（§7.2） | 已修复 | 发行时预留交接邮箱 + 单次发布事务；H9/H10/H11/H12/H13；显式 `DrainOrphans` |
| 13 | 索引外部寿命与关闭排空（§12.5.1） | 已修复 | `ResourceUseIndexAccess` + `DrainUseIndex` 可重试 Blocked + 单调总预算；I1–I8、G1/G2、G1-e/G1-f |
| 14 | 登记失败 fail-closed（§12.6） | 已修复 | U3/A6/A7、C8/C9、BO-35；登记拒绝闩阻断 dispatch/draw |

「未闭合」不等于「已发生故障」。本表只声明证据充分性，不宣称已观察到具体崩溃；
第 9 项不得因门禁变绿而改成闭合。

> 第 10、11 项原文把「用例缺失」写作「无设备环境无法构造」「超出可安全落地
> 范围」，属于把工程未完成表述为环境限制，已按实测代码更正。生产接线仍是
> 本专项必须完成的工程任务，不是外部阻塞。

## 12. 第四轮冻结设计（闭入线性化点）

本节是**设计目标**，实现进度以第 11 节与 `p4-*` 任务状态为准。

### 12.1 为什么当前没有闭入

`ResourceUseIndex::Query()` 在索引锁内取快照，**释放锁之后**才逐个询问集合；
`ResourceUseSet::AddUseWithDeps()` 在集合 `state_lock` 内改用途槽，之后才在
`SyncIndexLocked()` 里取索引锁登记。两段之间没有共同的可证明边界：

- 查询得到的 `Empty`/`Unindexed` 只说明「快照时刻没有登记项」；
- 快照之后、退休执行之前的任何一次成功登记都不会进入这次结论；
- 因此「闭入后仍无用途」这件事目前**没有证明**，`Empty` 不能作为稳定判据。

「设备静默」也不能补上这个洞：静默只描述 GPU 当前空闲，不阻止所有者之后提交
一条已录制的命令。

### 12.2 冻结的线性化点：索引锁

把 `ResourceUseIndex::lock` 作为「关闭用途」与「登记用途」的**唯一**串行化点。
不新增任何权威，只让已有的登记路径与新增的关闭路径共享同一把锁。

新增语义（`ResourceUseIndex`）：

| 操作 | 语义 |
|---|---|
| `CloseIdentity(key)` | 在索引锁内置该身份的 `closed` 位。此后 `Register` 为它返回 `Closed`。 |
| `Register(set,key,epoch)` | 在**同一次持锁**内判定 `closed`：已关闭时**仍然登记条目**，但返回 `Closed`，由调用方终止对应命令。 |
| `Query(key,out)` | 快照后逐集合询问的结果里，只要出现「关闭后新登记」的条目即判 `Pending`；`Empty` 仅在关闭后没有任何新条目时成立。 |
| `ReopenIdentity(key)` | 仅限撤销一次**未受理**的关闭（登记回滚/创建失败），身份换代不需要。 |

关键取舍：`Register` 遇到已关闭身份**登记而不是丢弃**。丢弃会把漏账写进
`unproven`，使该身份永久 `Unknown`（无法回收，也无法区分真实用途）；登记后
返回 `Closed` 既可让调用方立即终止命令，又保证「即使调用方不理会返回值，
这笔用途仍在账上」，属于失败安全方向。

### 12.3 正确顺序

```text
受理退休（管理侧）      AcceptClosing：Live → Closing（份额/新请求被拒）
    ↓  同一次调用内
CloseIdentity(本体身份)  索引锁内置 closed
    ↓  之后任意时刻
Query(本体身份)         此后不再可能出现未入账的新用途
    ↓  仅当 Empty/Pending 收敛
RetireDetailed / RetireQuiesced
```

- 必须**先受理、后关闭索引**：反过来会在「索引已关闭但受理失败」时得到一个
  谁都不能再使用、也没有人负责退休的身份。
- 顺序允许出现窗口：受理与 `CloseIdentity` 之间到达的用途会正常入账，使
  `Query` 得到 `Pending`，只是多等一轮泵；不会误放行。
- `CloseIdentity` 幂等；重复受理（`AlreadyAccepted`）不必重复关闭。

### 12.4 锁序（按路径记录，不是一条全局链）

以下是**逐路径**实际观察到的持锁嵌套；它们不能拼接成一条连续链，也不证明不存在
其他嵌套：

| 路径 | 嵌套顺序 | 依据 |
|---|---|---|
| 份额发行 `AcquireBufferShare` | `share_gate → entries_lock` | `BufferManager.cpp:744-800` |
| 退休执行 `ExecuteRetireThunk` | `share_gate → entries_lock` / `index.lock` / `graph.serial` | 执行器持 `share_gate`；载荷析构可回调 `Release → Pump` |
| 受理 `RequestRetirement` | `entries_lock → closing_lock`；`entries_lock → graph.serial` | `BufferLifecycleBook.h:539-543` |
| 图探针 `ProbeClosing` | `graph.serial → closing_lock`，不取 `entries_lock` | `BufferLifecycleBook.h:315-330` |
| 用途登记 | `ResourceUseSet::state_lock → ResourceUseIndex::lock` | `VKResourceUseSet.cpp` |
| 用途查询 | `index.lock` 取快照/引用 → 释放后取 `state_lock` → 尾部再取 `index.lock` 记统计 | `ResourceUseIndex.cpp:605-607` |

- **未观察到、也未证明不存在**：`graph.serial → entries_lock`、
  `index.lock → entries_lock`、`index.lock → graph.serial`。新增路径若引入其中任一条，
  必须重新论证是否成环；不得沿用本条目的表格当作已排除。
- `Visit` / `Pump` 的回调与执行器都在锁外调用（`BufferLifecycleBook.h:836-870`），
  因此 `entries_lock` 不与 `ResourceUseIndex::lock` 嵌套；`CloseUseAdmission`
  由 `Visit` 回调触发，同样在锁外执行。
- 执行器用 `TryLock` 而非阻塞取 `share_gate`：销毁载荷会回调 `Release → Pump`，
  阻塞锁会在非递归互斥量上自锁；`TryLock` 失败即返回 `Waiting`。
- 禁止持 `index.lock` 调用驱动、分配大对象或等待条件变量。
- 禁止持 `entries_lock` 调用执行器。

### 12.5 索引寿命与重绑定

`ResourceUseSet` 在**析构入口之前**完成解绑：由命令所有者（持有该集合的对象）
在 `Discard`/`Reset`/`Retire` 收尾时调用 `DetachSetFromIndex()`；析构函数只做
复核，不再是唯一解绑点。

- 两阶段重绑定：`BindUseIndex(new)` 先在 `state_lock` 内摘除旧索引登记并置
  `index_migrating`，释放集合锁后等待旧索引在飞查询退出（`DetachSetAndWait`），
  再在新索引登记当前用途。禁止在持集合锁期间等待查询——查询需要集合锁才能结束。
- **`DetachSetAndWait` 保护的是集合对象，不是索引对象。** `ResourceUseIndex::Query`
  在最后一次 `DropSetRef` 之后仍会再次取索引锁写统计
  （`ResourceUseIndex.cpp:605-607`），所以「引用归零」不等于「整个 `Query` 已返回」。
  索引自身的析构必须由索引所有者协调（阻止新查询 + 等所有在飞 `Query` 离开），
  不能拿集合引用计数代替。
- 生产上 `BindUseIndex` 只在 `VKCommandBuffer.cpp:146` 以设备属性里的**同一个**
  索引指针调用（同指针即提前返回）；切换到另一个索引不是现存生产路径。
- 允许的切换契约（已由 C26/C31 覆盖）：新索引先登记当前用途 → 释放集合锁 →
  对旧索引 `DetachSetAndWait`（摘条目并等在飞引用归零）→ 再允许旧索引析构。
  A→B→A 必须重新登记，不得因「曾经登记过」跳过；解绑后两侧都不得残留条目。
- **索引析构的判据是在飞查询数，不是集合引用数。** `Query` 在 `DropSetRef` 之后
  仍取索引锁写统计（`ResourceUseIndex.cpp`），因此提供：
  - `InFlightQueryCount()`：整个 `Query`（含尾部统计段）的在飞计数；
  - `CloseQueryAdmissionAndWait(timeout)`：关闭查询准入并等在飞归零，超时返回
    false，调用方不得析构；关闭后新查询保守返回 `Unknown`；
  - `SetQueryTailBarrierForTesting`：停在「引用已释放、尾部统计未取锁」的窗口。
  C30 证明「引用归零 ≠ Query 返回」。
- 设备侧：`VulkanDevAttr::CloseVkObjects` 在拆除前读取在飞计数，非零只记录契约
  违反、不阻塞关闭（§5：关闭/析构不作安全机制）。真正的析构门禁由需要并发查询
  的索引所有者显式调用 `CloseQueryAdmissionAndWait`。

- 测试同步点补充：`ResourceUseSet::SetPreRegisterBarrierForTesting` 停在
  「用途已合并、索引尚未登记」，用于钉住「早期闭入检查通过后才受理退休 + 容量
  耗尽」的交错（U5）；回调持 `state_lock`，只允许操作索引。
- `Forget` 只能在 `CloseIdentity` 之后调用，且仍有登记项时拒绝；它摘的是
  「已死身份的覆盖与漏账记录」，不是「仍然活着的用途」。

### 12.5.1 索引外部寿命协议（p9-index-design，已实现）

内部在飞计数只覆盖「已经进入 `Query` 的调用者」。仍有两类访问它无法保护：

1. 已取得 `ResourceUseIndex*`、尚未调用 `Query` 的线程；
2. 关闭开始后才走到取指针的调用者。

因此**索引寿命不能只靠索引自身计数**，必须由所有者把「取指针」与「准入」合并
成一步。当前实现（`fix/buffer-lifecycle-infra`，2026-12-11，第三轮修订）：

- **所有者**：`VulkanDevAttr` 持有一个**独立控制块** `ResourceUseIndexControl`
  的所有者引用；控制块同时持有「设备级门 + 索引对象」。索引指针私有，只由控制块
  创建与销毁。`VulkanDevAttr` 析构只交还所有者引用，**不能**销毁仍被 acquire
  窗口/访问租约使用的门锁与索引。
- **唯一取用入口**：`VulkanDevAttr::AcquireUseIndex()` 委托控制块返回 RAII
  `ResourceUseIndexAccess`。控制块门内完成三步：
  1. `closing`/索引为空 ⇒ 返回空租约；
  2. 否则 `++acquiring`（把「已读指针、尚未进入索引」的调用者计入）并为该窗口
     `RetainLease()`，读出索引指针，**释放门锁**；
  3. 构造 `ResourceUseIndexAccess`（索引锁内准入，同时持有控制块引用），随后
     再取门锁 `--acquiring` 并唤醒关闭。
  调用方**不得**直接持有裸 `ResourceUseIndex*` 跨调用使用。
- **关闭协议**：`VulkanDevAttr::ShutdownUseIndex(timeout)` → 控制块
  `Shutdown(timeout)`：
  1. 取门，置 `closing=true`（此后新租约为空），等待 `acquiring` 归零；
  2. 再以**同一总预算**的剩余值调用
     `ResourceUseIndex::CloseQueryAdmissionAndWait()`，等待访问租约与在飞查询；
  3. 只有两步都成功才允许销毁索引；引用归零由控制块负责。
- **关闭状态机**：`DeviceCloseStage::DrainUseIndex` 位于 **`RetireResources` /
  `CloseDomains` 之前**、`DestroyDependents` 之前。失败报告**专用可重试
  `Blocked`**（其它 post-quiesce 失败仍为 `Error`），且**零副作用**：没有任何
  资源被退休、没有域被清、任何依赖 / tracker / VkDevice 都不会被拆除；外部
  持有者释放租约后同一 `Close()` 可幂等重试。`DestroyDevice` 里的
  `CloseVkObjects` 只做非阻塞复核，不再承担排空决策。
- **预检门**：`VulkanDevice::PrepareCloseGate()`（`DeviceClosePolicy::prepare_gate_only`）
  只推进到 `DrainUseIndex` 完成为止，返回**非终态** `DeviceCloseStatus::GatePrepared`。
  宿主在退休资源/拆依赖树之前先调用它，因此高层关闭也具备「排空失败即零销毁」。
  `use_index_gate_drained` 与 `quiesce_proven` 是**彼此独立**的事实：预检完成
  只跳过 `DrainUseIndex`，完整关闭**始终**执行 `Quiesce`（同一提交纪元内已证明
  时复用）。静默证明带提交纪元：静默后的任何新提交都会作废旧证明。
- **退休期封门**：`DeviceCloseStage::SealUseIndex` 位于 `CloseDomains` 之后、
  `DestroyDependents` 之前。`VulkanDevice::SealRetirementAccess()` 永久关闭
  `AcquireForRetirement()` 并排空在飞访问；失败返回可重试 `Blocked` 且零销毁。
  封门一旦开始不会重新开放管理准入。设备丢失出口同样先封门再拆依赖。
  宿主（`AppFramework`）在退休上下文之前推进
  `StopAdmissions → ResolveRecorded → DrainSubmitted → Quiesce`，避免上下文与
  设备互相等待，并保证生产路径在关闭提交准入后退休。
- **索引寿命与准入分离**：内部持有者（命令单元的使用集合）用
  `PinUseIndex()` / `ResourceUseIndexPin` 只延长索引寿命、**不**计入关闭等待；
  每次 `Begin` 另取短期准入租约（`AcquireUseIndex()`）覆盖「读门 → 驱动
  `vkBeginCommandBuffer` → 发布 Recording」的关键窗口，返回即归还。只有准入
  租约与在飞查询参与排空。已有引脚**不能**代替准入：封门后 `Begin` 必须失败。
  关闭只封外部准入（`closing`），查询准入在控制块真正析构时才永久关闭。
- **管理侧证据访问**：`AcquireUseIndexForRetirement()`（`BufferManager::
  AcquireBufferUseIndexForRetirement`）不受 `closing` 限制，用于身份闭入、查询与
  `Forget`，仍计入在飞访问；控制块销毁前必须归还。`Unindexed` 只表示「从未
  接线」（无设备且无注入索引）；设备存在但取不到索引 ⇒ `Unknown`，静默路径
  不得据此退休。
- **析构兜底**：`~VulkanDevice` 在销毁任何依赖之前先做一次非阻塞索引排空；
  若 `acquiring` 窗口或访问租约仍在，**整组保留**（依赖、tracker、VkDevice 与
  `VulkanDevAttr` 本身都不销毁、不摘表），并如实报告。不得只保留控制块却
  删除 `VulkanDevAttr` —— 调用者可能仍持有它的门/索引，`this` 会悬垂。
  无访问者时，未经 `Close()` 的析构会执行一次真正的兜底拆除，而不是把
  tracker/VkDevice/属性一起泄漏。
- **门指针恒定**：`VulkanDevAttr::use_index_control` 在整个属性寿命内不变，
  所有者引用只在 `~VulkanDevAttr` 归还。关闭只影响准入，不再把指针置空 ——
  「读到指针、尚未进入门」的调用者因此不会读到已释放的控制块。
- **时间源**：设备门与索引排空共用基于 `GetMonotonicSec()` 的单一 deadline；
  系统墙钟回拨不得延长等待（I7/I8）。
- **与集合的关系不变**：`BindUseIndex` 的迁移只在拥有者约定下串行执行；
  允许切换时按 §12.5 的顺序（新索引登记 → 释放集合锁 → 旧索引摘除并排空）。
- **禁止**：把 `CloseQueryAdmissionAndWait` 当成「返回即可安全析构」的充分条件；
  它只证明已进入计数的查询与租约退出，不证明没有调用者正停在「已读指针」窗口。
  必须先封设备门。

验证：`TestUseEvidenceCore` I1–I8；`TestBufferC03Evidence` G1/G2/G3（G3 走
真实 `~VulkanDevice`）；`TestBufferCloseGate` G1-e/G1-f/G1-g；
`TestSubmissionTracker` 关闭阶段顺序与丢失出口。

### 12.6 用途登记失败必须阻断命令

**状态：已实现（`fix/buffer-lifecycle-infra`，2026-12-11）。**

1. `SyncIndexLocked()` 返回 `Ok / IdentityClosed / RegistrationFailed`；
   `AddUse` / `AddUseWithDeps` / `ExecuteSecondary` 在任一失败时返回 `Rejected`
   （reason 分别为 `identity-closing-no-new-use` / `index-registration-failed`）
   并整体回滚主用途、依赖闭包、事务租约与本次索引登记。
2. 回滚路径不再留下永久 `unproven`：命令没有发出，未登记的用途不存在；留下漏账
   只会让该身份永远无法退休。`Register` 的 `mark_unproven=false` 只用于可回滚
   路径；重绑定（无回滚点）仍标不可证明。
3. `ResourceUseSet` 记录「登记拒绝」闩；`Dispatch`/`DispatchIndirect` 与
   `DrawMeshTasks*` 在证据不完整时不再发出命令。阴影 pass 的附件登记失败改为
   放弃本 pass 绘制，不再只告警继续。
4. 覆盖声明（`DeclareFullCoverage`）与关闭共用索引锁，避免「先声明后关闭」的
   竞态（既有实现，本阶段复核保留）。

验证：`TestUseEvidenceCore` U3/A6/A7/U5、`TestBufferC03Evidence` C8/C9、
`TestBufferHandleLifecycle` BO-35。

### 12.7 静默的适用范围

- 已闭入且 `Empty`（或全部用途经所有者 reset/discard 并已证明完成）时才可
  免静默退休；`Pending`、`Unknown`、未覆盖、提交结果不明一律等待。
- 设备静默仍可用于两类明确场景：关闭序列里已确认没有录制/可重提交命令单元的
  最终退休；以及**未声明覆盖**的过渡路径，但必须计入关闭报告的滞留计数。
- 共享设备的一次 `vkDeviceWaitIdle` 不是排他证明：至少要求设备层在该时段关闭
  提交准入，或为其他上下文提供各自有效的完成证据；否则只能如实 `Blocked`。

### 12.8 关闭的可重试阶段

```text
StopAdmissions → StopProducers → 收敛命令所有者（录制/已录制/可重提交）
→ 取得证据（提交完成或已证明静默）→ 逐项交接（凭据簿/几何/份额）
→ 残留为零 → DestroyDependents → 解绑/dispatch 注销
```

每一阶段失败返回 `Blocked` 并保留协调器；**不得**先 `Clear` 再检查保留项，
也不得在 `ready=false` 之后依赖只在 ready 时运行的泵。几何注册表要区分：

- 延迟借用记录（`RetainDeferredAsset`，已置 `RB_POOL_RELEASED_ALL`）：没有池
  资源可还，归还后即可销毁，不因池缺失而 `PoolMissing`；
- 仍持有池资源的退休记录：必须在池存活且成对静默（或凭据完成）时推进，
  未走完时保留 targets 与池，允许下一轮关闭继续泵。

### 12.9 生产接线的最小证明

只有同时满足下列条件，才能为某类 Buffer 声明 `DeclareFullCoverage`：

1. 创建该 Buffer 的路径拿到了本体身份（托管句柄与本体身份已建立真实关联）；
2. 每个可能访问它的命令单元都能**枚举**出它（含 BDA 内联地址、间接绘制、
   线条/文本管线、回读、原生 `VkBuffer` 入口）；
3. 每条路径在录制前登记用途，登记失败即不发出命令；
4. 关闭/丢弃路径与提交同一套三态收据。

第 2/3 条对 **GPU 驱动的间接绘制**不可逐命令完成：接管后命令与实例由剔除输出
生成，CPU 不知道本帧读了哪些几何。这类路径以**装配期持有份额**满足同一目的：
装配时对将被引用的每个 IBO/VAB 取得 `ResourceHolderShare<BufferTag>`，随批次或
行表生命周期归还，退休由 `LiveSharesThunk` 阻塞。份额不是完成证明，但它给出
「此后仍有 CPU 侧持有」的可证明事实，不依赖对 GPU 的逐条观测。

任一条缺失时保持未声明覆盖：退休只能靠静默加滞留计数，并在报告中可见。
逐路径结论见 `doc/buffer-c03-wiring-audit.md`。

### 12.10 本轮任务映射

| 设计小节 | 任务 |
|---|---|
| 12.2–12.4 | `p4-fix-admission`、`p4-fix-index` |
| 12.5 | `p4-test-index`、`p4-fix-index` |
| 12.6 | `p4-fix-index`、`p4-fix-wiring` |
| 12.7 | `p4-fix-use`、`p4-fix-legacy` |
| 12.8 | `p4-fix-close`、`p4-fix-geometry`、`p4-fix-credential` |
| 12.9 | `p4-audit`、`p4-fix-mapping`、`p4-fix-wiring` |

Windows 并行构建曾出现 `ULRE.Vulkan.lib` 损坏；改用 `/m:1` 只是规避，根因未归因，
不作为任何结论的依据。

### 12.11 并发诊断工具现状与替代守卫

本仓库当前的 Windows 构建链是 MSVC（VS18 2026），没有 `clang-cl`，工程也没有
配置任何 sanitizer。因此：

- **不可用**：Clang 的 `-Wthread-safety` 注解检查（`GUARDED_BY` 等）、
  ThreadSanitizer、AddressSanitizer 的并发检测。MSVC 没有等价物。
- **已实现的替代守卫**（可执行、可观察）：
  1. `ResourceHolderRegistry` 拥有者线程守卫：越界发行/归还/计数返回
     `WrongThread` 或保守值，`ForeignThreadCallCount()` 可断言；
     由 `BufferManager::SetBufferHolders` 在生产与夹具同一入口启用。
  2. `BufferLifecycleBook::entries_lock`：记录表内部同步，只读询问可跨线程。
  3. `BufferManager::share_gate`：发行与退休执行互斥，执行器用 `TryLock`
     避免嵌套泵动自锁。
  4. 测试用可控同步点（`SetShareIssueBarrierForTesting`、
     `SetQueryBarrierForTesting`）把交错变成确定事件，而不是靠 `Sleep` 撞时序。
  5. 线程收尾：`StopThreadOrExit` 两次有界等待后 `_Exit(3)`，不带着运行线程
     离开作用域析构夹具；硬终止分支本身需要子进程隔离才能自动覆盖。
- **覆盖盲区**：守卫只能发现「线程越界」，不能发现同线程重入导致的逻辑错误；
  不能证明锁序无环；未启用守卫的注册表（如字体）上的竞争仍在盲区；
  `HasPendingReturnRef` 由图探针跨线程调用，其线程归属尚未审计。
- **归因义务**：任何「无数据竞争」的结论都必须写明由哪条证据保证。
  「测试通过」「压力跑过」不是证据。
- **启用条件**：若将来引入 `clang-cl` 或 TSan，应把 C03、份额、索引与关闭
  套件纳入动态检查，再补充机器可验证的结论。

## 13. 生命周期基建交付（2026-12-11，`fix/buffer-lifecycle-infra`）

本阶段只交付基建，不代替回读/线条/VDM/文本与整体 GPU 验收。

### 13.1 份额责任

- `ResourceHolderCookie` 持有与槽表同阶的交接邮箱；每份份额在 `Acquire` 时按
  槽位索引预留一格。析构路径只写格子（`handoff_lock`），不分配、不访问槽表。
- 注册表析构先 `SealForDestruction()`：封住新发布并等待在飞发布退出后再释放
  `cookie`；`ResourceHolderShare` 的 `Release` / `ReleaseOnDestroy` 进入发布
  临界区后才解引用注册表。
- `orphan_pending` 改为原子；`HasOrphanOverflow()` 只表示交接邮箱不变量被破坏
  （诊断位），不再是「64 项环满」的正常状态。
- 用例：H9（单条越界析构）、H10（256 份超过原环容量）、H11（钩子失败重试）。

### 13.2 索引外部寿命

- `ResourceUseIndexAccess`：取指针与准入检查在同一临界区；关闭后返回空。
- `CloseQueryAdmissionAndWait(timeout)` 使用**单一总预算**，同时排空访问租约与
  在飞查询；虚假唤醒只消耗剩余预算；`timeout <= 0` 只做一次非阻塞检查。
- `VulkanDevAttr` 隐藏裸索引指针；`CloseVkObjects` 在销毁 tracker/设备前等待
  排空，失败返回 `Blocked` 并保留全部上下文；析构兜底路径未排空时泄漏索引对象。
- `VulkanCmdBuffer` 在 `Begin` 取得租约并绑定集合，成员析构顺序保证集合先解绑；
  `BufferManager` 的查询/声明/`Forget` 逐次取租约。
- 用例：I1（取权未查询）、I2（非正超时）、I3（关闭后拒绝）、I4（在飞查询与
  总预算）、I5/I6（解绑、同指针重绑定、在飞查询时重绑定）。

### 13.3 登记事务

- `SyncIndexLocked` 返回 `Ok / IdentityClosed / RegistrationFailed`；可回滚路径
  不留下永久 `unproven`，重绑定路径保留不可证明标记。
- `ResourceUseSet` 记录登记拒绝闩；`Dispatch`/`DispatchIndirect`/`DrawMeshTasks*`
  在证据不完整时不再发出命令。
- 用例：U3、U5、A6、A7、C8、C9、BO-35。

### 13.4 未覆盖与前提

- 非 Linux POSIX 的子进程探针未验证（`TestThreadTeardown` 如实 SKIPPED）。
- 线程 ID 复用仍是守卫的已知限制。
- 生产调用点仍须满足：命令单元 `Begin` 时设备索引可用（关闭后 `Begin` 会拒绝）；
  阴影 pass 附件登记失败会放弃该 pass 绘制。
- 回读满队提前释放、来源保活、线条、VDM 子区间、文本缓冲与最终 GPU 验收
  **仍未完成**，不得由本阶段结论替代。

## 14. 第三轮复核修正（2026-12-11，`fix/buffer-lifecycle-infra`）

本轮只处理四条复核结论；不扩展生产路径覆盖。

### 14.1 设备/属性寿命

- 门与索引移入 `ResourceUseIndexControl`：所有者、acquire 窗口与访问租约各持
  一份引用，引用归零才销毁。
- `~VulkanDevice` 在拆任何依赖前做非阻塞索引排空；未排空时整组保留（含
  `VulkanDevAttr`），**但包装器本身已析构，必须先摘除设备表项**，否则
  `FromDevice()` 会返回悬垂指针。被保留的 `attr` 以后若再进 `CloseVkObjects`，
  命令池 `UntrackObject` 因找不到 owner 而跳过（只影响泄漏归因）。
- `ResourceUseIndexAccess` 由控制块交付时持有控制块引用；直接以裸索引构造的
  兼容用法不变（调用方必须自行保证索引寿命）。
- 用例：G3（真实 `~VulkanDevice` + 未释放租约 + 非空伪句柄验证设备表已摘除）。

### 14.2 关闭阶段的重试语义

- **第五轮修订**：次序改为 `DrainUseIndex → RetireResources → CloseDomains →
  DestroyDependents → DestroyDevice`；`DrainUseIndex` 失败仍是 post-quiesce
  唯一可重试 `Blocked`，且现在是**零副作用**（没有资源被退休、没有域被清）。
- **第七轮修订**：`CloseDomains` 与 `DestroyDependents` 之间插入
  `SealUseIndex`（退休期管理访问封门），失败同为可重试 `Blocked` 且零销毁；
  设备丢失出口在拆依赖前也执行该阶段。
- **第八轮修订**：封门失败后重试必须继续排空，不能因「门已关闭」直接成功；
  `use_index_retirement_closed` 只在门关闭**且**索引静默时为真。提交准入改为
  窗口租约：`CloseStopAdmissions` 封门，`CloseDrainSubmitted` 等待已获准的
  提交窗口退出后才判定 tracker；`DeviceQueue::SubmitDetailed` 从预留到提交
  绑定全程持有该租约。
- `GraphicsContext::Close` 仅在设备提交准入已关闭（设备整体关闭）时封设备级
  退休访问；独立关闭共享设备上的上下文不封闭其它上下文的证据入口。共享设备上
  的独立关闭本身也改为 fail-closed `Blocked`，见 §15.1。
  由 `ContributorRetireResources` 驱动的退休同样不提前封门：最终封门由设备
  状态机的 `SealUseIndex` 阶段在所有贡献者退休之后执行。
- `VulkanDevice::PrepareCloseGate()`（`prepare_gate_only`）让宿主在退休资源与
  拆依赖树之前先完成同一道 CPU 排空门；完整 `Close()` 不会跳过静默，只复用同一
  提交纪元内仍有效的静默证明。
- 报告新增 `resources_retired` / `domains_closed` / `dependents_destroyed` /
  `use_index_gate_drained`，`VulkanDevice::Close` 跨重试保留这些事实。
- 真实 `CloseRetireResources` 在成功退休后摘除贡献者，重试不会再次退休；
  由 `ScenarioDrainRetryDoesNotRepeatRetirement`、G1-e/G1-g/G1-h 钉住。

### 14.3 设备丢失终态出口

- `FinalizeDeviceLost` 先关闭提交准入并排空已取得的 CPU 提交窗口，再执行
  `DrainUseIndex`；设备丢失免除 GPU 完成证明，不免除 CPU 线程排空。
  任一 CPU 屏障超时均返回 `Blocked` 并保留上下文。
- CPU 访问排空后才退休资源；退休不完整返回 `DeviceLostLeaked`，保留贡献者、
  依赖和设备。退休成功后封闭退休管理访问，封门失败仍为 `Blocked`。
- 退休访问排空成功 ⇒ `DestroyDependents` → `DestroyDeviceOnLost`（允许强制关闭
  tracker，`vkDestroyDevice` 对丢失设备合法）→ `DeviceLostFinalized`。
  依赖拆除失败返回 `DeviceLostLeaked`，整组上下文保留，**不调用**
  `DestroyDeviceOnLost`；该状态不是终态成功（`IsTerminalSuccess()==false`）。
- `TestSubmissionTracker` 覆盖 CPU 提交窗口次序和阻塞；`TestAppFrameworkClose`
  覆盖静默阶段设备丢失注入、保留未收敛模块及重试。仍无真实硬件设备丢失夹具；
  驱动真实 `VK_ERROR_DEVICE_LOST` 行为明确未验证。

### 14.4 份额责任的长寿命承接

- `ResourceHolderShare` 持 `SharedPtr<ResourceHolderCookie>`；封口后的晚到
  归还/析构直接写入 `ResourceHolderOrphanLedger`（进程级、互斥保护）。
- 台账按注册表 `owner_id` 归因：`DrainFor(owner_id, out)` 只消费本实例的记录，
  并带回身份供逐条日志；`Drain()` 仅用于进程收尾。台账上限 4096 条；溢出不
  再合并到“最后一个 owner”，而是按 owner 独立计数（有界桶），桶满后单列
  `unattributed`，任何 owner 的 `DrainFor` 都不得消费它。
- 注册表析构（`SealAndTransferResponsibility`）**不读取槽表**，而是读取每次
  `pending_return` 变化时维护的、独立加锁的责任镜像。因此注册表在非拥有者
  线程析构也能完整转交；不会再出现“先置完成位、再因线程不符返回”而丢责。
- 槽位 `handed_off` 只表示“责任当前由某退休簿持有”。`~ResourceRetireBook`
  会把仍未完成的记录按 `owner_id` 转回台账，因此簿先于请求消亡时责任仍有
  确定去处，而不是依赖一个布尔位的运气。
- `GraphicsContext::Close` 成功终态后封口本上下文注册表并按 owner 消费、
  逐条告警；`Blocked` 路径不消费。宿主收尾的
  `DrainAllRegisteredOrphanLedgers()` 是所有 Tag 的最后消费者，负责报告封口
  之后才到达的晚到责任。
- 无法归因的溢出在 `GraphicsContext::Close` 入口直接 `Blocked`（零销毁）；
  `ResourceDrainReport::abandoned_unknown` 使 `Clean()` 无法成立。
- 用例：H14（真实析构 + 显式泵动）、H15（多注册表不串账）、H16（已交接
  不记为遗弃）、H17（非拥有者封口仍转交）、H18（溢出按 owner 归因 +
  未知残留）、H19（退休簿先消亡转回台账）、H20（封口后晚到责任由收尾消费）。

## 15. 共享设备上的独立关闭、外层提交租约与排空预算（2026-12-11）

本节记录共享设备关闭与提交边界的收口；贡献者退休与依赖销毁亦已拆分至 `SealUseIndex` 前后。

### 15.1 共享设备上的独立上下文关闭必须 fail-closed

此前 `ECSContext::Close` / `GraphicsContext::Close` 在「设备准入仍开放」时会
自行驱动 `ResolveRecorded → DrainSubmitted → Quiesce` 然后退休 GPU 对象。该证据
只是**点**证据：静默点之后仍有别的上下文（其它世界/图形上下文）可以提交，而它们
借用的正是本上下文即将释放的对象。

现规则（不以已登记贡献者数量推断提交者全集）：

- 设备仍接收提交（`AreAdmissionsOpen()==true`）且静默未证明 ⇒ 无论贡献者表中有
  一个还是多个上下文，在退休任何资源之前返回可重试 `Blocked`，原因说明
  「standalone context close cannot prove GPU quiesce」。
  该路径**零销毁**：不退休资源、不解除宿主借用、不注销贡献者。
- 收敛路径只有两条：由设备所有者关闭提交准入并建立静默（`AppFramework::Close`
  或 `VulkanDevice::Close`），设备在 `RetireResources` 阶段反调
  `ContributorRetireResources`；或等设备关闭开始之后重试本方法。
- 单个已登记贡献者不代表设备提交者全集；独立上下文不自行补齐设备证据。设备所有者
  关闭准入并建立静默后，贡献者回调再执行资源退休。
- 设备丢失仍走既有 `finalize_on_device_lost` 策略；无设备的纯 CPU 路径不变。

行为变化：多世界/多上下文共享设备时，**独立关闭某个世界或图形上下文不再成功**，
会得到 `Blocked` 直到宿主开始关闭设备。这一变化是被显式接受的。

### 15.2 `CloseDrainSubmitted` 的单一总预算

`DeviceClosePolicy::drain_timeout_ns` 此前被用了两次：先给
`WaitSubmitAdmitters` 一份完整预算，再给 tracker 轮询重新起算一份，最坏耗时翻倍
且与文档（「单次推进的预算」）不符。

现实现：入口用 `GetMonotonicUs()` 取一次 deadline，准入窗口等待与 tracker 轮询、
sleep 全部使用**剩余**预算；剩余为 0 时只做一次非阻塞检查。时钟来自平台单调
时钟，系统时间回拨不会延长或缩短等待。失败原因新增 `budget=` 与 `admission_wait=`
以便区分「准入窗口没退出」与「tracker 无法证明完成」。

用例：`TestBufferC03Evidence` G11（准入窗口先占 75% 预算后放行、tracker 仍无法
证明完成 ⇒ 总耗时被压在 1 份预算内，实测 212ms / 预算 200ms）。

### 15.3 外层帧提交事务租约与空录制命令单元收口

- **外层 `FrameSubmission` 租约**：`RenderTargetData::SubmitDetailed` 与
  `SwapchainRenderTarget::Submit` 在 `PrepareSubmit` 之前取得设备
  `BeginSubmitAdmission()` 租约，覆盖整个 `queue->SubmitDetailed` 调用及队列返回后
  的 `CommitSubmitted` / `CancelReservation` / `MarkSubmitUnknown` 结算，避免并发关闭
  在 `CloseDrainSubmitted` 提前放行。
- **空录制命令单元收口**：`DeviceQueue::SubmitDetailed` 对未登记资源用途
  （`GetActiveUseCount()==0`）且未进入关闭协议的 `Recorded` 命令单元不加入
  `UseSetSubmitGroup`（避免阻塞连续重录或故障重试后永久冻结），但在成功提交后立即
  收口复位，避免 `UseSetAuditRecorded` 计数永久滞留导致 `CloseResolveRecorded` 阻塞。
- **静默后纹理退休请求簿排空**：`GraphicsContext::Close` 在设备静默已证明后，除
  Buffer 类请求外，同步通过 `TextureManager::RetireTextureAssetOnQuiesce` 排空
  `credential_retire_book_` 中的 `TextureAssetRequests()`。
## 16. 第十六轮收口（2026-12-11，`fix/buffer-lifecycle-infra`）

本节只记录**本轮新增的结论与证据**，不重复 §1–§15 已冻结的内容。所有结论都以
已在册并通过的用例为凭据；全量 `ctest` 387 项全通过（`BidirectionalMapStressTest`
的迭代规模已由仓库所有者下调，不再超时）。

### 16.1 发行与退休执行共用同一个线性化边界

`BufferManager::AcquireBufferShare` 与退休执行器 `ExecuteRetireThunk` 共用
`share_gate`：

- 发行侧持锁完成整段「管理侧准入 `CanAcquireShare` → 撤销/拒绝 PendingReturn →
  `Acquire` → **复查 `IsRetireRequested`**」，复查发现期间被受理则立即
  `out_share.Release()` 并返回 false；
- 退休执行侧用 `TryLock`（不阻塞）拿同一把锁，拿不到即返回 `Waiting` 下一轮重数。
  用 `TryLock` 而非阻塞是为了避免「归还栈内递归泵动」在非递归互斥量上自锁。

判别性证据：`TestBufferC03Evidence` C25 —— 用
`SetShareIssueBarrierForTesting` 把发行停在「准入已过、尚未发行」的窗口内受理退休，
断言该次发行被拒、无残留份额与计数、当轮不销毁、窗口结束后身份收敛。
因此「发行与退休在同一边界上互斥」不是口头假设，而是被注入窗口钉住的行为。

### 16.2 生产接线下的线程边界必须被证明已启用

既有边界用例（C28、`TestResourceHolderRights` H7/H9/H10/H12）都在**测试夹具自己
启用**守卫的注册表上运行，只能证明「守卫开启后行为正确」。若生产接线漏掉启用，
它们仍会全绿，而运行时跨线程访问照样是数据竞争。

新增 `TestProductionBoundaryGuardGPU`（真实 `GraphicsContext` → `BufferManager`）：

- PG-1 初始化后 `IsOwnerThreadGuardEnabled()` 必须为真，且初始化阶段
  `ForeignThreadCallCount()==0`；
- PG-2 异线程 `Count`/`LiveShareCount` 返回 `UINT32_MAX`、`HasAny` 返回 `true`
  （保守而非「看起来是零」），并计入 `ForeignThreadCallCount`；拒绝不改变任何计数；
- PG-3 异线程显式发行被拒绝且不残留份额，拥有者线程发行/归还/释放不受影响；
- PG-4 上下文关闭达终态。

**接线点**（三处，缺一即漏）：`BufferManager::SetBufferHolders`（挂接即启用）、
`GraphicsContext` 初始化、`FontDataSourceManage::BindDomainOnce`。

### 16.3 设备直连几何不再是生产可达路径

生产里 `CreateGeometry` 的唯一调用点是 `LineBufferCandidate::Create`，其
`BufferManager` 来自 `GraphicsContext::GetBufferManager()`。此前 `bm` 为空会静默
回落到 `CreateGeometry(device, ...)` 的设备直连实现——产出一份**没有份额、没有退休
环**的几何，关闭期无法证明收敛。

现规则：两条线条管线（`LineRenderPipeline` / `SimpleLineRenderPipeline`）的
`EnsureCapacity` 在 `bm` 为空时记错误并返回 false（跳帧），不再建立直连几何。
`GeometryDataPrivateBuffer` 仍保留为纯设备侧 API，但生产路径不可达。

### 16.4 几何保活窗口必须覆盖「在飞使用者」

`TestGeometryHoldsGPU` 原有 H1–H3 只证明几何自己取/还 BDA 保活份额。真正会出事的
是另一种交错：命令所有者或行表在飞期间持有份额时几何被销毁。新增 H4：

装配后 VAB 句柄在托管侧可见 → 额外取一份份额模拟在飞持有 → 销毁几何后
`HasLiveBufferShares` **必须仍为真**（缓冲不得被判可退休）→ 归还该份额后才转假，
且总数回到基线。

### 16.5 文本三表的在飞扩容与关闭收敛

`TestTextTeardown` 只覆盖空资源表的幂等与源码契约。新增
`TestTextBufferCoverageGPU`（真实设备 + `AppFramework`）：

- TB-1 首帧建立三表 SSBO；
- TB-2 超长多行文本触发 `RebuildTextSSBO` 在飞扩容，设备未静默前旧表留在
  `retired_ssbo` 保活（`TrackedObjectCount` 不得下降）；
- TB-3 同容量下逐帧修改并写入同步；
- TB-4 设备开放准入时独立 `ECSContext::Close()` 必 `Blocked`（不半拆），宿主
  `AppFramework::Close()` 证明静默后全部收敛释放。

### 16.6 设备无关快速回路扩充到 16 项

`ctest -L fast` 从 4 项扩充到 16 项（实测 16/16 通过，14.56s），新增纳入的
纯 CPU 用例：`TestRetirementCredentialClock`、`TestProductionTokenContract`、
`TestProductionRetireWiring`、`TestRetirementReservation`、`TestRetirementQueueSource`、
`TestBufferHandleLifecycle`、`TestBufferLifecycleRepair`、`TestBufferC03Evidence`、
`TestBufferLifecycleAdmission`、`TestBufferCloseGate`、`TestLifecycleOrderInvariants`、
`TestDeferredRetirementQueue`。`scripts/ci/check-thread-contract.ps1` 的 `$fastTargets`
同步更新。

### 16.7 关闭诊断的分层报告口径

`scripts/ci/check-thread-contract.ps1` 三层实测结果：

| 层 | 触发条件 | 本轮结果 |
|---|---|---|
| FAST | 默认 | PASS（16 项） |
| INTEGRATION | `-WithIntegration` | PASS（C03 证据、准入、生命周期修复、Buffer 句柄） |
| DIAGNOSTIC | 默认 | UNSUPPORTED（无 sanitizer 目标，附原因与启用条件） |

退出码：选中层全通过为 0，任一层失败为 1；未选中的层报 SKIPPED，不计为通过。

### 16.8 未消除的限制（不得当作已解决）

- **线程 ID 复用**：新线程可能继承已退出线程的 ID，因而可能被误判为拥有者。
  这是已知限制，不是保证。
- **无真实并发诊断工具**：本机无 TSan/ASan 目标，MSVC 无 `-Wthread-safety`
  等价物；并发安全只由运行期守卫、越界计数、可控同步点与有界收尾支撑。
- **未验证真实物理掉卡**：设备丢失路径以注入方式验收
  （`TestGeometryPoolCloseGPU` G1/G2），不是真实掉卡实测。
- **静默点允许 `Unindexed` 承载退休**：`BufferManager.cpp` 的静默分支当前接受
  `Complete`/`Empty`/`Unindexed`。该策略已由 `TestBufferC03Evidence` C32-b/C32-c
  钉住，收紧的实测依据与前置条件见 §17.1（不能简单收紧）。
- **CMScript / CMAudio 子模块**：`WasmCScriptHost` 缺 `wasm_export.h` 等构建问题
  属外部既有问题，与本次生命周期工作无关，不在修复范围。
## 17. 第十七轮对账与「未覆盖身份静默退休」结论（2026-12-11）

### 17.1 静默分支不再接受 `Unindexed`（已收紧，根因是寿命令牌从未取得）

历史结论（保留备查）：早期尝试收紧时 C11/C25/C27/C28/C29 全部转红，当时判断为
「正常路径会落回 `Unindexed`，且生产没有创建点声明覆盖」。

**2026-12-12 的真实根因**：`BufferManager` 的 `dev_attr_lifetime`（用途索引门的
寿命引脚）**在生产里从未取得**。`GraphModuleManager::GetOrCreate<T>()` 以
`new T(nullptr)` 构造模块、随后才 `SetGraphicsContext(gc)` 挂上下文，所以
`GRAPH_MODULE_CONSTRUCT(BufferManager)` 里的 `GetDevice()` 恒为 `nullptr`。

后果：`HasUseIndexWiring()` 恒假 ⇒ 所有缓冲退休的裁决退化为 `Unindexed`
⇒ 收紧必然阻塞。这也解释了此前「必须放行 `Unindexed`」的实测结论。

**修复（`OnGraphicsContextChanged`）**：模块挂上上下文的那一刻补取引脚
（`AcquireDeviceAttrLifetime`），构造期与挂接期两处尝试、先到先得。修复后
`wiring=1`，缓冲的用途裁决恢复为真实结论。

**最终策略**：

1. `CommitManagedRegistration` 统一调用 `DeclareFullUseCoverage`，托管缓冲无用途
   时判 `Empty`；
2. `ExecuteRetireThunk` 与兼容释放路径只接受 `Complete` / `Empty`；
3. `Unindexed` / `Pending` / `Unknown` 一律等待。

判别性用例：

- C32-b：托管登记后无用途 ⇒ `Empty`，静默可收敛；
- C32-b2：撤销覆盖 ⇒ `Unindexed`，静默下也不得销毁；
- C4：撤销覆盖后凭据退休必须被拒；
- C31：切走后 A 索引为 `Empty`（覆盖已声明）；
- R7：绕过托管登记（未声明覆盖）的旧路径在静默下仍必须 `Failed`。

**关闭被阻塞时的诊断**：`BufferManager::DescribePendingLifecycleBlockers` 会把
每条未收敛记录的 `kind / shares / verdict / covered / closed` 拼进
`CloseReport::reason`，不再只报一个计数。

绕过 `CommitManagedRegistration` 直接使用 `CommitBufferRegistration` 的路径
（目前只有测试）不会获得覆盖声明，因此按 fail-closed 保留责任。新增创建入口时
必须同样声明覆盖。

### 17.2 本轮新增/收口的行为证据一览

| 用例 | 钉住什么 |
|---|---|
| `TestProductionBoundaryGuardGPU` PG-1..4 | 生产接线确实启用守卫；异线程只读返回保守值并记账；异线程发行被拒且不留计数；关闭达终态 |
| `TestTextBufferCoverageGPU` TB-1..4 | 文本三表首帧建立、在飞扩容时旧表保活、逐帧写入、独立关闭 Blocked + 宿主关闭收敛 |
| `TestGeometryHoldsGPU` H4 | 在飞使用者持份额时销毁几何，缓冲仍不得判可退休 |
| `TestVDMPoolLifecycleGPU` V6 | 未绑定时钟/零提交 ⇒ 无阈值（立刻归还），不得挂成永久等待 |
| `TestBufferC03Evidence` C32-a/b/c | Pending 挡静默；`Unindexed` 当前可退休；用途结束后裁决落回之事实 |
| `ctest -L fast` | 设备无关快速回路 4 → 16 项，14.56s |

### 17.3 对账结论

- 全量 `ctest` 串行 **389/389 通过**；`-j4` 并行时 `ArrayStressAndBoundaryTest`
  会因 CPU 争用超过自身时限（单跑 84s 通过），属负载导致的抖动，与本分支改动无关。
- 增量构建仅剩 CMScript 子模块 `wasm_export.h` 缺失（外部既有问题）。
- 接口级契约与评审清单见 `doc/buffer-lifecycle-interface-contract-table.md`。

### 17.4 仍然开放的独立改造（不在本轮范围）

1. **覆盖声明接线**：让生产创建点调用 `DeclareFullUseCoverage()`，之后才能安全
   收紧 `Unindexed`（§17.1）。
2. **静态并发检查**：需引入 `clang-cl`/TSan（§12.11）。
3. **真实物理掉卡**：目前只有注入式设备丢失验收。
4. **线程 ID 复用**：已知限制。

### 17.5 另一会话的崩溃/报错修复（本分支复核后提交）

三项修复与本契约直接相关，已由本分支复核并提交：

| 修复 | 与本契约的关系 |
|---|---|
| `SubmitTexture` 改用 `TextureCmdBuffer*` + `SubmitDetailed`，确定性未提交时 `RequestUseDiscard`/`ConfirmUseDiscard` | 否则「已录制但永不提交」会让 `CloseResolveRecorded` 永久阻塞，关闭只能一直 `Blocked` —— 正是 §6 关闭闸门描述的那类缺陷 |
| `WorldRenderRunner::BindRetirementClockQueue`：目标变化时统一校正纹理/几何/几何资产注册表的退休时钟队列 | 退休时钟队列属于「证据来源」，缓存已释放队列等于用失效证据做水位判断（§4 用途证据判定） |
| `TestRetirementCredentialClock` 补源码契约 | 钉住「目标切换与帧前上传泵必须在解引用前校正绑定」 |

验证：受影响 5 项用例通过；串行全量 `ctest` **389/389 通过**。

### 17.6 不执行合并（单线开发）
本分支 `fix/buffer-lifecycle-infra` 即当前唯一开发线，**不需要回头并入
`fix/buffer-c03-closure`**。合并前置曾核验为可 fast-forward（0 落后 / 81 领先），
该动作按所有者口径取消，记录保留以便日后需要时复查。

## 18. 第十八轮：统一生命周期协调器（2026-12-12）

### 18.1 问题

`BufferLifecycleBook`（BufferTag 专用）与 `ResourceRetireBook<Tag>` 各自实现了一遍
「记录表 + 闭入快照 + 图关闭票据 + 登记/受理/移除 + 泵动」。两套实现必须逐字一致，
否则同一进程里会出现「一个簿已闭入、另一个还能挂新依赖」的分裂；后续纹理、
Shader、Pipeline 若各自再仿写一遍，等于把同一状态机复制四份。

### 18.2 落地

新增 `inc\hgl\core\ResourceLifecycleCore.h`：

- `ResourceLifecycleCore<Tag>` 是**唯一实现**：记录表、`entries_lock` 并发只读、
  `closing_refs` + `closing_overflow` 图探针、`TryClaimClosing/FinishClosing`、
  `Reserve/Register/Forget`、`RequestRetirement`（要求已登记）与 `Request`（自主分配 +
  孤儿责任预留）两条受理路径、以及**唯一**的 `Pump(LifecycleDriver)`。
- 统一枚举 `LifecycleAccept` / `LifecycleExecute`：`AlreadyAccepted` 与
  `AlreadyPending` 同值、`RejectedStale` 与 `Stale` 同值，因此两个外观簿的既有
  拼写、`switch` 与比较保持不变。
- `BufferLifecycleBook`、`ResourceRetireBook<Tag>` 改为**薄外观**（分别
  `-1355 / +115` 行），只保留各自的公开名与统计投影。

关键不变量（与改造前逐条一致）：

| 不变量 | 实现位置 |
|---|---|
| 锁序 `entries_lock → closing_lock`、`entries_lock → graph.serial` | 核心类头注释 + 两个 `Mutex` |
| 探针路径 `graph.serial → closing_lock`，**不碰 entries** | `ProbeClosing` 只读 `closing_refs` |
| 受理即闭入：`MarkClosingRef` 先于票据尝试 | `RequestRetirement` / `Request` |
| **绝不持锁调用执行器** | `Pump` 先拷贝记录，锁外执行 |
| `Pump` 顺序：票据 → 份额 → 依赖 → 执行器 → `FinishClosing` → 移除 | `Pump` |
| `FinishClosing` 失败不得删记录 | `Pump` 中 `waiting_unknown` 分支 |
| 终态不重复调用执行器 | `Entry.terminal` 缓存 |

### 18.3 验证

- 逐项：`TestResourceRetireBook`、`TestResourceHolderRights`、
  `TestResourceRetirementDrain`、`TestResourceLifecycleSnapshot`、
  `TestBufferC03Evidence`、`TestBufferLifecycleAdmission`、
  `TestBufferLifecycleRepair`、`TestFontSourceOwnership`、
  `TestFontSourceRetirement`、`TestBufferHandleLifecycle`、`TestGeometryRetirement`、
  `TestBufferCloseGate`、`TestMultiWorldCloseGPU`、`TestProductionRetireWiring`、
  `TestProductionTokenContract`、`TestManagedResource` 全部通过。
- 全量 `ctest`：**389/389 通过**（串行、单测超时 300s）。

### 18.4 边界

- 本次只做**机制收敛**，不改变任何既有语义（Unindexed 策略、份额、依赖、票据均不变）。
- 纹理/Shader/Pipeline 的接入（`c03-texture-evidence-gate`、
  `c03-shader-pipeline-evidence-gate`）直接复用本核心，不再新建簿类型。
- 全量 `ALL_BUILD` 仍受两处外部环境问题影响（`WasmCScriptHost` 缺
  `wasm_export.h`、vcpkg `z-applocal` 后置步骤），与本次改动无关。
