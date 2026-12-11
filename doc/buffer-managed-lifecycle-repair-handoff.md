# Buffer 托管生命周期专项修复交接

## 1. 交接目的与范围

用户要求：

> 这里Buffer牵扯较大，请将此问题单独拆分描述现状，生成交接文档，我会在另一会话专修此问题

本文供另一会话独立复核、规划和修复 Buffer 生命周期问题。本文不是已完成修复的证明，
也不授权扩大到所有资源类别。原会话名为“Meshlet LOD 生命周期分析”，正在进行
示例托管生命周期重构，原始背景见 `doc\example-managed-lifecycle-handoff.md`。

本专项包含：

- BufferManager 管理的 IBO、VAB、DeviceBuffer 及共用退休入口的 Indirect 分类。
- 份额发行、退休意图受理、最后归还责任交接、借用与提交证据的分工。
- 通用释放、凭据派发、无后续帧关闭之间的一致性。
- `GeometryDataPrivateBufferBM` 的创建回滚、份额和借用归还、析构责任。
- `GeometryDataBuffer` / Primitive 的 IBO 身份比较缺陷。
- 与本专项直接相关的诊断、最小行为用例和任务完成口径。

不在本专项内：

- 字体 keeper / consumer 修复，由原会话另行处理。
- CMAudio、CMScript、TexConv。
- 重做已经合并的资源身份统一、恢复旧 ResourceKey 或保留旧名兼容。
- 默认开展 C13 全量 Buffer 迁移、全部 VDM / device 直连路径改造。
- 自动承接全部 C03 上传收据、多队列证据和纹理迁移工作。

本体用途如何约束 Buffer 物理销毁是紧邻本专项的未完成契约。接手会话必须明确
其接口和证据边界，不能以“身份已统一”冒充已接通；若确需实施该部分，先与用户
明确 C03 子任务的归属，不把两会话对同一权威的修改并行叠加。

## 2. 基线、提交与工作区

本文静态复核基线：

- 日期：2026-12-10。
- 仓库：`E:\ULRE`，Windows 原地 checkout，不是隔离 worktree。
- 分支：`feat/example-managed-lifecycle`。
- HEAD：`96a070fdeaaa8083990a4d184ed6b1c633e0b6bd`。
- Buffer 接线提交：`3e4d8265d7322bbdf1e6795b787b1b3cd2375945`。
- 后续字体提交：`6503fcee71d84eef26fa7f9d556acce9aec8b809`。
- 身份测试提交：`96a070fdeaaa8083990a4d184ed6b1c633e0b6bd`。

接手前重新读取 HEAD 和状态，不假定行号、分支和未提交内容不变。本次生成交接文档
没有修改生产代码，也没有为下述缺陷新增红灯或运行 GPU 复现。

生成前的既有未提交内容为：`res` 子模块、`src\Tools\TexConv` 子模块中的未跟踪内容，
以及根目录 `NUL.h`、`location.hh` 和
`scripts\ci\evidence\rh11-push-remotes.json`。不得清理、覆盖或顺手提交。

用户此前要求先写最小行为用例暴露缺陷，再修复，每 TASK 独立提交，不自动推送。
新会话执行前应确认当前任务与提交安排；不要把生成本文视为要求立即改代码。

## 3. 当前实际架构

### 3.1 权威与身份不是一回事

| 机制 | 现有职责 | 不能由它推导出的结论 |
|---|---|---|
| `BufferHandle` / `BufferTag` | BufferManager 槽表的托管访问身份 | 不是 Buffer 本体用途身份，也不是销毁证明 |
| `BufferObjectHandle` | `BufferOwner` 本体身份，通过 `GetObjectHandle()` 取得 | 不应通过托管句柄数值强转或重建 |
| `ResourceRef` | 已统一的128位身份载体 | 身份相等不等于载荷存活或 GPU 完成 |
| `BufferSlotMap` | 管理 `BufferOwner` 载荷、代际和借用，负责身份失效和载荷移交 | 不自动读取独立 holders |
| `ResourceHolderRegistry<BufferTag>` | 登记消费者权益及最后归还待交接责任 | 不拥有载荷，不证明完成，也不自动执行退休 |
| `ResourceDependencyGraph` | 依赖准入及占用普查 | 加入普查不等于所有单资产退休都经过它 |
| `CredentialRetireBook` | 保存等待凭据派发的句柄请求 | 不保存 token，不拥有载荷，Park 可能失败 |
| `ResourceRetirementRing` | 凭据/静默、借用等待及载荷销毁 | `RejectedDependents` 由上层保证，不是环自动检查 holders |

