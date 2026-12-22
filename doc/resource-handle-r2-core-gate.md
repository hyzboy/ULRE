# R2 核心安全底座门禁（`rh2-core-gate`）

本文件是 `rh2-core-gate` 的验收交付物：把 R2 全部原始逐条条件、两个会话附加门禁
与本轮在当前 HEAD 上的实测结果汇总成一份可复核的审计记录。结构门禁
（`scripts/ci/check-resource-task-evidence.ps1`）只证明证据结构齐全，
**不证明验收语义**；语义结论以本文件逐条列出的锚点与实测输出为准。

## 1. 验收判据

计划原文：「交互测试覆盖依赖阻塞重试、预留失败/取消、重复退休/归还和 owner 关闭；
**R2 原始逐条条件与会话 GPU 门禁均完成后才通过核心门禁**」。
因此本门禁要求同时满足：

1. 权威任务图声明的 3 个前置全部 `done` 且证据在新门禁下 PASS；
2. R2 的 11 个实现任务逐条验收条件全部有真实证据且当前 HEAD 上仍成立；
3. 会话门禁 `session-evidence-audit` 与 `session-gpu-cleanup` 均完成；
4. 当前 HEAD 上双配置全量构建与直接运行全绿，真实设备 GPU 关闭期无未归因残留。

## 2. 核验环境

| 项 | 值 |
| --- | --- |
| 仓库 | `E:\ULRE` |
| 分支 | `feat/resource-handle-infrastructure` |
| 受审代码提交 | `0d8912ca9a6df6b679d7bd602706abda7e701495` |
| 配置 | `build`、`build-bridge`（均 Windows_64_Debug） |
| 真实设备 | AMD Radeon RX 6700 XT，Vulkan API 1.4 |
| CPU 运行方式 | 直接运行可执行文件并落盘全文输出，不经 ctest |
| GPU 运行方式 | 门禁 `:222` 强制以 ctest `--timeout` 记录证据，加 `-V` 落盘全文（见 6.4）；另保留直接运行 exe 作交叉验证（见 6.3） |
| GPU 有界性 | ctest `--timeout` 取 CMake TIMEOUT 属性（180/300/600 秒），直接运行侧外部 watchdog 取同值加裕量；本轮两者均未触发 |

表中「受审代码提交」取 `src/` 与 `inc/` 的最后一次变更提交。本文件自身的提交只改动本文件，
不改变受审代码，故该值在文档提交前后保持一致；本轮全部构建与运行均在该代码状态下执行。

## 3. 前置链复核

权威任务图 `doc/resource-handle-task-graph.json` 中 `rh2-core-gate` 的前置恰为下列 3 项。
本轮对每项及其递归前置的证据重新运行结构门禁，全部退出码 0：

| 前置 | 声明提交 | 验收条目 | 门禁结果 |
| --- | --- | --- | --- |
| `rh0-evidence-gate` | `d450c3242` | 11/11 met | exit=0，PASS |
| `rh1-codec-hash` | `e7a95bb50` | 1/1 met | exit=0，PASS |
| `rh2-interaction-tests` | `143a7adea` | 4/4 met | exit=0，PASS |

## 4. R2 逐条条件审计

下表覆盖 R2 的 11 个实现任务共 72 条原始验收条件。
「锚点」列给出该条证据指向的主要源码位置与测试目标，
完整逐条论证（含断言行号、反例与 mutation 记录）见 `scripts/ci/evidence/` 下的同名证据 JSON。
所有条目在本轮当前 HEAD 上重新构建并运行后仍全绿，故判定维持 `met`。

### 4.1 `rh2-borrow`

- 声明提交：`fadf1b2e2`
- 结构门禁：exit=0，PASS；验收 6/6 met；测试记录 50 条

| # | 原始条件 | 判定 | 锚点 |
| --- | --- | --- | --- |
| 1 | 借用成功即取得租约并可解析到同一载荷；失效句柄被拒且保留原因码 | met | `src/ecs/tests/TestResourceBorrow.cpp:528；TestResourceBorrow` |
| 2 | 归还后结论必须是 Released，不得继续报告 Ok（审计缺陷 1） | met | `src/ecs/tests/TestResourceBorrow.cpp:531；inc/hgl/core/ResourceBorrow.h:186；TestResourceBorrow` |
| 3 | 移动语义不得让被移走对象冒充有效租约，也不得丢失新对象的结论 | met | `src/ecs/tests/TestResourceBorrow.cpp:545；TestResourceBorrow` |
| 4 | 无租约裸指针入口收敛为唯一且逐次留痕（审计缺陷 2） | met | `inc/hgl/core/ResourceControlStore.h:737；inc/hgl/core/ResourceControlStore.h:391；TestResourceBorrow` |
| 5 | 生产 registry 的裸指针逃逸必须可归因（审计缺陷 3） | met | `inc/hgl/scene/vulkan/assets/PrimitiveAssetRegistry.h:127；inc/hgl/scene/vulkan/assets/MaterialRecipeRegistry.h:175` |
| 6 | 借用/归还路径不新增分配，且其他消费者不因入口收敛而回归 | met | `inc/hgl/core/ResourceBorrow.h:181；TestSlotMapCapacity；TestResourceDomainResolve；TestResourceDomain` |

