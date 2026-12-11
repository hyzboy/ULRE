# Buffer 生命周期基建验收记录（2026-12-11）

分支：`fix/buffer-lifecycle-infra`（自 `2b97ed87f` 起）。合并目标 `fix/buffer-c03-closure`，
本阶段不自动推送。

本文只记录**实际执行过**的验证与未覆盖项；未运行的用例不表示为通过。

## 1. 提交清单

| 提交 | 内容 |
|---|---|
| `b65a3a4e3` | 基线与契约复核：份额归还现状、`orphan_pending` 竞争、过时关闭语义 |
| `7444e9439` | 线程收尾确定性同步、子进程探针引号/可执行路径/失败分支 |
| `6621a5b70` | 门禁脚本保留诊断、唯一日志、分层状态 |
| `0aeed36f7` | 份额红灯：256 份越界析构与原环容量、钩子失败重试 |
| `387e75b00` | 份额交接邮箱：发行时预留、析构不分配、注册表析构封口 |
| `1b5e6a38f` | 索引红灯：访问租约、非正超时、关闭总预算、查询在飞 |
| `b8f27debb` | `ResourceUseIndexAccess` 与单一总预算关闭 |
| `7c7d90959` | 重绑定屏障锁内读取；解绑/同指针/在飞重绑定用例 |
| `f7bb0da16` | 设备关闭先排空索引；命令缓冲与 BufferManager 租约化 |
| `1baff16a4` | 登记失败 fail-closed、原子回滚、无永久 `unproven` |
| `47e6ae162` | 登记拒绝闩：dispatch/draw 不再发出、阴影 pass 放弃绘制 |
| `9bb7efe9d` | 早期闭入检查命中同样阻断后续命令 |
| `9fc14754b` | 设备级门覆盖「读指针 → 进入索引」窗口（G1 用例） |
| `7cc515427` | BO-40 源码门禁：索引只能经访问租约取用 |
| `100abe5d4` | 契约、Book 注释与 §13 交付口径 |

## 2. 已执行验证

构建：Visual Studio 18 2026 / x64 / Debug，`/m:1`。

### 2.1 快速层

```powershell
pwsh -NoProfile -File scripts/ci/check-thread-contract.ps1
```

结果：

```text
[FAST       ] PASS        ctest -L fast
[INTEGRATION] SKIPPED     未指定 -WithIntegration
[DIAGNOSTIC ] UNSUPPORTED 无 clang/clang-cl：无 TSan；MSVC 仅提供 ASan，本仓库未配置
[ThreadContract] 选中层全部通过
exit=0
```

### 2.2 受影响集成层

```powershell
pwsh -NoProfile -File scripts/ci/check-thread-contract.ps1 -WithIntegration
```

结果：

```text
[FAST       ] PASS        ctest -L fast
[INTEGRATION] PASS        TestBufferC03Evidence
[INTEGRATION] PASS        TestBufferLifecycleAdmission
[INTEGRATION] PASS        TestBufferLifecycleRepair
[INTEGRATION] PASS        TestBufferHandleLifecycle
[DIAGNOSTIC ] UNSUPPORTED 无 clang/clang-cl
[ThreadContract] 选中层全部通过
exit=0
```

### 2.3 相邻回归（ctest）

```powershell
ctest --test-dir build -C Debug -R "^(TestResourceHolderRights|TestUseEvidenceCore|TestThreadTeardown|TestBufferC03Evidence|TestBufferLifecycleAdmission|TestBufferLifecycleRepair|TestBufferHandleLifecycle|TestBufferCloseGate|TestResourceRetireBook|TestResourceRetirementDrain|TestManagedResource|TestResourceBorrow)$" --output-on-failure
```

结果：`100% tests passed out of 12`（13.87 s）。

> 上述门禁在最终代码提交 `9fc14754b` 之后重新执行过一次，结果一致。

关键用例计数：

| 用例 | 结果 |
|---|---|
| `TestResourceHolderRights` | 433 项全部通过（含 H10/H11） |
| `TestUseEvidenceCore` | 118 项全部通过（含 I1–I6、U3/U5/A6/A7） |
| `TestThreadTeardown` | 通过（T2 同步点、T7 启动失败、T8 父超时） |
| `TestBufferC03Evidence` | 2351 项全部通过（C8/C9 fail-closed，G1 设备门） |
| `TestBufferLifecycleAdmission` | 381 项全部通过 |
| `TestBufferLifecycleRepair` | 84 项全部通过 |
| `TestBufferHandleLifecycle` | 884 项全部通过（BO-35 fail-closed、BO-40 租约门禁） |
| `TestBufferCloseGate` | 28 项全部通过 |
| `TestResourceRetireBook` | 137 项全部通过 |
| `TestResourceRetirementDrain` | 221 项全部通过 |
| `TestManagedResource` | 353 项全部通过 |
| `TestResourceBorrow` | 405 项全部通过 |

## 3. 验收矩阵对照

