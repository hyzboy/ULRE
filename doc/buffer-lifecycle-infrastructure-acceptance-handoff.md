# Buffer 生命周期基建：验收收口交接

## 1. 目标与当前结论

本交接供另一会话完成**生命周期基建收口**，使原 Buffer 生命周期计划能够在
可信基建上继续。它补充而不覆盖：

- `doc\buffer-lifecycle-infrastructure-handoff.md`：原基建范围和不变量。
- `doc\buffer-lifecycle-infrastructure-closure-handoff.md`：此前五项缺口的方案。
- `doc\buffer-lifecycle-infrastructure-verification.md`：实现侧的历史验收记录。

**当前不能宣称基建已验收或整体计划已完成。** 最近一轮关闭相关定向测试通过，
但五项直接受共享关闭机制影响的 GPU 测试仍失败，其中一项崩溃；另有字体测试失败
尚未完成可比基线对照。新增修复仍在未提交工作区，不能仅凭当前 HEAD 复现。

## 2. 接手基线与工作约束

- 本次快照：`fix/buffer-lifecycle-infra`，HEAD `c3eaafe43`。确认工作区后再
  操作；另一会话可能已经继续修改，不要把此快照当作实时状态。
- 基建涉及大量未提交的核心、Vulkan、上下文、测试及文档改动。另有 `res`
  子模块修改、未跟踪的 `src\Tools\TexConv`、交接文档及
  `scripts\ci\evidence\rh11-push-remotes.json`。保留用户及其他会话的工作，
  不要清理、覆盖或顺手提交，也不要并发修改同一文件。
- 用户要求暴露问题与风险的行为测试、任务拆细并逐任务提交。核对变更归属后，
  只提交当前任务直接相关内容；不重写既有历史、不自动推送。
- 整个专项最初的合并目标是 `fix/buffer-c03-closure`，不是验收文档首行的
  `main`。基建收口不等于上层专项验收，最终整合前须重新核对分支及用户工作区。
- 业务层提交释放或退出请求；管理侧依据依赖和完成证据执行最终销毁。台账、
  状态标记、日志和单次设备空闲均不能替代退休完成证明。
- 遵守 `.ai\skills\SKILL_INDEX.md` 及 HGL 规范。GPU 测试、示例和探针必须
  设置有限帧数、超时或自退出；超时后检查状态并按具体 PID 终止。区分通过、
  失败、跳过和不支持，不能把跳过记作 GPU 通过。

## 3. 已有证据：通过不等于全部收口

2026-12-11 在当前未提交源码上，使用 Windows Debug 现有构建目录增量重建
`TestBufferC03Evidence`、`TestBufferCloseGate`、`TestAppFrameworkClose`、
`TestMultiWorldCloseGPU`、`TestSubmissionEvidenceGPU`；随后 CTest **5/5 通过**。
本次没有做全量构建，也没有对每个 GPU 子用例另行记录跳过数量。

当前源码已包含下列针对上次复核的修复及测试，应保留并在收口后重验，而不是
将它们当作尚未实现或据此断言全部并发场景已证明：

| 问题 | 当前代码和局部证据 |
|---|---|
| 设备丢失绕过提交者排空 | `FinalizeDeviceLost` 先封提交准入并等待 CPU 提交窗口；`TestBufferC03Evidence` 的 `TestDeviceLostDrainsSubmitWindow` 用合成设备与线程屏障检查阻塞和重试。 |
| 宿主静默时发生设备丢失 | `AppFramework::Close` 的静默失败分支可转入设备终态仲裁；`TestAppFrameworkClose` 有注入丢失及保留管理访问的场景。 |
| 贡献者退休时提前销毁模块 | `GraphicsContext` 区分退休与封门后销毁；设备保留需要后续销毁的贡献者。已有设备丢失和管理访问保留用例；正常关闭、失败重试及多贡献者顺序仍应按实际代码核对。 |
| 独立关闭先冻结共享设备 | `GraphicsContext::Close` 在设备仍开放提交且无静默证明时，于设备级预检前返回 `Blocked`；多世界测试覆盖阻塞后取得共享索引及宿主收敛。应核对真实录制和提交，而不仅是取得索引。 |
| 提交事务窗口与瞬时静默 | `DeviceQueue` 外层 `UseSet` 事务已有提交租约；`TestSubmissionEvidenceGPU` 覆盖底层提交返回与事务交接之间的屏障。`CloseQuiesce` 要求准入已关、CPU 提交窗口已排空。上层 `FrameSubmission` 边界仍需第 5 节核实。 |

前两次复核中的管理访问封门重试、责任预留避让和 owner 冲突事务也已有对应
`G8–G11`、`H29–H30` 等用例；最终验收需重新构建、运行受影响测试，覆盖这些
修复与最新关闭协议组合后的行为。

## 4. 必须收口：GPU 关闭回归及崩溃

本次重建以下全部六个测试后，按 90 秒单项超时运行，结果：