### 4.2 `rh2-single-owner`

- 声明提交：`7bff78aef`
- 结构门禁：exit=0，PASS；验收 5/5 met；测试记录 50 条

| # | 原始条件 | 判定 | 锚点 |
| --- | --- | --- | --- |
| 1 | 拥有容器 / 槽表 / 退休记录的每一处物理释放都收敛到唯一授权点，引擎侧不再出现裸 new/delete/malloc/free | met | `inc/hgl/core/ManagedResource.h:72；inc/hgl/core/ManagedResource.h:440；TestManagedResource；TestRetirementTransaction` |
| 2 | 创建失败回滚、登记、替换、Clear/ReleaseAll、析构、预留取消六条路径均验证「持有关系不丢失、不会重复销毁」 | met | `src/ecs/tests/TestManagedResource.cpp；TestManagedResource` |
| 3 | 一个载荷只能有一个所有者；票据失效不得误伤同址新载荷（ABA 防线） | met | `inc/hgl/core/ManagedResource.h:440；src/ecs/tests/TestManagedResource.cpp:555；TestManagedResource` |
| 4 | 真实已接入的拥有容器改用 HGL 托管容器，不使用孤立模拟 | met | `inc/hgl/scene/module/GlobalSSBOBufferRegistry.h:176；inc/hgl/core/ResourceRegistryTransaction.h:62；TestGlobalSSBORowRange；TestRegistryCommit；TestModelTemplateHandleLifecycle` |
| 5 | 退役与热卸载既有契约不回归（地址中毒、泵动恰好一次、可重试性） | met | `src/ecs/tests/TestRetirementTransaction.cpp:147；src/ecs/tests/TestManagedResource.cpp:852；TestRetirementTransaction；TestManagedResource；TestDeferredRetirementQueue` |

### 4.3 `rh2-dependencies`

- 声明提交：`0ab95f45c`
- 结构门禁：exit=0，PASS；验收 7/7 met；测试记录 50 条

| # | 原始条件 | 判定 | 锚点 |
| --- | --- | --- | --- |
| 1 | 字段级租约可移动、可独立归还，支撑多父共享同一依赖 | met | `inc/hgl/core/ResourceDependencyGraph.h:146；src/ecs/tests/TestResourceDependencyGraph.cpp:417；TestResourceDependencyGraph` |
| 2 | 反向索引与权威边数组一致，索引不可用时查询必须回落而非失败 | met | `inc/hgl/core/ResourceDependencyGraph.h:816；src/ecs/tests/TestResourceDependencyGraph.cpp:718；TestResourceDependencyGraph` |
| 3 | 区分同端点多字段，手动登记与租约两种来源互不干扰 | met | `inc/hgl/core/ResourceDependencyGraph.h:620；inc/hgl/core/ResourceDependencyGraph.h:734；TestResourceDependencyGraph` |
| 4 | 拒绝陈旧槽/代际与未定义 kind，跨域/kind 合法性与设备/world 策略按真实域校验 | met | `inc/hgl/core/ResourceDependencyGraph.h:556；src/ecs/tests/TestResourceDependencyGraph.cpp:597；TestResourceDependencyGraph` |
| 5 | 陈旧租约与比图更长寿的租约都不悬空、不误伤重建后的同名边 | met | `inc/hgl/core/ResourceDependencyGraph.h:126；src/ecs/tests/TestResourceDependencyGraph.cpp:532；TestResourceDependencyGraph` |
| 6 | 注入环检测与各真实分配点失败后已有边完整，noexcept 路径不让分配失败终止进程 | met | `inc/hgl/core/ResourceDependencyGraph.h:226；src/ecs/tests/TestResourceDependencyGraph.cpp:631；Testing；TestResourceDependencyGraph` |
| 7 | 租约在场即阻塞卸载，归还后可重试；既有依赖/借用/单所有者契约不回归 | met | `src/ecs/tests/TestUnloadAdmission.cpp:178；src/ecs/tests/TestResourceDependencyGraph.cpp；TestUnloadAdmission；TestResourceDependencyGraph；TestResourceBorrow` |

### 4.4 `rh2-release-context`

- 声明提交：`ddff7d38d`
- 结构门禁：exit=0，PASS；验收 6/6 met；测试记录 50 条