| 领域 | 证据 |
|---|---|
| 份额：跨线程析构、超容量、移动、最后/非最后、钩子失败 | `TestResourceHolderRights` H3/H8/H9/H10/H11 |
| 份额并发：发布/收割/关闭、注册表析构 | H8/H9/H10 + `SealForDestruction` 发布封口 |
| 索引：取权未查询、在飞查询、关闭中新入口、超时/重试、非正超时 | `TestUseEvidenceCore` I1–I4；`TestBufferC03Evidence` G1（设备门） |
| 重绑定：A→B→A、解绑、同指针、在飞查询 | I5/I6；R1 保留 |
| 登记：容量、分配失败、依赖闭包、早期检查后闭入 | U3/U5/A6/A7；C8/C9 |
| 线程收尾：自然完成、请求停止、部分启动失败、硬终止子进程 | `TestThreadTeardown` T1–T8 |
| 门禁：零测试、构建失败、测试失败、跳过/不支持 | `check-thread-contract.ps1`（本地执行；未接入远端 CI） |
| 防再发：索引不得绕过租约 | BO-40（源码级） |

## 3.1 第二轮：四项审查结论的修复（2026-12-11）

本节只记录本轮实际改动与已执行验证；上一节的提交与计数保持不变。

| 提交 | 内容 |
|---|---|
| `76cf96e49` | `DrainUseIndex` 阶段（第五轮起位于 `RetireResources`/`CloseDomains` 之前）：索引未排空 ⇒ 可重试 `Blocked` 且零副作用；析构兜底整组保留 |
| `8d076bf0b` | 析构交接复用单次发布资格；移除只读查询的隐式收割，改为显式 `DrainOrphans()` + 保守结果 |
| `d446a54bf` | CMCore 指针推进到 `91ab806`：`GetMonotonicUs/Sec`；设备门与索引排空共用单调 deadline |
| `2083a5cb2` | G2：暂停「已读指针、acquiring 已登记、租约未构造」窗口，验证关闭必须等待 |
| `0cdf360dc` | 去掉语句行尾空格（无行为变化） |

### 3.1.1 已执行验证

```powershell
pwsh -NoProfile -File scripts/ci/check-thread-contract.ps1
pwsh -NoProfile -File scripts/ci/check-thread-contract.ps1 -WithIntegration
```

结果：

```text
[FAST       ] PASS        ctest -L fast
[INTEGRATION] PASS        TestBufferC03Evidence
[INTEGRATION] PASS        TestBufferLifecycleAdmission
[INTEGRATION] PASS        TestBufferLifecycleRepair
[INTEGRATION] PASS        TestBufferHandleLifecycle
[DIAGNOSTIC ] UNSUPPORTED 无 clang/clang-cl：无 TSan；MSVC 仅提供 ASan，本仓库未配置
[ThreadContract] 选中层全部通过
```

相邻回归（ctest，13 项）：

```powershell
ctest --test-dir build -C Debug -R "^(TestResourceHolderRights|TestUseEvidenceCore|TestThreadTeardown|TestBufferC03Evidence|TestBufferLifecycleAdmission|TestBufferLifecycleRepair|TestBufferHandleLifecycle|TestBufferCloseGate|TestResourceRetireBook|TestResourceRetirementDrain|TestManagedResource|TestResourceBorrow|TestSubmissionTracker)$" --output-on-failure
```

结果：`100% tests passed out of 13`。

新增/变更用例：

| 用例 | 结果 |
|---|---|
| `TestResourceHolderRights` H9/H10/H12/H13 | 全部通过（含保守只读、单次发布准入、封口与交接交错） |
| `TestUseEvidenceCore` I7/I8 | 全部通过（单调时钟契约、预算时钟注入、源码防回退） |
| `TestBufferC03Evidence` G1 + G2 | 全部通过（兜底不部分拆除、acquire 窗口等待） |
| `TestBufferCloseGate` G1-e/G1-f | 全部通过（索引阻塞为 Blocked、其它 post-quiesce 仍 Error） |
| `TestSubmissionTracker` 阶段序 | 全部通过（`...>C>I>N>X`） |

### 3.1.2 本轮仍不覆盖

- **设备丢失终态出口（第三轮已修正，见 §3.2）**：原实现不执行 `DrainUseIndex`，
  本轮改为「先排空 CPU 索引、再拆依赖/设备」；仍无真实丢失设备用例，只由
  伪造钩子覆盖，硬件行为明确未验证。
- **CMCore 非 Windows 平台**：新增单调时钟使用 `std::chrono::steady_clock`，
  只在本机 Windows 验证；未在 Linux/macOS 构建。
- **子模块指针**：`d446a54bf` 依赖 CMCore 提交 `91ab806`；推送前必须先推
  CMCore，否则远端无法解析该指针。

## 3.2 第三轮：四条复核结论的修复（2026-12-11）

### 3.2.1 改动

| 领域 | 内容 |
|---|---|
| 设备/属性寿命 | 新增 `ResourceUseIndexControl`：所有者、acquire 窗口、访问租约各持引用；`~VulkanDevice` 在拆依赖前非阻塞排空，未排空时整组保留（含 `VulkanDevAttr`），不摘设备表 |
| 关闭重试语义 | `DeviceCloseReport` 新增 `resources_retired` / `domains_closed` / `dependents_destroyed`；`VulkanDevice::Close` 跨重试保留；`Blocked` 原因明确写出「退休/清域已完成、重试不重复」 |
| 设备丢失 | `FinalizeDeviceLost` 先关闭提交准入并排空 CPU 提交窗口，再排空用途索引、退休资源、封闭退休管理访问；任一屏障失败均保留上下文，资源未收敛返回 `DeviceLostLeaked`，成功后才销毁依赖和设备 |
| 份额责任 | 份额持 `SharedPtr<cookie>`；封口后晚到归还/析构直接写 `ResourceHolderOrphanLedger`；注册表析构把未收割邮箱与 `pending_return` 槽位转入台账；`ResourceDrainReport::abandoned_orphans` 可见 |

