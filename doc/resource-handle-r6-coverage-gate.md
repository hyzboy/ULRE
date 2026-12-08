# R6 覆盖闭合门禁（rh6-coverage-gate）

前置：`rh4-reference-gate`、`rh6-compute`、`rh6-model-indirect`、`rh6-offscreen`、
`rh6-readback`、`rh6-shadow`、`rh6-upload`。

本节点不新增渲染语义，只做两件事：**把 R6 全量生产 choke point 的覆盖责任落到具体用例名上**，
以及**补上一个被既有节点漏掉的跨节点回归**。

---

## 1. 问题：各节点只跑自己的用例，跨节点回归无人接管

R6 的每个路径节点（main-draw / model-indirect / shadow / compute / upload / offscreen / readback）
都只在自己的证据矩阵里跑自己的用例。这带来一个结构性盲区：**A 节点改动的公共设施，
可能把 B 节点的断言打红，而 A 的矩阵全绿、B 的矩阵不再重放**。

本节点开工即撞上一个实证：

- 症状：`TestTextureUploadRetireGPU` 的 R1 轮次断言
  `device->GetTrackedObjectCount() == tracked0` 在 `build` 与 `build-bridge` **两个目录同时失败**。
- 定性：`tracked0` 采样早于该轮首次 `ReadbackTexture`；而
  `VulkanDevice::GetReadbackQueue()`（`src/Vulkan/VKDevice.cpp`）是双检锁**懒创建**的设备级常驻设施，
  首次调用会创建 `ReadbackQueue:Fence[0..15]` 共 **16 个 VkFence**，直到设备 `Close` 才销毁。
  实测 base=67 / after=83，差集恰好 16 条、全部 VkFence，无纹理 / Image / Memory 增量。
- 结论：**不是泄漏**。设备 `Close` 后 `residual_objects == 0`；
  `TestReadbackTrackedGPU` 的 D 段刻意 `(void)tracked0;` 只断言 Close 清零，佐证这是设计语义。
- 归属：这是 `rh6-readback` 引入持久读回队列后对 `rh6-upload` 造成的**跨节点回归**。
  `rh6-readback` 的证据矩阵只跑 `TestReadbackTrackedGPU`，因此没有捕获。

这正是 `doc/resource-handle-verify-infra-audit.md` §5 要求「覆盖矩阵必须由各路径自己的用例名汇总、
不能用一次全量 ctest 的绿代表」的现实理由，也是 `doc/resource-handle-r4-reference-gate.md` §I-1
把 G3 全量 choke 覆盖判定责任交给本节点的原因。

---

## 2. 落地结构

### 2.1 测试侧窄修：轮次基线预热（零基建改动）

`src/ecs/tests/TestTextureUploadRetireGPU.cpp` 在队列身份打印之后、`pump_until` 之前插入：

```cpp
Check(device->GetReadbackQueue() != nullptr,
      "读回托管队列必须可在真机设备上创建（轮次基线预热，失败即缺陷）");
```

把设备级常驻设施的创建移到所有轮次基线采样**之前**，使各轮 `tracked0` 只度量该轮自己创建的
纹理 / 上传资源。**不改 `GetReadbackQueue()` 的懒创建语义，不改任何生产代码。**
选择测试侧窄修而非改基建，是因为「设备级常驻设施不计入轮次增量」本身就是正确口径，
错的是采样时机。

### 2.2 源码契约钉：`TestChokeCoverageContract()`（CG-1..CG-6，32 项）

接在 BO-36 之后，一次读入 13 个源文件，分 6 组断言。它钉的不是「某处代码存在」，
而是**「每条生产 choke point 的登记入口数量与归属家族不许悄悄变化」**：