| # | 原始条件 | 判定 | 锚点 |
| --- | --- | --- | --- |
| 1 | 稳定释放上下文实际保护/隔离设备、分配器与合法线程寿命（引擎无跨平台线程身份 API，采用调用方声明的三元身份） | met | `inc/hgl/core/ResourceReleaseContext.h:48；src/ecs/tests/TestResourceReleaseContext.cpp:233；TestResourceReleaseContext` |
| 2 | 不保留可悬空的上下文裸指针 | met | `inc/hgl/core/GenerationalSlotMap.h:82；src/ecs/tests/TestResourceBorrow.cpp:493；TestResourceBorrow；TestResourceReleaseContext` |
| 3 | 目录注册/注销失败显式可判定、可归因；注册失败的上下文不得承载在途释放 | met | `inc/hgl/core/ResourceReleaseContext.h:470；src/ecs/tests/TestResourceReleaseContext.cpp:336；TestResourceReleaseContext` |
| 4 | Reserved 不得冒充已提交完成；取消/Lost 不作为 GPU 完成；关闭后一切作废 | met | `inc/hgl/core/ResourceReleaseContext.h:308；src/ecs/tests/TestResourceReleaseContext.cpp:213；TestResourceReleaseContext` |
| 5 | 迟到结果不得回写新对象（陈旧版本/伪造票据/跨 owner 生存） | met | `inc/hgl/core/ResourceReleaseContext.h:768；src/ecs/tests/TestResourceReleaseContext.cpp:164；TestResourceReleaseContext` |
| 6 | 既有契约不回归（稳定身份、正常路径与重复结果、容量、借用/关闭阻塞） | met | `src/ecs/tests/TestResourceReleaseContext.cpp；src/ecs/tests/TestResourceBorrow.cpp:488；TestResourceReleaseContext；TestResourceBorrow` |

### 4.5 `rh2-registry-commit`

- 声明提交：`b4f50a5fa7b44002be031b34fa6c718b3c25e3ba`
- 结构门禁：exit=0，PASS；验收 8/8 met；测试记录 50 条

| # | 原始条件 | 判定 | 锚点 |
| --- | --- | --- | --- |
| 1 | Prepare 实际预留唯一 pending 名字（两笔事务不得同名 Prepare） | met | `inc/hgl/core/ResourceRegistryTransaction.h:122；src/ecs/tests/TestRegistryCommit.cpp:238；TestRegistryCommit；TestPendingNameUnique` |
| 2 | Prepare 实际预留槽及控制块（索引/控制块/代际在 Prepare 期取得） | met | `inc/hgl/core/ResourceControlStore.h:529；inc/hgl/core/ResourceControlStore.h:843；TestRegistryCommit；TestCommitDoesNotAllocate` |
| 3 | 拥有授权与设备代际准入发生在 Prepare 期（而非 Commit） | met | `inc/hgl/core/ResourceControlStore.h:529；inc/hgl/core/ResourceRegistryTransaction.h:425；TestRegistryCommit；TestPrepareTimeAdmission；TestCommitLifecycleVeto` |
| 4 | Prepare 实际预留全部依赖边（合法性/策略/成环预检 + 一次性容量），Commit 期不扩容 | met | `inc/hgl/core/ResourceDependencyGraph.h:358；inc/hgl/core/ResourceDependencyGraph.h:1259；TestRegistryCommit；TestEdgeReservation；TestDeadDependencyRejected` |
| 5 | 逐个实际分配点注入失败，名字/对象/边/所有权均无残留或丢失 | met | `inc/hgl/core/ResourceRegistryTransaction.h:371；inc/hgl/core/ResourceRegistryTransaction.h:342；TestRegistryCommit；TestEdgeFailureRollsBackEverything` |
| 6 | Commit 不分配、不普通失败 | met | `inc/hgl/core/ResourceControlStore.h:675；inc/hgl/core/ResourceRegistryTransaction.h:298；TestRegistryCommit` |
| 7 | 重复请求不会产生多个拥有者 | met | `inc/hgl/core/ResourceRegistryTransaction.h:298；inc/hgl/core/ResourceRegistryTransaction.h:130；TestRegistryCommit；TestDuplicateCommitRejected` |
| 8 | 已接入注册表及直接调用者必须迁移，剩余类型按 R4 处理 | met | `src/Scene/module/TextureAssetTable.cpp:58；src/Vulkan/VKRenderPass.cpp:207；TestRegistryCommit` |

### 4.6 `rh2-dependency-admission`

- 声明提交：`04a6569d91e00c4a04a39e6b00ce34762773a268`
- 结构门禁：exit=0，PASS；验收 8/8 met；测试记录 50 条