### 3.2.2 新增/变更用例

| 用例 | 结果 |
|---|---|
| `TestBufferC03Evidence` G3 | 真实 `~VulkanDevice` + 未释放租约：析构后属性/门/索引仍存活，新租约被拒，释放后可排空 |
| `TestBufferCloseGate` G1-g | 退休/清域完成后索引阻塞：报告如实标注、依赖零销毁、重试只拆一次 |
| `TestSubmissionTracker` 21d | 设备丢失 + 索引未排空 ⇒ `Blocked`，不拆依赖/设备，原因含 context retained |
| `TestSubmissionTracker` 丢失出口次序 | 关闭准入、CPU 提交者排空、索引排空、资源退休和依赖销毁顺序符合状态机 |
| `TestAppFrameworkClose` 设备丢失 | 静默阶段注入设备丢失后进入设备仲裁；未收敛资源保留，重试后才允许终态 |
| `TestSubmissionEvidenceGPU` 提交交接屏障 | 活跃 `ResourceUseSet` 在底层返回后、事务结算前暂停；关闭继续等待外层提交租约 |
| `TestSubmissionTracker` `drain_retry_retirement` | 索引排空失败后重试：贡献者只退休一次，依赖/设备各拆一次 |
| `TestResourceHolderRights` H14 | 真实注册表析构后的显式归还与份额析构都进入持久台账，显式泵动消费 |
| `TestSubmissionTracker` 丢失出口次序 | 更新为 `A>P>R>S>A>I>T>K>N>X>`（CPU 提交者和索引排空、资源退休先于依赖/设备） |

### 3.2.3 本轮仍不覆盖

- **真实设备丢失**：没有可确定触发的硬件夹具；状态机分支和宿主接线由伪造钩子/
  故障注入覆盖，真实驱动 `VK_ERROR_DEVICE_LOST` 及 `DestroyDeviceOnLost` 尚未验证。
- **`DestroyDeviceOnLost` 的真实 Vk 路径**：未在真实丢失设备上执行。
- **跨注册表实例的孤儿台账消费策略**：台账只保留记录并由显式 `Drain()` 消费，
  没有自动归因到新注册表（同一 handle 的旧 serial 不可安全退休）。第三轮已补
  `owner_id` 与 `DrainFor`，见 §3.3。

## 3.3 第三轮审查修复（2026-12-11）

### 3.3.1 改动

| 领域 | 内容 |
|---|---|
| 设备表悬垂 | `~VulkanDevice` 保留分支先 `EraseDeviceMapEntry(this)`；G3 用非空伪句柄断言 `FromDevice()==nullptr` |
| 台账归因 | 注册表 `owner_id`；`OrphanRecord` 带 owner；`PendingCountFor` / `DrainFor(owner,out)` 只消费本实例；`Drain()` 仅进程收尾 |
| 台账有界 | 4096 条上限；溢出按 owner 归因桶记录（每 owner 独立计数），桶满后单列 `unattributed`，不再合并到“最后一个 owner”；`Drain` 清空 |
| 台账接线 | `GraphicsContext::Close` 成功终态后 `SealAndTransferResponsibility()` + 按 owner 消费并逐条告警；宿主收尾 `DrainAllRegisteredOrphanLedgers()` 消费封口后的晚到责任 |
| 遗弃精度 | 槽位 `handed_off`：`Accepted`/`AlreadyPending` 置位；复用/撤销/Forget/Reap 清零；析构只记未交接项 |
| 丢失终态 | 依赖拆除失败 ⇒ `DeviceLostLeaked`，保留上下文、不调 `DestroyDeviceOnLost`、不算终态成功 |
| 清理 | 台账进程生命周期（不参与静态析构）；注册表转交读取独立加锁的报告镜像（非拥有者析构也可安全转交）；测试构造入口改为友元测试访问器，Debug/Release 一致 |

### 3.3.2 验证

```text
TestResourceHolderRights   494 项全部通过（含 H15/H16）
TestBufferC03Evidence      2377 项全部通过（含 G3 设备表断言）
ctest 13 项聚焦回归        100% tests passed out of 13
```

`check-thread-contract.ps1 -WithIntegration` 结果见 §3.3.3 之后的实际执行记录。

### 3.3.3 本轮仍不覆盖

- **真实设备丢失**：`DeviceLostLeaked`、`DeviceLostFinalized` 与 `Blocked`
  分支仍只由伪造钩子验证，没有硬件夹具。
- **`DestroyDeviceOnLost` 的真实 Vk 路径**：未在真实丢失设备上执行。
- **台账溢出明细**：超过 4096 条后按 owner 计数归因，但不再保留逐条身份；
  归因桶（32 个 owner）满后单列 `unattributed`。这是有界存储的明确取舍。

## 3.4 第四轮审查修复（2026-12-11）

### 3.4.1 改动

