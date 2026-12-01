# 资源同步范围模型契约（S2）

本文是 `SyncResourceRegistry` 与 `SyncPlanBuilder` 的对外契约。S3 只**消费**这里的类型与语义，不改动它们；如需扩展，先改本文再改代码。

代码位置：

| 文件 | 内容 |
|---|---|
| `inc/hgl/vk/SyncResourceRegistry.h` | 身份与资源描述 |
| `inc/hgl/vk/SyncPlan.h` | 声明、段、barrier 计划、失败状态 |
| `src/ecs/tests/TestSyncPlan.cpp` | 22 个可执行用例，是本文的可验证副本 |
| `src/ecs/tests/TestSyncAutomatic.cpp` | 附件接管边级断言（S4） |
| `src/ecs/tests/TestSyncShadowContrast.cpp` | 计划 vs 实际对照（S3） |

本模型是**纯 CPU** 的：不提交 Vulkan 命令、不访问设备、不推断 shader 访问。

---

## 1. 身份

```text
SyncResourceHandle { index, generation, device_generation }
```

- `index` 是槽位，可被复用；**身份由三元组共同确定**。
- `generation` 在同一槽位每次分配时递增；`Destroy` 也递增，因此旧 handle 立即失效。
- `device_generation` 由 `SetDeviceGeneration` 提升；旧 handle 一律失效。
- 原生 `VkImage` / `VkBuffer` 数值（`SyncResourceDesc::native`）只用于填 barrier 字段与日志，**不参与匹配**。
- 销毁后 `Get` 返回空、`IsValid` 为假；规划器必须把这种引用报成 `StaleHandle`。

资源描述（登记时确定，之后只读）：

| 字段 | image | buffer |
|---|---|---|
| `full_aspect` | 全部可用 aspect | — |
| `mip_count` / `layer_count` | 完整范围，用于边界校验 | — |
| `byte_size` | — | 归一化上界 |
| `format` | 用于 aspect 合法性判断 | — |

---

## 2. 范围

| 类型 | 表示 | 交集判据 |
|---|---|---|
| image | `aspect` + `[base_mip, +level_count)` + `[base_layer, +layer_count)` | `aspect` **完全相等**，且 mip / layer 两轴分别重叠 |
| buffer | `[offset, offset+size)` | 一维区间重叠 |

归一化：`buffer_size == 0` 表示 `[offset, byte_size)`，登记与声明都不得把 `VK_WHOLE_SIZE` 泄漏到段里。

`aspect` 不做 depth/stencil 拆分：声明里的 aspect 若不是资源的子集，或与已有段不同，都返回 `UnsupportedAccess`，而不是猜一个拆分方式。

---

## 3. 段

每个资源维护一组**互不重叠**的段。一次声明到达时：

1. 用声明的矩形对现有段做交集，重叠部分**切出来**参与迁移，余下的部分原样保留（image 一分为最多 4 块，buffer 一分为最多 2 块）。
2. 声明范围内没有任何段覆盖的"空洞"按资源的**初始状态**建段。
3. 空洞段与既有段一起参与第 4 步，因此全新资源的第一条声明同样会产生 barrier。

段状态：

| 字段 | 含义 |
|---|---|
| `layout` | 段当前布局（buffer 恒为 `UNDEFINED`，不参与判断） |
| `writer_stage/access/use` | 最近一次写者；`use = 0xFFFFFFFF` 表示"初始状态"这个隐含写者 |
| `reader_stage/access` | 自上次写以来的读者**并集**，被写消费时清空 |
| `last_pass` | 最近一次触碰该段的 pass，用于同 pass 冲突检测 |

硬上限 `kMaxRangeSegmentsPerResource = 64`：超限返回 `RangeFragmented`，并把该资源已产生的 barrier **全部撤回**（`DropBarriersFor`）。不做静默粗化——要么完整规划，要么完全交给人工路径。

扁平存储：段表是一个 `ValueArray<Segment>`，每个资源持有 `[seg_begin, +seg_count)` 切片；垃圾切片超过 `2×存活数 + 512` 时整体压缩。

---

## 4. 依赖派生

对每次声明，与命中的每个段比较：

| 条件 | 原因位 | src 掩码 |
|---|---|---|
| 读 且 段有写者 | `RAW` | 写者的 stage/access |
| 读 且 段无写者 | 无（RAR） | — |
| 写 且 段有读者并集 | `WAR` | 写者 ∪ **全部读者** |
| 写 且 段有写者 | `WAW` | 写者（∪ 读者，若有） |
| `layout` 不同 | `Layout` | 写者 ∪ 读者（若有） |
| 写者/读者掩码含 `ALL_COMMANDS` 或 `MEMORY_READ/WRITE` | `Conservative` | 原样保留 |

硬规则：

1. **可见性不继承**。`compute write → fragment read → compute read` 中第二个读者仍拿自己的 `RAW`；不允许"发过一次就跳过"。
2. **不能只保留最后一次读**。`WAR` 的 src 是自上次写以来所有读者的并集；一个读者在写者之前必须先 retire。
3. **RAR 不产生 barrier**，但读者要累积；layout 变化时为 `Layout`，src 取读者并集。
4. **顺序**：同 pass 内按声明顺序处理；同一范围在同一 pass 内声明两个不同 layout 直接 `IncompatibleLayoutInPass`，不采用"最后一条生效"。
5. **丢弃（R1 修订）**：`discard = true` 只说明**旧内容不需要保留**，它**不证明**前序访问已经结束。因此 discard 仅免除**旧数据可见性**（`srcAccessMask = 0`、`oldLayout = UNDEFINED`），**不免除执行顺序**：已知写者仍产生 `WAW`、已知读者仍产生 `WAR`（`srcStageMask` 保留前序前沿），原因中叠加 `Layout`。discard 同时**不再绕过来源校验**：未声明初态（新建/外部同步凭据）的资源即使 discard 写也报 `UnknownInitialState`——"内容可丢弃"不等于"从未被使用"；`discard` 与读意图自相矛盾，报 `UnsupportedAccess`。这条同时用于 buffer（例如每帧先 `FillBuffer` 清零的 cull 缓冲）。
6. **初态只在"段为空"时要求**：`UnknownInitialState` 的判据是"该资源此范围内还没有任何段、且未声明初态"，与是否 discard 无关。真新建资源须声明无历史初态（`stage = NONE`）才获得"无前驱"的豁免。`discard` 建段之后，同一 pass 里紧跟的普通读/写已经处在已知状态（段里的写者就是当前状态），不应再被拒绝。