| # | 原始条件 | 判定 | 锚点 |
| --- | --- | --- | --- |
| 1 | 将依赖登记、解除、准入复核与资源身份失效纳入共同串行化边界 | met | `inc/hgl/core/ResourceDependencyGraph.h:290；inc/hgl/core/ResourceDependencyGraph.h:342；TestUnloadAdmission；TestSnapshotIsAtomicUnderChurn` |
| 2 | 不仅比较数量（准入复核必须是身份级） | met | `inc/hgl/core/ResourceDependencyGraph.h:366；inc/hgl/core/ResourceDependencyGraph.h:382；TestUnloadAdmission；TestEqualCountReplacement；TestEdgeIdentityChurnIsRevalidated` |
| 3 | 验证准备与提交间加入、移除或替换依赖 | met | `src/ecs/tests/TestUnloadAdmission.cpp:142；src/ecs/tests/TestUnloadAdmission.cpp:158；TestUnloadAdmission；TestInsertionBetweenPrepareAndCommit；TestIdentityRetryAfterLastRelease` |
| 4 | 有依赖拒绝后身份与所有权不变 | met | `inc/hgl/core/ResourceDependencyGraph.h:921；inc/hgl/core/ResourceDependencyGraph.h:518；TestUnloadAdmission；TestCommitWindowRevalidation；TestForcedTeardownIsAttributable` |
| 5 | 最后租约归还后重试 | met | `inc/hgl/core/ResourceDependencyGraph.h:1198；inc/hgl/core/ResourceUnloadAdmission.h:155；TestUnloadAdmission；TestLeaseBlocksUnloadUntilReturned` |
| 6 | 限制 Clear/Close 绕过 | met | `inc/hgl/core/ResourceDependencyGraph.h:921；inc/hgl/core/ResourceUnloadAdmission.h:167；TestUnloadAdmission；TestClearCannotBypassClose` |
| 7 | 按依赖者优先顺序关闭 | met | `inc/hgl/core/ResourceUnloadAdmission.h:183；src/ecs/tests/TestUnloadAdmission.cpp:229；TestUnloadAdmission；TestUnloadOrder；TestUnloadOrderIsExecutable` |
| 8 | 计划补充 G3：登记提交期必须复检端点存活、类型、策略与环（验收原文未单列，属修复设计第 3 条） | met | `inc/hgl/core/ResourceDependencyGraph.h:518；src/ecs/tests/TestUnloadAdmission.cpp:323；TestUnloadAdmission` |

### 4.7 `rh2-domain-close-leases`

- 声明提交：`105f0783c`
- 结构门禁：exit=0，PASS；验收 9/9 met；测试记录 50 条

| # | 原始条件 | 判定 | 锚点 |
| --- | --- | --- | --- |
| 1 | 正常关闭第一步就阻止新生产（新登记/新解析/新借用一律拒绝） | met | `inc/hgl/core/GenerationalSlotMap.h:330；src/ecs/tests/TestResourceBorrow.cpp:601；TestResourceBorrow` |
| 2 | 有借用或在途回收任务时返回可归因的阻塞（谁在挡、挡了几何） | met | `inc/hgl/core/GenerationalSlotMap.h:96；src/ecs/tests/TestResourceBorrow.cpp:601；TestResourceBorrow` |
| 3 | 占用归还/任务完成后可重试并成功关闭 | met | `inc/hgl/core/GenerationalSlotMap.h:330；src/ecs/tests/TestResourceBorrow.cpp:601；TestResourceBorrow` |
| 4 | 依赖租约在场时必须阻塞关闭（HEAD 上此处是漏的，已取到红测反例） | met | `inc/hgl/core/GenerationalSlotMap.h:83；inc/hgl/core/ResourceDependencyGraph.h:452；TestResourceBorrow；TestResourceDependencyGraph` |
| 5 | owner 只在允许关闭后才析构；准入关闭与违约析构可区分 | met | `inc/hgl/core/GenerationalSlotMap.h:135；src/ecs/tests/TestResourceBorrow.cpp:835；TestResourceBorrow` |
| 6 | 违约关闭不得 UAF、不得非法销毁设备 | met | `inc/hgl/core/GenerationalSlotMap.h:177；src/ecs/tests/TestResourceBorrow.cpp:835；TestResourceBorrow` |
| 7 | 覆盖跨 owner 生存与同址重建 | met | `src/ecs/tests/TestResourceBorrow.cpp:753；TestResourceBorrow` |
| 8 | 关闭后残留依赖边可按域归因清理，且回报陈旧租约 | met | `inc/hgl/core/ResourceDependencyGraph.h:494；src/ecs/tests/TestResourceDependencyGraph.cpp:834；TestResourceDependencyGraph；TestResourceBorrow` |
| 9 | 既有测试与生产调用点不被本步改动破坏（默认参数保持源码兼容） | met | `inc/hgl/core/GenerationalSlotMap.h:330；TestResourceBorrow；TestResourceDependencyGraph` |

### 4.8 `rh2-retire-reserve`

- 声明提交：`675cf1ff1e12d373738ebae00c88874b02ec0c1d`
- 结构门禁：exit=0，PASS；验收 6/6 met；测试记录 50 条