`BufferTag` 与 `BufferObjectTag` 的 ResourceKind 同为 Buffer，编译期标签不同；
运行时仍必须以完整域、槽位、代际区分。IdentityOnly 域不能通过活目录解析，
解析为空不等于已死。具体见：

- `doc\resource-identity-contract.md`
- `doc\resource-identity-inventory-current.md`

### 3.2 当前生产接线

1. `GraphicsContext` 持有 `buffer_slots_`、`buffer_holders_`、`buffer_retire_ring_`；
   BufferManager 持非拥有指针，初始化时挂接。
2. IBO / VAB / DeviceBuffer 的六个专用 Release/Retire 入口按 holder 数拒绝。
3. 无份额、设备不静默的 Release 会尝试 Park 到 `CredentialRetireBook`。
4. `DispatchCredentialRetires` 用真实提交 token 调专用 Retire；
   受理或已失效才摘除请求，其余保留。
5. 设备静默关闭时，有直接调用 `buffer_retire_ring_.RetireQuiesced` 的派发路径。
6. 几何 BM 路径持 `ibo_handle`、长期 `ibo_borrow` 和新增 `ibo_share`；
   析构归还借用、份额后调用 ReleaseIBO。
7. Primitive 侧继续持 IBO 观察指针，同时新增 `ibo_handle` 参与比较；
   尚未完成裸指针访问契约收口。

## 4. 已由当前代码确认的缺陷

以下是源码路径确定的机制缺口，不等于已经观察到真实 GPU 早释放事故。
各项仍需先用最小行为用例量化后果。

### B1. 通用释放与关闭直达路径绕过份额门

证据：

- `src\SceneGraph\module\BufferManager.cpp:160–211,281–392`：
  六个专用入口先判 `HasLiveBufferShares`。
- 同文件约553–568行：`Release(BufferOwner*)` 不判份额，
  静默时直接 `RetireQuiesced`。
- `src\SceneGraph\render\GraphicsContext.cpp:1108–1140`：
  关闭期 `drain_parked` 直接调用退休环，不经专用入口。
- `inc\hgl\vk\ResourceRetirementRing.h:255`：
  依赖阻塞结果约定由上层保证。

后果：CPU 消费者仍持份额时，静默入口仍可让身份失效并移交载荷；
若恰有借用，借用可能延缓物理销毁，但不能证明份额保护成立。

修复方向：所有退休入口必须共用一条权威准入链；静默只改变 GPU 完成证据，
不能跳过消费者权益、依赖和责任检查。不要只补六个字符串匹配门。

### B2. 有份额时丢弃释放意图，最后归还没有退休交接

证据：

- `BufferManager.cpp:165–170` 明确在有份额时拒绝且不 Park；
  VAB / DeviceBuffer 同类分支如此。
- `AcquireBufferShare` 只转发 Registry，初始化只挂 holders；
  Buffer 接线没有安装最后归还 hook / 对应 handoff。
- `PumpIBORetirement:214–226` 仅 Reap 已死亡身份的 pending，再泵退休环；
  不能使仍存活且没有退休请求的身份进入退休。

可构造链路：

> 另一消费者仍持份额 → 原拥有者请求 Release 被拒 → 原拥有者析构消失 →
> 最后消费者归还 → Registry 留下 pending_return，但没有管理侧退休请求。

修复方向：区分“退休请求已受理但等待”与“未受理，责任仍在调用方”。
已受理意图必须保存在寿命足够长的管理侧，最后归还可靠交接并安排 owner-thread
推进。不是要求每次拒绝都无限追加一条请求；应幂等、可观测并处理容量失败。

