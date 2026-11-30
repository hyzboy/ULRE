# P4-B 生产语义清理、验收及后续任务执行清单

本文档为另一会话执行后续工作的精准指导清单，涵盖代码清理、构建验证、实机验收、独立提交以及后续任务（P3-C / P4-C）的操作要点。

---

## 阶段一：P4-B 生产语义合拢与清理 (refine-b5)

### 1.1 移除主帧临时调试同步与 Trace 打印
- **目标文件**：`src/ecs/support/render/WorldRenderRunner.cpp`
- **问题现状**：
  在 `WorldRenderRunner::SubmitFrameToRenderTarget` 完成后，代码中遗留了临时性调试调用 `SyncForParityReadback()`，导致 CPU 每一帧都调用 `WaitLastSubmitFence()` 强等 GPU 并在控制台打印 `[P4B][trace]`，严重破坏了异步渲染流水线。
- **具体操作**：
  定位到 `src/ecs/support/render/WorldRenderRunner.cpp` 约 558~584 行：
  ```cpp
  if (auto cull_system = context->GetSystem<GPUCullSystem>())
  {
      if(submitted)
          cull_system->NotifyDepthRendered();
      if(submitted && cull_system->SyncForParityReadback())
      {
          cull_system->DumpCullSSBOs("P4B_TRACE");
          if(auto *device = context->Environment().GetGPUDevice())
          {
              graph::IndirectMeshTaskBuffer *commands =
                  cull_system->GetIndirectCommandsBuffer();
              if(commands)
              {
                  VkDrawMeshTasksIndirectCommandEXT early{};
                  VkDrawMeshTasksIndirectCommandEXT late{};
                  const VkDeviceSize late_offset =
                      VkDeviceSize(CullOutputStream::MainLate)
                      * GPUCullSystem::kBatchBlockStride
                      * sizeof(VkDrawMeshTasksIndirectCommandEXT);
                  if(graph::ReadbackBuffer(
                         device,commands->GetVkBuffer(),0,
                         sizeof(early),&early)
                      && graph::ReadbackBuffer(
                         device,commands->GetVkBuffer(),late_offset,
                         sizeof(late),&late))
                      GLogInfo("[P4B][trace] icb early=(%u,%u,%u) late=(%u,%u,%u)",
                               early.groupCountX,early.groupCountY,
                               early.groupCountZ,late.groupCountX,
                               late.groupCountY,late.groupCountZ);
              }
          }
      }
      cull_system->ProcessCullDiagnosticCapture(
          render_frame_cache.frame_serial,
          GetRenderDiagnosticWorldID(),
          submitted);
  }
  ```
- **修改要求**：
  删除 `if(submitted && cull_system->SyncForParityReadback()) { ... }` 这一整段临时同步与读回代码。
- **保留代码**：
  必须完整保留以下合法受控设施：
  1. `if(submitted) cull_system->NotifyDepthRendered();`（用于标记深度已渲染，供 HZB 状态判断）
  2. `cull_system->ProcessCullDiagnosticCapture(...)`（受控于 MCP / DebugBridge 的诊断捕获）

---

## 阶段二：构建与回归测试验证 (refine-b6 前置)

### 2.1 全量编译
```powershell
cmake --build build --config Release
```
- 确认编译通过，无任何 C++ 语法报错与链接错误。

### 2.2 运行核心 CTest 回归
```powershell
ctest --test-dir build -C Release --output-on-failure -R "(Cull|FrameDebugger|Entity|GPUModel|PartHistory)"
```
- 确认包含 `TestCullOutputStreamContract`、`TestFrameDebugger`、`TestGPUModelComponents` 等在内的 17 项关键测试 100% 全部通过。

### 2.3 运行 Python MCP 诊断测试
```powershell
python tools/ulre-mcp-server/test_mcp_review_fixes.py
```
- 确认 22 项单测全部 PASS（包含 `ActiveEntityZeroGenerationViolation`、`TwoPhaseHistoryStarvation`）。

---

## 阶段三：实机多模式有限帧验收 (refine-b6 实机门禁)

> ⚠️ **注意**：遵守用户工作流偏好，运行图形示例必须设置有限帧环境变量 `CB_FRAMES`，禁止无界运行。