barrier 字段映射：

- image → `VkImageMemoryBarrier2`，`subresourceRange` 取该段的精确矩形。
- buffer → `VkBufferMemoryBarrier2`，`offset/size` 取该段的精确区间。
- `producer_use` 指回产生写者的声明下标（初始状态为 `0xFFFFFFFF`），`consumer_use` 是当前下标。S3 用它做"建议 vs 实际"的对照。

---

## 5. 失败状态

| 状态 | 触发条件 | 调用方应做 |
|---|---|---|
| `Ok` | 全部声明可规划 | 采用计划 |
| `UnknownInitialState` | 该范围还没有任何段，且未提供初始状态，或资源被标为 external | 保留人工 barrier，不接管 |
| `StaleHandle` | 代际/设备代际不符，或已销毁 | 丢弃该资源的状态，不沿用旧计划 |
| `InvalidRange` | mip/layer/buffer 区间越界、长度 0、加法溢出 | 声明错误，需修正 |
| `InvalidStage` | `stage == NONE` | 声明错误 |
| `InvisibleLayoutTransition` | 声明的目标 layout 为 `UNDEFINED` | 声明错误 |
| `IncompatibleLayoutInPass` | 同一 pass 同一范围两个 layout | 声明冲突 |
| `RangeFragmented` | 段数超过 64 | 放弃该资源，全部走人工 |
| `TooManyBarriers` | barrier 数达到 8192 | 计划不完整 |
| `UnsupportedAccess` | aspect 不是资源子集，或与段 aspect 不一致 | 不支持，不接管 |

失败不中断其余资源：`GetFailures()` 逐条给出 `use_index` 与 `status`，`Build()` 返回**首个**非 Ok 状态。被 `RangeFragmented` 的资源后续声明静默跳过，且其全部 barrier 已撤回。

---

## 6. 确定性与容量

- `Build()` 幂等：每次从初始状态重算，同一输入两次调用产生逐字段相同的 barrier 序列（测试用例 19）。
- 上限：`kMaxSyncPlanUses = 4096`、`kMaxSyncPlanBarriers = 8192`、每资源 64 段。
- `AddUse` 超过 4096 条直接返回 false（不静默截断）。

---

## 7. HZB buffer 依赖盘点（S5-A 门槛）

HZB 是**单 buffer**（`hzb_depth_buffer_`，`SHADER_DEVICE_ADDRESS_BIT`），cull shader 经 device-address 隐式采样，因此写入与读取都不在 Vulkan 层的资源列表里，只能通过人工声明表达。

### 7.1 写者

| 位置 | 通道 | 区间 | stage / access |
|---|---|---|---|
| `HZBearlyBuild`（`RecordHZBReduction`） | compute | 整 buffer（逐 mip 写） | `COMPUTE` / `SHADER_WRITE` |
| `HZBFinalBuild`（`RecordHZBReduction`） | compute | 整 buffer（逐 mip 写） | `COMPUTE` / `SHADER_WRITE` |

每次构建都**整链重写**全部 mip → 旧内容被完全覆盖。

### 7.2 读者

| 位置 | 通道 | 读的是 | 时序 |
|---|---|---|---|
| `MainLateCull` | compute | HZBearly 的结果 | 同帧、`HZBearlyBuild` 之后 |
| `MainEarlyCull`（下一帧） | compute | HZBFinal 的结果 | **跨帧** |
| cull 诊断 / readback | compute / transfer | buffer 任意区间 | 帧内任意（读回路径） |

### 7.3 依赖分类

| 边 | 类型 | 现有同步 | S5 处置 |
|---|---|---|---|
| HZBearly 写 → MainLateCull 读 | 同帧 RAW | HZB 后置 barrier（`COMPUTE→ALL_COMMANDS`）+ cull 全局 memory barrier | **接管**：per-buffer RAW |
| HZBFinal 写 → 下帧 MainEarlyCull 读 | 跨帧 RAW | 同上的 `ALL_COMMANDS` 覆盖到下一帧提交 | **接管**：跨帧初态 + RAW |
| HZB 逐 mip（mip N-1 写 → mip N 读） | intra-pass RAW | `RecordHZBReduction` 循环内 barrier（`:1147`） | **保留**，不并入 pass 间 |
| HZB 构建前（避免与上帧读者/写者冲突） | 同帧 / 跨帧 WAR/WAW | 前置 barrier（`:1101`，`ALL_COMMANDS→COMPUTE`） | **保留** |
| cull 读 HZB 前的全局 memory barrier | 全局 | cull 内 `MemoryBarrier2`（覆盖 device-address） | **保留**（其余 device-address 仍需要） |

### 7.4 首帧特例

门控用 `hzb_initialized_`：只有它为真时 cull 才真正采样 HZB（与 `GetHZBDepthAddress()` 同源），此时才声明 HZB 读。**不能用** `depth_rendered_frames_ >= 1` 代替——那个计数器早一帧满足，会在 HZB 尚未写出结果时就声明读，导致每帧计划因缺少写者而整帧失败并回退 legacy（HZB 边从未被接管）。

于是首帧：cull 不声明 HZB 读、不产生 HZB 依赖；HZB buffer 真新建 → 须声明无历史初态（`stage=NONE`），首次 discard 写无前驱（0 条 barrier，见 §4.5 R1）。之后每帧的写都需要与上帧读者/写者结算。

### 7.5 不接管的部分

#### 7.5.1 cull → graphics indirect：边已存在，但是手动的

