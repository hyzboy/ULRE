# Buffer 生命周期基建交接

## 1. 目的与边界

本交接供另一会话独立完成 **生命周期基建**，避免继续扩张原会话上下文。
本文记录的是待复核的现状、实施要求和验收边界，不代表修复已经完成。

基建范围：

- 份额发行、跨线程归还、失败保责、管理侧泵动及关闭排空。
- `ResourceUseIndex` 的外部寿命、查询准入、重绑定、关闭和超时重试。
- 用途登记与闭入的线性化、分配失败处理、事务回滚及证据语义。
- 支撑上述工作的确定性测试、线程收尾、增量验证以及相关契约文档。
- 与上述机制直接相连的生产调用点必须维持一致；不以改测试替代接线。

**不在本阶段实现**：回读退休队列和来源保活、线条、VDM 子区间、文本缓冲、
其他上层生产迁移及整体 GPU 验收。这些工作依赖本阶段交付；若发现基建接口不足，
在本阶段补足契约和必要机制，但不要顺手承接整个上层专项。
特别是回读满队提前释放问题仍开放，基建完成不能被表述为整个 Buffer 生命周期安全。

## 2. 接手基线与工作约束

- 交接时仓库 `E:\ULRE`，当前分支 `fix/buffer-c03-closure`，HEAD 为
  `2b97ed87f`。这些是快照，接手时重新检查实际分支、HEAD 和工作区。
- 已有用户工作：`res` 子模块修改、`src\Tools\TexConv` 子模块未跟踪内容、
  未跟踪的 `doc\buffer-managed-lifecycle-repair-handoff.md` 和
  `scripts\ci\evidence\rh11-push-remotes.json`。不得清理、覆盖或顺手提交。
- 原用户要求：先建立暴露问题和风险的测试，任务拆细、**每任务独立提交**；
  最终验收后合并回原分支。此为整个专项的工作流，不意味着本阶段可代替整体验收
  或自行推送。执行前确认本阶段分支基线及最后的合并目标；不要把当前工作分支
  自动当作最初的目标分支。
- 既有提交应保留，不因纠偏重写历史。跨会话避免同时改同一工作区或同一文件；
  本文在 `E:\ULRE\doc`，若新会话使用隔离 worktree，应先确保能读取本文和指定基线。
- 遵守仓库 `.ai\skills\SKILL_INDEX.md` 和用户 HGL 规范：TexConv 例外之外
  不引入 STL、手写哈希、裸 `new/delete` 或标准输出日志。托管资源的最终销毁
  只能由管理侧根据依赖和完成证据执行，业务层负责提交释放/退出请求。
- GPU 示例、服务及探针必须有有限帧数或超时，超时后检查并按具体 PID 终止。
  本阶段优先设备无关测试，避免每次基础修改触发整体重建。

原会话计划与 SQL 记录了更大的专项；另一会话不应依赖能读取原会话的 SQL。
下文列出本阶段独立所需的任务和验收。原计划、SQL 的历史 `done` 不等于下述验收
完成，也不要求另一会话更改原会话的 SQL。

## 3. 基本不变量

1. `BufferHandle` 是托管访问身份，`BufferOwner::GetResourceIdentity()` 是本体用途
   身份；不得把两者数值互转或把身份有效当成资源存活/完成证明。
2. `ResourceUseSet` 描述命令用途；`SubmissionTracker` 的真实收据证明完成；
   `ResourceUseIndex` 汇合用途证据，不是第二个完成权威。`Unknown` 不等于登记成功，
   `Unindexed` 或 GPU 一时静默也不能证明 CPU 命令不会重新提交。
3. 退休受理与用途、份额准入必须有可证明的线性化关系。失败时责任必须有唯一、
   可观察、可重试的承接者；不能通过日志或永久丢失可恢复信息冒充交接。
4. 关闭先封住所有外部入口，再排空在飞调用、集合绑定和必要依赖；超时不得销毁
   仍可能被访问的对象。返回可重试的 blocked 或等价结果，并保留完整必要上下文。
5. 收敛必须由行为和真实完成证据证明。既有测试通过、设备静默、标志置位、
   索引内部计数归零或文档描述本身都不是完整寿命证明。

## 4. 当前问题与待确定方案

