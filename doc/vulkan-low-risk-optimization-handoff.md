# Vulkan 低风险高收益优化交接文档

> 面向后续接手实施的三项独立、低风险、高收益 Vulkan 优化任务包。
> 严格遵守 ULRE 编码规范：**零 STL**（使用 `hgl::UnorderedMap` / `hgl::ValueArray` / `hgl::hash::FNV1aHasher64`）、**严禁修改 `*.gen.h` 与 `HGL_PROPERTY(...)`**。

---

## 总览

| 序号 | 优化项 | 所在模块 / 关键文件 | 预期收益 | 风险等级 |
|---|---|---|---|---|
| **O1** | `ApplyPipelineState` 动态状态去重 | `inc/hgl/vk/CommandBuffer.h`<br>`src/Vulkan/VKCommandBufferRender.cpp` | 消除同帧相邻 Batch 间大量冗余 `vkCmdSet*` 驱动调用 | 极低 |
| **O2** | `PipelineResolver` 缓存查找哈希化 | `src/Vulkan/pipeline/VKPipelineResolver.cpp` | 管线解析热路径从 O(N) 线性扫描降至 O(1) | 低 |
| **O3** | `SyncPlan` Buffer 屏障合并为 `VkMemoryBarrier2` | `src/Vulkan/SyncPlan.cpp`<br>`src/ecs/support/render/FramePassScheduler.cpp` | 减少多 SSBO/BDA 场景下驱动逐条解析 `VkBufferMemoryBarrier2` 的开销 | 低 |

三项互相独立，可按 **O1 → O2 → O3** 顺序逐项实施、逐项验证。

---

## O1：`RenderCmdBuffer::ApplyPipelineState` 动态状态去重

### 1.1 现状与问题
- 位置：`src/Vulkan/VKCommandBufferRender.cpp`（`RenderCmdBuffer::ApplyPipelineState`）与 `inc/hgl/vk/CommandBuffer.h`。
- 引擎采用 EDS 1/2/3 全动态状态，`Pipeline` 只含 shader + 附件格式，每次绘制 Batch 都会调用 `ApplyPipelineState(config)`，无条件依次下发：
  - `cmd_set_cull_mode`
  - `cmd_set_depth_test_enable`
  - `cmd_set_depth_write_enable`
  - `cmd_set_depth_compare_op`
  - `cmd_set_color_blend_enable`
  - `cmd_set_color_blend_equation`
  - `cmd_set_color_write_mask`
  - `vkCmdSetBlendConstants`
  - `cmd_set_polygon_mode`
  - `vkCmdSetLineWidth`
- 在多材质 / 多 Batch 场景下，相邻 Batch 往往仅改变 shader 或个别字段（如仅 `cull_mode` 或完全相同），每次重发全部 10 项动态状态属于纯冗余调用。

### 1.2 改造方案
1. 在 `RenderCmdBuffer`（`inc/hgl/vk/CommandBuffer.h`）增加轻量状态缓存：
   ```cpp
   bool has_cached_pipeline_state_ = false;
   ::hgl::mtl::MaterialPipelineConfig cached_pipeline_config_{};
   uint32_t cached_effective_cull_mode_ = 0;
   bool cached_effective_depth_write_ = false;
   bool cached_color_blend_applied_ = false;
   ```
2. **关键失效点（必须严格重置，防止跨 Pass / 跨帧污染）**：
   - `RenderCmdBuffer::Begin()`（或命令缓冲重录入口）重置 `has_cached_pipeline_state_ = false`、`cached_color_blend_applied_ = false`。
   - `RenderCmdBuffer::BeginRendering(...)` 与 `EndRendering(...)` / `EndRenderingPresent(...)` 内重置 `has_cached_pipeline_state_ = false`、`cached_color_blend_applied_ = false`（不同 `VkRenderingInfo` / `active_color_attachment_count_` / `active_depth_read_only_` / `cull_mode` 下状态必须重新建立）。
   - `BindPipeline(...)`：动态状态在 `vkCmdBindPipeline` 之间按 Vulkan 规范保留，但若管线绑定失败则不更新缓存。