| 领域 | 内容 |
|---|---|
| 测试构建 | 移除 `#ifdef _DEBUG` 的 `CreateForTesting`，改为友元测试访问器；Debug/Release 类定义一致，Release 测试目标可构建 |
| 属性寿命 | `VulkanDevAttr` 增加引用计数；令牌 `VulkanDevAttrAccess` 在创建边界取得，覆盖“读门指针 → 进入索引”的窗口；关闭后属性延迟析构（`vk_closed` 才删） |
| 命令单元 | `VulkanCmdBuffer` 持令牌，析构时若设备已拆除则跳过 Vk 调用并记录，而不是使用悬空 `dev_attr` |
| 封口语义 | `SealAndTransferResponsibility` 读取独立加锁的待交接镜像，不再读槽表；非拥有者线程析构同样完成转交，且不再提前置不可逆完成位 |
| 溢出归因 | 每 owner 独立溢出桶；桶满后 `unattributed`；`DrainFor` 不得消费未知残留 |
| 晚到责任 | 宿主收尾 `DrainAllRegisteredOrphanLedgers()` 遍历所有 Tag；`GraphicsContext::Close` 入口对 `unattributed` 直接 `Blocked` |
| 交接存续 | `~ResourceRetireBook` 按 `owner_id` 把未完成记录转回台账；`handed_off` 不再是“免死金牌” |

### 3.4.2 验证

```text
TestResourceHolderRights   534 项全部通过（含 H17–H20）
TestBufferC03Evidence      2382 项全部通过（含 G4 寿命令牌）
TestResourceRetirementDrain 221 项全部通过
TestResourceRetireBook     137 项全部通过
TestSubmissionTracker      通过
```

### 3.4.3 本轮仍不覆盖

- 真实 Vulkan 设备上的命令缓冲跨关闭存活行为（无硬件夹具）。
- 跨线程注册表析构在拥有者线程**同时**修改槽表时的竞争：镜像本身受锁保护，
  但槽表仍按单线程契约使用，未做并发压力测试。

## 3.5 第五轮审查修复（2026-12-11）

### 3.5.1 改动

| 领域 | 内容 |
|---|---|
| 索引寿命 | 索引/准入拆分：内部持有者用 `ResourceUseIndexPin`（只保寿命、不计关闭等待），准入租约仍计入；消除「关闭等依赖树释租约」的循环 |
| 门指针 | `VulkanDevAttr::use_index_control` 在属性寿命内恒定，所有者引用只在 `~VulkanDevAttr` 归还；关闭不再置空指针 |
| tracker 访问 | `VulkanDevAttr::WithTracker()` 与追踪器销毁互斥；`PollUseCompletions()` 走该入口，追踪器已消失时返回 `Unknown` |
| 析构兜底 | 无访问者的未关闭设备在析构时执行一次真正的兜底拆除，不再泄漏 tracker/VkDevice/属性；仍有访问者时整组保留 |
| 关闭次序 | `DrainUseIndex` 提到 `RetireResources`/`CloseDomains` 之前，失败即零副作用；新增 `PrepareCloseGate()` 预检门 + `use_index_gate_drained` |
| 宿主接线 | `AppFramework::Close` 在 ECS/GC 退休前先跑预检门；`GraphicsContext::Close` 单独关闭时也先跑 |
| 责任镜像 | 发行时同时预留镜像与台账容量；失败拒绝发行（`Capacity`），不再事后丢责 |
| 台账去重 | `Record()` 按 `(owner, handle, serial)` 去重；封口与晚到归还不会重复计数 |
| 台账事务 | `DrainFor()` 先复制/交出快照、失败不改台账；删除只做原地移位 |
| 台账不是退休 | `DrainAllRegisteredOrphanLedgers()`/`PendingAll()` 只报告不消费；`GraphicsContext` 用 `SnapshotFor()`；残留 ⇒ 报告 `Error` |
| 判干净 | `ResourceDrainReport::Clean()` 纳入本 owner 的 `abandoned_orphans` |
| 退休簿归属 | `Request()` 在 `AlreadyPending` 时补登记 owner；`PendingContextMatches()` 核对 owner，拒绝跨 owner 冒名 |

### 3.5.2 验证

```text
TestResourceHolderRights    544 项全部通过（新增 H21 去重、H22 发行前拒绝）
TestBufferC03Evidence       2388 项全部通过（新增 G5 门指针恒定）
TestBufferCloseGate         通过（新增 G1-h 预检门；G1-g 改为零副作用）
TestSubmissionTracker       通过（权威阶段次序更新为 Q>I>T>C>N>X）
TestAppFrameworkClose       通过（P1/P3/P4，含预检门）
TestResourceRetirementDrain / TestResourceRetireBook / TestUseEvidenceCore /
TestBufferLifecycleRepair / TestBufferLifecycleAdmission /
TestBufferHandleLifecycle / TestProductionRetireWiring / TestDeferredDrainWiring /
TestGeometryRetirement / TestRetirementCredentialClock / TestResourceUseEvidence /
TestFrameSubmission / TestSubmissionEvidenceChain  全部通过
```

### 3.5.3 本轮仍不覆盖

- 真实设备丢失路径（无硬件夹具）；只用伪造钩子覆盖状态机分支。
- 真实 GPU 上的命令缓冲跨关闭存活与 `DrainUseIndex` 早于退休的端到端时序。
- 台账容量耗尽后的「逐条身份」恢复：溢出只保留按 owner 的计数与全局未知计数，
  不保留逐条 handle/serial；该情形按未收敛处理（阻塞/非成功报告）。