| 组 | 项数 | 判据 |
|---|---|---|
| CG-1 | 5 | 命令缓冲登记家族入口计数：`PipelineMaterialRenderer.cpp` `RecordResourceUse(`==2、`ShadowPassUse.cpp`==1、`CullComputeUse.cpp` `RecordDispatchUse(`==1、`GpuUploadQueue.cpp` `RecordResourceUse(`==1 与 `RecordResourceUseWithDeps(`==1 |
| CG-2 | 5 | 生产调用点存在：`RecordIndirectDrawUse(cmd_buf,`==1、`RecordModelIndirectUses(cmd_buf,`==1、`WorldRenderRunner.cpp` `RecordShadowTargetUses(`==1、`GPUCullSystem.cpp` `RecordCullDispatchUses(cmd);`==2 与其定义==1 |
| CG-3 | 3 | 渲染目标走**另一套家族**：`VKRenderTargetData.cpp` `tx.AcquireResource(MakeAttachmentResourceKey(`==2、`VKSwapchainRenderTarget.cpp` `tx.AcquireResource(`==4，且两文件 `RecordResourceUse(` 均==0（两套账不得交叉） |
| CG-4 | 3 | 非用途登记路径保持为零：`FramePassScheduler.cpp` 两个登记 API 均==0（它是 sync-trace）、`WorldRenderRunner.cpp` `RecordResourceUse(`==0（它是 advisory lease）、两个 Readback 实现==0 |
| CG-5 | 14 | 7 个真机用例在 `src/ecs/CMakeLists.txt` 中 `add_ecs_test(<Name> `==1 且 `NAME <Name>`==1，杜绝「用例写了但没注册 / 注册了但没进 ctest」 |
| CG-6 | 2 | 上传轮次基线口径：预热断言恰 1 次，且位置在 `int main(` 与首个 `tracked0` 采样之间 |

CG-5 的用例清单：`TestMainDrawUsesGPU`、`TestModelIndirectUsesGPU`、`TestShadowUsesGPU`、
`TestComputeUsesGPU`、`TestOffscreenUsesGPU`、`TestTextureUploadRetireGPU`、`TestReadbackTrackedGPU`。

### 2.3 聚合取证矩阵

9 个用例 × 4 个配置（`build`/`build-bridge` × Debug/Release）= **36 条 ctest**，
逐条锚定 `-R ^<Name>$`，结果落在 `scripts/ci/evidence/rh6-coverage-gate.json`。
这是 R6 第一次把全部路径的用例放进**同一个**矩阵重放。

---

## 3. 覆盖矩阵：8 类生产 choke point × 用例 × 证据类型

「真机」= 有真实设备提交与断言；「源码钉」= 只有源码契约，无真实提交证据。两者不可互相冒充。

| # | choke 家族 | 生产入口 | 覆盖用例 | 证据类型 |
|---|---|---|---|---|
| 1 | main-draw 间接绘制 | `PipelineMaterialRenderer.cpp` `RecordIndirectDrawUse` → `RecordResourceUse(Read)` | `TestMainDrawUsesGPU`、`TestBufferHandleLifecycle`(BO-32)、`TestBufferTransferCapGPU` | 真机 + 源码钉 |
| 2 | model-indirect 模型间接 | 同文件 `RecordModelIndirectUse(s)` | `TestModelIndirectUsesGPU`、`TestBufferHandleLifecycle`(BO-34)、`TestMainDrawUsesGPU` | 真机 + 源码钉 |
| 3 | shadow 阴影附件 | `ShadowPassUse.cpp` `RecordShadowAttachmentUse` → `RecordResourceUse(Write)`；调用点 `WorldRenderRunner.cpp` | `TestShadowUsesGPU`、`TestBufferHandleLifecycle`(BO-35)、`TestOffscreenUsesGPU` | 真机 + 源码钉 |
| 4 | compute 剔除派发 | `CullComputeUse.cpp` → `RecordDispatchUse`；`GPUCullSystem::RecordCullDispatchUses` 13 条登记 | `TestComputeUsesGPU`、`TestBufferHandleLifecycle`(BO-33)、`TestMainDrawUsesGPU` | 真机 + 源码钉 |
| 5 | upload 纹理/缓冲上传 | `GpuUploadQueue.cpp` 源 `Read` + 目标 `RecordResourceUseWithDeps(Write)` | `TestTextureUploadRetireGPU`、`TestBufferHandleLifecycle`(BO-12、CG-1、CG-6) | 真机 + 源码钉 |
| 6 | offscreen 离屏附件 | `VKRenderTargetData.cpp` `tx.AcquireResource(MakeAttachmentResourceKey(...), Write)` ×2 | `TestOffscreenUsesGPU`、`TestBufferHandleLifecycle`(BO-36)、`TestShadowUsesGPU` | 真机 + 源码钉 |
| 7 | swapchain 附件 / present | `VKSwapchainRenderTarget.cpp` `tx.AcquireResource` ×4 | `TestBufferHandleLifecycle`(BO-36g、CG-3) | **仅源码钉** |
| 8 | readback 托管提交 + 退休挂账 | `VKTextureReadback.cpp` / `VKBufferReadback.cpp` / `ReadbackRetirement.h` / `VKDevice.cpp` | `TestReadbackTrackedGPU`（含自身 `TestSourceContract`）、`TestBufferHandleLifecycle`(CG-4) | 真机 + 源码钉 |

