# rh6-shadow：阴影 pass 附件的 GPU 写用途登记

## 1. 问题

级联阴影（CSM）的每一张深度图此前**只在 Vulkan 事务账上有引用**：
`RenderTargetData::TxOpen` 在 `BeginRender()` 里对颜色/深度附件调 `AcquireResource`，
于是事务侧知道「这一帧碰过这张图」。但命令单元自带的 `ResourceUseSet` 始终为空——
用途侧不知道「这条命令缓冲写过它」。

退休门禁（`rh8-retire-gate`）读的是**用途账**，不是事务账。两套账各记各的，
结果是阴影深度图在用途口径下等于从未被使用：一旦有别的系统试图退休或复用这张纹理，
用途账提供不了任何保活证据。

同一根因还有第二个面：附件身份规则当时有**三份副本**——
`VKRenderTargetData.cpp` 的匿名 `MakeAttachmentKey`、
`VKSwapchainRenderTarget.cpp` 的私有 `MakeSwapchainAttachmentKey`，
以及用途侧尚无实现。三份副本今天恰好一致，但没有任何机制阻止它们漂移；
一旦漂移，事务引用与用途登记就会指向**不同的键**，保活链静默断裂。

## 2. 落地结构

### 2.1 附件身份统一（`inc/hgl/vk/VKRenderTarget.h`）

```cpp
inline ResourceKey MakeAttachmentResourceKey(Texture2D *tex)
{
    ResourceKey key;
    key.owner_id   = tex ? tex->GetUniqueID() : 0u;
    key.generation = 0u;
    return key;
}
```

* 全仓**唯一**一份附件身份实现；两个私有副本已删除，7 处调用点（离屏 2 + 交换链 5）全部改用它。
* `generation` 恒 0：`Texture` 没有代际字段，重建纹理会得到新的 `unique_id_`，
  身份天然换新，不需要额外代际计数。
* 空纹理归零键（`owner_id == 0`），交由用途集合的 `zero-resource-owner` 门拒绝，
  不在身份层编造合法键。

### 2.2 登记入口（`hgl::ecs`，`ShadowPassUse.h` / `.cpp`）

```cpp
graph::FrameDiag RecordShadowAttachmentUse(graph::RenderCmdBuffer *cmd,
                                           graph::Texture2D *attachment,
                                           graph::ResourceUsage usage);
graph::FrameDiag RecordShadowTargetUses(graph::RenderCmdBuffer *cmd,
                                        graph::IRenderTarget *target,
                                        uint32_t *refused_count = nullptr);
```

* **单附件入口是唯一的 `RecordResourceUse` 调用点**；目标入口只做聚合，
  顺序与 `TxOpen` 取事务引用的顺序一致（颜色按下标序，其后深度）。
* 单独成文件而不是在 `RenderTo` 里内联：登记语义只落地一次，接线处才能被源码钉
  逐字钉住；否则日后离屏路径复刻一遍必然漂移。

### 2.3 拒绝口径（fail-closed，reason 可断言）

| 情形 | status | reason |
|---|---|---|
| `cmd == nullptr`（两入口） | `Invalid` | `shadow-use-cmd-null` |
| `attachment == nullptr` | `Invalid` | `shadow-use-attachment-null` |
| `target == nullptr` | `Invalid` | `shadow-use-target-null` |
| 目标既无颜色也无深度 | `Invalid` | `shadow-target-no-attachment` |
| 用途集合不在 `Recording` | `Rejected` | **当前状态名**（`ResourceUseSetStateName`） |
| 全部登记成功 | `Ok` | `shadow-uses-registered` |

* 参数门失败时 `refused_count` 保持 0（进函数先清零）。
* 非 `Recording` 不猜完成、也不替调用方丢弃旧用途：如实报 `Rejected`，
  让证据链自己解释缺口。
* 缺省颜色槽（`GetColorTexture(i) == nullptr`）`continue`，**不计入被拒**——
  该槽位本来就没有附件，没有写依赖可登记。