- 跨线程注册表析构与拥有者线程同时改槽表的压力测试。

## 3.6 第六轮审查修复（2026-12-11）

### 3.6.1 改动

| 领域 | 内容 |
|---|---|
| 预检语义 | 新增非终态 `DeviceCloseStatus::GatePrepared`；预检不再伪装成 `Closed` |
| 静默事实 | 预检完成后完整关闭**仍执行** `Quiesce`；`use_index_gate_drained` 与 `quiesce_proven` 分开报告 |
| 录制准入 | `Begin` 每次取短期准入租约（覆盖驱动调用与状态发布），长期引脚只保寿命；已有引脚不再绕过封门 |
| 管理证据访问 | `AcquireUseIndexForRetirement()` / `AcquireBufferUseIndexForRetirement()`：关门后仍可闭入/查询/遗忘，计入在飞访问 |
| 证据降级 | `Unindexed` 仅限「从未接线」；设备存在但取不到索引 ⇒ `Unknown`，不得静默退休 |
| 控制块析构 | `CloseQueryAdmissionAndWait(0)` 失败时记错并保留索引，不把「关不上」当「已关上」 |
| 预留所有权 | 非最后份额归还释放自身预留；最后份额的预留随责任转移给退休簿，完成时归还、簿亡由台账消费 |
| owner 事务化 | `Request` 先校验 `user`/owner 再绑定；新增 `ContextConflict`，冲突不改字段、不转移预留 |
| 查询可见性 | `PendingAll`/`SnapshotFor` 返回显式成功或不可判定；台账注册失败置全局不完整事实 |

### 3.6.2 验证

```text
TestResourceHolderRights    568 项全部通过（新增 H23 预留不累积、H24 owner 冲突、
                                          H25 查询失败可见）
TestBufferC03Evidence       2394 项全部通过（新增 G6 关门后管理访问）
TestBufferCloseGate         65 项全部通过（G1-h 预检非终态、G1-i 预检后仍静默）
TestBufferHandleLifecycle   887 项全部通过（BO-40 准入 + 引脚双入口）
```

### 3.6.3 本轮仍不覆盖

- 真实 GPU 上「预检 → 完整关闭」的端到端静默时序；用伪造钩子覆盖状态机分支。
- 真实设备丢失；命令缓冲在真实驱动上的跨关闭存活。
- 台账注册失败路径只在代码层 fail-closed，未做进程级注入。



## 3.7 第七轮审查修复（2026-12-11，基于 `c3eaafe43`）

### 3.7.1 改动

| 领域 | 内容 |
|---|---|
| 静默证明有效性 | 设备级提交纪元 + 静默纪元；`IsQuiesceProven()` 只在纪元未变时成立，静默后的新提交立即作废旧证明 |
| 提交准入 | `CloseStopAdmissions` 同时关闭设备级提交准入；`DeviceQueue::SubmitDetailed` 在预留 fence 前拒绝，不再依赖 DestroyDevice 才终结的 tracker |
| 上下文退休闸门 | `GraphicsContext`/`ECSContext` 只有在真实静默已证明（或按设备丢失策略终结）后才清理 GPU 依赖对象；`can_retire` 不再当作完成证明 |
| 宿主次序 | `AppFramework::Close` 在退休上下文之前推进 StopAdmissions→ResolveRecorded→DrainSubmitted→Quiesce；避免「上下文等设备、宿主等上下文」互等，也保证生产路径在关闭提交准入后退休 |
| 退休期封门 | 新增状态 `RetirementSealed`、阶段 `SealUseIndex`、`SealRetirementAccess()`；管理侧证据访问在依赖树销毁前永久关闭并排空，失败可重试且零销毁 |
| 设备丢失出口 | 丢失设备拆除前同样封住管理访问；失败保留上下文并报告非成功 |
| 台账预留 | 预留改为**按凭据**（`OrphanReservation`）：未知/重复凭据不影响他人名额；`Record` 只消费显式转入的凭据 |
| 镜像容量 | 按全部槽位数预留镜像容量，多个身份同时待交接不再共用一格 |
| Forget | 身份失效时对每个被作废槽位归还自己的凭据，反复作废/复用不再耗尽台账 |
| 兼容 Buffer 路径 | 旧路径的闭入/查询/带凭据退休改用管理侧证据访问；有接线却取不到索引时 `CloseUseAdmission` 不再谎报成功 |

### 3.7.2 验证（Debug，Windows 18 2026）

```text
TestResourceHolderRights    582 项全部通过（新增 H26 Forget 归还、H27 凭据隔离、
                                          H28 多待交接各自保留凭据）
TestBufferC03Evidence       2405 项全部通过（新增 G7 退休期封门）
TestBufferCloseGate         81 项全部通过（新增 G1-j 封门先于拆依赖、G1-k 静默失效）
TestSubmissionTracker       PASS（阶段次序含 SealUseIndex，含丢失出口）
TestBufferLifecycleRepair   84 项全部通过
TestBufferHandleLifecycle   887 项全部通过
TestResourceRetireBook      137 项全部通过
TestResourceRetirementDrain 221 项全部通过
TestManagedResource         353 项全部通过
TestRetirementTransaction   222 项全部通过
TestUseEvidenceCore         131 项全部通过
TestProductionRetireWiring  98 项全部通过
TestLifecycleOrderInvariants 30 项全部通过
TestGeometryRetirement      442 项全部通过
TestComputePipelineOwnership 通过
TestAppFrameworkClose       通过
TestMultiWorldCloseGPU      62 项全部通过（真实设备，跳过 0；新增 MW-6 未静默拒绝退休）
TestGeometryRetireGPU       134 项全部通过（真实设备）
TestBufferRetireGPU         226 项全部通过（真实设备）
```

