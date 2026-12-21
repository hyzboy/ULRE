# P5-B / D7 零误剔除门禁验收报告

状态：**未通过（UNKNOWN）**。本报告只记录实测结果，不含推断性 PASS。

## 1. 被测对象

| 项 | 值 |
|----|----|
| 场景源 | `example/Culling/CullAcceptanceFixture.cpp`（`CAF_SCENARIO=E1..E5`） |
| 判定器 | `CullAcceptanceRunner::Evaluate()` / DebugBridge `run_cull_acceptance` / MCP `run_cull_acceptance` |
| 诊断 | `ULRE_HZB_MODE=two_phase`，two_phase 诊断（`execution=cumulative`，`stage_mask=1<<8`） |
| 失败模式 | `ULRE_CULL_FAULT=wrong_z_comparison|shrink_bounds|reverse_cone|force_hzb_miss` |
| 分辨率 | 1280×720（台架固定） |
| 设备 | AMD Radeon RX 6700 XT（驱动来自 Vulkan 设备属性，见运行日志） |
| 定帧 | 有限帧（W1）：身份抓帧 `CAF_FRAMES=400`；诊断会话预算 `max(frames, 480+60+660)`，`CAF_FRAME_SLEEP_US=16000` 节流，进程自然退出记 UNKNOWN |

## 2. 复跑命令

```powershell
# 1) 单场景冒烟（5 个场景都应 exit 0）
$env:CAF_FRAMES="4"; $env:ULRE_HZB_MODE="two_phase"
foreach ($s in "E1","E2","E3","E4","E5") {
    $env:CAF_SCENARIO=$s
    & .\build\out\Windows_64_Release\CullAcceptanceFixture.exe
}

# 2) D7 门禁（25 组：5 场景 × {未注入 + 4 种故障}）
python tools/hzb-acceptance/run_d7.py --frames 400 --json out/d7.json
```

## 3. 实测结果

### 3.1 场景可运行性：PASS

E1-E5 在 `CAF_FRAMES=4`、`ULRE_HZB_MODE=two_phase` 下全部 `exit=0`，输出无
`[ERROR]` / 无 Vulkan 校验错误。非法 `CAF_SCENARIO=E9` 与非法
`ULRE_CULL_FAULT=bogus_fault` 均 fail-fast（`exit=2`），符合设计。

### 3.2 D1 收口：`cull_identity` 目标已可建立并抓取（W1 修复后）

W1（提交 `b18b66d13`）修复身份渲染后，原 `no_cull_identity_target` 阻塞已消除：
本轮 25 组全部成功抓到非空 Baseline 可见身份（`baseline_visible` 非空，判定链
越过 `no_baseline_visible` 进入帧序号核对）。`get_debug_view` 返回
`mode=cull_identity, target_id>0, batches` 非空，`capture_frame(color)` 成功落盘。
**D1 已完整收口**：错误分支的 sticky `last_error` 亦已实现并有测试钉死——
`DebugViewState::SetStatus` 存 `last_error`（成功清桩、失败换桩），
`GetStatusJSON` 在 `last_error != error` 时输出该字段，`GetLastError()` 提供访问；
`TestDebugViewLifecycle`（`src/ecs/tests/TestDebugViewLifecycle.cpp:61-75`）验证
`"last_error":"identity_format_unavailable"` 活过逐帧清理直到下次成功。
失败原因明确暴露到 `get_debug_view`，不再静默复位 `Off` 而丢因。

### 3.3 D7 判定：UNKNOWN（25/25，frame_serial_mismatch）

```
gate    = UNKNOWN
counts  = { pass: 0, fail: 0, unknown: 25 }
exit    = 2
reason  = frame_serial_mismatch ×24；diagnostic_capture_unavailable ×1（E1/shrink_bounds，瞬态抓取失败）
```

`CullAcceptanceRunner::Evaluate` 要求 `rejected_frame_serial == baseline_frame_serial`
（同帧可比性，清单 D3 硬约束）。当前 25 组全部在该检查处短路返回 UNKNOWN，
**不会**退化成 PASS。实测 candidate_count 非空（如 E1/none=54、E5/reverse_cone=123），
说明诊断记录链本身工作；阻塞纯粹是帧序号无法对齐。

根因链（实测 + 代码核实，非推断）：

