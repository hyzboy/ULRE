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
5. **丢弃**：`discard = true` 时旧内容视为可丢弃——忽略写者/读者历史，`oldLayout` 用 `UNDEFINED`，`srcStage/srcAccess` 为 0，原因只剩 `Layout`。**此时不要求提供初始状态**：内容本来就要被覆盖，等待历史没有意义。这条同时用于 buffer（例如每帧先 `FillBuffer` 清零的 cull 缓冲）。

barrier 字段映射：

- image → `VkImageMemoryBarrier2`，`subresourceRange` 取该段的精确矩形。
- buffer → `VkBufferMemoryBarrier2`，`offset/size` 取该段的精确区间。
- `producer_use` 指回产生写者的声明下标（初始状态为 `0xFFFFFFFF`），`consumer_use` 是当前下标。S3 用它做"建议 vs 实际"的对照。

---

## 5. 失败状态

| 状态 | 触发条件 | 调用方应做 |
|---|---|---|
| `Ok` | 全部声明可规划 | 采用计划 |
| `UnknownInitialState` | 未提供初始状态（且未声明 `discard`），或资源被标为 external | 保留人工 barrier，不接管 |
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

## 7. S3 的接入点（本文承诺）

S3/S4 需要做、而本模型**不**做的事（S4 已接管附件 image，buffer 仍待 S5）：

1. 把 `Texture2D*` / `VkBuffer` 映射到 `SyncResourceHandle`（S3 已完成；`FramePassScheduler` 持有 registry 与映射）。
2. 把 `FramePassScheduler` 的 `TextureUse` / `BufferUse` 转换成 `SyncResourceUse`，并补齐 `pass_index` / `order`。
3. 在 `legacy` 模式下完全不调用本模型；`shadow` 模式下只比较计划与实际发出的 barrier，不发新命令。
4. 对 `RangeFragmented` / `UnknownInitialState` 的资源整体回退到人工路径，不做部分接管。

本模型保证：**同样的声明序列，同样的计划**；不保证"最少 barrier"——保守项会被显式标记。