### 3.7.3 本轮仍不覆盖 / 已知边界

- **独立上下文关闭与并发外部提交**：上下文自行驱动静默时设备准入可能仍开放；
  Buffer/身份闭入提供逐身份保护，管线等上下文私有对象依赖生产者已停与录制审计。
  生产关闭路径已由 `AppFramework` 先关闭设备提交准入；若多个上下文共享设备且
  其它上下文仍在提交，独立关闭无法证明安全，调用方应走宿主关闭。
- **真实设备丢失**：状态机分支由伪造钩子覆盖，未构造真实 `VK_ERROR_DEVICE_LOST`。
- **`DeviceQueue` 之外的提交入口**：若有绕过 `DeviceQueue::SubmitDetailed` 的
  驱动提交，纪元不会被推进；本阶段未发现此类路径，未做全仓证明。
- 台账凭据发号耗尽（`2^64-1`）按拒绝发行处理，未做实际回绕测试。

## 3.8 第八轮复核修复（2026-12-11）

### 3.8.1 改动

| 领域 | 内容 |
|---|---|
| 封门≠排空 | `CloseSealUseIndex` 不再把「门已关闭」当成成功；每次调用都重新排空。`IsUseIndexRetirementSealed()` 要求门已关闭**且**索引静默；`Close()` 跨重试的事实位也据此计算 |
| 提交准入窗口 | `VulkanDevAttr` 新增准入租约：`BeginSubmitAdmission`/`EndSubmitAdmission` 覆盖 `DeviceQueue::SubmitDetailed` 的预留→驱动→提交绑定全过程；`CloseStopAdmissions` 只封门，`CloseDrainSubmitted` 等待在飞窗口退出后才轮询 tracker |
| 无凭据落账 | `Record` 的零/未知凭据记录必须为未消费预留让出容量；否则身份明细会被溢出掩盖。`Drain()`（进程收尾）同时清空预留，使其成为真正的收支归零 |
| 独立上下文封门 | `GraphicsContext::Close` 仅当设备提交准入已关闭（设备整体关闭）时才封设备级退休访问；共享设备上的独立上下文关闭保留访问，由整机关闭负责最终封门；设备贡献者回调中的退休推迟到 `SealUseIndex` 阶段再封门 |
| owner 事务 | 凭据冲突判定移到 owner 绑定之前；零 owner 且持有凭据的记录在簿析构时归还凭据，而非随记录消失 |

### 3.8.2 验证（Debug、Windows 18 2026）

```text
TestResourceHolderRights    593 项全部通过（新增 H29 无凭据容量、
                                          H30 owner/凭据事务顺序）
TestBufferC03Evidence       2425 项全部通过（新增 G8 设备层封门重试、
                                          G9 提交准入窗口协议、G10 设备层等待提交窗口）
TestBufferCloseGate         81 项全部通过
TestSubmissionTracker       PASS
TestResourceRetireBook      137 项全部通过
TestResourceRetirementDrain 221 项全部通过
TestManagedResource         353 项全部通过
TestRetirementTransaction   222 项全部通过
TestBufferLifecycleRepair   84 项全部通过
TestBufferHandleLifecycle   887 项全部通过
TestAppFrameworkClose       通过
TestMultiWorldCloseGPU      62 项全部通过（真实设备）
TestGeometryRetireGPU       134 项全部通过（真实设备）
TestBufferRetireGPU         226 项全部通过（真实设备）
```

Release 复跑：`TestResourceHolderRights` 593、`TestBufferC03Evidence` 2425、
`TestBufferCloseGate` 81、`TestMultiWorldCloseGPU` 62，全部通过。

### 3.8.3 仍不覆盖

- 独立上下文关闭时设备仍接收其它上下文的提交：提交准入窗口与纪元只能保证
  本上下文的证据边界；跨上下文并发提交未被构造为判别性测试。
  （第九轮已把该场景改为 fail-closed，见 §3.9。）
- 真实设备丢失、绕过 `DeviceQueue::SubmitDetailed` 的提交入口、凭据发号回绕。

## 3.9 第九轮：共享设备独立关闭与排空预算（2026-12-11）

### 3.9.1 改动

| 领域 | 内容 |
|---|---|
| 独立关闭 | `ECSContext::Close` / `GraphicsContext::Close` 在「设备仍接收提交 + 静默未证明」时，无论贡献者数量多少，都在退休任何资源之前返回可重试 `Blocked`（零销毁：不退休、不解除借用、不注销贡献者）；`AppFramework::Close` / `VulkanDevice::Close`（设备整体关闭）后重试正常收敛。设备丢失与无设备的纯 CPU 路径不变 |
| 单贡献者边界 | 单个已登记贡献者不能证明不存在未登记队列提交者；独立上下文不再自行补齐设备静默证据，必须由设备所有者关闭准入并建立静默 |
| 排空预算 | `CloseDrainSubmitted` 入口取一次 `GetMonotonicUs()` deadline，准入窗口等待与 tracker 轮询/sleep 共用剩余预算；失败原因新增 `budget=` / `admission_wait=` |

