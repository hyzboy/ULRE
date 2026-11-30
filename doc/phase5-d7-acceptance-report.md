# P5-B / D7 零误剔除门禁验收报告

状态：**未通过（UNKNOWN）**。本报告只记录实测结果，不含推断性 PASS。

## 1. 被测对象

| 项 | 值 |
|----|----|
| 场景源 | `example/Cull/CullAcceptanceFixture.cpp`（`CAF_SCENARIO=E1..E5`） |
| 判定器 | `CullAcceptanceRunner::Evaluate()` / DebugBridge `run_cull_acceptance` / MCP `run_cull_acceptance` |
| 诊断 | `ULRE_HZB_MODE=two_phase`，two_phase 诊断（`execution=cumulative`，`stage_mask=1<<8`） |
| 失败模式 | `ULRE_CULL_FAULT=wrong_z_comparison|shrink_bounds|reverse_cone|force_hzb_miss` |
| 分辨率 | 1280×720（台架固定） |
| 设备 | AMD Radeon RX 6700 XT（驱动来自 Vulkan 设备属性，见运行日志） |
| 定帧 | 身份抓帧 `CAF_FRAMES=200`；诊断会话 `CAF_FRAMES=3000000`（会话内由脚本终止） |

## 2. 复跑命令

```powershell
# 1) 单场景冒烟（5 个场景都应 exit 0）
$env:CAF_FRAMES="4"; $env:ULRE_HZB_MODE="two_phase"
foreach ($s in "E1","E2","E3","E4","E5") {
    $env:CAF_SCENARIO=$s
    & .\build\out\Windows_64_Release\CullAcceptanceFixture.exe
}

# 2) D7 门禁（25 组：5 场景 × {未注入 + 4 种故障}）
python tools/hzb-acceptance/run_d7.py --frames 200 --json build/d7_result.json
```

## 3. 实测结果

### 3.1 场景可运行性：PASS

E1-E5 在 `CAF_FRAMES=4`、`ULRE_HZB_MODE=two_phase` 下全部 `exit=0`，输出无
`[ERROR]` / 无 Vulkan 校验错误。非法 `CAF_SCENARIO=E9` 与非法
`ULRE_CULL_FAULT=bogus_fault` 均 fail-fast（`exit=2`），符合设计。

### 3.2 D7 判定：UNKNOWN（25/25）

```
gate    = UNKNOWN
counts  = { pass: 0, fail: 0, unknown: 25 }
exit    = 2
reason  = no_cull_identity_target（每个场景/故障组合相同）
```

原因链（实测，非推断）：

1. 台架以 `CAF_DEBUG_VIEW=cull_identity` 启动，初始化日志确认请求已发出：
   `[CAF] CAF_DEBUG_VIEW=cull_identity`。
2. 运行中 `get_debug_view` 返回 `mode=off, requested_mode=off, target_id=0`，
   `list_capture_targets` 只列出 swapchain（`target_id=1`）——`cull_identity`
   独立离屏目标从未建立。
3. `DebugViewPass::Record()` 在目标建立失败或批次不支持该视图时会
   `SetStatus(..., mode=Off, error)`，并在 `requested_mode==CullIdentity` 时把
   请求复位为 `Off` —— 与观测到的“请求被吞掉”一致。
4. 同一现象在 `GPUModelChessboard`（`CB_DEBUG_VIEW=cull_identity`）上复现，
   说明不是台架特有，而是 `cull_identity` 视图当前无法产出可抓取目标。

因为没有 Baseline 可见身份，`run_cull_acceptance` 按设计只能返回
`UNKNOWN`（`no_baseline_visible`），**不会**退化成 PASS。

### 3.3 故障注入检出：不可测

故障注入路径本身已验证生效（`ULRE_CULL_FAULT` → `arena.flags`，
`mask=0x200/0x2200` 实测），但“注入后必须检出”需要 Baseline 可见身份做对照；
在 3.2 未解决前只能记 UNKNOWN，不能记 PASS。

## 4. 结论与影响

- P5-B 的**台架**与**判定器**已落地并可用（B1/B2 已验证：故障名解析、
  三态语义、跨进程 `run_cull_acceptance` 实测 FAIL/PASS/UNKNOWN 三种返回）。
- **D7 门禁本身未通过**：缺 `cull_identity` 可抓取目标 ⇒ 无真值 ⇒ 全 UNKNOWN。
- 因此 P5-C 的严格启用门禁**不满足**：`HZBProductionEvidence` 五项证据没有任何
  一项被实测证明，默认模式保持 `Single`（见 `doc/phase5-acceptance-summary.md`）。

## 5. 后续项（未在本阶段实施）

1. 定位 `cull_identity` 视图目标未建立的具体错误码（`PrepareBatch` 的
   `unsupported_scene_batch` / `identity_format_unavailable` 二选一）：需要把
   `DebugViewPass` 的错误串暴露到 `get_debug_view` 结果里。
2. 让 `CullIdentity` interstage varying 在材质程序变体中可用（当前推测为
   程序未生成该语义 ⇒ `PrepareBatch` 拒绝）。
3. 目标能力就绪后重跑本报告第 2 节命令，把 `gate` 从 `UNKNOWN` 推到
   `PASS`/`FAIL`，再据此更新 `HZBProductionEvidenceBaseline.generated.h`。