### B3. 发行只查结构，没有权威准入

`BufferManager.cpp:250–255` 仅判断 holders 指针、`handle.IsValid()` 后发行。
`ResourceHolderRights.h:499–522` 检查 share 状态、结构、Registry 关闭及 pending，
但不替 BufferManager 验证所属槽表、实际存活或退休簿 Closing。

修复方向：经同一管理权威确认域、存活和退休准入；将检查与发行放在可证明的
所有者线程/事务边界上，不能仅先 `IsAlive` 再假定并发不会变化。
未绑定必要权威时 fail-closed；不要把 Registry 的通用能力当资源有效性证明。

### B4. 几何创建回滚与析构责任未闭合

`src\SceneGraph\geo\VKGeometryData.cpp:239–332`：

- CreateIBO 份额发行失败后调用 ReleaseIBO，忽略返回值并清空句柄。
  设备不静默时可能已成功 Park，但簿未绑定、满表或 Park 失败时不能保证承接。
- 取得份额后 BorrowIBO 失败，没有在该失败点完成明确回滚。
- DestroyIBO 归还份额时不处理交接失败结果。
- ReleaseIBO 失败后保留成员，只能帮助仍存活对象重试；不能解决析构后的责任。
- 仍长期持有借用，不能声称已实现“借用只保护访问期间”。

修复方向：用管理侧可验证的创建撤销/退休事务；任何失败都明确唯一责任归属。
保留观察指针时必须仍有访问保障，不能先清借用却假设指针永久有效。
移除长期借用前先盘点 IBO 裸指针使用窗口，不做局部替换。

### B5. 几何 IBO 比较不满足排序与等价规则

`inc\hgl\graph\mesh\GeometryDataBuffer.h:78–125`：

- `<=>` 双方有句柄时只比较 Index / Generation，遗漏 Domain；
  `==` 使用完整句柄，两者结论可冲突。
- 只有双方都有句柄才按句柄比较，否则按指针。
  对相同指针 p，A=(h1,p)、B=(无句柄,p)、C=(h2,p)，h1 != h2，
  会出现 A==B、B==C、A!=C。

修复方向：统一比较键，先区分托管 / 非托管；
托管比较完整身份，非托管比较指针，两类不因地址相同而相等。
`==` 与全序必须一致。此项可以独立于退休状态机修复。

### B6. 普查、实际关闭和泵动的口径不一致

- `GraphicsContext.cpp:740–760` 的采样传入依赖图，却未采集 holders。
- 实际关 Buffer 域约800行仍调用 `buffer_slots_.TryClose(nullptr,...)`。
- `GraphicsContext::PumpBufferRetirement:89–102` 直接泵环，
  不经 BufferManager 中的 `ReapStalePendingReturns`。
- Reap 只能处理权威证明死亡的身份，不能用清除 pending 替代履行退休责任。

修复方向：统一生命周期普查、退休、关域及重试的权威口径；
记录真实 holder / pending handoff / 退休记录 / 借用 / 证据阻塞原因。
关闭无下一帧时主动 drain，无法收敛则明确阻塞并保责，不以清账冒充完成。

### B7. 现有凭据簿不是完整的共享退休请求簿

`inc\hgl\graph\core\CredentialRetireBook.h` 每类上限4096，Park 返回 bool；
现有 Release 多处忽略其结果。它保存等待某次真实提交后派发的句柄，不保存完整
最后用途证据或消费者归还事务。关闭末尾还存在统一 Clear。

这不是要求另建第二本拥有载荷的簿。接手时应先明确既有凭据簿、核心
`ResourceRetireBook`、holders pending、退休环各承担的责任及移交条件，
优先复用既有机制，不能简单叠加多个相互都以为“已接管”的容器。

特别注意：某次有效提交 token 不天然覆盖该资源的所有录制、队列及未知用途。
这部分证据契约属于 C03 接口边界，不能靠本专项的份额数归零绕过。

