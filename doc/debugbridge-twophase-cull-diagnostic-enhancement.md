# DebugBridge 与 ulre-render：两阶段剔除与实体世代诊断增强方案

## 1. 概述与背景

在排查 GPU 驱动两阶段遮挡剔除（Two-Phase Hi-Z Occlusion Culling）时，曾出现一个隐蔽缺陷：
- 渲染管线与 GPU 着色器（`entity_gpu_cull.glsl`、`PartHistoryVisibilityBuffer`）约定 `entity_generation == 0` 为未发布/无效哨兵。
- 但 `EntityManager` 分配新实体时默认将 `generation` 设为 0，且行表写入侧未设防，导致有效实体的 GPU 代数恒为 0。
- 最终导致 GPU 侧 `part_history_mark_visible` 直接返回、`part_history_was_visible` 恒为 false；所有部件永远无法进入 Early 阶段，每帧全部走 Late 阶段。
- 当时的 `FrameDebugger` / `DebugBridge` 与 MCP `ulre-render` 缺乏对**分流统计（Early vs Late）**与**实体世代哨兵（Generation Sentinel）**的针对性监测，使得该问题完全处于诊断盲区，只能通过侵入式代码打点追踪。

本文档定义一套在 C++ 引擎诊断层与 Python MCP 诊断服务中增强对该类问题自动化检测的具体实现方案。

---

## 2. 架构分层与职责划分

```
┌─────────────────────────────────────────────────────────────┐
│                       Copilot / Agent                       │
│    调用: ulre-render-audit_cache_invariants                 │
│          ulre-render-inspect_render_pipeline                │
└──────────────────────────────┬──────────────────────────────┘
                               │ JSON-RPC (stdio)
┌──────────────────────────────▼──────────────────────────────┐
│       Python MCP Server (tools/ulre-mcp-server/)             │
│   · mcp_server.py: 校验规则与断言计算                         │
│     - ActiveEntityZeroGenerationViolation                   │
│     - TwoPhaseHistoryStarvation                             │
└──────────────────────────────┬──────────────────────────────┘
                               │ 命名管道: \\.\pipe\ulre_render_debug
┌──────────────────────────────▼──────────────────────────────┐
│       Engine DebugBridge (src/Vulkan/DebugBridgeServer.cpp)  │
│   · 序列化 FrameDebugger 快照并响应 RPC                       │
└──────────────────────────────┬──────────────────────────────┘
                               │ C++ 内部调用
┌──────────────────────────────▼──────────────────────────────┐
│       Engine FrameDebugger & GPUCullSystem                   │
│   · inc/hgl/vk/FrameDebugger.h                              │
│   · src/ecs/support/cull/GPUCullSystem.cpp                  │
│     - 收集分流计数 (early/late/shadow)                       │
│     - 统计 active 态 generation == 0 实体数                 │
│     - 采集 PartHistoryFrameState 状态                        │
└─────────────────────────────────────────────────────────────┘
```

---

## 3. 具体修改规范

### 3.1 C++ 引擎数据结构扩展 (`inc/hgl/vk/FrameDebugger.h`)

在 `PipelineInspectionSnapshot` 结构体中扩展两阶段剔除与世代审计字段：

```cpp
struct PipelineInspectionSnapshot
{
    // ... 保持原有字段不变 ...

    // ── 两阶段剔除分流计数（GPU DrawCount SSBO 或 ICB 派发真值）──
    bool     cull_streams_available = false;
    uint32_t early_draw_count       = 0;  ///< CullOutputStream::MainEarly 幸存数
    uint32_t late_draw_count        = 0;  ///< CullOutputStream::MainLate 幸存数
    uint32_t shadow_draw_count      = 0;  ///< CullOutputStream::Shadow 幸存数

    // ── 历史可见性缓冲与 HZB 状态 ──
    uint32_t hzb_mode               = 0;  ///< 0: None/Off, 1: Single, 2: TwoPhase
    bool     history_valid          = false; ///< PartHistoryFrameState.valid
    uint32_t history_read_index     = 0;  ///< 当前帧读取的 ping-pong buffer index
    uint32_t history_write_index    = 1;  ///< 当前帧写入的 ping-pong buffer index

    // ── 实体世代哨兵健康统计 ──
    uint32_t zero_gen_active_count  = 0;  ///< 处于 Active 态但 generation == 0 的实体数
};
```