| # | 原始条件 | 判定 | 锚点 |
| --- | --- | --- | --- |
| 1 | 预留票据绑定队列身份、资源身份及代际 | met | `inc/hgl/vk/DeferredRetirementQueue.h:101；inc/hgl/vk/DeferredRetirementQueue.h:174；TestRetirementReservation` |
| 2 | 验证双队列同号、跨资源提交、覆盖/移动、重复消费和取消 | met | `src/ecs/tests/TestRetirementReservation.cpp:258；inc/hgl/vk/DeferredRetirementQueue.h:187；TestRetirementReservation；TestDualQueueSameId；TestBindingMismatchKeepsTicket` |
| 3 | Ring 使用实际票据协议，消除旧计数 API 可绕过授权的路径 | met | `inc/hgl/vk/DeferredRetirementQueue.h；inc/hgl/vk/ResourceRetirementRing.h:290；TestRetirementReservation；TestManagedResource；TestDeferredRetirementQueue` |
| 4 | 真实队列拒收与各分配失败均保持资源 Alive、拥有及索引不变 | met | `inc/hgl/vk/ResourceRetirementRing.h:241；inc/hgl/vk/ResourceRetirementRing.h:382；TestRetirementReservation；TestRingReserveFailureKeepsHandle；Testing` |
| 5 | 计划补充 G4 与 G5：移动赋值不得静默丢容量，提交失败不得消费票据（验收原文未单列，属修复设计第 4、5 条） | met | `inc/hgl/vk/DeferredRetirementQueue.h:133；src/ecs/tests/TestRetirementReservation.cpp:325；TestRetirementReservation；TestDeferredRetirementQueue；TestManagedResource` |
| 6 | 计划补充 G6 与 G7：等待表与授权必须在身份失效前备妥，补交失败保留载荷并可重试（验收原文未单列，属修复设计第 6、7 条） | met | `inc/hgl/vk/ResourceRetirementRing.h:300；inc/hgl/vk/ResourceRetirementRing.h:530；TestRetirementReservation；TestDeferredRedeliveryRetries` |

### 4.9 `rh2-retire-transaction`

- 声明提交：`8ef814d6b99cffc39d91a943b3a8d27e1c8ce61e`
- 结构门禁：exit=0，PASS；验收 6/6 met；测试记录 50 条

| # | 原始条件 | 判定 | 锚点 |
| --- | --- | --- | --- |
| 1 | 在身份失效前备妥队列、等待表和授权 | met | `inc/hgl/vk/ResourceRetirementRing.h:270；inc/hgl/vk/ResourceRetirementRing.h:398；TestRetirementTransaction；TestQueueReserveFailureKeepsEverything；TestDetailedResults` |
| 2 | 提交不分配、不普通失败 | met | `inc/hgl/vk/DeferredRetirementQueue.h:237；src/ecs/tests/TestRetirementTransaction.cpp:510；TestRetirementTransaction；TestCommitDoesNotAllocate；Testing` |
| 3 | 拒绝必须原子且可归因 | met | `inc/hgl/vk/ResourceRetirementRing.h；inc/hgl/vk/ResourceRetirementRing.h:257；Testing；TestRetirementTransaction；TestCommitViolationDefersInsteadOfLying` |
| 4 | 已有借用返回 RetiredPendingUses | met | `inc/hgl/vk/ResourceRetirementRing.h:342；src/ecs/tests/TestRetirementTransaction.cpp:367；TestRetirementTransaction；TestRetireWithActiveBorrowBothOrders` |
| 5 | 只有从真实使用闭包证明 NoUses 才可无 token，调用方布尔值不是 GPU 无使用证明 | met | `inc/hgl/vk/ResourceRetirementRing.h:89；inc/hgl/vk/ResourceRetirementRing.h:128；TestRetirementTransaction；TestCpuOnlyNeedsRealDomainProof` |
| 6 | Unknown 和设备丢失保持 fail-closed，避免 CPU-only 与 GPU 路径混用提前销毁 | met | `inc/hgl/vk/DeferredRetirementQueue.h:36；src/ecs/tests/TestRetirementTransaction.cpp:457；TestRetirementTransaction；TestUndecidableCompletionKeepsPayload` |

### 4.10 `rh2-retirement-pump`

- 声明提交：`cd956f295fa71f85c78acfed0b2fc299bc89a795`
- 结构门禁：exit=0，PASS；验收 7/7 met；测试记录 50 条

