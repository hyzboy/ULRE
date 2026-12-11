# Buffer 托管生命周期：接口契约表与评审要求

本文是**接口级**契约表，供代码评审逐行核对用。语义正文与设计理由见
`doc/buffer-c03-closure-contract.md`（下文简称「主契约」）；本文只列「每个入口
在什么线程、持什么锁、活多久、返回什么、出错谁负责、关闭期怎么表现」。

所有行都标注了可执行的核对方式：`[用例]` 表示有行为用例钉住，`[源码]` 表示
只有源码契约用例（`ContainsInOrder` 类），`[审计]` 表示仅有只读审计结论。

---

## 1. 份额注册表 `ResourceHolderRegistry<BufferTag>`

| 项 | 契约 | 核对 |
|---|---|---|
| 线程 | **拥有者线程独占**写；异线程只许读询问，且读询问返回保守值 | `[用例]` C28、PG-1/2 |
| 锁域 | `gat`（槽表）、`handoff_lock`（交接邮箱）、`pending_mirror_lock` 三者互不嵌套持有 | `[审计]` p8-lock-audit |
| 寿命 | 注册表必须活过所有份额；先于份额析构时归还 fail-closed | `[用例]` H6 |
| `Acquire` | `Ok` / `WrongThread` / `Capacity`（计数与序号均未改变） | `[用例]` H4、C28 |
| `Release` | `Released` / `ReleasedLast` / `AlreadyReleased` / `WrongThread` / `StaleShare` | `[用例]` H1/H2/H5 |
| `Count` | 异线程或存在未收割孤儿 ⇒ `UINT32_MAX`（**不得报零**） | `[用例]` PG-2、C28 |
| `HasAny` | 同上 ⇒ `true` | `[用例]` PG-2 |
| `LiveShareCount` | 同上 ⇒ `UINT32_MAX` | `[用例]` PG-2 |
| 失败责任 | 被拒的调用**不改变任何状态**，责任仍在调用方；重试合法 | `[用例]` H4、PG-3 |
| 关闭期 | 不参与关闭状态机；关闭期只读询问仍须可用 | `[用例]` C20 |

**评审要求**：新增任何读写注册表的入口，必须先声明它属于「拥有者线程」还是
「异线程只读」，并在 `AdmitOwnerCall` 覆盖范围内；异线程写入口一律不接受。

---

## 2. 生命周期簿 `BufferLifecycleBook`

| 项 | 契约 | 核对 |
|---|---|---|
| 线程 | 写路径拥有者线程；**只读询问允许跨线程**（`entries_lock` 内部同步） | `[源码]` 类头注释 |
| 锁序 | `entries_lock → closing_lock`、`entries_lock → graph.serial`；探针路径 `graph.serial → closing_lock` 且不碰 `entries`，无反向嵌套 | `[审计]` p8-lock-audit |
| `Register` | `Accepted` 或拒绝枚举；`RejectedCapacity` 表示**什么都没做** | `[用例]` A6 |
| `RequestRetirement` | `Accepted` / `AlreadyAccepted`（幂等）；拒绝时不改变状态 | `[用例]` A1、C20 |
| 闭入记录 | `CloseIdentity` 失败 ⇒ 该身份**不得**收敛（不得降级为静默放行） | `[用例]` C20、C32-a |
| 寿命 | 必须活过 `BufferManager`；未绑定 ⇒ 创建与退休一律 fail-closed | `[源码]` |

**评审要求**：任何「查不到就当没有」的推断必须禁止；簿缺失/未绑定/查询失败一律
按最坏情况处理，并在日志里留下原因。

---

## 3. 用途索引 `ResourceUseIndex`

| 项 | 契约 | 核对 |
|---|---|---|
| 线程 | `Query` 可从任意线程；`CloseIdentity` / `Forget` / `DetachSetAndWait` 由管理侧推进 | `[用例]` C26/C30 |
| 查询租约 | `Query` 全程持在飞计数（含尾部统计）；准入关闭后新查询 fail-closed | `[用例]` C30、I1/I2/I7 |
| 裁决 | `Unindexed`（无持有且未声明覆盖）/ `Empty`（无持有且覆盖完整）/ `Pending` / `Complete` / `Unknown` | `[用例]` C32-b、C20 |
| 容量不足 | 只阻塞**该身份**，绝不置全局位；槽位释放后可重试恢复 | `[用例]` C20 |
| 析构 | 判据是「无在飞 Query」，不是「集合引用归零」 | `[用例]` C30 |
| 重绑定 | 先登记新索引、**释放集合锁后**再 `DetachSetAndWait`（持锁等待会互等） | `[用例]` C26/C31 |