| 测试 | 本次结果及可观察证据 |
|---|---|
| `TestTextureRetireGPU` | 失败并 SegFault；在此之前测试报告 `GraphicsContext` 关闭未到终态，`status=4 stage=1`。崩溃具体调用栈尚未确定。 |
| `TestResourceRetirePerfGPU` | 失败；独立上下文关闭未到终态，随后设备关闭报告 `recorded=1`，有残留及验证层错误。 |
| `TestTextureUploadRetireGPU` | 失败；上下文关闭未到终态，随后设备关闭 `recorded=1`；73 项通过、4 项失败，包括关闭和验证层断言。 |
| `TestReadbackTrackedGPU` | 失败；上下文关闭未到终态，随后设备关闭 `recorded=1`；172 项通过、5 项失败，包括关闭、退休挂账和验证层断言。 |
| `TestWireContractGPU` | 失败；本次 CTest 捕获输出不足以确定具体失败原因，须取得完整测试日志后单独归因。 |
| `TestFontSourceRetirement` | 失败；63 项检查中 7 项失败，详见第 7 节。 |

原始本机日志：
`C:\Users\hyzbo\.copilot\session-state\e96e8ebb-9a8e-4720-8448-6067dc41052f\files\baseline-regression-20261211.log`。
它只在该机器的原会话中可用；不能访问时按第 8 节复现并保存新日志。

### 4.1 已知交错与待证明关系

`src\ecs\tests\TestTextureRetireGPU.cpp:278` 等测试先直接调用
`GraphicsContext::Close()`；失败后使用 `Discard()` 丢弃上下文所有权。
当前 `src\SceneGraph\render\GraphicsContext.cpp:1027` 在设备仍开放提交且
尚无静默证明时，会在设备级预检前拒绝独立关闭。多个失败测试随后报告设备
`DrainSubmitted` 受到 `recorded=1` 阻塞，且仍有 `GraphicsContext` 贡献者。

这些事实表明**测试夹具关闭顺序需要检查**，但不能仅凭同时出现就断言：

- 所有 `recorded=1` 都来自该上下文或只是测试问题；
- SegFault 必然由 `Discard()` 引起；
- 修改测试顺序即可证明生产关闭不会死锁或泄漏。

应在不制造真实 UAF 的前提下追踪每个未收敛命令单元的创建者、所属上下文、
录制/提交/丢弃状态、负责结束它的生产者以及设备关闭依赖。结合完整日志和
必要的有界调试，找出崩溃实际位置与因果关系。核对 `Blocked` 后谁仍持有
上下文、设备和依赖，以及失败退出是否错误地拆除了存活的设备或对象。

### 4.2 修复与验收要求

1. 先为已确认的缺陷建立能区分修复前后的行为测试，明确红灯或无法构造原因。
2. 如果是夹具违反新契约，改为由正确的设备所有者协调关闭；如果是生产关闭
   形成互等或不能收敛，修复生产状态机及调用方。允许为生命周期明确所有权而
   调整夹具，但不能仅改断言、跳过、丢弃所有权或移除校验。
3. 不得删除提交/录制/索引准入门、把 `recorded=1` 清零冒充完成，或以
   `WaitIdle`、日志、台账清空代替命令丢弃及真实完成证据。
4. 校验正常、失败和重试：未完成前保留必要上下文及依赖；外部使用者退出后
   能收敛；最终状态、贡献者表、退休挂账、跟踪对象与 Vulkan 验证层均符合
   各测试既有契约；不得再发生异常或崩溃。
5. 五项 GPU 测试分别重新构建、有限时运行，记录通过、失败、跳过、退出码
   和验证层结果。存在缺失设备或其他无法运行的场景时明确标注，不能伪称通过。

## 5. 基建协议仍需判别性复核的边界

### 5.1 提交事务的最外层交接

`src\Vulkan\VKQueue.cpp` 已将外层 `UseSetSubmitGroup` 的准备、驱动调用和
`Commit/Cancel/MarkUnknown` 纳入提交租约；当前屏障测试证明这一层尚未交接时
租约仍在。但 `src\Vulkan\VKRenderTargetData.cpp:79-128` 还在队列调用之前
预留 `FrameSubmission`，并在队列调用返回之后更新 lane 与
`FrameSubmission::CommitSubmitted` 等状态。

需要核对这层对象寿命和关闭排空是否另有充分保护，尤其是关闭发生在队列返回、
上层事务交接之前时。**这是尚待证明的边界，不是已复现的 UAF。** 若无等价保护，
应扩展完整事务准入或建立可证明等价的在飞协议；以屏障覆盖成功、确定未提交和
未知提交的交接及重试，不只覆盖队列内部。

### 5.2 设备丢失各入口及分阶段销毁

- 除“静默调用返回丢失”外，还要检查设备在预检、提交排空、退休与重试前已丢失
  或中途丢失时，宿主是否保留必要对象、不会无限卡在普通静默，并可按策略收敛。
- CPU 提交者、外部索引访问者和退休管理访问者分别在飞时，验证封门、排空、
  超时和重试；丢失只免除无法获得的 GPU 完成证明，不免除 CPU 寿命安全。