| # | 原始条件 | 判定 | 锚点 |
| --- | --- | --- | --- |
| 1 | 在 Query 回调触发队列扩容的场景中验证无悬空、无丢记录且恰好一次销毁 | met | `inc/hgl/vk/DeferredRetirementQueue.h；inc/hgl/vk/DeferredRetirementQueue.h:464；TestDeferredRetirementQueue；TestQueryCallbackGrowsQueue` |
| 2 | 在释放回调触发队列扩容的场景中验证无悬空、无丢记录且恰好一次销毁 | met | `inc/hgl/vk/DeferredRetirementQueue.h:473；src/ecs/tests/TestDeferredRetirementQueue.cpp:388；TestDeferredRetirementQueue；TestReleaseCallbackGrowsQueue` |
| 3 | 在递归 Pump 的场景中验证无悬空、无丢记录且恰好一次销毁 | met | `inc/hgl/vk/DeferredRetirementQueue.h:453；src/ecs/tests/TestDeferredRetirementQueue.cpp:410；TestDeferredRetirementQueue；TestRetirementQueueSource；TestReentrancyAndDrainGuard` |
| 4 | 在逆序完成/借用归还的场景中验证无悬空、无丢记录且恰好一次销毁 | met | `src/ecs/tests/TestDeferredRetirementQueue.cpp:198；src/ecs/tests/TestDeferredRetirementQueue.cpp:203；TestDeferredRetirementQueue；TestPumpDoesNotSkipSwappedRecords；TestRetirementQueueSource` |
| 5 | 在同址重建的场景中验证无悬空、无丢记录且恰好一次销毁 | met | `inc/hgl/vk/DeferredRetirementQueue.h:177；src/ecs/tests/TestDeferredRetirementQueue.cpp:441；TestDeferredRetirementQueue；TestRebuiltQueueRejectsOldTicket；TestRetirementQueueSource` |
| 6 | 在合法线程的场景中验证无悬空、无丢记录且恰好一次销毁 | met | `inc/hgl/core/ResourceReleaseContext.h:254；src/ecs/tests/TestDeferredRetirementQueue.cpp:524；TestDeferredRetirementQueue；TestIllegalThreadCannotReachPump；TestResourceReleaseContext` |
| 7 | 在凭关闭证据 Drain 的场景中验证无悬空、无丢记录且恰好一次销毁 | met | `inc/hgl/vk/DeferredRetirementQueue.h:535；src/ecs/tests/TestDeferredRetirementQueue.cpp:411；TestDeferredRetirementQueue；TestDrainAfterCloseEvidence；TestDrainHandsOffEverything` |

### 4.11 `rh2-interaction-tests`

- 声明提交：`143a7adea398d6df7fdba4f76d67b10da78c7e68`
- 结构门禁：exit=0，PASS；验收 4/4 met；测试记录 50 条

| # | 原始条件 | 判定 | 锚点 |
| --- | --- | --- | --- |
| 1 | 交互测试覆盖依赖阻塞重试 | met | `src/ecs/tests/TestRetirementTransaction.cpp:624；inc/hgl/core/ResourceDependencyGraph.h:430；TestRetirementTransaction；TestAdmissionBlockedRetryRetiresOnce` |
| 2 | 交互测试覆盖预留失败/取消 | met | `src/ecs/tests/TestRetirementTransaction.cpp:691；inc/hgl/vk/DeferredRetirementQueue.h:377；TestRetirementTransaction；TestReserveFailureKeepsDependencyAndRetries；Testing` |
| 3 | 交互测试覆盖重复退休/归还 | met | `src/ecs/tests/TestRetirementTransaction.cpp:781；inc/hgl/core/ResourceControlStore.h:723；TestRetirementTransaction；TestDuplicateRetireAndReturnDuringDefer` |
| 4 | 交互测试覆盖 owner 关闭 | met | `src/ecs/tests/TestRetirementTransaction.cpp:842；inc/hgl/core/GenerationalSlotMap.h:361；TestRetirementTransaction；TestOwnerCloseWaitsForDeferredRetirement` |

## 5. 会话附加门禁

这两项只存在于会话任务跟踪中，**不冒充权威任务图节点**，因此不产出
`scripts/ci/evidence/session-*.json`（门禁脚本会拒绝图外任务）。
其结论与证据并入本文件与本任务的证据 JSON。

### 5.1 `session-evidence-audit`（已完成）

- 增强 `scripts/ci/check-resource-task-evidence.ps1` 与 `test-resource-task-evidence.ps1`：
  拒绝占位/不可执行命令、不可信时间、缺失实际退出码，并补齐对应负例。
- 重审 23 份历史证据，4 PASS / 19 FAIL；不满足项全部重开并重做。
- 后续 `session-r1-evidence-refix` 与 `session-r2-rework` 按增强门禁重做不可信证据。
- 本轮门禁自测：**55 项全部通过**；权威任务图 **114 节点 / 439 边 / 无环 / 推送全量依赖**。

### 5.2 `session-gpu-cleanup`（已完成，代码提交 `0d8912ca9`）

真机诊断出三处生产缺陷并修复，第四处现象判定为设计内保留并逐条归因：

| 现象 | 判定 | 处置 |
| --- | --- | --- |
| 设备销毁时「仍有 N 个提交环未注销」 | 误报：判据取了含保活环的 `GetRingCount()` | 新增 `EvaluateRingTeardown`，仅对仍在册 wrapper 告警，保活环降为事实性 `GLogInfo` |
| `DESTROY-WARNING` 无法归因到对象 | 误报：命令池创建早于 `g_device_map` 登记，`TrackObject` 从未生效 | 在 `VulkanDevice` 构造后回登记主/转移命令池 |
| 关闭后残留记录告警 + 头文件「关闭时应为 0」 | 文档错误：`GetRecordCount()` 统计的是未回收记录，回收只在达到上限时推进 | 更正文档；新增 `AuditRecords()` 逐条分类并输出归因行 |
| `untracked_ops=1` | 设计内：每个测试 `Teardown()` 中唯一一次受保护的 `RunRawQueueOp(WaitIdle)` | 不参与任何完成判定，逐次留痕并收口 |