### 3.9.2 验证（Debug，Windows 18 2026）

| 用例 | 结果 |
|---|---|
| `TestBufferC03Evidence` | 2434 项全部通过（新增 G11 排空预算） |
| `TestMultiWorldCloseGPU` | 72 项全部通过（真实设备；MW-2/MW-3/MW-5 改为「独立关闭先 Blocked、宿主关闭开始后收敛」并保留零销毁断言） |
| `TestSubmissionTracker` / `TestBufferCloseGate` / `TestAppFrameworkClose` / `TestGeometryRetireGPU` / `TestOffscreenUsesGPU` / `TestResourceRetirementDrain` | 全部通过 |
| 32 项邻近回归（含 `TestResourceHolderRights`、`TestBufferRetireGPU`、`TestGeometryRetirement`、`TestRetirementTransaction`、`TestProductionRetireWiring`、`TestLifecycleOrderInvariants`、`TestEcsCloseStateMachine`、`TestPipelineRetireGPU` 等） | 通过 27 项 |

G11 实测：准入窗口占用 150ms 后放行、tracker 仍无法证明完成（预算 200ms）时，
`CloseDrainSubmitted` 总耗时 212ms —— 若「等准入」与「轮询 tracker」各拿一份完整
预算，总耗时会超过 350ms，因此该用例是可判别的。

本次单贡献者回归验证：`TestGeometryRetireGPU` 在仅有 GraphicsContext 一个已登记关闭
贡献者、设备开放提交且未证明静默时，确认独立关闭返回 `Blocked` 且不退休对象或注销
贡献者；随后由设备所有者关闭可成功收敛。`TestGeometryRetireGPU`、
`TestMultiWorldCloseGPU`、`TestEcsCloseStateMachine` 与 `TestAppFrameworkClose` 均通过。

### 3.9.3 五项直接 GPU 消费者回归与基建闭环修复（2026-12-11）

此前 5 项直接 GPU 消费者测试失败的真实原因经逐项复现与归因已明确并修复：

| 套件 | 归因 | 修复与当前结果 |
|---|---|---|
| `TestTextureRetireGPU` | 夹具在设备仍开放提交时独立调用 `GraphicsContext::Close()` 返回 `Blocked`，失败后 `graphics.Discard()` 置空却在下一行解引用 `graphics->IsClosed()` 触发空指针崩溃；此外 `GraphicsContext::Close()` 在静默后未排空 `credential_retire_book_` 中的 `TextureAssetRequests()` | 夹具改走设备所有者先停准入并建立静默的关闭顺序并加空指针保护；新增 `TextureManager::RetireTextureAssetOnQuiesce` 于静默后排空 `TextureAssetRequests()` → **PASS** |
| `TestTextureUploadRetireGPU` | 夹具关闭顺序不匹配；且空录制命令单元（`GetActiveUseCount()==0`）在 `End()` 计入 `UseSetAuditRecorded` 后被 `DeviceQueue::SubmitDetailed` 跳过，导致 `recorded=1` 滞留 | 夹具按设备所有者协议关闭；`DeviceQueue::SubmitDetailed` 对跳过但已 `Recorded` 的空命令单元在提交成功后收口复位（不进 `UseSetSubmitGroup`、不阻塞连续录制或故障重试） → **PASS** |
| `TestReadbackTrackedGPU` | 同上（夹具顺序不匹配 + 空录制命令单元 `recorded=1` 滞留） | 同上 → **PASS** |
| `TestResourceRetirePerfGPU` | 同上 | 同上 → **PASS** |
| `TestWireContractGPU` | 夹具 `CloseContextTerminal` 在设备开放提交时独立关闭上下文导致 exit 453 | 夹具在最后一个 GPU 阶段按设备所有者顺序先停准入与静默再关闭上下文 → **PASS** |

同时补齐以下基建协议边界与判别性验证：
- **外层 `FrameSubmission` 提交租约**：`RenderTargetData::SubmitDetailed` 与 `SwapchainRenderTarget::Submit` 现已在外层事务入口持有 `BeginSubmitAdmission()` 租约，覆盖 `PrepareSubmit → queue->SubmitDetailed → CommitSubmitted / CancelReservation / MarkSubmitUnknown`；`TestSubmissionEvidenceGPU` 新增队列返回后、外层 `FrameSubmission` 结算前的交接屏障验证（**PASS**）。
- **共享设备录制与多贡献者管理访问**：`TestMultiWorldCloseGPU` 补充了独立关闭 `Blocked` 后同设备另一队列真实录制、提交并证明完成的验证；`TestAppFrameworkClose` 补充了正常关闭路径下 `SealUseIndex` 持有管理访问阻塞、保留依赖树与释放重试收敛的验证（均 **PASS**）。

当前基建阶段门（2026-12-11，12 项定向回归与 5 项直接 GPU 消费者测试）：**12/12 PASS**（`TestAppFrameworkClose`、`TestSubmissionEvidenceGPU`、`TestMultiWorldCloseGPU`、`TestTextureRetireGPU`、`TestResourceRetirePerfGPU`、`TestTextureUploadRetireGPU`、`TestReadbackTrackedGPU`、`TestWireContractGPU`、`TestResourceHolderRights`、`TestBufferC03Evidence`、`TestUseEvidenceCore`、`TestBufferCloseGate`）。