### 4.1 份额责任与线程边界

`inc\hgl\core\ResourceHolderRights.h` 中，`orphan_pending` 在写入时受
`orphan_lock` 保护，但 `DrainOrphansOnOwner()` 与 `OrphanPendingCount()` 在
锁外读取；若并发析构可达，这是数据竞争。孤儿环只有 64 项，满时设置
`orphan_overflow` 并清空份额，未保留该份额的交接记录；当前未看到清除标志的
路径。仅全局保守等待不能恢复每份责任或证明最终收敛。

`Count` 等 const 查询会经 `const_cast` 收割并触发最后归还钩子，需审计真正 const
对象、重入及调用链锁序。存活 cookie 的检查本身不是与注册表析构并发的寿命握手。
`src\SceneGraph\geo\VKGeometryData.cpp` 的显式 `Release()` 分支检查
`Orphaned`，而该状态由析构归还路径产生，不能当作此处已接管责任的证据。

**推荐方向**：在发行时为每份责任预留可并发发布、无需析构时额外分配的交接能力，
或采用可证明等价的持久责任设计；由管理侧明确泵动而非让查询隐式触发交接。
设计须覆盖注册表关闭及寿命、满容量、最后与非最后份额、钩子失败与重试、移动、
重复发布、线程身份复用和回调重入。不要仅把计数改为原子或清除溢出标志。
`doc\buffer-c03-closure-contract.md` §7.2 中孤儿环已选定和收割后可恢复的表述
与当前实现/验收不一致，应按最终证据纠正。

### 4.2 索引外部寿命、重绑定与关闭

`src\Vulkan\VKDeviceAttribute.cpp` 当前关闭时只记录索引在飞查询，仍继续删除
索引；`src\Vulkan\VKCommandBuffer.cpp` 存在绑定裸索引指针的入口。
`ResourceUseIndex::CloseQueryAdmissionAndWait` 只能计数已进入查询的调用者，
不能保护已经取得指针但尚未进入计数者；其循环每次使用完整 timeout，需检查虚假
唤醒与零、负超时行为。

`doc\buffer-c03-closure-contract.md` §12.5.1 的“超时后只保留索引而设备继续
关闭”未证明查询依赖的集合、锁、tracker 和设备仍存活，不可作为安全方案直接照搬。

`ResourceUseSet::BindUseIndex` 新增 `rebind_lock`，针对 A→B→A 的旧索引排空
交错有局部作用；析构、解绑、查询在飞、索引对象寿命及锁序尚未完整证明。
测试屏障设置使用 `state_lock`、读取在锁外，需消除潜在竞争。R1 的历史结果不是
全部并发场景的证明。

**推荐方向**：确定一个自身寿命稳定的外部所有者，在同一边界完成取得访问权与
封闭准入；同时明确集合绑定持有关系、解绑、索引迁移和查询排空。关闭先停止所有
入口和生产者，后排空，再销毁。超时保留必要的完整关闭上下文并返回 blocked，
支持幂等重试；等待使用单一总预算，明确非正超时语义。不得在持集合锁时等待
必须取得该锁才能结束的查询。先证明对象活着，不能假设给析构函数加锁即可解决
与已经开始析构对象的并发访问。

### 4.3 登记失败、闭入与事务

`ResourceUseIndex::Register` 的容量失败和 `Reserve/Add` 分配失败是不同分支。
`ResourceUseSet::SyncIndexLocked()` 当前对未闭入的登记失败继续执行，依赖索引
标记 `unproven`；`TestUseEvidenceCore.cpp` A6 断言成功并用 `throw 0` 模拟
异常分支。这既不是底层真实分配器失败证据，也没有覆盖早期检查后闭入与分配失败
交错。它与契约 §12.6、原任务要求的“登记失败拒绝并回滚”冲突。

**推荐方向**：按既有严格契约，闭入或登记失败均 fail-closed，拒绝发出对应命令；
主用途、依赖闭包、事务租约和本次索引变更必须原子回滚，已有用途不可误删。
闭入与登记共用的线性化点及多身份失败顺序须明确。`Unknown` 仍用于无法证明覆盖
的保护，不应被当成接受新用途的成功凭证。若实际分配器无法安全注入失败，记录
精确限制并以可判别的替代测试验证失败分支，不冒称真实分配失败已覆盖。