先把消费者定位清楚（此前只知道"某处会读"，不知道是谁）：

| 环节 | 位置 | 事实 |
|---|---|---|
| 批对象持有命令缓冲 | `GPUCullSystem.cpp:3005` | `batch->icb_mesh_tasks = indirect_commands_buffer_` |
| graphics 侧读取 | `PipelineMaterialRenderer.cpp:110`（`ProcIndirectRender`） | `cmd_buf->DrawMeshTasksIndirect(icb_mesh_tasks->GetVkBuffer(), first*stride, cmd_count)` |
| 读取阶段 | Vulkan 规范 | `VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT` / `VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT` |

所以主帧**确实**存在 `COMPUTE WRITE → DRAW_INDIRECT READ` 这条边，且它**不是**只靠"全局 `MemoryBarrier2` 顺带覆盖"。两处都显式写了它：

```text
GPUCullSystem.cpp:2465  （RecordInlineMainCull 路径）
GPUCullSystem.cpp:2868  （Update 路径）
  MemoryBarrier2(src = COMPUTE_SHADER | SHADER_WRITE,
                 dst = DRAW_INDIRECT | ALL_GRAPHICS,
                 dstAccess = INDIRECT_COMMAND_READ | SHADER_READ | SHADER_WRITE)
```

外加同缓冲的 per-buffer barrier（`GPUCullSystem.cpp:2376`、`:2828`，两处都是 `FillBuffer` 清零后的 `TRANSFER_WRITE → COMPUTE SHADER_READ|WRITE`）。

因此 S5 之后这一项的真实状态是：**边已被手动表达、语义正确、但不在计划里**。计划目前只声明的这块 buffer 的**写侧**（`GPUCullSystem.cpp:901`，`COMPUTE` / `SHADER_READ|SHADER_WRITE`），读侧（`DRAW_INDIRECT`）没有对应声明，所以规划器看不到 `compute → graphics` 这条依赖。

**为什么不现在迁移**（记录，不硬修）：

1. 写侧用的是 `discard = true`（每帧先 `FillBuffer` 清零）。一旦声明 graphics 读，规划器就要为"上一帧 graphics 读 → 本帧 discard 写"决定 WAR 是否成立；而 `indirect_commands_buffer_` 是**单实例、非帧槽**，这条跨帧 WAR 的正确答案取决于帧间 fence 的实际等待点，需要独立验证。
2. 该边横跨 compute → graphics 两个阶段，且 `ALL_GRAPHICS` 同时覆盖 shader 读（BDA 表），拆成 per-buffer 边要把"命令读"与"BDA 读"分开论证。
3. 属于 S7「逐域扩大覆盖」的评估范围：先补用例与边界，再迁移。

结论上限：这条边**不计入**"无人管辖"，而是计入"手动表达、未进计划"。在盘点表里应标 `manual-observed`，不是 `manual-unobserved`。

#### 7.5.3 discard 写的跨帧 WAR（T6，R1 已修）

要把这条边搬进计划，必须先回答一个问题：**上一帧 graphics 读 → 本帧 `discard` 写** 这条 WAR 需不需要。

R1 的答案是：**只要前序读者是已知的（已声明/已记录），WAR 就必须存在**——discard 免除的是旧数据可见性，不是执行顺序。`TestSyncPlan` 用例 23 现在把这一语义钉住（同时给出对照）：

| 场景 | 初始状态（上一帧收尾） | 本帧声明 | 规划器产出（R1） |
|---|---|---|---|
| (a) discard 写 | `DRAW_INDIRECT` / `INDIRECT_COMMAND_READ` | `COMPUTE` / `SHADER_WRITE`，`discard=true` | **1 条 buffer WAR**：`srcStage=DRAW_INDIRECT`，`srcAccess=0` |
| (b) 同样的初始状态，非 discard 写 | 同上 | 同上，`discard=false` | **1 条 buffer WAR**：`srcAccess=INDIRECT_COMMAND_READ` |

R1 之前 (a) 是 **0 条 barrier**——那是 `discard` 的旧定义（§4.5 原文）在吞掉一条真实需要的执行顺序边。现在两种场景都产出 WAR，唯一差别是可见性位，缺口回到**声明侧**：

- 上一帧的 graphics 读**必须被声明或回写进跨帧状态**，规划器才知道有读者。当前 `indirect_commands_buffer_` 的读侧（`DRAW_INDIRECT`）仍未进计划（§7.5.1），由手动 barrier 表达（`manual-observed`）。
- "1 帧间隔够不够"依旧取决于 submit 与下一帧录制之间的实际等待点（§10.4）；R1 保证**一旦声明了读者，WAR 不会被 discard 吞掉**，不保证未声明的读被凭空发现。

因此：`indirect_commands_buffer_` 写声明保持 `discard`（语义上确实不需要旧内容），跨帧读侧的迁移结论见 §7.5.4（R4：显式拒绝接管，修复菜单待 GPU 验收阶段择一验证）。

#### 7.5.2 part_history：双缓冲 ping-pong，边是单向的

part_history 不是"无人管辖"，而是**由它自己的 ping-pong 状态机管辖**。时序如下（全部已核对）：

| 环节 | 位置 | 事实 |
|---|---|---|
| 缓冲数量 | `PartHistoryVisibilityBuffer.cpp:134`（`for i<2`） | **两块**，`GPUCullSystem.PartHistory[0]` / `[1]`，均带 `SHADER_DEVICE_ADDRESS` |
| 索引翻转 | `PartHistoryVisibilityBuffer.h:64`（`GetWriteIndex`）、`.cpp:70`（`Commit` 里 `read_index ^= 1u`） | `write = read ^ 1`；只有 `write_contents_produced` 时才翻转 |
| 每帧清零写 | `GPUCullSystem.cpp:2333` → `RecordClearWriteBuffer`（`:185`） | 仅 `TwoPhaseEarly`；`FillBuffer` 整块除 header + `TRANSFER_WRITE → COMPUTE_SHADER_READ\|WRITE` |
| 清零后产出 | `GPUCullSystem.cpp:2476` → `MarkWriteContentsProduced`（`:209`） | 仅 `TwoPhaseLate`；标记"内容已写出" |
| 读侧地址 | `GPUCullSystem.cpp:1947` | `arena.part_history_read_addr`（BDA，隐式读），配 `:1949` 的 `history_flags` |
| 帧末提交 | `WorldRenderRunner.cpp:1455` → `CommitPartHistoryFrame`（`GPUCullSystem.cpp:475`） | 用 `submit_ok`；失败则不翻转（`.cpp:223` 早退） |
| 失效 | `GPUCullSystem.cpp:462`（`InvalidateHistory`） | `DebugViewMode::CullIdentity` 时不发布，直接失效 |

