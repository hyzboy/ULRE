# rh6-offscreen：离屏提交的完成回报与用途收敛

## 1. 问题

`rh6-shadow` 把阴影附件的 **GPU 写用途**登记进了命令单元的 `ResourceUseSet`，
但生产链上**没有任何人回报完成**。

链路事实：

* `DeviceQueue::SubmitDetailed`（`src/Vulkan/VKQueue.cpp`）在驱动提交成功后，
  会把本次涉及的用途集合自动绑定到真实提交凭据（`UseSetSubmitGroup::Prepare` → `Commit(token)`）。
  所以用途侧**知道**「这些用途属于哪一次提交」，状态进入 `Submitted`。
* 离屏 RT 的 `Submit()` 是 `SubmitDetailed()` 的 bool 适配层，凭据由
  `RenderTargetData::SubmitDetailed` 记进**该槽的事务**（`FrameSubmission`）。
  ECS 层（`WorldRenderRunner::SubmitFrameToRenderTarget` 的无 `SwapchainSubmitSystem` 分支）
  丢弃返回值不影响这一点——凭据在 RT 事务里自持。
* 但 GPU 完成之后，用途集合的 `ReportCompletion` **零调用**。

后果在 `VulkanCmdBuffer::Begin()`（`src/Vulkan/VKCommandBuffer.cpp`）：

```cpp
vkBeginCommandBuffer(...);  cmd_begin = true;
use_set.ConfirmReset(use_owner, "cmd-begin");   // 失败只 LogWarning
// 仅当状态 ∈ {Invalid, Reset, DiscardConfirmed, Retired} 才 ++generation; Open(); BeginRecording();
```

上一轮提交已绑定但未回报 ⇒ `ConfirmReset` 被 `in-flight-submission` 拒 ⇒
集合停在 `Submitted`，**不 Open** ⇒ 新一轮 `RecordResourceUse` 全部
`Rejected` / `not-recording`。

生产后果：**`rh6-shadow` 的阴影登记从同一 RT 槽的第 2 次 `BeginRender` 起静默失效**
（dirty-rect 多 strip、跨帧槽复用都命中）。旧用途永久保活，新用途一条也进不来。
`rh6-shadow` 的真机用例当时是**手动**回报 + 手动 reset 才走通闭环的，
恰好把这个缺口遮住了。

## 2. 落地结构

### 2.1 唯一收敛入口（`RenderTargetData::TxConvergeUseSet`）

`inc/hgl/vk/VKRenderTargetData.h`（protected）：

```cpp
bool TxConvergeUseSet(uint32_t slot,uint64_t qid,
                      const hgl::ValueArray<DependencySnapshot> &deps,const char *why);
```

事务引用与用途登记是**两套账**。事务侧原本已经会 `tx.ReportCompletion` +
`TxRetireActiveRefs`；本节点把**同一份完成证明**再回报给该槽命令单元的用途集合。

语义（`src/Vulkan/VKRenderTargetData.cpp`）：

| 情形 | 结果 | 理由 |
|---|---|---|
| 该槽无命令单元（空数组 / 越界） | `true` | 没有用途集合，无可收敛 |
| `rep.submits_live == 0` | `true` | 无在飞提交 ⇒ 无需回报 |
| 有在飞但 `qid == 0` | `false` + `LogError` | 缺队列身份不得伪造完成 |
| 任一 `us.ReportCompletion` 非 Ok | `false` + `LogError` | 硬阻塞，不静默销账 |
| 回报后 `rep.submits_live > 0` | `false` + `LogError` | 两套账不一致，不算收敛 |
| 其余 | `true` | 全部在飞已证明 |

**`submits_live == 0` 放行不是放水**，它覆盖三种真实情形：

1. 该命令单元从未接入用途（生产尚未登记的路径）⇒ 零行为变化；
2. 提交已被证明完成（重入 / 幂等）；
3. 所有者已确认 `reset`/丢弃，**提交历史被清空**。