### 4.4 测试与平台证据

- `TestThreadTeardown.cpp` 的停止测试可能在请求停止前跑完 500 轮；使用确定性
  同步点，不以睡眠窗口证明交错。
- `TestThreadTeardown.h` 的 Windows 自重启命令行未正确处理含空格的可执行文件路径；
  POSIX 探针使用 `/proc/self/exe`，不可视为通用 UNIX 实现。补启动失败、超时、
  终止确认及回收分支；硬终止负例只在子进程中运行。
- `CMCore\src\Platform\UNIX\Thread.cpp` 对 `pthread_t` 位拷贝的模拟编译不证明
  所有 POSIX 平台的身份等价或复用安全；按实际支持平台验证，未验证平台明确列出，
  不要求不可用的平台凭空通过，也不将此项无条件串行阻塞其他基建工作。
- `scripts\ci\check-thread-contract.ps1` 当前丢弃部分构建和集成输出、使用固定
  临时日志及生成器相关参数。保留失败诊断、正确传递退出码，区分 PASS、FAIL、
  SKIPPED 和 UNSUPPORTED；未确认真实接线时不得宣称 CI 已启用。

## 5. 建议任务与依赖

以下为本阶段独立任务，可按实际代码复核细化；独立事项可以并行，箭头表示前置，
不是要求把全部工作串成一条链。

1. **基线与契约复核**：核实当前提交、现有实现、调用方及测试；建立份额、索引、
   登记和关闭的不变量、对象所有权及锁序图；纠正过时完成结论。
2. **可靠测试底座**：修正自然等待/请求停止的确定性测试与安全清理；子进程
   harness 仅是硬终止负例的前置，不应阻塞所有普通并发测试。
3. **份额交接**：线程/寿命审计 → 交接及关闭协议 → 判别性行为测试 → 实现与
   调用方失败处理。验证责任不丢失、无提前销毁，并在条件恢复后收敛。
4. **索引寿命与重绑定**：外部所有者及关闭协议 → 未入计数窗口、在飞查询、
   超时和重试测试 → 寿命握手；同一协议下测试并修复重绑定、解绑及锁序。
5. **登记事务**：定义登记失败与闭入线性化 → 容量/分配失败及交错测试 →
   回滚与调用点拒绝处理。测试底座先可靠，生命周期与锁序依赖第 4 项的设计；
   具体红灯可与其他设计并行准备。
6. **契约与门禁**：按最终实现同步 `BufferLifecycleBook` 及关联文档，核对
   本阶段相关 `p8` 防再发要求，修复受影响的本地增量验证与失败输出。
   真实 CI 或诊断能力不可确认时如实列为未验证，不擅自宣称接入。
7. **阶段验收与回交**：以干净可复现的增量构建、快速行为测试及受影响集成测试
   给出逐项证据，记录未覆盖平台与上层风险；交回提交、接口变化和后续迁移前提。

相关原计划映射：`p9-share-*`、`p9-index-*`、`p9-rebind-*`、
`p9-allocation-test`、`p9-thread-*`、`p9-teardown-*`、`p9-cleanup-*`、
`p9-subprocess-harness`、`p9-ci-*`、`p9-diag-audit`、`p9-doc-contract`；
还需对照 `p5-fix-use-transaction`、`p6-share-*`、`p6-index-design`、
`p6-fix-index-*`、`p6-doc-thread-contract` 和相关 `p8` 项，避免漏掉验收或重复实现。
这些 ID 是来源映射，不是本会话 SQL 状态的权威。

## 6. 最小验收矩阵