### B8. 生命周期记录表本身不是单线程数据（已修复）

**契约纠偏（重要）：** 修复前的头文件写「只在拥有者线程调用」，而生产上份额
发行方会在其他线程询问发行准入。两者矛盾，实现又按前一句话写（完全不加锁）。
定稿后的契约是**分层的**：变更仍归拥有者线程，只读询问可跨线程并由
`entries_lock` 串行化；跨线程不得直接遍历 `entries`。详见
`doc/buffer-c03-closure-contract.md` §7 与 §12.4。

`inc\hgl\graph\core\BufferLifecycleBook.h` 的 `entries` 曾被当成「只由拥有者
线程访问」的数组：`CanAcquireShare` / `IsRegistered` / `PendingCount` 等查询
在**任意消费线程**上调用，读 `GetCount()` 与取 `entries[i]` 之间没有同步边界；
而登记（`Reserve` + `Add`，会重新分配）、受理（改 `closing`）、泵动删除
（`Delete`，元素搬家并缩短长度）都发生在拥有者线程。

后果不是理论窗口：`TestShareIssuanceRaceWithRetirement`（C27）在调试器里直接
断在 MSVC 硬化检查 `vector subscript out of range`，调用栈
`BufferManager::AcquireBufferShare → BufferLifecycleBook::CanAcquireShare →
Find → ValueArray::operator[]`。

修复要点（只改记录表，不动归属与销毁责任）：

- 新增 `entries_lock`，`entries` 的**全部**访问（含统计 `stats`）都在锁内完成；
- 临界区只做表内拷贝/改动：**绝不在持锁时调用执行器**（它会销毁载荷并回调
  `Release` → 嵌套泵动），跨调用不保留下标，一律按句柄 `FindLocked` /
  `RemoveByHandle` 重定位；
- 锁序固定为 `entries_lock → closing_lock`、`entries_lock → graph.serial`；
  依赖图探针路径是 `graph.serial → closing_lock` 且不碰 `entries`，无反向嵌套；
- 回归用例 C29 `TestLifecycleBookQueriesUnderConcurrentChurn`：3 个查询线程
  对已失效句柄做整表扫描，主线程同时按批登记/受理/泵动删除 200 轮，要求全程
  不越界不死锁、每个载荷恰好销毁一次、收尾记录表为空。

## 5. 建议先建立的最小行为用例

测试名字是交接建议，不是已创建的 SQL ID；应由接手会话落到其 PLAN / SQL。
不要通过主动制造 UAF 来验证缺陷，用身份、析构计数、待办及阻塞状态安全观察。

| 建议测试任务 | 最小场景与验收 |
|---|---|
| buffer-compare-red | 跨域同槽同代、同址换代、托管/非托管混合三元组；验证全序、等价及传递性 |
| buffer-entry-gates-red | 同一真实管理入口创建的缓冲持消费者份额；分别走专用、通用释放与静默关闭派发，权益不得被绕过 |
| buffer-last-return-red | 两个真实消费者；只发一次释放请求，原调用者退出，最后消费者归还；不补调用被测内部重试入口，最终自动收敛或明确可追踪阻塞 |
| buffer-authority-red | 外域、已失效、旧代、Closing、必要权威缺失时发行失败且不改账 |
| buffer-rollback-red | 创建后份额/借用失败、Park容量或分配失败、析构时仍有其他份额；责任唯一保留，不遗失句柄、不提前销毁 |
| buffer-close-red | 无后续帧、仍有消费者、待交接失败后恢复、图中依赖未解除；关闭阶段与普查一致 |
| buffer-evidence-red | 已完成、Pending、Unknown、Failed 及多队列的相关用途；无证据时不销毁，证据到齐后恰好一次；范围与 C03 归属先明确 |
| buffer-repeat-red | 反复创建/归还/退休及域重建，账目不累计耗尽；旧句柄不能影响新资源 |

两份裸 Registry share 只能证明组件计数，不等于两个生产消费者。
“没有销毁”只证明保守分支；必须同时证明阻塞解除后能够最终销毁，且没有遗留责任。

