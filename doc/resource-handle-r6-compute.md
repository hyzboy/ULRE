# rh6-compute：计算管线（GPU Cull）的用途登记与提交收敛

任务图节点：`rh6-compute`（implementation，前置 `rh3-multi-queue` / `rh4-compute-pipeline` / `rh5-wire-contract`）
证据：`scripts/ci/evidence/rh6-compute.json`

## 1. 问题

`GPUCullSystem` 是本仓库唯一拥有**独立 compute 队列 + 独立命令缓冲池**的生产系统。
迁移前它把提交凭据（`GpuSubmissionToken`）丢在局部变量里，命令单元的用途集合因此
永远拿不到完成回报：被登记保活的缓冲不会随帧轮转释放，退休闸门只能靠超时兜底。
同时 dispatch 读写的 SSBO / ICB 表完全没有进入用途集合，「资源仍被 GPU 使用」这一
事实在引擎侧不可见。

本节点补齐两件事：**登记**（dispatch 读写的资源进入命令单元用途集合）与
**收敛**（提交凭据被保存，并在槽位复用与系统关闭两条路径上向用途集合回报完成）。

## 2. 落地结构

### 2.1 统一 helper（`CullComputeUse`）

- `inc/hgl/ecs/support/cull/CullComputeUse.h`
- `src/ecs/support/cull/CullComputeUse.cpp`

入口语义不重叠（R1-A 后）：

| 入口 | 职责 |
| --- | --- |
| `RecordComputeUse(cmd, const BufferOwner*, usage)` | 身份入口：参数门 → `cmd->RecordDispatchUse(owner->GetResourceIdentity(), usage)` |
| `RecordComputeUse(cmd, BufferManager*, const BufferHandle&, usage)` | 兼容可选 General 入口：空句柄静默跳过 → `BorrowDeviceBuffer` 解析 owner → 委托身份入口 |
| `RecordComputeIndirectUse(...)` | 显式 Indirect 类型入口：只经 `BorrowIndirectBuffer` 解析，类型不符报 `compute-use-buffer-kind-mismatch` |
| `RequireComputeUse(...)` / `RequireComputeIndirectUse(...)` | 必需入口：空句柄报 `compute-use-required-missing`；已启用资源的失效/错类型/借用失败均返回错误 |
| `SettleComputeSubmission(cmd, queue, token&, wait)` | 收敛入口：身份门 → 完成证明 → `ReportCompletion` → 作废凭据 |

借用只用于解析 owner，不跨调用持有：登记进用途集合后，生命周期由用途保活接管，
与借用租约无关（这一点与 `rh6-main-draw` 的两层入口同构）。

### 2.2 拒绝口径（全部 fail-closed，reason 可断言）

登记：

- `compute-use-cmd-null` / `compute-use-owner-null` / `compute-use-buffer-manager-null` ⇒ `Invalid`
- `compute-use-handle-empty` ⇒ **`Ok`**：句柄本帧未创建是正常形态，调用点不必为可选缓冲逐个判空
- `compute-use-buffer-borrow-failed` ⇒ `Invalid`（借用失败绝不降级成静默不登记）
- `compute-use-buffer-kind-mismatch` ⇒ `Invalid`（经受管载荷只读诊断确证类型不符）
- `compute-use-required-missing` ⇒ `Invalid`（必需入口不得把空句柄当可选跳过）
- 命令单元非 `Recording` ⇒ `Rejected`，reason 是 `ResourceUseSetStateName` 给出的**当前状态名**

收敛：

- `settle-cmd-null` / `settle-queue-null` ⇒ `Invalid`
- 无凭据且无活跃用途 ⇒ `Ok` / `settle-nothing`（幂等）
- 无凭据但有活跃用途 ⇒ `Invalid` / `settle-token-missing` + `GLogError`（提交事实丢失必须报出来）
- **凭据身份不符**（`queue_instance` 或 `device_generation` 与本队列不一致）⇒ `Rejected` /
  `settle-unknown-submission`，**保留凭据**
- 未证明完成 ⇒ `Rejected` / `settle-in-flight`（非阻塞）或 `settle-wait-failed`（阻塞等待失败），
  **保留凭据**，不伪造完成
- `ReportCompletion` 非 `Ok`/`Already` ⇒ 原样透传