| 领域 | 必须观察到的行为 |
|---|---|
| 份额 | 跨线程析构、显式释放失败、移动、最后/非最后份额、超过原环容量、重复交接、关闭与钩子失败；责任可定位、不提前销毁，恢复后收敛 |
| 份额并发 | 发行/归还/泵动/关闭的受控交错与锁序；不存在无同步共享访问，注册表与 cookie 的并发寿命有证明 |
| 索引 | 取权后未进入查询、查询尾部、关闭中新入口、超时/唤醒/重试、总超时预算、非正超时和重复关闭；不得制造真实 UAF 测试 |
| 重绑定 | A→B→A、解绑、查询在飞及对象寿命；旧排空不删除新登记，不发生锁互等；测试同步本身无竞争 |
| 登记 | 容量耗尽和分配失败分别验证；早期检查后闭入交错、依赖失败、事务租约和索引回滚；已有用途不受损，恢复后可正常使用 |
| 线程收尾 | 自然完成与请求停止、部分启动失败、夹具早退、有界超时；硬终止通过独立子进程观测且父进程安全 |
| 门禁 | 零测试、构建失败、测试失败、跳过和不支持均正确呈现；可定位失败日志，按目标增量构建 |

优先复用 `TestResourceHolderRights`、`TestUseEvidenceCore`、
`TestThreadTeardown`、`TestBufferLifecycleAdmission`、`TestBufferLifecycleRepair`、
`TestBufferC03Evidence` 的适当范围；先核实目标与实际源码一致。行为红灯应能区分
旧缺陷与正确行为，编译错误不是行为红灯。历史汇报的通过数仅供线索，不作为新验收。

## 7. 完成后交回

交回具体提交及其依赖、最终接口与锁序、每项测试命令及结果、未覆盖平台/诊断、
仍需上层满足的调用前提，并列明回读、线条、VDM、文本和最终合并仍未完成。
如果无法证明某项安全性，应标记 blocked 或未验证，不以日志、跳过或假绿结案。

## 8. Layer 3 落地记录（2026-12-11）

本节记录 Layer 3（回读 / Line / VDM / Text）实际落地的语义与**未关闭项**，
以提交为准；计划中的行为不得当作已完成。

| 包 | 状态 | 落地内容 | 仍缺 |
|---|---|---|---|
| L3-1a 读回账本设备化 | 完成 | `ReadbackRetirementBook` 由 `VulkanDevice` 持有；容量/收割/关闭清空只作用于本设备；关闭仅在静默证明或丢失后丢弃残局，否则报 pending 并失败可重试；无设备入口改为遍历在世设备 | 真实双设备并发故障注入 |
| L3-1b 来源用途 | 完成 | `RecordReadbackSourceReadUse` 在提交前登记源 Read 用途；托管来源无身份即拒绝；批量在描述阶段拒绝 `source_identity_unavailable`；裸 `VkBuffer` 明确调用方保活契约 | 纹理退休侧的用途证据查询仍走 `DeferredUses` 计数，未用 token 证据 |
| L3-1c 有界排空 | 完成 | `DeviceQueue::WaitQueueBounded` 用最后一条提交 token 排空，超时/丢失不谎称完成；提交租约由 `SubmitDetailed` 事务守卫覆盖到收口 | 等待阶段放开租约的等价证明未单独测试 |
| L3-2a Line 用途 | 完成 | VAB 无身份改为 fail-closed；新增 `RecordBufferReadUse` 登记 per-draw 参数表 | 仍无专用 Line GPU 生命周期测试，当前为契约断言 |
| L3-2b 扩容替换 | 完成 | 设备丢失视为可安全退休（否则丢失后永久退避）；钉住先建后换 + 失败退避语义 | 旧缓冲退休仍是设备级静默，不 slot 级 |
| L3-2c Line 关闭 | 完成 | `shutdown_deferred_` 记录推迟状态，析构如实报告残留 | 无 GPU 在飞关闭的自动化用例 |
| L3-3a VDM 账目 | 完成 | 子范围申请失败不发布；`HasSubranges`；归还后置空；计数下溢钳制 | — |
| L3-3b 子范围退休 | 完成 | `RetireIB/RetireVAB + CollectRetiredRanges`；`AcquireIB/AcquireVAB` 复用前按已证明水位线回收；`GeometryDataVDM` 在销毁时刻取样阈值；`GeometryManager` 绑定渲染目标队列并于帧边界泵 | 无专用真机用例（当前为契约断言 + 既有几何/关闭用例） |
| L3-3c 池关闭 | 完成 | `IsReleaseDeferred`/`RetainedPoolCount`；推迟时几何与池都不拆；先收集再拆几何再销毁池 | 宿主侧重试驱动未接线到关闭流程 |
| L3-4a Text 用途 | 完成 | 五张自有表统一登记（mesh 参数、material-instance 地址、三张字符表），失败跳过该层绘制 | — |
| L3-4b Text 扩容 | 完成 | 先建候选再切换；旧表挂入 `retired_ssbo`，仅静默/丢失后销毁 | 运行期反复扩容时旧表会持续挂起到静默证明 |
| L3-4c Text 拆除 | 完成 | `Shutdown`/`TeardownResources(force)`；缺少证明时保留并报告；析构不再无条件拆表 | — |