**依赖方向**：帧 N 读 A、写 B，提交后 `read=B / write=A`；帧 N+1 读 B、写 A。因此"被写的块"正是"上一帧被读的块"——WAR 间隔只有 **1 帧**，而 ping-pong 深度是 2。

**计划里只有一半**：S3 声明的是**写侧**（`GPUCullSystem.cpp:847` 取 `GetWriteBuffer()`，`discard = true`）。读侧是 BDA 隐式读，没有声明。所以规划器看到的是"每帧对某一块做 discard 写"，看不到"上一帧读过它"。

**为什么现在不接管**（记录，不硬修）：

1. `discard = true` 在这里是正确的语义（内容要被整块重写）。R1 之后 discard **不再吞掉 WAR**——只要上一帧的读被声明/回写进跨帧状态，规划器就会发出纯执行顺序的 WAR（`srcAccess=0`）。当前缺口在**读侧未声明**：读是 BDA 隐式读，规划器看不到"上一帧读过它"，所以这条边仍不在计划里。"1 帧够不够"取决于 submit 与下一帧录制之间的实际等待点。
2. 读侧是 BDA，声明它需要与 `history_flags` 的门控保持一致（历史无效的帧不读），否则会出现"声明了不存在的读"。
3. 属于 S7「逐域扩大覆盖」：先补 ping-pong 时序用例（含提交失败、视图切换失效），再迁移。

结论上限：当前危险区由**双缓冲 + 同队列执行顺序**承担，不由计划承担；这一点**未经运行时证明**，记为 UNKNOWN（见盘点表 U8）。在盘点表里标 `manual-observed`。

#### 7.5.4 U8 跨帧读写证据表（R4，CPU 侧）

按清单要求逐环节记录（全部已核对代码）。引擎只有一个参与渲染的 `VkQueue`（graphics 家族）：设备最多创建 2 个队列，第 2 个（纯 transfer）仅供 `GpuUploadQueue` 的 staging DMA（`src\SceneGraph\module\GpuUploadQueue.cpp:326`），`GPUCullSystem` 甚至硬断言 cull 队列必须是 graphics 队列（`src\ecs\support\cull\GPUCullSystem.cpp:2204-2208`）。因此两条 U8 边都不涉及跨队列，问题收敛为**跨 submission 的帧间依赖**。

**帧间等待链**（每帧顺序）：

| 环节 | 位置 | 事实 |
|---|---|---|
| 帧 F 录制起点 | `VKSwapchainRenderTarget.cpp:127`（`slot.queue->WaitLastSubmitFence()`） | 每槽队列只有 1 条 fence（`SwapchainModule.cpp:273`，slot_count=image_count）→ 等待的是**本槽上次提交**＝帧 `F−image_count` 的 fence，不是帧 `F−1` |
| image 级补充 | `VKSwapchainRenderTarget.cpp:184-199` | 仅当该 image 的上一个持有者是**别的槽队列**时才再等它的 fence；轮转步调一致时不触发 |
| image_count 下限 | `SwapchainModule.cpp:35-36`（`image_count<3 → 3`） | 在途深度 ≥3 帧 ⇒ 帧 F 与帧 F−1 的 GPU 执行**可以重叠** |
| 提交 | `VKQueue.cpp:333-335`（`vkQueueSubmit2(..., fence)`） | 同队列按提交顺序**开始**，不保证**完成**顺序即无重叠 |
| 历史翻转 | `WorldRenderRunner.cpp:1482-1497` → `GPUCullSystem.cpp:475` → `PartHistoryVisibilityBuffer.cpp:62-75` | 仅在真实 queue submit 成功后翻转（R2/R3 已修）；这是 CPU 状态证明，不是 GPU 退休证明 |

**资源证据**：

| 资源 | 写侧 | 读侧 | 现存 barrier 覆盖 | 跨帧边缺口 |
|---|---|---|---|---|
| `PartHistory[0..1]`（`GPUCullSystem.PartHistory[i]`，持久，2 块） | 帧 F：`GetWriteIndex()=read^1`（`.h:64`），`FillBuffer` 清零（`PartHistoryVisibilityBuffer.cpp:185-207`，仅 TwoPhaseEarly）+ compute 写（`:2474-2477` 标记产出） | 帧 F：cull compute 经 BDA `arena.part_history_read_addr`（`GPUCullSystem.cpp:1947`），隐式读、**未声明** | 同 submission 内：`TRANSFER→COMPUTE`（`.cpp:199-205`）、`ALL_COMMANDS→…`（`GPUCullSystem.cpp:2325-2330`） | 帧 F−1 读 buffer k → 帧 F 写 buffer k（间隔 1 帧）：**无 barrier、fence 距离不足**（见上）→ WAR 未证明。反向 RAW（帧 F−1 写 buffer k′ → 帧 F 读 k′，k′=F−1 槽）同样间隔 1 帧、同样无跨 submission 屏障 → **WAR 与 RAW 双向都未证明**；flip 只说明 CPU 已轮换，不说明 GPU 已退休 |
| `indirect_commands_buffer_`（持久单实例，`GPUCullSystem.cpp:1232-1242`；按 stream 分区 `:723-727`） | 帧 F：`FillBuffer`+compute 写（`:2373-2380`，discard 声明 `:894-906`） | 同帧：`DrawMeshTasksIndirect`（`PipelineMaterialRenderer.cpp:110-113`，同 cmd buffer）；**跨帧**：帧 F−1 的 DrawMeshTasksIndirect 读 stream 区 | 同 submission 内：`COMPUTE→DRAW_INDIRECT|ALL_GRAPHICS`（`:2465-2470`）；standalone 路径另有 `WaitForCullSlot` fence 环（`:2228`，8 深） | 帧 F 的清零写 vs 帧 F−1 的 indirect 读：不同 submission、fence 距离不足 → WAR 未证明；`DRAW_INDIRECT/INDIRECT_COMMAND_READ` 读侧**从未声明** |
| shadow 路径 | `WorldRenderRunner.cpp:817-824`：shadow scope 不注册 cull pass；历史 commit 跳过（`:1482`） | 同一批 buffer、同队列；shadow 用 indirect 的 `Shadow` stream 区，且由**主帧**的 SinglePhase 循环写出（`GPUCullSystem.cpp:2346-2352`） | 与主路径共享上表 barrier | 与主路径同构，无额外边 |