身份门必须先于完成查询：跨队列比 `submit_serial` 会让先完成的那条提交替别的队列背书。
这是本节点在 M3 修掉的缺陷——头文件早已承诺该 reason，实现里却缺这一段。

### 2.3 生产接线（`GPUCullSystem`）

- `RecordCullDispatchUses(cmd)`（R1-F 起返回 `bool`）：主 cull 与 shadow cull 的首条 GPU 命令
  （含全局屏障、清零、拷贝）**之前**调用；必需资源经 `RequireComputeUse` 登记，`IndirectCommands`
  经 `RequireComputeIndirectUse`（显式 Indirect 类型），Meshlet 工作项按缓冲启用、HZB 按深度缓冲
  建成分可选。任一必需登记失败返回 false 并毒化所在录制，End/Queue 拒绝提交半套结果。
  写表 12 条（`visible_indices` / `indirect_commands` / `draw_count` / `l2w_out` / `cmds_out` /
  `mtl_out` / `bone_offset_out` / `batch_counter` + ModelBatch 4 张表），另按启用登记 4 条 Meshlet
  输出；读表 4 条（`batch_tag` / `batch_info` / `custom_data_out` / `expansion_arena`）与外部批次矩阵。
- HZB 归约：`hzb_depth_handle_` 在逐 mip 循环前一次登记 **Read+Write**（同一持有合并访问掩码，
  见 §3.2）。
- `custom_data_out_seeded_` / `bone_offset_out_seeded_`（R1-G）：录制期只记 pending；只有真实提交
  `Submitted` 才置 seeded，`NotSubmitted` 撤销重录，`Failed/Unknown` 冻结不猜。
- `cull_submit_tokens_[HGL_FRAME_SLOT_TOTAL]`：提交成功保存凭据；`SubmitDetailed` 确定未提交时
  丢弃用途并清零；Failed/Unknown 保留用途、将槽标记为占用且凭据无效以拒绝复用（冻结）。
- `WaitForCullSlot(slot)`：按精确凭据收敛；无有效凭据/未知结果拒绝复用槽位。
- `Shutdown`：以**阻塞**模式逐槽收敛（必须在释放 `cull_queue_` 之前，回报完成需要队列的证明链），
  失败只告警不静默；收尾清零全部凭据。
- `End` / `Submit` 失败：`RequestUseDiscard` + `ConfirmUseDiscard`，reason 分别为
  `cull-end-failed` / `cull-submit-failed`，不留悬挂用途。主帧历史/相位/票据由
  `NotifyMainCullSubmitStatus` / `CommitModelBatchDemandFeedbackSubmitted` 等按真实三态收口：
  Present 失败但队列 `Submitted` 仍提交状态一次；`Failed/Unknown` 冻结不撤销。

## 3. 关键语义（真机钉住，非缺陷）

### 3.1 同一录制一份持有 / 访问掩码合并（R1-B）

`ResourceUseSet` 的合并语义（`src/Vulkan/VKResourceUseSet.cpp`，非绑定集合）：

- 同一完整身份的首次用途登记返回 `Ok`，建立一份槽位与租约。
- 同键 **Read + Read** ⇒ `Already` / `read-reused`；涉及 **Write** 的合法重复登记
  （R→W、W→R、W→W）⇒ `Already` / `hold-reused`；`reuse_count++`，槽位与 epoch 不变。
- `access_mask` 按 Read/Write 位取并集，`usage` 保留最强用途（有写即 Write）。
- `Snapshot`/`Present` 与其他用途混用仍拒绝为 `exclusive-usage-conflict`；真实依赖环为
  `dependency-cycle`。绑定事务的独占/升级规则另行由 R1-C 约束。

### 3.2 HZB 的写读同键（R1-F）

HZB 压缩既写目标 mip 又读上一级 mip（同一键）。R1-F 在逐 mip 循环前一次性登记
`RequireComputeUse(..., Write)` 与 `RequireComputeUse(..., Read)`：R1-B 的访问掩码合并让
两者共用一份持有并保留读写掩码；循环内只保留真实的逐 mip dispatch 与屏障，不再重复登记，
不再忽略登记失败。

### 3.3 保活与收敛的分工