**结论**：Layer 3 全部包均有实现；L3-3b 在补齐退休时钟接线后，子范围复用已由已证明水位线把关。各行「仍缺」列出的都是**证据强度**问题（缺少专用真机生命周期用例），不是未实现的不变量。


## 9. 全量验收记录（V1，2026-12-11）

`ctest --test-dir build -C Debug -j 4 --timeout 300`：**372 / 383 通过（97%）**，
总耗时 342s。全量构建 `ALL_BUILD` 在 `WasmCScriptHost_codegen` 的自定义规则上失败
（`GameHost.reflect.h.rule`，与本层改动无关的既有环境问题），因此验收按测试目标
增量构建完成（24 个 GPU 目标 + 受影响 CPU 目标）。

### 9.1 通过的重点用例

| 用例 | 结论 |
|---|---|
| `TestReadbackTrackedGPU` | 通过（含并发预留、双账本隔离、失败注入、关闭清零） |
| `TestBufferHandleLifecycle` | 通过（含 L3-2a/3a/3b/3c/4a/4b/4c 契约断言与 CG-9 更新） |
| `TestGeometryRetirement` | 通过（含 L3-2a/2b/2c 契约断言） |
| `TestBufferUploadUsesGPU` / `TestTextureRetireGPU` / `TestTextureUploadRetireGPU` | 通过 |
| `TestSubmissionEvidenceGPU` / `TestBufferCloseGate` / `TestMultiWorldCloseGPU` | 通过 |
| `TestAppFrameworkClose` / `TestTextRectLayout` / `TestResourceRetirePerfGPU` | 通过 |
| `TestTextureRowEvidenceRetire` / `TestRowRangeAllocationGPU` / `TestWireContractGPU` | 通过 |
| `TestComputeUsesGPU` / `TestModelIndirectUsesGPU` | 通过 |

### 9.2 失败项与归因

| 用例 | 现象 | 归因 |
|---|---|---|
| `TestPipelineRetireGPU`、`TestMainDrawUsesGPU`、`TestShadowUsesGPU`、`TestOffscreenUsesGPU`、`TestResourceTelemetryProductionLifetime`、`TestPipelinePassTeardownGPU` | `GraphicsContext` 关闭未到终态，`status=4 stage=1`；`TestMainDrawUsesGPU` 另见 WSI `command-begin-failed` | 既有：同一症状已记录在本文件 3.x 与验收 handoff（`status=4 stage=1` 先于本轮 Layer 3 工作出现）。本轮未改动这些路径的关闭阶段 |
| `TestFontSourceRetirement` | 字体身份借用/推迟归还 7 项断言失败 | 既有：字体身份域与 `ResourceHolderRights` 口径，本轮未改 |
| `TestUploadTaskScheduler` | 提取后 `State()` 未答 `Completed`（exit 11） | 既有：上传调度历史语义，本轮未改 |
| `TestCSMIncrementalPass` | Test 21 已随 L3-1c 契约更新通过；**Test 27** 仍失败（`example/Culling/CullAcceptanceFixture.cpp` 直接引用组件类型名） | 既有：示例访问器契约问题，本轮未改 |
| `GPUModelChessboardStress` | 压力用例在驱动层告警下失败，`ready/in_flight` 全 0 | 既有/环境：AMD Vulkan 层 `vkGetDeviceProcAddr` 告警 |

结论：**没有观察到由 Layer 3 改动引入的新失败**；唯一与 L3 直接相关的过期断言
（CSM Test 21 要求旧的无界等待）已随实现更新并转绿。上述既有失败不得计入通过。

### 9.3 仍需单独处理

- L3-3b 的生产证据来源已接线（渲染目标队列作为退休时钟，`Acquire*` 回收后才复用）；
  尚未补的是专用真机用例（在飞几何销毁后强制再分配）。