**判定（拒绝接管，维持 UNKNOWN=U8）**：分析证明——在 `image_count≥3` 的现行等待链下，**没有任何 fence/semaphore/barrier 保证帧 F−1 的 part-history 读或 indirect 读在帧 F 的清零写开始前已退休**。R1 保证的是"一旦读被声明，WAR 不会被 discard 吞掉"；而这里读侧本身未声明（BDA 隐式读）。同队列 FIFO 只约束开始顺序，不能替代执行依赖证明（清单 §R4 明文）。内容侧仅靠 `GenerationMatches`/`history_flags` 兜底（撕裂读到 gen=0 条目会被拒绝），**这只限制后果，不消除数据竞争**。因此本项**显式拒绝由计划接管**，保留全部手动/清零 barrier（不删除，符合"证据完整前不删屏障"）。

**修复菜单**（后续 GPU 验收阶段择一验证）：

1. 历史环扩到 `image_count+1` 块并让写槽绑定帧槽： WAR 间隔 ≥ image_count，被现行 fence 链直接覆盖（改动最小、无串行化代价）。
2. 帧 F 的 submission 追加对帧 F−1 timeline lane 的等待（引擎已有 lane 机制，`WorldRenderRunner.cpp:1218-1220`）：语义等价于把在途深度钳到 1 帧，代价是主链串行。
3. 把 part-history 读（受 `history_flags` 门控）与 `DRAW_INDIRECT` 读声明进计划，配合 1/2 的等待点后由 R1 语义自动发 WAR——注意声明本身**不构成** GPU 保证，必须与 1 或 2 组合。

### 7.6 S5 结论：HZB 后置屏障保留

S5 把 cull 的 HZB 读纳入计划后，同帧/跨帧两条 HZB 边都由 per-buffer barrier 表达（`COMPUTE WRITE → COMPUTE READ`）。但 HZB 还有第二个消费者：

| 消费者 | 通道 | 是否被计划覆盖 |
|---|---|---|
| cull shader（device address） | compute | ✅ `COMPUTE → COMPUTE` |
| `DebugCaptureQueue::ProcessBuffer`（诊断捕获） | **transfer 读回** | ❌ 计划不覆盖 transfer |

因此 `RecordHZBReduction` 的 HZB 后置屏障（`COMPUTE → ALL_COMMANDS`）**保留**：它是唯一能同时表达 transfer 读回的屏障。删除它会破坏诊断捕获路径。重复覆盖（计划边 + 后置屏障）对 cull 无害。

这条结论按迁移计划的原则得出："未查明的消费者保留旧屏障 + 标注"，不是遗漏。

## 8. 接入点与阶段状态

S3/S4 需要做、而本模型**不**做的事（S4 已接管附件 image，buffer 仍待 S5）：

1. 把 `Texture2D*` / `VkBuffer` 映射到 `SyncResourceHandle`（S3 已完成；`FramePassScheduler` 持有 registry 与映射）。
2. 把 `FramePassScheduler` 的 `TextureUse` / `BufferUse` 转换成 `SyncResourceUse`，并补齐 `pass_index` / `order`。
3. 在 `legacy` 模式下完全不调用本模型；`shadow` 模式下只比较计划与实际发出的 barrier，不发新命令。
4. 对 `RangeFragmented` / `UnknownInitialState` 的资源整体回退到人工路径，不做部分接管。

本模型保证：**同样的声明序列，同样的计划**；不保证"最少 barrier"——保守项会被显式标记。

### 8.1 阶段状态（S7 收尾）

| 阶段 | 范围 | 状态 |
|---|---|---|
| S0 | 盘点与基线 | 完成 |
| S1 | 唯一提交点 + SyncTrace 骨架 | 完成 |
| S2 | registry + 纯 CPU 规划器 | 完成 |
| S3 | shadow 对照（只对照不发命令） | 完成 |
| S4 | 附件 image 接管（`vksyncauto`） | 完成 |
| S5 | HZB buffer 写/读边接管 | 完成（后置屏障按 §7.6 保留） |
| S6 | DebugBridge `get_sync_trace` + MCP 审计 | 完成 |
| S7 | 逐域评估 + 四态盘点 + 回退语义 | 完成 |

**能力边界（本模型明确不做）**：跨队列所有权转移（§9.1）、fence/读回进入模型、逐 shader 访问反射（U1）、HZB 逐 mip 区间细化（U3）。

---

## 9. S7 域评估：剩余路径为什么不在本模型内

S4/S5 接管了主帧里**同队列、单事务**的两类资源（附件 image、HZB buffer）。剩下五个域逐一评估如下。评估判据只有一条：**该路径是否属于本模型的适用前提**——同一队列、同一事务边界、资源布局由本模型独占管理。

### 9.1 能力边界：本模型不处理跨队列