非空转证明：把 `EvaluateRingTeardown` 的 `registered` 改回 `total_rings` 后重编重跑，
`TestSubmissionTracker` 以退出码 **561** 失败，失败项恰为
「已注销但保活的环不得判为 wrapper 泄漏」；探针后逐字还原。

## 6. 本轮实测矩阵（当前 HEAD）

### 6.1 构建

- CPU 矩阵：**62 次构建全部 exit=0**（每配置先串行构建 6 个生产库，再串行构建 25 个测试目标）。
  其中 50 个测试目标构建逐条落盘于会话产物；12 次生产库构建
  （`ULRE.ECS.Core` / `ULRE.ECS.Render` / `ULRE.Work` / `ULRE.WorldAssembly` / `ULRE.SceneGraph` / `ULRE.Vulkan`）
  退出码由驱动脚本逐次校验，任一非 0 立即中止。
- GPU 目标：**6 次构建全部 exit=0**（3 个 GPU 目标 × 2 配置）。
  GPU 目标不在 CPU 矩阵的 25 个目标内，必须显式重建，否则会链接到旧的 `ULRE.Vulkan`。

### 6.2 CPU 直接运行

- `build`：25/25 目标 exit=0 且 passed，断言合计 **6776** 项，失败 0 项。
- `build-bridge`：25/25 目标 exit=0 且 passed，断言合计 **6776** 项，失败 0 项。

两配置断言数逐字一致，且与 R2 各步收口时的基线相同，说明本轮 GPU 修复未改变任何既有契约。

### 6.3 真实设备 GPU 运行

| 配置 | 目标 | exit | SKIP | watchdog 击杀 | 耗时(s) | 输出字节 |
| --- | --- | --- | --- | --- | --- | --- |
| `build` | `TestSubmissionEvidenceGPU` | 0 | False | False | 0.4 | 56428 |
| `build` | `TestDeferredRetirementGPU` | 0 | False | False | 0.3 | 64776 |
| `build` | `TestHotUnloadStressGPU` | 0 | False | False | 0.6 | 49071 |
| `build-bridge` | `TestSubmissionEvidenceGPU` | 0 | False | False | 0.3 | 56888 |
| `build-bridge` | `TestDeferredRetirementGPU` | 0 | False | False | 0.3 | 65236 |
| `build-bridge` | `TestHotUnloadStressGPU` | 0 | False | False | 0.6 | 49531 |

6 次运行全部真实创建设备、非 SKIP、未被 watchdog 击杀、退出码 0。

### 6.4 GPU 证据的有界超时记录（门禁强制）

`check-resource-task-evidence.ps1:222` 明确拒绝把 GPU 测试记为直接运行 exe：
「直接运行时无法加 `--timeout`，须改用 ctest `--timeout` 记录」，
理由是挂死与跳过在直接运行下无法区分；`:624` 另要求每条 GPU 测试记录实际 `device` 名。
因此本步证据中的 6 条 GPU 记录采用 ctest 调用，并加 `-V` 保留测试全文输出，
使「有界超时」与「全文落盘」两个要求同时成立；50 条 CPU 记录仍全部为直接运行 exe。

| 配置 | 目标 | ctest 命令 | exit | device | SKIP | 超时击杀 | 耗时(s) | 输出字节 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| `build` | `TestSubmissionEvidenceGPU` | `ctest --test-dir build -C Debug -R ^TestSubmissionEvidenceGPU$ --timeout 180 -V` | 0 | AMD Radeon RX 6700 XT | False | False | 0.6 | 59824 |
| `build` | `TestDeferredRetirementGPU` | `ctest --test-dir build -C Debug -R ^TestDeferredRetirementGPU$ --timeout 300 -V` | 0 | AMD Radeon RX 6700 XT | False | False | 0.5 | 68353 |
| `build` | `TestHotUnloadStressGPU` | `ctest --test-dir build -C Debug -R ^TestHotUnloadStressGPU$ --timeout 600 -V` | 0 | AMD Radeon RX 6700 XT | False | False | 0.8 | 52359 |
| `build-bridge` | `TestSubmissionEvidenceGPU` | `ctest --test-dir build-bridge -C Debug -R ^TestSubmissionEvidenceGPU$ --timeout 180 -V` | 0 | AMD Radeon RX 6700 XT | False | False | 0.4 | 60337 |
| `build-bridge` | `TestDeferredRetirementGPU` | `ctest --test-dir build-bridge -C Debug -R ^TestDeferredRetirementGPU$ --timeout 300 -V` | 0 | AMD Radeon RX 6700 XT | False | False | 0.4 | 68866 |
| `build-bridge` | `TestHotUnloadStressGPU` | `ctest --test-dir build-bridge -C Debug -R ^TestHotUnloadStressGPU$ --timeout 600 -V` | 0 | AMD Radeon RX 6700 XT | False | False | 0.7 | 52872 |