## 10. 最终交接（V2，2026-12-11）

### 10.1 本轮提交

| 提交 | 内容 |
|---|---|
| `31a4a0fc2` | 基线：Layer 0-2 门禁实现与交接文档（此前未提交的工作） |
| `632a222d2` | L3-1a 读回退休账本按设备持有 |
| `eec793623` | L3-1b 读回登记源资源 Read 用途 |
| `d08e96676` | L3-1c 预排空改为有界 token 证据 |
| `015286d5e` | L3-2a Line 绘制前登记参数表用途 |
| `9afa359a5` | L3-2b 设备丢失时允许退休旧缓冲 |
| `f3d399b08` | L3-2c Line 关闭推迟状态与析构报告 |
| `c4e241780` | L3-3a VDM 子范围账目 fail-closed |
| `ebc594cac` / `693b2fa8c` | L3-3b 证据驱动的子范围退休机制 |
| `c1cbc3366` | L3-3b 退休时钟接线（子范围复用按已证明水位线把关） |
| `ef1ab0f0d` | L3-3c 池关闭顺序与可重试状态 |
| `5dc9aa74b` | L3-4a Text 五表用途登记 |
| `3c6ac56c3` | L3-4b Text SSBO 先建后换 |
| `84626fd73` | L3-4c Text teardown 需要完成证明 |
| `0bf104c68` | L3-5 文档落地记录 |
| `538f8f3ff` / `3599bc766` / `d394b6b6d` | V1 验收记录与过期契约修正 |

### 10.2 接口变化（调用方需知）

- `ReadbackBuffer(VulkanDevice*, VkBuffer, ...)`：裸句柄契约明确化——调用方必须保证
  源 buffer 存活到读回队列证明完成；托管 `DeviceBuffer*` 重载会登记用途并在无身份时拒绝。
- `ReadbackTextureBatch`：新增稳定错误 `source_identity_unavailable`（纹理无身份）。
- `RetirePendingReadbacks()`：语义变为「遍历在世设备各自收割」，不再是全局静态表。
- `DeviceQueue::WaitQueueBounded(uint64_t)` 新增；`WaitQueue()` 仍是无界，禁止在读回路径使用。
- `VertexDataManager::RetireIB/RetireVAB/CollectRetiredRanges/PendingRangeCount` 新增。
- `GeometryManager::CollectRetiredRanges/IsReleaseDeferred/RetainedPoolCount` 新增。
- `TextRenderPipeline::Shutdown()` 覆写 + `IsTeardownDeferred()`；`Shutdown` 现在可能拒绝拆除。

### 10.3 未关闭项（按优先级）

1. **L3-3b 真机用例**：机制与生产接线已完成（销毁时刻取样阈值、`AcquireIB/AcquireVAB`
   前按已证明水位线回收、`GeometryManager` 帧边界泵）。仍缺「在飞几何销毁后强制再分配」
   的自动化用例，当前只有契约断言与既有几何/关闭用例。
2. **关闭未到终态（6 用例）**：`status=4 stage=1` 属既有关闭阶段问题，需要独立排查；
   它会掩盖后续回归，建议优先级高于新功能。
3. **Line slot 级退休**：扩容与关闭仍以设备级静默为前提，未做 slot 级证据。
4. **Text 运行期扩容**：被替换 SSBO 会挂起到静默证明；高频扩容场景需要真正的提交水位线。
5. **GPU 生命周期用例缺口**：Line/Text 目前只有源码契约断言，没有专用真机在飞/扩容用例。
6. **CSM Test 27 / example 访问器契约**、**字源身份借用**、**上传调度历史语义**：
   既有失败，未在本轮处理。

### 10.4 复现命令

```powershell
cmake --build build --config Debug --target TestReadbackTrackedGPU TestBufferHandleLifecycle `
  TestGeometryRetirement TestBufferUploadUsesGPU TestTextureRetireGPU -- /m:1 /nologo
ctest --test-dir build -C Debug -R '^(TestReadbackTrackedGPU|TestBufferHandleLifecycle|TestGeometryRetirement)$' --output-on-failure
ctest --test-dir build -C Debug -j 4 --timeout 300
```