第 3 种若仍按事务凭据硬回报，会得到 `Invalid` / `unknown-submission`，
把 `BeginRender` **永久挡死**——那不是 fail-closed，是误锁。
真正的 fail-closed 由「回报被拒」与「仍有在飞」两条承担。

### 2.2 两条路径各接一次

* **槽复用** `TxConvergeForReuse(slot)` 的 `Submitted` 分支：
  外来队列检查 → `tx.ReportCompletion` 循环 → **`TxConvergeUseSet(slot,qid,deps,"slot-reuse")`**
  → `TxRetireActiveRefs(tx,"slot-reuse")`。任一失败 ⇒ `BeginRender()` 返回 `nullptr`。
* **关闭** `TxRetireAll(proof)` 的 `Submitted` 分支（设备已静默）：
  同构，`why = proof ? proof : "device-idle"`；成功后再由所有者
  `cmd->ConfirmUseReset("rt-clear")` 把用途归零。
  重置被拒**不阻断销毁**（结构即将消失），但必须 `LogWarning` 报出来，不静默销账。

两条路径都**先收敛用途、再退休事务引用**：先有用途完成证明，才允许销引用。

### 2.3 不需要改 ECS 层

用途↔凭据绑定由队列在提交时自动完成，凭据由 RT 事务自持，
收敛发生在下一次 `BeginRender()` 或 `Clear()`。
因此 `WorldRenderRunner` / `SwapchainSubmitSystem` **零改动**，
`BindUseTransaction` 在生产中仍是零调用。

## 3. 关键语义（真机钉住，非缺陷）

* **完成证明不释放用途**：`use_resubmittable` 默认 true，回报完成后
  `uses_active` 保持不变（在飞保活 → 已证明保活），必须所有者 `ConfirmUseReset` 才归零。
* **幂等**：同一凭据重复回报返回 `Already` / `already-complete`，`FrameDiag::Ok()`
  把 `Already` 视为成功——收敛实现据此可安全重入。
* **reset 清历史**：`ConfirmReset` 成功后提交历史被清空，此后回报旧凭据得到
  `Invalid` / `unknown-submission`。这是**正确行为**（不得为已消失的提交伪证），
  也意味着「幂等」只能在 reset **之前**观测。
* **未知凭据不释放用途**：`unknown-submission` 与 `zero-queue` 两条拒绝都不改状态、
  不动任何用途槽。
* **未提交槽走丢弃协议**：只 Begin/登记/End 不提交的槽位，复用时
  `RequestDiscard("slot-reuse-unsubmitted")`，确认延到 `Begin()` 成功后
  `TxConfirmPendingDiscard`——不得把未提交当已完成。

## 4. 验证

### 4.1 真机用例 `TestOffscreenUsesGPU`（`src/ecs/tests/TestOffscreenUsesGPU.cpp`）

真实 Vulkan 设备 + Khronos 校验层，**157 项断言全通过**，校验层零错误，
设备关闭终态 `Closed`，事务审计 `rt_refs / rt_discards / rt_live` 全部回到基线。

台架照 `TestShadowUsesGPU`：`DeviceProbe`（64×64 窗口 + 校验层）、`SilentObserver`、
`RenderTargetDesc::OffscreenColorDepth(64,64,...)`（⇒ 颜色 + 深度共 2 条用途），
登记直接复用**生产入口** `RecordShadowTargetUses`（不是测试专用副本），
因此能真实复现 `rh6-shadow` 的生产缺陷。

相位（**全程不做任何手动回报 / 手动 reset**，除 OS-3/OS-4 的语义观测）：

1. **OS-1 槽复用**：8 轮 `BeginRender → 登记 → EndRender → SubmitDetailed → 等完成`，
   轮数远超帧槽数，用命令缓冲指针比对确认**真的发生过槽复用**；
   每轮断言集合 `Recording`、用途从零开始、`submits_bound >= 1`、
   `submits_live == 1 && uses_active == 2`。