`use_resubmittable` 默认 `true`：完成证明到达后用途**保活**，状态仍为 `Submitted`，
直到所有者 `ConfirmUseReset`。一次性命令单元（`Begin()` 之前 `SetUseResubmittable(false)`）
则在证明后自动收敛并转 `Retired`。退休闸门依赖的正是后者，本节点用
`PhaseOneShotConverge` 直接钉住。

`ConfirmUseReset` 在有在飞提交时返回 `Rejected` / `in-flight-submission`，
且**不释放任何用途**——不允许用 reset 抹掉未证明的提交。

## 4. 验证

### 4.1 真机用例 `TestComputeUsesGPU`（`src/ecs/tests/TestComputeUsesGPU.cpp`）

真实设备（AMD Radeon RX 6700 XT）+ Khronos 校验层，真实 `ComputeCmdBuffer` +
真实 `DeviceQueue::SubmitDetailed`，六相位 **183 项**断言：

| 相位 | 覆盖 |
| --- | --- |
| CU-1 参数与状态门 | 四个参数门、`Begin` 前登记被拒且不占槽、收敛三门 |
| CU-2 登记与独占语义 | 写独占冲突、读共享去重（`reuse_count`）、未登记键不命中 |
| CU-3 提交-证明-收敛（×3 轮） | `FillBuffer` → 写屏障 → `vkCmdCopyBuffer` → 提交 → 证明 → 收敛 → reset → 逐字节读回 |
| CU-4 在飞与身份 | reset 被拒不释放用途、伪造队列实例/设备代际被拒且保留凭据 |
| CU-5 一次性收敛 | 证明后 `uses_active==0`、`Retired`、再收敛幂等 `settle-nothing` |
| CU-6 跨队列 wrapper | 另一队列提交后，用错 wrapper 收敛被拒，用正确 wrapper 收敛成功 |

### 4.2 源码钉 BO-33（`TestBufferHandleLifecycle::TestComputeUseContract`）

30 项结构钉：helper 唯一入口与委托、全部 reason 字面量、身份门先于完成查询、
两处 dispatch 统一登记、13 条句柄登记、凭据保存与两条复用路径收敛、失败丢弃协议。

## 5. 诚实边界（本节点**没有**证明的事）

1. **不执行真实 `vkCmdDispatch`**。仓库内没有 `.spv` / `.comp` 产物，
   `ShaderProgramManager::CreateComputePipeline` 强制 bindless（`DESCRIPTOR_BUFFER`）
   布局 + push constant，台架造不出可运行的 compute 管线。本用例用真实 compute
   命令缓冲 + 真实提交 + fill/copy/读回证明「用途登记 → 提交凭据 → 完成证明 → 收敛」
   这条链，与 `rh6-main-draw` 不执行 mesh draw 同构。着色器本身的正确性属既有
   cull 验收用例（`run_cull_acceptance` / `GPUModelChessboardStress`）范围。
2. **`BufferHandle → BorrowDeviceBuffer` 一段未在真机覆盖**。`BufferManager`
   构造函数 private 且仅 `friend GraphModuleManager`，台架取不到真实例。
   由 BO-33 源码钉 + 两层入口共享同一身份实现 + 既有 Device 家族借用测试代偿。
3. **5 个句柄未登记用途**：`meshlet_work_item_handle_`、`meshlet_work_item_count_handle_`、
   `late_meshlet_work_item_handle_`、`late_meshlet_work_item_count_handle_`（Cluster
   meshlet 展开路径消费，不属本节点的 cull dispatch）与 `cull_diagnostic_handle_`
   （debug-bridge 诊断读回，由 capture 队列自己同步）。前三族随
   `rh6-cluster-bare-cb-migration` 节点迁移，诊断表随 debug-bridge 收口节点处理。
4. **Cluster 裸命令缓冲不在本节点范围**。`GPUCullSystem` 之外的 cluster 展开路径
   仍走裸 CB，已登记为后续节点 `rh6-cluster-bare-cb-migration`。

## 6. 后续

按任务图顺序：`rh6-model-indirect` → `rh6-shadow` → `rh6-offscreen` → `rh6-coverage-gate`；
`rh6-cluster-bare-cb-migration` 承接 §5.3/§5.4 的出界项。