补充口径：

- 第 8 类**不是用途登记家族**。它的语义是「托管提交 + 退休挂账」，
  禁止 `vkCreateFence` / `return vkQueueSubmit` / `UINT64_MAX` 等旁路回流，
  由 `TestReadbackTrackedGPU::TestSourceContract` 正反双向钉住；CG-4 只负责确认它**没有**混进用途登记账。
- 第 6/7 类走 `tx.AcquireResource`，与第 1–5 类的 `cmd->RecordResourceUse` 是**两套账**。
  CG-3 同时钉住「渲染目标侧 `RecordResourceUse(` 必须为 0」，防止有人把两套账混起来。
- `FramePassScheduler::RecordPassUses` 走 `SyncTrace::RecordUse`，
  `WorldRenderRunner` 的 swapchain advisory buffer lease 属 R5 wire-contract，
  `VKResourceUseSet.cpp` 内部 Read 合并属依赖闭包实现——三者**都不是** choke point，CG-4 钉住其零出现。

---

## 4. 验证

### 4.1 跨节点回归的修复前后对照

| 状态 | `build` Debug | `build-bridge` Debug |
|---|---|---|
| 预热前 | R1 轮次基线断言 FAIL（delta=16 VkFence） | 同因 FAIL |
| 预热后 | 49 项断言全通过 | 49 项断言全通过 |

### 4.2 CG 钉的红证（真实取红，不是纸面推演）

CG 钉在**运行时读磁盘源码**，因此扰动被测源文件后**无需重新构建**即可取红证：

- 把 `TestTextureUploadRetireGPU.cpp` 的预热断言临时改名为 `CheckREDPROOF(...)`；
- 直接跑 lifecycle exe ⇒ **恰好 2 项 CG-6 失败、732 项通过、退出码 1**；
- 恢复后 ⇒ **734 项全部通过**。

失败项数与 CG-6 的项数完全一致，说明钉子确实咬住了它声称的那一处，且没有误伤其他组。

### 4.3 全量断言与聚合矩阵

- `TestBufferHandleLifecycle`：**734 项全部通过**（原 702 + CG 32）。
- 9 用例 × 4 配置 = 36 条 ctest 全部 `passed`，设备 `AMD Radeon RX 6700 XT`，
  逐条命令与退出码见 `scripts/ci/evidence/rh6-coverage-gate.json`。
- 四个配置的 9 个目标在取证前**全部重新构建**（陈旧产物会给出完全错误的红/绿定性）。

### 4.4 前置证据链深度规范化