2. **OS-2 未提交复用**：8 轮只 Begin/登记/End 不提交，每轮 `Recording` + 用途归零 + 登记成功。
3. **OS-3 幂等**：一轮未回报 → 手动首次回报 `Ok` → 再回报 `Already` / `already-complete`
   → `submits_live == 0` 且 `uses_active == 2`（完成不释放用途）
   → `ConfirmUseReset` Ok → 用途归零 → 旧凭据必须 `Invalid` / `unknown-submission`。
4. **OS-4 未知凭据**：独立命令缓冲上 `ReportCompletion(qid, 100000, Complete)`
   ⇒ `Invalid` / `unknown-submission`；`ReportCompletion(0, 1, Complete)`
   ⇒ `Invalid` / `zero-queue`；两次都**不释放任何用途**；随后 reset 归零。
5. **OS-5 关闭收敛**：再留一轮未回报在飞提交 → 销毁目标（`Clear` 路径）
   → 事务审计引用回到基线。

**红绿证据**：临时禁用槽复用路径的 `TxConvergeUseSet` 调用后重编重跑，
用例在第 2 轮即失败（`OS-1 槽复用后用途集合必须重新进入 Recording`、
`OS-1 无手动收敛的多轮槽复用必须闭环`，退出码 1）；恢复后 157 项全绿。

### 4.2 源码钉 BO-36（`TestBufferHandleLifecycle::TestOffscreenUseConvergeContract`）

7 组结构契约（`TestBufferHandleLifecycle` 共 **702 项全通过**）：

* **36a** 收敛入口声明 1 次 / 实现 1 次；
* **36b** 两条路径各接 1 次，且段内次序都先于 `TxRetireActiveRefs`；
* **36c** 按槽取命令单元（越界守卫）+ `submits_live == 0` 放行且先于队列身份门；
* **36d** 缺队列身份的 `LogError` 字面量 1 次 + 返回 `false`；
* **36e** 用事务凭据 `submit_serial` 回报 + 两条硬阻塞 `LogError` 各 1 次 + 回报后复查在飞；
* **36f** `ConfirmUseReset("rt-clear")` 1 次 + 被拒告警 1 次 + 排在引用退休之后；
* **36g** 诚实边界：交换链侧 `TxConvergeUseSet` 出现 0 次（本节点范围外）。

### 4.3 矩阵

`build` / `build-bridge` × `Debug` / `Release` 四配置，
`TestOffscreenUsesGPU` / `TestBufferHandleLifecycle` / `TestShadowUsesGPU` 三目标。
本节点改动含公共头 `inc/hgl/vk/VKRenderTargetData.h`，故 `build-bridge` 两配置为必需项。

## 5. 诚实边界（本节点**没有**证明的事）

1. **不执行真实绘制**：仓库内无 `.spv` 产物，命令缓冲里只有附件布局与空 pass。
   证明的是「提交凭据 → 完成证明 → 用途收敛 → 下一轮可重新登记」链。
2. **交换链同构缺口未处理**：`SwapchainRenderTarget` 有一份独立的
   `TxConvergeForReuse` / `TxRetireAll` 实现（`src/Vulkan/VKSwapchainRenderTarget.cpp`），
   同样缺用途完成回报。本节点**只修离屏**，交换链改动须另立节点
   （BO-36 的 36g 把这一现状钉住，防止悄悄扩散或悄悄声称已修）。
3. **关闭路径的用途归零只由源码钉保证**：`OffscreenRenderTarget::data` 是 private，
   测试无法在 `Clear` 之后读取已销毁槽的用途集合；OS-5 断言的是事务审计与设备终态。
4. **「在飞未证明时拒绝 reset」的时序不由本用例覆盖**：真机提交完成过快，
   无法稳定构造未完成窗口；该口径由既有 `ResourceUseSet` 用例与 BO-36 承担。
5. **不改 `Begin()` 语义**：`ConfirmReset` 被拒仍只 `LogWarning`。
   本节点从**上游**消除「未回报」这一原因，而不是放宽 reset 门禁。

## 6. 后续

* 交换链侧同构收敛（`SwapchainRenderTarget`）——另立节点。
* `rh6-coverage-gate`：覆盖率门禁与既有回归红点收口。