### 3.1 Single 模式验证
```powershell
$env:CB_FRAMES="4"
$env:ULRE_HZB_MODE="single"
.\build\out\Windows_64_Release\GPUModelChessboard.exe
```
- 确认退出码为 0，控制台无 Validation Error，无残留 `[P4B][trace]`。

### 3.2 TwoPhase 模式验证
```powershell
$env:CB_FRAMES="4"
$env:ULRE_HZB_MODE="two_phase"
.\build\out\Windows_64_Release\GPUModelChessboard.exe
```
- 确认退出码为 0，稳态帧两阶段正常运作，无 CPU 卡顿与死锁。

### 3.3 Off 模式验证
```powershell
$env:CB_FRAMES="4"
$env:ULRE_HZB_MODE="off"
.\build\out\Windows_64_Release\GPUModelChessboard.exe
```
- 确认退出码为 0，传统前向/视锥剔除正常工作。

---

## 阶段四：P4-B 独立 Git 提交 (refine-b6 收口)

### 4.1 检查工作区文件状态
```powershell
git status
```
- 确认仅包含 P4-B 相关实现代码与诊断增强：
  - `inc/hgl/ecs/...`、`src/ecs/...`、`src/Vulkan/...`、`ShaderLibrary/...`
  - `tools/ulre-mcp-server/...`
- **严禁**暂存或提交：
  - 未跟踪的 `.ulre-analysis`、本地抓取临时 dump 文件、子模块变更等。

### 4.2 独立原子提交
- 提交主题建议：
  `feat(ecs): implement 8-step two-phase main frame schedule with unified opaque equal pass (P4-B)`
- 提交说明要点：
  1. 落地 8 步两阶段主帧调度（EarlyCull -> EarlyDepth -> HZBearly -> LateCull -> LateDepth -> HZBfinal -> UnifiedOpaque EQUAL -> Translucent）。
  2. 修复实体世代哨兵（generation=0）冲突，打通 GPU 原生双缓冲部件级历史位图流转。
  3. 增强 DebugBridge 与 FrameDebugger 诊断快照及 MCP 两阶段饥饿与零世代审计能力。
  4. 清理临时同步调试代码，恢复 GPU-CPU 生产异步管线。

---

## 阶段五：后续任务规划 (P3-C / P4-C)

在 P4-B 提交并合入后，按计划拓扑顺序推进后续任务：

### 5.1 P3-C 延期任务：两阶段 HZB 归约端到端校验 (refine-c0)

> 状态：已完成。HZB mip 布局已统一到 `HZBDiagnosticOracle`；
> `inspect_render_pipeline` 暴露 `part_history.hzb_build`；
> `audit_cache_invariants` 新增 `TwoPhaseHZBBuildIncomplete`。
> 详见 `doc/p3c-hzb-chain-validation.md`。

- **核心目标**：
  在真实 `GPUCullSystem` 归约链路中核对 `EarlyDepth -> HZBearly -> LateCull -> LateDepth -> HZBfinal` 的完整数据流。
- **验收要点**：
  1. 验证 `HZBearly` 与 `HZBfinal` 是否来自对应子 Pass 的实际深度缓冲。
  2. 验证 Reversed-Z min 归约算法与奇数分辨率/Resize 下 Mip 链构建的正确性。
  3. 验证 Sync2 状态机在 Compute 读 HZB 与 Depth 写之间的屏障无 WAR 冒险。

### 5.2 P4-C：DebugView 属性视图与离屏 CullIdentity 兼容性收口 (refine-d0 ~ refine-d2)

> 状态：已完成。`CullIdentity` 帧只失效、不发布部件历史；
> 支持矩阵与两阶段隔离已写入 `doc/debug-analysis-and-view-modes.md`；
> 示例新增 `CB_DEBUG_VIEW` 用于 `CB_FRAMES` 有限帧验收。

- **核心目标**：
  收口 DebugView 离屏属性视图（法线、BaseColor、Surface 等），保证在两阶段开启下属性视图渲染正常。
- **验收要点**：
  1. 梳理离屏视图支持矩阵，隔离 CullIdentity 基准（确认 CullIdentity 仅覆盖未剔除的 Opaque Meshlet）。
  2. 确保 DebugViewPass 不破坏两阶段主帧历史状态与深度缓冲。
