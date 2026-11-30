# P3-C 两阶段 HZB 归约链路验证

本文档记录两阶段主帧（`ULRE_HZB_MODE=two_phase`）中 HZB 归约链路的
单一真源、运行期证据与验收方法。对应 `doc/p4b-cleanup-and-next-steps-tasklist.md`
§5.1（refine-c0）。

## 1. 链路顺序

两阶段主帧由 `WorldRenderRunner::ExecuteScheduledTwoPhaseMainFrame` 组装：

```text
MainEarlyCull
  -> EarlyDepthPrepass        (写主深度：early 流)
  -> HZBearlyBuild            (采样 EarlyDepthPrepass 刚写完的深度)
  -> MainLateCull             (读 HZBearly)
  -> LateDepthPrepass         (load 主深度，写 late 流)
  -> HZBFinalBuild            (采样 LateDepthPrepass 刚写完的深度)
  -> UnifiedOpaquePass        (depth EQUAL, read-only)
  -> TransparentAndOverlayPass
```

`HZBearlyBuild` 与 `HZBFinalBuild` 都引用 `target->GetDepthTexture()`
（同一张主深度纹理，LateDepth 用 `load_depth` 继续写入）；归约输出写到
`GPUCullSystem.HZBDepth` 这条单一 SSBO，按 pass 顺序覆盖，下一帧的
EarlyCull 读取最终版本。

## 2. 布局单一真源

`HZBDiagnosticOracle` 是 mip 链尺寸/offset/总元素数的唯一实现：

- `CalcMipCount` / `CalcMipWidth` / `CalcMipHeight`（ceil-half）
- `CalcMipOffset`（前序 mip 面积前缀和）
- `CalcLayoutElementCount`（整链 float 元素总数）

`GPUCullSystem::EnsureHZBResources` 的 mip 数与 SSBO 字节数、
`RecordHZBReduction` 的每级源/目标尺寸与 offset 全部改用上述 API，
不再内联重复计算。`TestHZBDiagnosticOracle` 覆盖：

- `1279×719`、`719×1279`、`1×1279`、`3×5` 等奇数/极端尺寸；
- 逐 mip offset 与布局总数自洽；
- `4096×1` / `1×4096` → 13 级、8191 个 float；
- 2×2 reversed-Z 取 min、普通 Z 取 max；
- NaN/Inf 清洗与 invalid 计数。

## 3. 运行期证据（`inspect_render_pipeline`）

`part_history.hzb_build` 由 `GPUCullSystem::CollectCullDiagnostics` 采集：

```json
"hzb_build": {
  "available": true,
  "width": 1280,
  "height": 720,
  "mip_count": 11,
  "reversed_z": true,
  "build_mask": 3,
  "reduce_count": 2,
  "early_built": true,
  "final_built": true,
  "single_built": false
}
```

- `build_mask`：bit0 = Early、bit1 = Final、bit2 = Single（`HZBReductionPass`）。
- `reduce_count`：本帧成功记录的 scheduled 归约遍数。
- 计数仅在 `RecordReduceToCmd` 成功后累加，并按 `Runner().GetFrameIndex()` 逐帧重置；
  无归约的帧报告 `build_mask=0 / reduce_count=0`，不会沿用上一帧。

`audit_cache_invariants` 新增 `TwoPhaseHZBBuildIncomplete`：

- `TwoPhase` 且 `early_built && final_built && reduce_count == 2` → PASS；
- 任一缺失 → FAIL（证据含宽高、mip 数、reversed-Z、mask、reduce_count）；
- 非 TwoPhase → PASS + `hzb_mode_not_two_phase`；
- `part_history` / `hzb_build` 缺失（旧快照）→ UNKNOWN，绝不 PASS。

## 4. 验收方法

1. `ULRE_DEBUG.toml` 开启 `debugbridge`，进程环境 `ULRE_HZB_MODE=two_phase`，
   有限帧启动示例（例如 `CB_FRAMES=60`）。
2. MCP 查询 `inspect_render_pipeline`：
   - `part_history.hzb_mode == "TwoPhase"`；
   - `hzb_build.early_built == true`、`final_built == true`、`reduce_count == 2`；
   - `mip_count` 与 `CalcMipCount(width,height)` 一致；
   - `reversed_z` 与当前相机约定一致。
3. `audit_cache_invariants`：`TwoPhaseHZBBuildIncomplete` 为 PASS。
4. 单元回归：
   - `TestHZBDiagnosticOracle`（布局/奇数/Resize 等价）
   - `TestFramePassScheduler`（EarlyDepth→HZBearly、HZBearly→LateDepth、
     LateDepth→HZBfinal、HZBfinal→UnifiedOpaque、UnifiedOpaque→Translucent）
   - `TestFrameDebugger`（`hzb_build` 合并与序列化）

## 5. 已知边界

- `HZBearlyBuild` 与 `HZBFinalBuild` 共用同一条 SSBO 与同一张主深度纹理，
  依赖 pass 顺序与 scheduler 发出的布局/内存屏障；顺序变更必须同步更新
  `TestFramePassScheduler`。
- Shadow 流若走独立 cull 队列，`shadow_draw_count` 可能滞后一帧（既有边界）。
- HZB 资源仅为交换链主帧创建；离屏/DebugView pass 不参与该链路。