6 次 ctest 运行同样全部 exit=0、非 SKIP、未触发 `--timeout`，
设备名逐次从输出中的 `PhysicalDevice[...]` 行提取，均为 AMD Radeon RX 6700 XT。
直接运行与 ctest 两条路径的归因行、告警计数与退出码一致，互为交叉验证。

结构门禁另要求 `build.verified_at` 不早于 sources 的最后提交时间（`:576`），
而本文件的 sources 就是本文件自身，故本文件提交后会在同一受审代码状态下再跑一轮确认运行，
证据 JSON 取该轮时间。上表记录的是提交前那一轮：GPU 日志字节数在两轮间可能相差 1 字节，
原因是日志内时间戳文本长度变化；退出码、归因行与告警计数逐字一致。

### 6.5 GPU 关闭期逐条归因

对 12 份 GPU 输出（6 份直接运行 + 6 份 ctest `-V`）全文扫描：
`DESTROY-WARNING` **0** 条，「仍有 N 个提交环未注销」**0** 条。
每个测试的残留记录均输出归因行，且保活环以事实性信息而非告警呈现：

| 目标 | 残留归因行 |
| --- | --- |
| `TestSubmissionEvidenceGPU` | `[CLOSE] residual after quiesce 已逐条归因: records=8 (complete=5 provable=1 abandoned=2) leases=0 rings=0 untracked=1` |
| `TestDeferredRetirementGPU` | `[CLOSE] residual after quiesce 已逐条归因: records=8 (complete=4 provable=4 abandoned=0) leases=0 rings=0 untracked=1` |
| `TestHotUnloadStressGPU` | `[CLOSE] residual after quiesce 已逐条归因: records=26 (complete=26 provable=0 abandoned=0) leases=0 rings=0 untracked=1` |

两配置输出逐字一致。`records` 为未回收记录数（非泄漏）：`complete` 已完成、
`provable` 可由真实使用闭包证明完成、`abandoned` 已放弃；`leases=0` 表示无在场租约，
`rings=0` 表示无仍在册 wrapper，`untracked=1` 即上表第 4 项的设计内 WaitIdle。

## 7. 结构门禁复核

本轮对 13 份前置/R2 证据重新运行 `check-resource-task-evidence.ps1`，全部 exit=0 且输出 `RESULT: PASS`：

| 任务 | exit | 验收 met | 测试记录 |
| --- | --- | --- | --- |
| `rh0-evidence-gate` | 0 | 11/11 | 2 |
| `rh1-codec-hash` | 0 | 1/1 | 2 |
| `rh2-borrow` | 0 | 6/6 | 50 |
| `rh2-single-owner` | 0 | 5/5 | 50 |
| `rh2-dependencies` | 0 | 7/7 | 50 |
| `rh2-release-context` | 0 | 6/6 | 50 |
| `rh2-registry-commit` | 0 | 8/8 | 50 |
| `rh2-dependency-admission` | 0 | 8/8 | 50 |
| `rh2-domain-close-leases` | 0 | 9/9 | 50 |
| `rh2-retire-reserve` | 0 | 6/6 | 50 |
| `rh2-retire-transaction` | 0 | 6/6 | 50 |
| `rh2-retirement-pump` | 0 | 7/7 | 50 |
| `rh2-interaction-tests` | 0 | 4/4 | 50 |

门禁自测 `test-resource-task-evidence.ps1`：**55 项全部通过**，
并确认权威任务图 **114 节点 / 439 边 / 无环**。

## 8. 本门禁未证明的事项

- 本门禁只覆盖 R2 核心安全底座。真实 `BufferManager` 的 copy/readback 端到端验证属 `rhp-*`，
  `TestHotUnloadStressGPU` **不替代**该试点。
- 其余资源类型的拥有端/消费者迁移、CPU 行与区间、GPU 长期依赖属 R4–R7，尚未开始。
- 来源级账本、不可变快照、实体级悬挂审计与真实工具协议属 R8–R10；
  `rh0-tool-source` 仍因缺少权威工具源码而阻塞，R10 与最终交付随之阻塞。
- 多 world/多设备关闭与性能验收属 R11。
- 结构门禁 PASS 不等于语义验收；本文件的逐条锚点与实测输出才是语义依据。

## 9. 结论

R2 的 72 条原始验收条件全部 `met`，3 个图内前置与 11 份 R2 证据在当前 HEAD 上结构门禁全 PASS，
两个会话附加门禁均完成，双配置 62 次构建 + 50 次 CPU 直接运行 + 6 次 GPU 构建 + 6 次真实设备 GPU 直接运行 + 6 次 ctest 有界超时 GPU 运行全绿，
GPU 关闭期零生命周期告警且残留逐条归因。**`rh2-core-gate` 判定通过，允许进入 R3。**