本节点是第一个同时前置 `rh6-compute` 与 `rh6-model-indirect` 的节点，
其最长纯 evidence-path 前置链达 **7 层**
（`rh6-coverage-gate → rh6-compute → rh5-wire-contract → rh5-cull-history →
rh5-template-links → rh5-template-owner → rh4-model-streaming → rh2-release-context`），
超过门禁 `RH_GATE_DEPTH >= 6` 的防循环上限，导致 `rh4-model-streaming` 的
3 个前置在嵌套第 6 层被误判为「证据链过深」，上卷成两条 FAIL。这是**深度伪失败**，
不是证据缺失。

门禁的深度守卫只在「无 commit 字段」的递归分支内生效；带 `commit` 的前置走
git 捷径（`cat-file -e` + `merge-base --is-ancestor` + 主题前缀核验）后即终止递归。
既有兄弟证据（`rh6-upload`、`rh6-readback`）本就采用 commit 式前置，属通行写法。

因此本节点在 `scripts/ci/evidence/rh5-cull-history.json` 的 `rh5-template-links`
前置条目补了一行 `commit: 76b5f0b2fafbe4a7c4e4056169ecc5eed6509946`
（主题 `rh5-template-links: 补齐验收证据与任务图标 done`，已核验为 HEAD 祖先）。
该节点 `rh5-template-links.json` 的 `status` 仍受 fail-closed 检查，**判据未削弱**。

**未改门禁脚本、未加任何绕过开关、未降低任何判据。**
之所以不改门禁：`rh0-evidence-gate.json` 把门禁脚本本身列为 source，
改脚本会让 rh0 自身「取证时间不早于源文件最后提交」的时序判据倒置。

> ⚠️ 后续隐患：R7 全部 16 个退休节点的前置都含 `rh6-coverage-gate`，链深将 ≥8。
> 届时仍应优先用 commit 式规范化收敛；若确需改门禁防循环算法（如换 visited-set），
> 属基建改动，须中断汇报。

---

## 5. 诚实边界

1. **交换链侧同构收敛缺口未修**。`VKSwapchainRenderTarget.cpp` 的 `TxConvergeForReuse` /
   `TxRetireAll` 仍未接 `TxConvergeUseSet`，第 7 类 choke 只有源码钉、没有真机提交证据。
   修它属于改公共渲染路径，超出本节点范围，留作独立后续节点。
2. **CG 钉只能覆盖已枚举的文件**。新增一个生产文件并在新文件里登记用途，CG 不会自动发现；
   必须人工把新文件加进 CG 清单。钉头注释已写明这一点。
3. **`TestCaptureGroup` 不可用作覆盖来源**。它存在既有链接失败（`DebugCaptureQueue` 8 个符号未解析），
   本节点不修、也不把它算进任何一格覆盖。
4. **CTest 标签过滤不可用**（`-L resource_handle -N` 返回 0 项），
   所有命令必须 `-R ^<Name>$` 锚定；输出里的 Label Time Summary 不代表过滤可信。
5. **全量构建不可作门禁**（`sndfile.lib` 全仓缺失、`WasmCScriptHost_codegen` 未验证），
   本节点只记录直接受影响的 9 个目标的构建。
6. **不执行真实绘制**（仓库无 `.spv`），真机证据的语义是「真实设备 + 真实提交 + 校验层零错误」，
   不是像素正确性。
7. `rh6-cluster-bare-cb-migration` 仍为 planned，**出界**，本节点不触碰裸命令缓冲迁移。
8. 本节点**零生产代码改动**：只改两个测试文件。因此「覆盖闭合」的成果是**发现并钉住**，
   不是修复全部已知缺口。

---

## 6. 后续

- 独立节点：交换链侧用途收敛（与 offscreen 同构），完成后第 7 类 choke 升级为「真机 + 源码钉」。
- R7 各退休节点的前置里都含 `rh6-coverage-gate`：它们改动任何 choke 家族时，
  必须重放本节点的 36 条矩阵，而不是只跑自己的用例。
- 新增生产 choke 文件时，同步把它加进 CG-1/CG-2/CG-3 的枚举与 CG-5 的用例清单。