**评审要求**：新增裁决分支必须在主契约里写明「静默能否承载」，并补判别性用例；
不得把 `Unknown` 归并进 `Empty`。

---

## 4. `BufferManager` 生产入口

| 入口 | 返回 | 失败责任 | 核对 |
|---|---|---|---|
| `CreateIBO` / `CreateVAB` | 有效句柄；失败返回无效句柄且**不发布** | 调用方 | `[用例]` PG 前置 |
| `AcquireBufferShare` | `bool` | 拒绝时不改状态；发行后复查 `IsRetireRequested` 并回滚 | `[用例]` C25、PG-3 |
| `Release*` | `Accepted` / `Released` / `Failed` | `Failed` ⇒ 什么都没变，责任仍在调用方 | `[用例]` A1、C20 |
| `HasLiveBufferShares` | 与注册表 `HasAny` 同口径（未收割孤儿也算在世） | — | `[用例]` H4 |
| 退休执行器 | `Retired` / `Waiting` / `Stale` | `Waiting` 表示责任已被接管、下轮重试 | `[用例]` C20/C32 |

**评审要求**：任何绕过 `BufferManager` 直接创建 GPU 缓冲的生产路径必须被拒绝。
当前唯一例外（设备直连几何）已在 `LineRenderPipeline` / `SimpleLineRenderPipeline`
的 `EnsureCapacity` 中改为 fail-closed（`bm` 为空即跳帧）。

---

## 5. 退休簿与凭据

| 组件 | 线程 | 契约 | 核对 |
|---|---|---|---|
| `BufferRetireRing` | 渲染线程帧边界 | 无凭据或证据不足 ⇒ 保持等待，绝不裸销毁 | `[用例]` C20 |
| `CredentialRetireBook` | 渲染线程帧边界 | **非线程安全**（与环同规格）；只存句柄不存 token | `[源码]` 类头注释 |

**评审要求**：把凭据簿挪到其它线程使用，等于重新引入数据竞争；如需跨线程设计，
必须先改契约并补基线用例。

---

## 6. 关闭

| 层 | 契约 | 核对 |
|---|---|---|
| 独立上下文关闭 | 设备准入仍开放 ⇒ `Blocked`，且**零销毁**（不退休、不解除借用、不注销贡献者） | `[用例]` MW-2、G1-j |
| 宿主驱动关闭 | 关准入 → 解析已录制 → 排空已提交 → 证明静默 → 退休 → 拆依赖 → 关设备 | `[用例]` MW-3、G1-i |
| 关闭清单 | 终态时清单为空（含 `owns_image=false` 的对称注销） | `[用例]` MW-6 |
| 失败 | `Blocked`/`Error` 一律 leak-and-report，可重试，不得半拆 | `[用例]` G1-c/G1-f/G1-k |

**评审要求**：任何新增的「关闭期销毁」必须能回答两个问题：静默是否已证明？
该对象的用途是否已被所有者没收（discard）？答不上来就只能 `Blocked` 重试。

---

## 7. 已知边界（不得当作已解决）

| 边界 | 说明 |
|---|---|
| 线程 ID 复用 | 新线程可能继承已退出线程的 ID，可能被误判为拥有者 |
| 无 TSan/ASan | 本机无 sanitizer 目标，并发安全只由运行期守卫与计数支撑（主契约 §12.11） |
| 未验证真实物理掉卡 | 设备丢失以注入方式验收（G1/G2） |
| `Unindexed` 静默退休 | **已收紧**（2026-12-12）：根因是模块构造期拿不到设备、用途索引寿命令牌从未取得（`HasUseIndexWiring()` 恒假）。改在 `OnGraphicsContextChanged` 补取后，托管登记统一声明覆盖，静默只接受 `Complete`/`Empty`；未声明覆盖的旧路径 fail-closed（C32-b2 / C4 / R7） |
| CMScript 子模块 | `wasm_export.h` 缺失属外部既有问题 |

---

## 8. 评审检查清单（逐条打勾）

1. 新入口是否声明了线程归属，并在 `AdmitOwnerCall` 覆盖范围内？
2. 拒绝路径是否**真的**没有副作用？（计数、序号、责任位置都不变）
3. 失败是否保留了失败责任，而不是把「查不到」当成「没有」？
4. 新增裁决/结论是否有判别性用例（不只是源码契约）？
5. 跨线程是否只做只读、且返回保守值？
6. 关闭期新增销毁是否同时证明了「静默」与「用途已没收」？
7. 是否绕过 `BufferManager` 自行创建 GPU 缓冲？（禁止）
8. 文档是否同步更新了主契约与本文对应行？