## 6. 修复依赖建议

1. 先复核基线和当前代码，定义受理/拒绝/等待、份额归还、身份失效和物理销毁边界；
   列出所有通用、专用、关闭直达入口。
2. 比较红灯 → 比较修复，可独立推进。
3. 入口/归还/权威/失败红灯 → 统一管理侧准入、可靠责任承接与推进。
   修改公共核心机制时同步验证字体等直接依赖者，但不接管字体专项。
4. 统一权威就绪后，修复几何创建回滚和析构；按访问契约调整长期借用与裸指针。
5. 关闭/重复红灯 → 关闭普查、主动 drain、pending 清理和域重建。
6. 完成 Buffer 与 C03 的证据接口约定；若在本专项实施在途销毁门，
   先证据红灯再修复，不因较新 token、队列水位或设备静默之外的推断而放行。
7. 聚合验证并提交交接结果：实际覆盖、未覆盖、每项提交、准确返回状态及剩余阻塞。

测试与修复按独立 TASK 提交。不要将全部生产修改和最后补测合成一个“全绿”提交，
也不要为追求原用例全绿而把新用例改成源码字符串或测试侧手动补泵。

## 7. 原会话 PLAN / SQL 状态及完成口径纠偏

原会话计划位于：

`C:\Users\hyzbo\.copilot\session-state\d7e1ea9f-045f-41c9-86bc-1685ce38deab\plan.md`

SQL 是原会话隔离数据库，新会话不能假定共享同一份 SQL。本文只抄录相关现状，
没有改变原会话计划或任务状态；建议在新会话建立本专项任务，并在完成后回传证据。

| 原任务 | 当前状态 | 实际边界 |
|---|---|---|
| `c02-buffer-shares` | done | 仅有份额局部门和几何接线；未完成原描述的图、退休簿与 holders 最小权威，done 过强 |
| `c02-production-holder` | pending | 聚合项，同时等 Buffer 与字体，不应随交接自动完成 |
| `c03k-association-test` | done | BO-39 仅局部身份/源码检查，生产关联、同址重建、原生未知未闭合 |
| `c03k-flight-destruction-gate` | pending | 本体在途用途与物理销毁门，紧邻但不是自动划入本专项 |
| `c03-key-mapping` | pending | 身份关联、证据收据及在途门的父项 |

相关直接依赖：

- `c02-buffer-shares` ← `c00-pilot-review`、`c02-rights-retire`。
- `c02-production-holder` ← `c00-pilot-review`、`c02-rights-retire`、
  `c02-font-shares`、`c02-buffer-shares`。
- `c03k-flight-destruction-gate` ← `c03k-association-test`。
- `c03-key-mapping` ← `c00-pilot-review`、`c02-rights-retire`、
  `c01-submit-evidence-lifetime`、`c03-identity-inventory`、
  `c03k-association-test`、`c03k-flight-destruction-gate`、`c03k-evidence-receipts`。

不要仅按这些历史状态解锁下游。C02 公共交接、图寿命和无事件重试本身也有历史
证据边界，原计划有多段纠偏与历史记录；应以具体不变量和新行为证据验收，
不是要求接手会话顺便重做所有 C02。

## 8. 已有测试证据与局限

`3e4d8265d` 当时报告：

- `TestBufferHandleLifecycle`、`TestGeometryRetirement`、
  `TestPrimitiveHandleLifecycle` 通过。
- `TestBufferRetireGPU` 仅构建，没有运行新增份额生产路径。

这些是历史报告，不是本文在当前环境重新运行的结果。

`src\ecs\tests\TestBufferHandleLifecycle.cpp:3765–3855` 的 BO-38：

- 组件面仅测试 Registry 两份 share 和共享谓词。
- 接线面大量 `strstr` / 出现次数断言，只证明文本存在。
- 未走 BufferManager 两真实消费者、通用入口、关闭直达、无帧最后归还。
- 检查 `destroyed==0`，没有验证最终经退休环恰好销毁一次。