- 对正常关闭及丢失终态均检查贡献者退休、清域、管理访问封门、依赖销毁和设备
  销毁的顺序。封门失败时保留必要模块；释放屏障后恰好一次销毁，并核实多
  贡献者依赖次序。当前合成/注入用例不是实际硬件丢失的证明。

### 5.3 共享设备和可重提交

独立上下文关闭被拒后，验证同设备其他上下文能够**实际录制并提交**，而不只是
能够取得用途索引。构造另一线程已获提交准入、正在交接时的关闭交错；覆盖旧
命令可重提交、失败回滚、关闭重试和最终收敛，避免既误放行也永久滞留。
该项对应原计划 `p6-test-close-scope` / `p6-fix-close-scope` 的验收边界，
不能仅因局部测试通过就将其整体标记完成。

## 6. 责任与索引机制的组合验收

原基建交接中的份额责任、索引外部寿命、管理侧证据及分配失败要求仍有效；
本次不重新列为全新缺陷。与最新关闭实现组合后至少核对：

- 封外部门后管理侧仍可查询真实用途；不可访问不得伪装成 `Unindexed` 或
  “无责任”。最终封管理门时等待在飞访问，超时重试不得误报已排空。
- 份额非最后归还、最后责任转移、预留容量竞争、owner/凭据冲突和失败查询
  均保持唯一责任与失败可见；台账记录不等于退休完成。
- 已取得索引指针但尚未进入查询、查询尾部、关闭超时和重试覆盖真实所有者寿命；
  内部计数归零本身不能证明外部裸指针已安全。
- `ResourceOrphanLedger::Drain()` 会清除预留；本次只找到测试调用，尚未发现
  活跃生产调用。确认其“仅在无活动责任的进程收尾使用”前置有可执行约束或明确
  契约；不要未经调用证据将其记为已复现生产故障。

## 7. 基线、范围及文档纠偏

- 字体：本次 `TestFontSourceRetirement` 仍有 7/63 失败。`6503fcee7` 是
  基建分叉点 `2b97ed87f` 的祖先，但没有在隔离基线重新构建并运行该测试；
  仅凭提交时间不能证明当前失败早于基建或与共享改动无关。应在不扰动用户
  工作区的前提下对照可用基线，或明确记录无法对照、未归因及验收限制。
  字体专项本身不自动并入本阶段；如确认共享基建造成不兼容，应在本阶段处理。
- 全量构建：本次仅重建相关测试目标成功，先前全量构建失败没有可比基线，
  仍属未归因。不要把本轮定向构建成功写成全量构建通过。
- `doc\buffer-lifecycle-infrastructure-verification.md` 当前首行合并目标
  写成 `main`；其 §3.9.4 仍称贡献者阶段拆分未处理，而当前未提交代码已有
  分阶段实现。§3.9 日期为 `2026-12-12`，晚于本次检查日期。按实际代码和
  测试证据修正，并将“既有失败、与本轮无关”的结论限定到已验证范围。
- 非 Windows 平台、真实硬件设备丢失、线程 ID 复用及真实 CI 接线按实际证据
  单独列出；未运行不表示失败，也不表示通过。

## 8. 建议执行顺序与复现

1. 核对当前分支、未提交 diff、所有权和其他会话状态；保留既有改动。
2. 定位五项 GPU 失败、崩溃和 `recorded=1` 的责任；先建立判别性测试，再按
   根因修复夹具或生产关闭；失败保留完整诊断。
3. 复核第 5、6 节的事务、设备丢失、共享设备和责任证据，补齐缺失交错测试；
   不应因为某些失败发生在夹具就跳过生产路径核验。
4. 复核字体及构建基线，更新契约和验收文档，明确真正未覆盖项。
5. 逐任务验证并提交相关改动；向原会话交回提交、接口变化、实际命令和结果、
   未解决事项及上层接线前提。原会话负责同步自己的计划与 SQL，另一会话不必
   假定能够访问原会话的 SQL。

本次使用的定向命令，均从仓库根执行：

```powershell
cmake --build build --config Debug --target TestBufferC03Evidence TestBufferCloseGate TestAppFrameworkClose TestMultiWorldCloseGPU TestSubmissionEvidenceGPU -- /m:1 /nologo /verbosity:quiet
ctest --test-dir build -C Debug -R '^(TestBufferC03Evidence|TestBufferCloseGate|TestAppFrameworkClose|TestMultiWorldCloseGPU|TestSubmissionEvidenceGPU)$' --output-on-failure --timeout 90

cmake --build build --config Debug --target TestFontSourceRetirement TestTextureRetireGPU TestTextureUploadRetireGPU TestReadbackTrackedGPU TestResourceRetirePerfGPU TestWireContractGPU -- /m:1 /nologo /verbosity:quiet
ctest --test-dir build -C Debug -R '^(TestFontSourceRetirement|TestTextureRetireGPU|TestTextureUploadRetireGPU|TestReadbackTrackedGPU|TestResourceRetirePerfGPU|TestWireContractGPU)$' --output-on-failure --timeout 90
```

上层回读退休队列满时保责、来源保活、线条、VDM、文本缓冲等仍由原计划推进，
不因本基建交接自动纳入；但共享关闭机制的直接消费者回归必须有明确结论。