### 3.2 引擎侧快照发布与数据采集 (`src/ecs/support/cull/GPUCullSystem.cpp`)

在 `GPUCullSystem` 提交帧或发布管线快照时，将两阶段内部状态推送到 `FrameDebugger`：

1. **HZB 与历史状态**：
   - 从 `m_hzb_mode` 获取当前模式（`HZBMode::Single` / `HZBMode::TwoPhase`）。
   - 从 `m_part_history_state`（`PartHistoryFrameState`）提取 `valid`、`read_index`、`GetWriteIndex()`。
2. **分流计数**：
   - 若启用了 `DrawCount` 读回（或根据当前帧 `m_draw_count_buffer` 对应的流基址），分别填入 `MainEarly`、`MainLate`、`Shadow` 的幸存数目。
3. **世代合法性巡检**：
   - 遍历 `EntityGPUTable` 中 `Active` 实体行，统计 `entity_generation == 0` 的违规条数：
   ```cpp
   uint32_t zero_gen_count = 0;
   const uint32_t row_count = entity_gpu_table.GetCapacity();
   for (uint32_t i = 0; i < row_count; ++i)
   {
       const EntityGPU *row = entity_gpu_table.Row(i);
       if (row && (row->flags & uint32_t(EntityGPUFlags::Active)))
       {
           if (row->entity_generation == 0u)
               ++zero_gen_count;
       }
   }
   snapshot.zero_gen_active_count = zero_gen_count;
   ```

### 3.3 管道序列化 (`src/Vulkan/FrameDebugger.cpp`)

在 `FrameDebugger::GetPipelineInspectionJSON` 中序列化新字段：

```cpp
// 在 funnel 同级或顶层加入 cull_streams 与 part_history 字典
nlohmann::json cull_streams = nlohmann::json::object();
if (snap.cull_streams_available)
{
    cull_streams["early_draw_count"]  = snap.early_draw_count;
    cull_streams["late_draw_count"]   = snap.late_draw_count;
    cull_streams["shadow_draw_count"] = snap.shadow_draw_count;
}

nlohmann::json part_history = {
    {"hzb_mode", snap.hzb_mode == 2 ? "TwoPhase" : (snap.hzb_mode == 1 ? "Single" : "Off")},
    {"history_valid", snap.history_valid},
    {"read_index", snap.history_read_index},
    {"write_index", snap.history_write_index},
    {"zero_generation_entities", snap.zero_gen_active_count}
};

// 插入结果对象
result["cull_streams"] = cull_streams;
result["part_history"] = part_history;
```

---

## 4. MCP 服务端审计规则实现 (`tools/ulre-mcp-server/mcp_server.py`)

在 `audit_cache_invariants` 处理函数中新增两个专属审计规则：

### 4.1 规则 1：`ActiveEntityZeroGenerationViolation`
- **目的**：检测是否存在进入 GPU 渲染列表但代数仍为 0 的非法实体。
- **输入依赖**：
  - `pipe_data.get("part_history", {}).get("zero_generation_entities", 0)`
  - 或者 `pipe_data.get("trace_samples", [])` 中任何 `generation == 0` 的实体。
- **判定逻辑**：
  ```python
  zero_gen_entities = part_history.get("zero_generation_entities", 0)
  trace_zero_gen = [
      s.get("name") or str(s.get("entity_id"))
      for s in pipe_data.get("trace_samples", [])
      if s.get("generation") == 0
  ]
  is_violation = (zero_gen_entities > 0) or (len(trace_zero_gen) > 0)

  add_rule(
      "ActiveEntityZeroGenerationViolation",
      "FAIL" if is_violation else "PASS",
      "active_entities_with_zero_generation_sentinel" if is_violation else None,
      {
          "zero_generation_entities_count": zero_gen_entities,
          "violating_samples": trace_zero_gen[:8]
      }
  )
  ```