3. **差异下发逻辑**：
   - 先计算当前有效的派生值：
     - `effective_cull_mode`：综合 `config.cull_mode` 与 pass 级覆盖 `this->cull_mode`（保持现有 `cull_mode >= 0 && cull_mode_value != eNone` 语义不变）。
     - `effective_depth_write`：`config.depth_write && !active_depth_read_only_`。
   - 若 `!has_cached_pipeline_state_`，全量下发一次并置位缓存（其中 `vkCmdSetBlendConstants` 与 `cmd_set_color_write_mask` 当前固定为 `{0,0,0,0}` 和 `RGBA`，全 Pass 内只需下发一次，无需每 Batch 重发）。
   - 否则逐项比对，仅在值发生变化时调用对应 `vkCmdSet*` / `dev_attr->cmd_set_*`：
     - `effective_cull_mode` 变化 → `cmd_set_cull_mode`
     - `config.depth_test` 变化 → `cmd_set_depth_test_enable`
     - `effective_depth_write` 变化 → `cmd_set_depth_write_enable`
     - `config.depth_compare_op` 变化 → `cmd_set_depth_compare_op`
     - `active_color_attachment_count_ > 0` 且（首次或 `config.alpha_blend` / `blend_src` / `blend_dst` 变化）→ 分别更新 `cmd_set_color_blend_enable` / `cmd_set_color_blend_equation`
     - `config.wireframe` 变化 → `cmd_set_polygon_mode`
     - `config.line_width` 变化 → `vkCmdSetLineWidth`

### 1.3 验收标准
- `TestPipelineHandleLifecycle`、`TestCSMIncrementalPass`、`TestMainDrawUsesGPU`、`TestOffscreenUsesGPU`、`TestMultiMaterialModelTemplate` 全部通过。
- 开启 Vulkan Validation Layer 运行示例无动态状态未设置或状态泄漏警告。

---

## O2：`PipelineResolver` 管线缓存查找哈希化

### 2.1 现状与问题
- 位置：`src/Vulkan/pipeline/VKPipelineResolver.cpp`（第 59–210、425–480 行）。
- 当前实现：
  - `g_pipeline_cache` 为 `ValueArray<FinalPipelineCacheEntry>`。
  - `TryGetCachedFinalPipeline` 从 `0` 到 `count - 1` 线性遍历比对 `device`、`pipeline_layout`、`key == key`。
  - `ReleaseFinalPipeline` 反向线性查找，删除时调用 `cache.Delete(i)`（数组搬移）。
  - `ClearCacheForDevice` 全表扫描压缩。
- 随着材质/渲染输出组合增多，管线解析查找与释放均为 O(N)。

### 2.2 改造方案
1. **保持 `ValueArray<FinalPipelineCacheEntry>` 作为连续存储池（或 Slot 数组）+ `hgl::UnorderedMap<uint64_t, int>` 索引映射**：
   - 使用 HGL 原生容器（`#include <hgl/type/UnorderedMap.h>`），**禁止 `std::unordered_map`**。
   - 定义缓存键哈希函数 `HashFinalPipelineCacheLookup(device, pipeline_layout, key)`（使用 `hgl::hash::FNV1aHasher64`）。
   - 注意处理极小概率哈希冲突：映射表值存链表头下标（Entry 内嵌 `int next_in_bucket = -1`），实现零堆碎片的侵入式哈希桶，既保证 O(1) 命中，又做到 100% 精确相等比较。
2. **释放与清理一致性**：
   - `ReleaseFinalPipeline`：引用计数归零时销毁 `VkPipeline`、从哈希桶摘除，并把槽位下标压入 `free_indices`（`ValueArray<int>`），避免移动其他元素导致哈希桶下标失效。
   - `ClearCacheForDevice(device)`：遍历清理目标设备条目并同步从哈希桶摘除、回收槽位。
3. **线程安全**：继续沿用现有的 `MutexLock resolver_lock(&g_resolver_mutex)` 保护缓存容器与统计结构。