### 3.9.4 贡献者阶段拆分与真实设备丢失

- **贡献者「退休 / 销毁」阶段拆分**：已在设备关闭流程中将 `ContributorRetireResources`、`SealUseIndex` 与 `ContributorDestroyDependents` 拆开，正常与设备丢失路径下均已有持有管理访问阻塞并保留依赖树、释放后重试收敛的测试覆盖。
- **真实设备丢失**：仍只有伪造/注入钩子覆盖，未在物理掉卡环境验证。

## 4. 未覆盖 / 不在本阶段

- **非 Linux POSIX**：`TestThreadTeardown` 的自身可执行路径仅实现 Linux/macOS；
  其它 POSIX 平台如实跳过，未验证。
- **线程 ID 复用**：守卫仍按线程 ID 判定；新线程可能继承旧 ID。已知限制，
  本阶段未消除。
- **`CMCore` `pthread_t` 位拷贝**：未在非 Windows 平台验证；列为未验证。
- **真实 CI 接线**：`check-thread-contract.ps1` 只在本地执行；未确认仓库远端
  CI 会调用它，因此不宣称 CI 已启用。
- **`TestFontSourceRetirement` 7/63 项失败（未归因 / 不在基建范围）**：
  当前仅能确认 `6503fcee7` 为当前 `HEAD` 祖先，尚无同环境隔离对比基线证明这些失败
  由何引入；本阶段未修改字体生命周期（超出基建边界），不宣称通过，也不归为基建缺陷。
- **回读退休队列与来源保活、线条、VDM 子区间、文本缓冲、整体 GPU 验收**：
  仍未完成；本阶段结论不能替代。
- **回读满队提前释放**：仍开放。

## 5. 上层调用前提

1. 命令单元 `Begin` 时必须能取得设备用途索引租约；设备关闭后 `Begin` 返回
   false（fail-closed），不得强行录制。
2. 设备关闭的 `DrainUseIndex` 只等待**准入租约**与在飞查询；内部持有者（命令
   单元使用集合）用寿命引脚保活索引，不再阻塞关闭。未排空时返回可重试
   `Blocked`，且此时没有任何资源被退休、没有域被清，依赖/tracker/VkDevice
   全部保留，调用方可幂等重试。
3. 用途登记被闭入或索引失败时，命令单元会拒绝后续 dispatch/draw；调用方不得
   忽略 `FrameDiag`。
4. 跨线程析构份额走发行时预留的交接格子；拥有者线程必须显式 `DrainOrphans()`
   （帧边界/关闭泵已接入），只读 `Count/HasAny/LiveShareCount/HasPendingReturn`
   在未泵动时返回保守值。注册表析构后仍可能有晚到份额析构：其责任进入
   `ResourceHolderOrphanLedger`，由 `GraphicsContext::Close` 按 `owner_id`
   调用 `DrainFor` 消费并逐条告警；`Drain()` 只用于进程收尾。
   `ResourceDrainReport::abandoned_orphans` 非零表示本注册表这类无法再退休的
   责任仍存在。
5. 未经 `Close()` 的 `VulkanDevice` 析构在索引仍有 acquire 窗口/访问租约时
   **不会**拆除任何对象（依赖、tracker、VkDevice、`VulkanDevAttr` 全部保留），
   但包装器已析构 ⇒ 必须摘除设备表；被保留的 `attr` 后续 `CloseVkObjects`
   会跳过命令池 `UntrackObject`。**没有**访问者时，析构兜底会真正执行一次拆除
   （不再只归还寿命引用而让整组泄漏）。宿主的正确做法是修复关闭路径，而不是
   依赖析构兜底。
6. `DrainUseIndex` 位于 `RetireResources` / `CloseDomains` **之前**：失败返回的
   `Blocked` 是**零副作用**的（没有资源被退休、没有域被清、依赖未拆）。宿主应在
   退休资源前调用 `VulkanDevice::PrepareCloseGate()`；预检只排空 CPU 访问者，
   完整 `Close()` **仍会**执行真实静默（同一提交纪元内已证明时复用）。
7. 退休完成、销毁依赖树之前，宿主必须调用 `SealRetirementAccess()`（`AppFramework`
   与 `GraphicsContext` 已接入）：管理侧证据访问被永久关闭并排空。失败返回
   `Blocked` 且不得销毁依赖/设备；封门一旦开始不会重新开放准入。
8. 设备丢失终态出口会先解除管理访问再拆依赖；拆除失败返回 `DeviceLostLeaked`：
   整组上下文保留，`DestroyDeviceOnLost` 不会被调用，`IsTerminalSuccess()` 为假。
   调用方不得把它当成已释放，也不得继续按正常关闭流程使用该上下文。
9. 份额责任预留按**凭据**归属：发行取得 `OrphanReservation`，只有对应责任能消费
   或归还它；未知/重复凭据不会扣减其他 owner 的名额。镜像容量按全部槽位数预留。
10. 台账**不是**退休：`DrainAllRegisteredOrphanLedgers()` 只报告不消费；存在
    残留时关闭报告为非终态成功。`DrainFor(owner)` 仅用于测试与显式进程收尾，
    生产关闭路径不得用它冒充「已清理」。