### 4.2 规则 2：`TwoPhaseHistoryStarvation`
- **目的**：检测在已建立历史可见性的两阶段运行中，Early 阶段是否出现异常归零（流饥饿）。
- **输入依赖**：
  - `part_history.get("hzb_mode") == "TwoPhase"`
  - `part_history.get("history_valid") is True`
  - `cull_streams.get("early_draw_count")` 与 `cull_streams.get("late_draw_count")`
- **判定逻辑**：
  ```python
  if part_history.get("hzb_mode") == "TwoPhase" and part_history.get("history_valid"):
      early_count = cull_streams.get("early_draw_count")
      late_count = cull_streams.get("late_draw_count")
      if early_count is not None and late_count is not None:
          # 若有存活绘制，但 early 恒为 0 且 late > 0，说明历史完全未命中
          is_starved = (early_count == 0 and late_count > 0)
          add_rule(
              "TwoPhaseHistoryStarvation",
              "FAIL" if is_starved else "PASS",
              "early_cull_stream_starved_under_valid_history" if is_starved else None,
              {
                  "early_draw_count": early_count,
                  "late_draw_count": late_count,
                  "history_valid": True
              }
          )
  ```

---

## 5. 测试与验证策略

### 5.1 C++ 单元测试扩展 (`src/ecs/tests/TestFrameDebugger.cpp`)
- 构造 `PipelineInspectionSnapshot` 并设置 `zero_gen_active_count = 5`、`early_draw_count = 0`、`late_draw_count = 100`。
- 验证 `GetPipelineInspectionJSON` 序列化包含完整的 `cull_streams` 与 `part_history` 节点，并且格式符合预期。

### 5.2 Python MCP 回归测试 (`tools/ulre-mcp-server/test_mcp_review_fixes.py`)
- 添加模拟输入：
  1. 模拟含 `zero_generation_entities = 3` 的快照响应，断言 `audit_cache_invariants` 返回 `ActiveEntityZeroGenerationViolation` 为 `FAIL`。
  2. 模拟 `TwoPhase` 模式且 `history_valid: true`、`early: 0, late: 300`，断言返回 `TwoPhaseHistoryStarvation` 为 `FAIL`。
  3. 模拟修复后 `early: 300, late: 0`，断言两项规则均返回 `PASS`。

### 5.3 生产运行时验证
- 启动 `GPUModelChessboard`，配置 `ULRE_HZB_MODE=two_phase`。
- 使用 `ulre-render-audit_cache_invariants` 查询 Frame 1 与 Frame 2：
  - Frame 1（冷启动）：`history_valid: false`，规则应评估为冷启动豁免。
  - Frame 2（已翻转）：`history_valid: true`，规则应返回 `PASS`（`early: 300, late: 0`）。

---

## 6. 实施检查清单

- [ ] **Step 1**: 更新 `inc/hgl/vk/FrameDebugger.h` 增加分流计数与历史状态字段。
- [ ] **Step 2**: 在 `src/ecs/support/cull/GPUCullSystem.cpp` 中将两阶段状态和零世代实体统计发布至快照。
- [ ] **Step 3**: 在 `src/Vulkan/FrameDebugger.cpp` 的 `GetPipelineInspectionJSON` 中添加 `cull_streams` 和 `part_history` 字段。
- [ ] **Step 4**: 更新 `tools/ulre-mcp-server/mcp_server.py`，实现 `ActiveEntityZeroGenerationViolation` 和 `TwoPhaseHistoryStarvation` 审计规则。
- [ ] **Step 5**: 在 `tools/ulre-mcp-server/test_mcp_review_fixes.py` 中增加断言测试用例并执行 `python -m unittest`。
- [ ] **Step 6**: 运行 `GPUModelChessboard` 实际连接 DebugBridge 进行端到端确认。