### 2.3 验收标准
- `TestPipelineHandleLifecycle`、`TestPipelinePassTeardownGPU`、`TestPipelineRetireGPU`、`TestCSMIncrementalPass`（含 D2 `FinalPipelineKey` 内容哈希契约）全部通过。
- 验证引用计数递增/归零销毁、`ClearCacheForDevice` 泄漏检测日志行为与原实现完全一致。

---

## O3：`SyncPlan` Buffer 屏障合并为全局 `VkMemoryBarrier2`

### 3.1 现状与问题
- 位置：`src/Vulkan/SyncPlan.cpp`（`EmitBufferBarrier`）与 `src/ecs/support/render/FramePassScheduler.cpp`（`ApplyAutomaticBarriers`）。
- 引擎大量使用 BDA（Buffer Device Address）与全局 SSBO；在 `SyncPlanBuilder::Build()` 中，每个 Buffer 的 RAW/WAR/WAW 依赖都会各自生成一条独立的 `VkBufferMemoryBarrier2`。
- 在没有跨队列族所有权转移（`srcQueueFamilyIndex == dstQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED`）的前提下，驱动对大批量 `VkBufferMemoryBarrier2` 通常退化为同样的内存范围刷新，但逐条提交上百个 `VkBufferMemoryBarrier2` 会增加驱动层遍历结构体数组的 CPU 成本，也会放大 `SyncTrace` 记录体量。

### 3.2 改造方案（保持语义精确与可回退）
1. **合并边界**：放在 `FramePassScheduler::ApplyAutomaticBarriers(cmd, pass_index)` 组装 `VkDependencyInfo` 阶段（**不改变 `SyncPlanBuilder` 自身的逐资源诊断与冲突检测粒度**，确保 `TestSyncPlan` 与 `SyncShadowContrast` 逐资源对比语义完全不受影响）。
2. **合并条件**：
   - 对于同一个 `pass_index` 下待提交的 `buffer_barriers`：
     - 确认 `srcQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED && dstQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED`。
     - 将可合并的 `VkBufferMemoryBarrier2` 的 `(srcStageMask, srcAccessMask, dstStageMask, dstAccessMask)` 归并到按 `(srcStageMask, dstStageMask)` 分组或单一保守合并的 `VkMemoryBarrier2` 中（推荐：**按 `(srcStageMask, dstStageMask)` 相同组别合并**，避免把无关 stage 杂糅在一起造成过度同步）。
     - 若某条 Buffer 屏障存在队列族转移，仍保留在 `pBufferMemoryBarriers` 中。
3. **调试/追踪开关与可观测性**：
   - 增加可选开关（默认开启，或由配置位控制），方便与逐 Buffer 屏障模式做性能与 Validation 对拍。
   - `SyncTrace::RecordDependency(*dep_info)` 已直接接收最终 `VkDependencyInfo`（支持 `pMemoryBarriers`），无需改写底层追踪接口；但需核对 `TestSyncShadowContrast` / `TestSyncTrace` 是否对 `bufferMemoryBarrierCount` 有硬编码断言。

### 3.3 验收标准
- `TestSyncPlan`、`TestSyncAutomatic`、`TestSyncHZBDependency`、`TestSyncFallback`、`TestSyncShadowContrast`（若开启 `ULRE_ENABLE_DEBUG_BRIDGE`）、`TestBufferUploadUsesGPU`、`TestComputeUsesGPU` 全部通过。
- 全量 CTest 回归全绿，且开启 Vulkan Synchronization Validation 无新增 hazard 报错。

---

## 推荐实施节奏

1. **Step 1**：实施 O1（`ApplyPipelineState` 缓存去重）→ 编译验证 + 跑渲染/管线相关测试。
2. **Step 2**：实施 O2（`PipelineResolver` 哈希化）→ 编译验证 + 跑管线生命周期与销毁测试。
3. **Step 3**：实施 O3（`ApplyAutomaticBarriers` 合并 `VkMemoryBarrier2`）→ 跑全套 Sync 测试与全量 CTest（含 DebugBridge 开启/关闭两种配置）。
