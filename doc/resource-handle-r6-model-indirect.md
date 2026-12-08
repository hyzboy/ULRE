# rh6-model-indirect：间接绘制模型数据缓冲的 GPU 读用途登记

## 1. 问题

`rh6-main-draw` 只把 **ICB**（`indirect_command_buffer`）登记进了当前命令单元的用途集合。
但 mesh/task 着色器真正读取的模型数据并不在 ICB 里，而在 `PipelineMaterialRenderer::Render()`
通过 `graph::PushRootAddresses` 下发的 4 张 SSBO 里：

| 根地址来源 | 含义 |
| --- | --- |
| `batch->mesh_draw_params_buffer` | 每 draw 的网格参数 |
| `batch->l2w_index_buffer` | local→world 行索引 |
| `batch->material_data_index_rows_buffer` | 材质数据行索引 |
| `transform_buffer->GetTransformDataBuffer()` | L2W 变换表（可能缺省） |

这 4 张缓冲此前**完全没有用途登记**：提交完成证据不覆盖它们，所有者可以在 GPU 仍在读时
收敛/回收其用途槽位。本节点补上这层登记，使「下发根地址」与「登记读依赖」成对出现。

四者都是 `graph::DeviceBuffer* : BufferOwner`，可直接取 `GetResourceKey()`，
因此本节点**不需要**改动句柄/用途集合基建。

## 2. 落地结构

### 2.1 登记入口（`PipelineMaterialRenderer` 静态成员）

```cpp
static graph::FrameDiag RecordModelIndirectUse(graph::RenderCmdBuffer *cmd,
                                              const graph::BufferOwner *data_owner);
static graph::FrameDiag RecordModelIndirectUses(graph::RenderCmdBuffer *cmd,
                                               const MaterialBatch *batch,
                                               TransformAssignmentBuffer *transform_buffer,
                                               uint32_t *refused_count = nullptr);
```

- **单缓冲入口**：参数门 → 状态门 → `cmd->RecordResourceUse(key, ResourceUsage::Read, lease)`。
- **批级入口**：把上表 4 个来源摊成 `owners[4]`，逐个走单缓冲入口，返回**首个**失败诊断，
  并通过 `refused_count` 回报被拒条数。生产与台架走同一实现（不存在第二份登记逻辑）。

与既有 `RecordIndirectDrawUse`（ICB）并列，构成同一命令单元上的**两个身份入口**；
两者都只在自身入口取一次 `cmd->GetUseSet()`，批路径不得各自开集合（BO-32 计数钉为 2）。

### 2.2 拒绝口径（fail-closed，reason 可断言）

| 情形 | 返回 | reason |
| --- | --- | --- |
| `cmd == nullptr` | Invalid | `model-indirect-cmd-null` |
| `data_owner == nullptr`（单缓冲入口） | Invalid | `model-indirect-owner-null` |
| `batch == nullptr`（批级入口） | Invalid | `model-indirect-batch-null` |
| 用途集合非 `Recording` | Rejected | `ResourceUseSetStateName(state)` |
| 全部登记成功 | Ok | `model-indirect-uses-registered` |

参数门失败时 `refused_count` 保持 **0**（参数错误不是「某条用途被拒」，不污染计数）。

### 2.3 生产接线（`Render()` mesh 分支）

在 `graph::PushRootAddresses(...)` **之前**调用批级入口；被拒只 `GLogWarning` 一次
（`model_indirect_use_refused_logged_` 每实例闩），**不阻断绘制**——与 ICB 登记被拒时的既有
处置一致：用途登记是生命周期证据，不是绘制前置条件。

`owners[4]` 中的空指针直接 `continue`：本批没有这类数据 ⇒ 没有读依赖可登记，
既不算成功也不算失败。

## 3. 关键语义（真机钉住，非缺陷）

- **Read + Read 复用**：同键重复读登记返回 `Already` / `read-reused` 且 `reuse_count` 递增，
  不额外占用途槽；不同键各自占槽（`uses_acquired == 3`）。
- **参数门先于状态门**：`cmd`/`batch` 为空时不触碰用途集合，槽位不变。
- **保活与收敛分工**：`use_resubmittable` 默认 true ⇒ 完成证明后用途保活到所有者
  `ConfirmUseReset`；在飞提交存在时 `ConfirmUseReset` 一律 Rejected / `in-flight-submission`；
  `SetUseResubmittable(false)` 的一次性命令单元才「证明即退休」（active 0 / `Retired`）。