BO-39（约3857行）只检查类型不可隐式转换、构造身份的域/槽位/代际和访问器文本，
不证明托管到本体生产关联，更不证明 GPU 用途阻止物理销毁。

## 9. 入口文件与建议验证命令

| 文件 | 重点 |
|---|---|
| `inc\hgl\graph\module\BufferManager.h` | slots / ring / holders / credential book 非拥有指针及接线策略 |
| `src\SceneGraph\module\BufferManager.cpp` | 六入口、通用 Release、发行、泵动 |
| `inc\hgl\graph\core\GraphicsContext.h` | 管理侧值成员寿命及析构顺序 |
| `src\SceneGraph\render\GraphicsContext.cpp` | 初始化、凭据派发、采样、关域、静默兑现和关机清账 |
| `src\SceneGraph\geo\VKGeometryData.cpp` | BM 几何 IBO 创建回滚、长期借用、份额与析构 |
| `inc\hgl\graph\mesh\GeometryDataBuffer.h` | 比较规则 |
| `src\SceneGraph\mesh\Primitive.cpp` | IBO 指针/身份构造及 Update |
| `inc\hgl\vk\VertexBufferAllocator.h` | 共享准入谓词与 allocator 接口 |
| `inc\hgl\vk\buffer\BufferOwner.h` | 托管身份、本体身份、BufferKind |
| `inc\hgl\core\ResourceHolderRights.h` | last-return、失败保份额、pending、清理、移动语义 |
| `inc\hgl\core\ResourceRetirementDrain.h` | 既有可靠交接与 drain，可复用性须核实 |
| `inc\hgl\core\ResourceRetireBook.h` | 身份级退休受理与依赖准入 |
| `inc\hgl\core\GenerationalSlotMap.h` | 借用、失效、TryClose 与载荷移交 |
| `inc\hgl\graph\core\CredentialRetireBook.h` | 幂等 Park、容量、返回值、Clear |
| `inc\hgl\vk\ResourceRetirementRing.h` | 证据、预留、借用等待及最终销毁 |

现有构建目录为 `build`，Debug x64，运行目录为仓库根。先读取当前 CTest 注册项，
再运行最小相关集合：

```powershell
cmake --build build --config Debug --target TestBufferHandleLifecycle TestGeometryRetirement TestPrimitiveHandleLifecycle -- -m
ctest --test-dir build -C Debug -N -R "TestBufferHandleLifecycle|TestGeometryRetirement|TestPrimitiveHandleLifecycle"
ctest --test-dir build -C Debug --output-on-failure --timeout 180 -R "^(TestBufferHandleLifecycle|TestGeometryRetirement|TestPrimitiveHandleLifecycle)$"
```

GPU 部分应先构建、检查当前用例是否具备有限帧数/自退出，再设置真实进程超时：

```powershell
cmake --build build --config Debug --target TestBufferRetireGPU -- -m
ctest --test-dir build -C Debug --output-on-failure --timeout 300 -R "^TestBufferRetireGPU$"
```

以上是接手执行建议，不是本文已经运行的命令。shell 等待时长不是进程超时；
不得无界启动示例或探针。区分通过、失败、SKIP 和仅构建。

编码前读取 `.ai\skills\SKILL_INDEX.md` 及 HGL 类型参考。
本范围禁止新增 STL、手写哈希、业务手动销毁托管资源或 printf 日志；
使用 HGL 容器、智能所有权和日志，不借本专项清理无关历史代码。

## 10. 回传原会话的最低信息

- 修复后的准确 HEAD / 每 TASK 提交及实际修改边界。
- 上述 B1–B7 各自如何闭合，哪些仍是待办，尤其 C03 证据门的归属。
- 红灯与绿灯的真实命令、结果、退出和超时/跳过情况。
- 两真实消费者、创建失败回滚、无帧最后归还、关闭、重复重建的证据。
- 统一比较规则，以及访问借用与裸指针契约是否已迁移。
- 哪些原任务可重新验收；不能仅回传“全部测试通过”。

原会话在收到这些证据前不应把 Buffer 最小生产权威或依赖它的聚合项视为完成。