* 失败逐条计数，只保留**首个**非 Ok 诊断（`if (1 == refused)`），不用末次覆盖。

### 2.4 生产接线（`WorldRenderRunner::RenderTo`）

在 `PublishCamera` 之后、`RenderDrawOnly` 之前：

```cpp
if (req.is_shadow_pass)
{
    uint32_t shadow_use_refused = 0;
    const graph::FrameDiag shadow_use_diag =
        RecordShadowTargetUses(render_core->GetRenderCmd(), current_target, &shadow_use_refused);
    if (!shadow_use_diag.Ok() && !shadow_use_refused_logged_)
    {
        shadow_use_refused_logged_ = true;
        GLogWarning(...);   // count / status / reason，本进程只告警一次
    }
}
```

* 登记失败记录一次性告警，同时经命令缓冲的必需失败路径**毒化本录制**：End/Queue
  拒绝提交，避免下发挥霍缺账资源；下一帧重新录制。
* `shadow_use_refused_logged_` 是每实例一次性闩，避免逐帧刷屏。
* 登记先于绘制下发——下发即产生 GPU 写依赖。

## 3. 关键语义（真机钉住，非缺陷）

* **同一录制一份持有（R1-B）**：同一附件键重复 Read/Write 合并进访问掩码，返回
  `Already` / `hold-reused`，既有槽位与租约不变；`Snapshot`/`Present` 混用仍报
  `exclusive-usage-conflict`。跨录制独占与绑定事务规则不放宽。
* **dirty-rect 多 strip 互不自冲突**：`GetRenderCmd()` 是 per-target 的，
  `BeginRender()` 每次推进槽位并 `cmd_buf->Begin()`（内部 `ConfirmUseReset`），
  所以每个 strip 拿到的是**全新**用途集合。真机用例第二轮 `BeginRender` 后
  `uses_active == 0` 即是此事实的直接证据。
* **事务引用 ≠ 用途登记**：`BindUseTransaction` 在生产中零调用，用途集合与 RT 事务
  未绑定，因此登记 Write 不会与 `TxOpen` 的 Write 引用互相判冲突。两套账并行，
  但**现在共用同一身份键**。
* **容量上限硬拒**：`SetUseSetCapacity(2)` 后第三个键返回
  `Blocked` / `use-capacity-exhausted`，既有槽位不受影响。
* **登记后未提交不会悬挂**：命令缓冲下一次 `Begin()` 的 `ConfirmUseReset("cmd-begin")`
  自然销账；录制期必需失败会毒化 End/Queue，丢弃后下一帧可重录。
* **交换链录制失效（R1-E）**：`SwapchainRenderTarget::EndRender` 失败时
  `IsRenderRecordingValid()` 为 false、立即确认丢弃并请求重建，未消费 acquire
  拒绝再次 `NextFrame`；重建后恢复真实 acquire/record/submit/present。
* **提交三态（R1-G）**：Present 失败但队列 `Submitted` 仍保留真实提交凭据与 CPU 已提交
  状态；`Failed/Unknown` 冻结，不撤销未明预留、不猜完成。

## 4. 验证

### 4.1 真机用例 `TestShadowUsesGPU`（`src/ecs/tests/TestShadowUsesGPU.cpp`）

真实 Vulkan 设备 + Khronos 校验层，**107 项断言全通过**，校验层零错误
（覆盖 SH-1..SH-5、R1-D 毒化拒绝提交、R1-E 交换链首项/中途失败丢弃与重建恢复，
以及 R1-H 队列提交成功但 Present 失败仍保留提交凭据与事实）。

台架：`GraphicsContext` + 按生产路径构造 `RenderTargetManager`
（`new RenderTargetManager(gc, observer, gc->GetTextureManager(), gc->GetRenderPassManager())`
→ `gc->GetModuleManager()->Register(rtm)`，与 `AppFramework` 一致），
观察者用空实现 `SilentObserver`（`Create` 要求非空 observer，之后只在 Resize 回调用它），
建两张真实离屏目标（深度-only 与颜色+深度）。