- **只登记不提交的相位**收尾须先 `End()` 再 `ConfirmUseReset`，否则状态门拒绝。

## 4. 验证

### 4.1 真机用例 `TestModelIndirectUsesGPU`（`src/ecs/tests/TestModelIndirectUsesGPU.cpp`）

真实设备（AMD Radeon RX 6700 XT）+ Khronos 校验层，6 相位 **176 项断言**：

| 相位 | 内容 |
| --- | --- |
| MI-1 | 参数门与状态门（4 个 reason 字面量、Begin 前登记被拒且槽位不变） |
| MI-2 | 批级聚合登记与同键去重（三键 Read、`reuse_count >= 1`、无关身份不混叠） |
| MI-3 | 缺省容忍（部分批 / 全空批均 Ok 且 `refused == 0`） |
| MI-4 | 3 轮提交-证明-收敛-读回闭环（`FillBuffer` → barrier → `vkCmdCopyBuffer` → `Map` + `InvalidateMapped` 逐字比对） |
| MI-5 | 在飞保活（`ConfirmUseReset` Rejected / `in-flight-submission`） |
| MI-6 | 一次性命令单元自动收敛 |

### 4.2 源码钉 BO-34（`TestBufferHandleLifecycle::TestModelIndirectUseContract`）

7 组钉（34a–34g）：头文件声明与闩、全部 reason 字面量与门次序、`Recording` 状态门、
唯一 `RecordResourceUse` 调用点与委托、`owners[4]` 四类来源、空指针 continue 与首个失败语义、
生产调用点存在且**先于** `PushRootAddresses`、warn-once 条件与闩置位。

同时修正 BO-32 的一处计数：`cmd->GetUseSet()` 由 1 处变为 **2** 处（ICB / 模型数据各一处），
批路径仍不得各自开集合。新增身份入口必须同步此数。

### 4.3 矩阵

`build` 与 `build-bridge` × `Debug`/`Release` 共 4 配置，每配置 3 条测试
（`TestModelIndirectUsesGPU` / `TestBufferHandleLifecycle` / `TestMainDrawUsesGPU`）全绿，
证据见 `scripts/ci/evidence/rh6-model-indirect.json`。改动含公共头，故 build-bridge 必跑。

## 5. 诚实边界（本节点**没有**证明的事）

1. **不执行真实 mesh draw**：仓库内无 `.spv` 产物，台架不发起
   `vkCmdDrawMeshTasksIndirectEXT`；证明的是「登记 → 凭据 → 证明 → 收敛」链，
   与 `rh6-main-draw` / `rh6-compute` 同构。着色器正确性属既有渲染验收范围。
2. **L2W 变换表的非空路径未真机覆盖**：`BufferManager` 构造函数 private 且仅
   friend `GraphModuleManager`，台架取不到真实变换缓冲，`GetTransformDataBuffer()` 返回空，
   故 MI 相位覆盖的是**缺省分支**；非空分支由 BO-34 源码钉代偿。
3. **生产路径只编译验证**：`Render()` 的接线由 BO-34 钉住结构与次序，未在真机跑整帧
   mesh 绘制；上传 Write 与登记 Read 若落在同一命令单元，Read 会被预检拒（同键涉及写即独占），
   届时表现为 warn-once 告警而非绘制中断——该组合仍待真机确认。
4. **提交口径**：本节点分 3 个提交落地（M1 `f63355e98` 头 + cpp 登记 seam；
   M2 `834f63b06` 生产接线；M3 `621cfbabc` 真机用例 + BO-34 + CMake 注册）。
   证据门禁要求「单个 commit 修改每一个声明的 source」，故 `sources` 声明的是基准提交
   `621cfbabc` 实际修改的 3 个文件；M1/M2 的两个文件与其提交 SHA 在证据 `notes` 与
   `acceptance` 中逐条列明，且同样被上述 4 配置矩阵构建与测试覆盖。

## 6. 后续

按任务图顺序：`rh6-shadow` → `rh6-offscreen` → `rh6-coverage-gate`。
出界项 `rh6-cluster-bare-cb-migration`（GPUCullSystem 5 个未登记句柄与裸命令缓冲路径）保持不变。