`SyncPlanBuilder` 的段模型只有 `srcStageMask / srcAccessMask / oldLayout` 三要素，没有 `srcQueueFamilyIndex / dstQueueFamilyIndex`。它因此表达不了 queue ownership release/acquire，也表达不了"同一 buffer 在两个队列上各有历史"。

这不是遗漏，是刻意的最小化：一旦引入所有权转移，每个资源的"当前所有者队列"就成了新的跨帧状态，且必须在转移点做 acquire 等待，模型复杂度与出错面都会跳一个量级。S7 明确**不做**跨队列，凡跨队列的路径一律保留手动同步。

### 9.2 shadow / offscreen：同队列，但生命周期独立

| 事实 | 位置 |
|---|---|
| cull 走 `GPUCullSystem::Update`（硬编码 `CullPhaseMode::TwoPhaseEarly` + `CullOutputStream::Shadow`） | `GPUCullSystem.cpp:2522` 起 |
| 该路径自建命令缓冲 `cull_cmds_[batch_slot]`（`:2557`），自己等待 `WaitForCullSlot`（`:2562`），自己提交（`cull_queue_->Submit`，`:2922`） | 同上 |
| 主视图 cull 走 `RecordInlineMainCull`，接受调用方传入的 phase | `:2244` |

**为什么不迁移**：`Update` 的主循环不经过 `FramePassScheduler`——它没有 pass 序列、没有 `Use*` 声明、也没有计划可挂。要迁移必须先把 shadow cull 改造成 scheduler 的一个 pass；那是渲染架构改动，不是同步迁移，会同时改变提交时机与帧槽策略。

**结论**：`manual-observed`。手动屏障保留，消费点已查明（表 5 U5）。

### 9.3 Debug View：独立 blit pass

| 事实 | 位置 |
|---|---|
| src/dst 两张 image 一批 2 条 barrier（blit 前） | `DebugViewPass.cpp:346`（barrier 数组在 `:315`） |
| src 转 SAMPLED、dst 转 PRESENT_SRC（blit 后） | `DebugViewPass.cpp:385` |

**为什么不迁移**：Debug View 是诊断通道，只在 `debugbridge` 打开时运行，且它的布局转换是"一次性、成对、随 blit 走"的——没有跨帧依赖，也没有多处声明需要协调。把它接入规划器只增加一条恒定的边，收益为零。

**结论**：`manual-observed`。

### 9.4 上传：buffer 同队列，image 跨队列

| 路径 | 队列 | 位置 |
|---|---|---|
| `RenderBufferUploadSystem` 上传后全局 `MemoryBarrier2`（`ALL_TRANSFER → ALL_GRAPHICS|…`） | 主 graphics queue | `RenderBufferUploadSystem.cpp:83` |
| image 上传（Transfer DMA 后端） | **专用 transfer queue** `GpuUploadTransferQueue`（`:326`） | `GpuUploadQueue.cpp:692`、`:750` |
| image 上传（Graphics 后端） | 主 graphics queue | `GpuUploadQueue.cpp:912`、`:993` |
| buffer 上传 | 两条后端各一套 | `GpuUploadQueue.cpp:1162`、`:1179` |

后端选择在 `:369-386`：有 transfer family 且是纯字节拷贝 → DMA，否则回落 graphics。跨队列路径用 **fence 等待**衔接（`transfer_queue_->WaitLastSubmitFence()`，`:609`），不做所有权转移。

**为什么不迁移**：
- buffer 上传那条是"上传后对所有图形阶段可见"的粗屏障，属于 §9.1 之外的另一种情况——它是**全局内存屏障**，覆盖的消费点没有逐项枚举（U2 同类），迁移的前提是先枚举。
- image 上传跨队列，直接落在 §9.1 的能力边界外。

**结论**：`manual-observed`（buffer 上传）/ `manual-observed`（image 上传，含跨队列原因）。

### 9.5 纹理 mip：随上传走，逐 mip 链

| 事实 | 位置 |
|---|---|
| `GenerateMipmaps` 逐层 blit，每层前后各一条 image barrier | `GenMipmaps.cpp:41`、`:56`、`:68` |
| 调用方可能是 transfer cmd buffer 或 graphics cmd buffer | `GpuUploadQueue.cpp:937`；`:1113` 决定 `via_transfer` |
| 其他上传入口各自带 barrier | `TextureManager2DArray.cpp:225`、`TextureManagerTransfer.cpp:35`、`:57` |

**为什么不迁移**：mip 生成是**同一资源内部的逐层依赖链**，与 HZB 逐 mip 结构同类（§7.3）。S5 已确定 HZB 的内部链保留手动，mip 生成是同一判断：内部序列由录制者掌握最清楚，外层 pass 已声明整资源写不得吞并内部屏障。

**结论**：`manual-observed`。

### 9.6 readback：跨队列 staging

| 事实 | 位置 |
|---|---|
| 目标 image 转入 `TRANSFER_SRC` | `VKTextureReadback.cpp:181` |
| 读回后恢复布局 | `VKTextureReadback.cpp:194` |
| buffer 读回（已收敛到唯一提交点） | `VKBufferReadback.cpp:59`（S1-4 已改走 `cmd->PipelineBarrier2`） |

**为什么不迁移**：读回是 CPU 侧同步点（staging + Map），生命周期在帧事务之外，且 buffer 读回与 transfer 队列关联。S7 不引入 fence/读回进模型（§4.1 的硬约束）。

**结论**：`manual-observed`；buffer 读回因已收敛到唯一提交点，可计入 wrapper 覆盖（表 5 U7）。

### 9.7 汇总