相位：

1. **门控**：4 个 `Invalid` reason 逐字断言 + 参数门失败时 `refused` 保持 0；
   未 `Begin` 的命令单元两入口均 `Rejected` 且 reason 为状态名；
   无附件目标 `refused == 1`；全程 `GetActiveUseCount() == 0`。
2. **形状与容量**：缺省颜色槽跳过（`refused == 0`、`active == 1`）；
   第二个键 `active == 2`；容量 2 下第三键 `Blocked` / `use-capacity-exhausted`
   且不命中、既有槽不变。
3. **颜色+深度**：真实颜色目标两键各命中 `Write`，`active == 2`。
4. **提交-证明-收敛**：`BeginRender` → 登记 → 身份键等于 `GetUniqueID()` 且
   `generation == 0` → 重复 Write 合并返回 `hold-reused`（同一持有/槽位/epoch） → `EndRender` → `SubmitDetailed` 取得有效凭据
   → `WaitProven` → `uses_active == 1`（在飞保活）→ `ReportCompletion`
   → `ConfirmUseReset` → `Clean()`；第二轮 strip 全新集合 `active == 0` 后再走一遍闭环。

### 4.2 源码钉 BO-35（`TestBufferHandleLifecycle::TestShadowUseContract`）

7 组结构契约：

* **35a** 附件身份唯一实现 + 离屏 2 处 / 交换链 5 处调用 + 两个私有副本零出现；
* **35b** 两个入口声明各 1 次 + 出参默认参数 + 生产 warn-once 闩；
* **35c** 4 个 reason 字面量出现次数 + 「先 cmd 再 attachment/target」段内次序 + 空目标门；
* **35d** `Recording` 状态门 + reason 取状态名；
* **35e** 唯一 `RecordResourceUse` 调用点用统一身份 + 颜色/深度各委托 1 次且口径 `Write`；
* **35f** 空槽 `continue` 不计失败 + 两路各保留首个诊断 + 出参先清零；
* **35g** 生产调用点 1 次、只在阴影 pass 且先于 `RenderDrawOnly`、warn-once 条件与闩置位各 1 次。

### 4.3 矩阵

`build` / `build-bridge` × `Debug` / `Release` 四配置，
`TestShadowUsesGPU` / `TestBufferHandleLifecycle` / `TestModelIndirectUsesGPU` 三目标。
本节点改动含 3 个公共头（`VKRenderTarget.h` / `ShadowPassUse.h` / `WorldRenderRunner.h`），
故 `build-bridge` 两配置为必需项。

## 5. 诚实边界（本节点**没有**证明的事）

1. **不执行真实阴影绘制**：仓库内无 `.spv` 产物，台架不跑真实 mesh draw。
   证明的是「登记 → 凭据 → 完成证明 → 收敛」链，与 `rh6-main-draw` /
   `rh6-model-indirect` 同构；`RenderTo` 生产路径只编译验证 + 源码钉。
2. **不覆盖采样读端**：阴影图被主 pass 采样时的 `Read` 登记不在本节点范围。
3. **不验证生产链上的自动收敛**：本用例手动持凭据、手动回报、手动 reset。
   生产的自动收敛已由 `rh6-offscreen` 补齐
   （`RenderTargetData::TxConvergeUseSet`，槽复用与 Clear 两条路径），
   见 `doc/resource-handle-r6-offscreen.md` 与 `TestOffscreenUsesGPU`。
   因此本节点仍是**纯写入端登记节点**：只证明用途能被登记、能被证明、能被显式收敛。
4. **纹理无代际**：`generation` 恒 0 依赖「重建纹理换新 `unique_id_`」这一事实；
   若日后引入纹理原地重建而复用 ID，身份规则需同步改造。

## 6. 后续

按任务图顺序：`rh6-offscreen`（离屏提交的完成回报与用途收敛，**已完成**）→
`rh6-coverage-gate`（覆盖率门禁与既有回归红点收口）。
交换链侧（`SwapchainRenderTarget`）的同构收敛缺口另立节点。