1. **跨进程帧计数器独立**：`run_d7` 当前用两个独立台架进程——Baseline 身份走
   legacy HZB 进程（`hzb_mode=None`），诊断走 two_phase 进程。两进程帧序号各自
   单调递增，天然不同，跨进程无法构成同帧证据。
2. **颜色捕获不暴露 frame_serial**：`DebugCaptureQueue::GetResultJSON`
   （`src/Vulkan/DebugCaptureQueue.cpp`）仅对 `Attachment::Buffer` 输出
   `source_frame_serial`；Color/Depth 附件只有 `frame_id`，无 `frame_serial`。
   故 `capture_identity` 取 `status.get("frame_serial")` 恒为 `None`，
   `evaluate_scenario` 回退 `int(... or 1)=1`，与诊断 frame_serial（实测 3–7）必不一致。
3. **同帧双模式架构缺口（核心）**：即便单进程，Baseline 需 `cull_identity`
   （arena 级 `CULL_BYPASS`，晚门全绘制、无剔除），诊断需正常剔除 + 故障注入
   （`rejected_stage_mask` 非空才能检出误剔除）。两种渲染模式互斥，引擎当前
   **不支持同一帧同时产出 identity 真值与正常剔除决策**。
   - `ShouldPublishPartHistory(CullIdentity)==false`（`GPUCullSystem.cpp:468`，
     P4-C 设计，`TestDebugViewLifecycle` 钉死，不可改）→ identity 每帧
     `InvalidateHistory` → GLSL 早门（`entity_gpu_cull.glsl` `two_phase_main_early`）
     因 `history VALID==0` 跳过全部部件；晚门按 bypass 全绘制。
   - 仅改 GLSL 早门令 bypass 部件早段发射，只能覆盖 `none` 故障（bypass 下
     `rejected=0`，无法检出故障误剔除），且改动渲染语义、有早/晚重绘风险，
     不满足 D3“故障注入必须检出”的核心要求，故本轮**不做**该侵入式修改。

### 3.4 故障注入检出：不可测（依赖同帧双模式）

故障注入路径本身已验证生效（`ULRE_CULL_FAULT` → `arena.flags`）。但“注入后必须
检出”需要**同帧**的 identity 真值与正常剔除决策对照；在 §3.3 同帧双模式缺口
解决前只能记 UNKNOWN，不能记 PASS。

## 4. 结论与影响

- P5-B 的**台架**与**判定器**已落地并可用；W1 后 **D1 目标创建已收口**，
  Baseline 身份可抓取，诊断记录链工作（candidate_count 非空）。
- **D7 门禁本身仍未通过**：阻塞从 `no_cull_identity_target` 推进到
  `frame_serial_mismatch`——缺**同帧双模式捕获**能力 ⇒ 无同帧真值对照 ⇒ 全 UNKNOWN。
- 因此 P5-C 的严格启用门禁**不满足**：`HZBProductionEvidence` 五项证据没有任何
  一项被实测证明，默认模式保持 `Single`（见 `doc/phase5-acceptance-summary.md`）。
- 诚实性约束：本轮**未**为凑 PASS 而跨进程传播 `frame_id` 冒充 `frame_serial`
  （两独立计数器可能巧合相等 ⇒ 伪造同帧 PASS），亦**未**改 GLSL 渲染语义。
- 本报告的 UNKNOWN 在 W10 E3 四态台账中归"未证明"态（见
  `resource-sync-range-model.md` §11）；台架/判定器/D1 收口归"已提交"，五场景可运行性归"特定场景通过"。

## 5. 后续项（需专项引擎改动，未在本阶段实施）

1. **同帧双模式捕获（D7 解锁的关键）**：让引擎在同一帧、同一 world 内既产出
   `cull_identity` 真值（全可见参考），又产出正常剔除 + 故障的诊断决策，并以
   **同一 frame_serial** 标记两者；或为 identity 颜色捕获暴露真实 `frame_serial`
   并支持单会话同帧抓取。需渲染架构设计，单独评审，不放宽剔除语义。
2. 同帧能力就绪后重跑第 2 节命令，把 `gate` 从 `UNKNOWN` 推到 `PASS`/`FAIL`，
   再据此更新 `HZBProductionEvidenceBaseline.generated.h`。

> D1 错误分支 sticky `last_error` 已实现并测试（见 §3.2），不再列为待办。