| 域 | 队列模型 | 结论 | 迁移前置条件 |
|---|---|---|---|
| 附件 color/depth | 同队列单事务 | **auto**（S4） | — |
| HZB buffer 写/读 | 同队列单事务 | **auto**（S5） | — |
| cull indirect / BDA | 同队列，`ALL_GRAPHICS` 侧未枚举 | `manual-observed`（indirect）/ `manual-unobserved`（BDA） | U2 枚举完成 |
| cull HZB 内部（逐 mip、前置、后置） | 同队列 pass 内 | `manual-observed` | 诊断捕获改走声明（§7.6） |
| shadow/offscreen cull | 同队列，独立生命周期 | `manual-observed` | shadow cull 改造成 scheduler pass |
| Debug View blit | 同队列，一次性 | `manual-observed` | 无收益，不计划 |
| buffer 上传 | 主队列，全局屏障 | `manual-observed` | 消费点枚举（同 U2） |
| image 上传 | **跨队列**（transfer DMA） | `manual-observed` | 模型支持所有权转移（不做） |
| 纹理 mip 生成 | 随上传队列 | `manual-observed` | 同 9.5 |
| readback | **跨队列** staging | `manual-observed` | 同 9.6 |
| `GLTFConvert` 等第三方 | 不参与主帧 | `external` | 不统计 |
---

## 10. legacy 回退语义（S7）

`vksyncauto` 默认关；打开后也不是"一开到底"——每一帧都有回退判断。这节把回退的行为固定下来，因为它是"可回退"这个承诺的实际内容。

### 10.1 回退粒度是整帧

`FramePassScheduler::Execute` 在每帧开头决定本帧模式（`:1579`）：

```text
auto_enabled   = ULRE_DEBUG_ON(VkSyncAuto);
shadow_enabled = !auto_enabled && ULRE_DEBUG_ON(VkSyncShadow);

if(auto_enabled && !BuildAutomaticPlan()) {
    // 计划不完整 ⇒ 本帧整帧回退 legacy
    auto_enabled = false;
}
```

**不做部分接管**：一旦 `BuildAutomaticPlan` 返回失败（任一资源 `UnknownInitialState` / `RangeFragmented` / 代际冲突），本帧全部资源退回 legacy 路径，不保留"附件已接管、buffer 未接管"的混合状态。理由是混合状态下"这条屏障是谁发的"无法回答，而审计与回退都依赖这个答案。

### 10.2 回退只发生在帧边界

模式在 `Execute` 开头一次确定，整帧内不变。因此不存在"帧内一半 auto 一半 legacy"的窗口，也就不存在"已按 auto 计划转换过的布局被 legacy 再用一次"的情形。

切换所需的唯一前提是**跨帧状态必须真实**：

| 状态 | 来源 | 回退帧是否更新 |
|---|---|---|
| 附件收尾布局 | `NoteAttachmentFinalLayout(texture->GetImageLayout())` | **是**（S7 起无条件回写） |
| buffer 收尾 stage/access | `NoteBufferFinalLayout(use.buffer, use.stage, use.access)` | **是**（同上） |

S7 之前这两处被 `if(auto_enabled)` 门控，回退帧不回写；那时下一帧 auto 若重新成功，会拿上一帧 auto 的过期布局当初态，而 GPU 的实际布局是回退帧 legacy 留下的。S7 移除了门控——legacy 帧的收尾布局同样真实（`ApplyPassResources` 的 `SetImageLayout`、`TransitionSwapchainToPresent`、`EndRenderingPresent` 都会更新它），所以回写永远有真值可取。

### 10.3 回退不改 legacy 行为

无条件回写**只写**跨帧状态，不改任何屏障。跨帧状态只被 automatic 路径消费（`GetAttachmentInitialState` / `GetBufferFinalLayout`），legacy 路径完全不读它（`ApplyPassResources` 用 `textures[i].state` / `buffer_states`，那是另一套单状态模型）。

实机证据（`two_phase`，各 60 帧）：`vksyncauto=true` → hazard 0 / 计划回退 0 次；`vksyncauto=false` → hazard 20（与 S1–S5 同值）；两者像素哈希均为 `07457D7A…16D7C3`。

### 10.4 不接受的状态复用

| 情形 | 处理 |
|---|---|
| 设备重建 | `NotifyDeviceRecreated`：`sync_registry.SetDeviceGeneration(+1)`，全部旧 handle 失效，并清空 `attachment_states` / `buffer_frame_states` |
| 每帧重置 | `ResetFrame` **不**清跨帧状态（只清本帧 pass 与 use 列表）——跨帧状态正是它要跨越的东西 |
| 资源销毁后重建同地址 `VkBuffer` | `EnsureBufferHandle` 在 size 不符时重建身份并递增代际；跨帧状态按 handle 键控，不按地址裸认 |
| 帧未收口就开下一帧 | `SyncTrace::BeginFrame` 把上一帧按 `Aborted` + `NotSubmitted` 收口，不把两帧事件混在一起 |
| 计划失败但已发出部分障碍？ | 不会：`BuildAutomaticPlan` 在 `ExecutePass` 之前完成，失败时 `auto_enabled` 已在任何 barrier 之前被置假 |

## 11. E3 证据收口（W10，四态台账）

本节是 W0–W9 全部工作的**统一收口台账**，与基线清单（表 5/5.1/5.2/9）、迁移计划
（§5.1/§8）、Phase5 D7 验收报告、`SKILL_RENDER_DIAGNOSTICS.md` 互为索引。任何结论必须
落入下列**四态之一**，不得跨态升级（尤其不得把"已提交"或"特定场景通过"当成"全引擎已同步"）。

**四态定义**：
- **已提交（committed）**：代码已入库 + CPU 单测通过；**不**蕴含实机因果或全场景正确。
- **特定场景通过（scenario-passed）**：有限实机会话在**明确列出的场景**取得 PASS；外推到其他场景仍 UNKNOWN。
- **未证明（unproven）**：证据不足，记 UNKNOWN/开放发现；**不是** PASS 也**不是**"无问题"。
- **不在范围（out-of-scope）**：本计划显式不实现/不统计，不得据其缺失推断同步缺陷或同步完整。

| 主张 | 态 | 证据（commit / 文档 / 本地 JSON） |
|------|----|------------------------------|
| R1 discard 前沿、R2/R3 调度器 pending/submit-present 拆分 | 已提交 | CPU `TestSyncPlan`/`TestPartHistoryVisibilityBuffer`；range-model §7.5.3 |
| S1–S7 跟踪骨架 + 身份/范围/段 + 四态盘点 | 已提交 | `TestSyncTrace`；range-model §1–§6、基线清单表 9 |
| D1 `cull_identity` 目标创建 + sticky `last_error` | 已提交 | `b18b66d13`；Phase5 报告 §3.2 |
| W1 有限帧抓帧 + MCP pipe guard | 已提交 | `89a3b6ccb`/`b18b66d13`；Phase5 报告 §1 |
| P3 证据生成器 + 默认值门禁（五项全 false ⇒ Single） | 已提交 | `396bd7042`；`test_production_evidence.py` 8 例；`out/p3.json` gate=UNKNOWN |
| D4 HZB 位精确 oracle：single_normal / two_phase_normal / odd_resolution | 特定场景通过 | `e0c8a7e67`；`out/d4.json` 三项 compare match/mismatch=0；first_frame_edge 仍 UNKNOWN |
| R10 协议矩阵：分页一致性 / 8 槽回绕 / 旧协议降级 | 特定场景通过 | `c8f2b57ec`；迁移计划 §5.1；`out/r10.json` gate=PASS（**协议行为非 GPU 因果**） |
| D7 五场景可运行性（E1–E5 各 exit 0） | 特定场景通过 | `7f483d107`；Phase5 报告 §3.1 |
| R4 同步回归：14 对 buffer hazard 中 3 对可证覆盖 | 特定场景通过 | `eb9680109`；基线清单表 5.1（部分覆盖，非全绿） |
| D7 零误剔除门禁（25/25） | 未证明 | `out/d7.json` gate=UNKNOWN，`frame_serial_mismatch`；缺同帧双模式捕获（Phase5 §3.3/§5） |
| HZB 性能收益 | 未证明 | `out/bench.json` `performance_gain_valid=false`、`no_gpu_history`；U9/U10 |
| U8 part_history 跨帧 WAR/RAW | 未证明 | range-model §7.5.4：fence 距离不足，双向未证明 ⇒ 拒绝接管、保留清零屏障 |
| U1 全 shader 实际访问集合 / U2 逐 shader BDA 覆盖 | 未证明 | 基线清单表 5.2：可枚举 ≠ 可证明覆盖 |
| layout_continuity（9 对图像布局转换不接续） | 未证明（开放发现） | `out/r4.json` FAIL；基线清单表 5.1：引擎次序缺陷 vs 审计单时序假象未定性 |
| submit_state GPU 退休 | 未证明 | 恒 UNKNOWN（无 fence/读回）；迁移计划 §5.1 边界 |
| 跨队列 ownership 转移 / 多队列调度 / transient aliasing / 自动内存分配 / 自动 pass 重排 / shader 反射推断 | 不在范围 | 迁移计划 §1；range-model §9.1 |
| shadow/offscreen/DebugView/upload/mip/readback 六域屏障 | 不在范围（显式保留） | 迁移计划 §8（W9）：全部保留，无一迁移 |
| 第三方 `src/Tools/**` 屏障 | 不在范围 | 基线清单 U6：external，不统计 |
| Release validation-layer 零错误证明 | 不在范围 | 基线清单表 5.1：Release 无 validation layer，需 Debug 构建 |

**收口结论**：首批已接管范围（主帧 color/depth、HZB/cull/indirect 写侧）有 CPU 证明与
**特定场景**实机佐证；**全引擎自动同步、零误剔除、性能收益、跨帧 WAR 安全性均未证明**，
默认 HZB 保持 `Single`（P3 门禁 CLOSED）。六域屏障显式保留。后续推进须按各自门禁逐项
补证，不得以本台账的"已提交/特定场景通过"外推为整体结论。

## 12. MRT / 捕获组章节索引（批次 F 追加）

批次 F 把抓帧侧从「单附件 / `color_depth` 双附件」扩展到**多附件捕获组**。这不改变本文件的
同步接管范围，但与本模型有直接接口关系，故在此建立索引并明确口径。

| 主题 | 权威位置 |
|------|---------|
| 捕获组协议（参数、错误口径、身份一致性、生命周期） | `doc/ulre-mcp-server-integration.md` §6.6 |
| 逐附件能力真值与调试视图声明 | `doc/debug-analysis-and-view-modes.md`「捕获组：同帧多附件（MRT）」 |
| 组事务实现（`RequestGroup` / `ProcessGroup` / 组清单发布） | `src/Vulkan/DebugCaptureQueue.cpp` |
| 真实 GPU 端到端验收与证据 | `doc/resource-sync-mrt-workspace-baseline-2026-12.md` §7、`tools/ulre-mcp-server/gpu_capture_acceptance.py` |
| 手工同步模式矩阵口径（为何保持 UNKNOWN） | `doc/resource-sync-mrt-edge-ledger.md` |

**同步口径**：

- 捕获组读回仍全部落在 `DebugCaptureQueue` 自身的抓取时序内（提交后、present 前的合法窗口，
  或托管离屏目标提交成功之后），**不属于** §8 已接管的自动同步范围；组事务只是把同一次
  合法窗口内的多次拷贝收拢为一个 request/frame 绑定，不新增 barrier，也不替代任何既有屏障。
- 因此「组捕获成功」不能被读作「该附件的跨帧/跨队列同步正确」：它证明的是**同帧多附件
  读回的因果一致性**（同一 `frame_id`、同一组清单），属于本台账的**特定场景通过**态。
- 与 §10 legacy 回退语义无耦合：抓帧路径不参与 `auto → legacy` 整帧回退判定，回退帧上
  的组请求按目标可用性正常成功或以 `frame_unavailable`/`unknown_target` 失败，不产生部分成功。
- 逐附件能力声明（§12 第 2 行）是**声明的真值**，不是从 `VkFormat` 或 attachment 数量推断，
  避免把未验证的 MRT 组合写成受支持能力；交换链目标刻意不声明，保持 UNKNOWN 而非猜测。