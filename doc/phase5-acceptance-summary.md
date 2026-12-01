# P5 验收总结（P5-A / P5-B / P5-C）

结论：**P5-A 落地完成；P5-B/P5-C 门禁未通过 ⇒ 默认模式保持 `Single`。**
本文件不伪造 PASS：任何没有实测支撑的项都记为未通过并写明阻塞原因。

## 1. 交付物

| 阶段 | 内容 | 提交 |
|------|------|------|
| P5-A | 诊断记录携带相位（`hzb_sampled_and_phase`，bit 8-15）、两阶段追加采集、联合验收比较器、`ULRE_CULL_FAULT` 故障注入 | A1-A4 |
| P5-B | `CullAcceptanceFixture`（E1-E5）、`CullAcceptanceRunner` + DebugBridge/MCP `run_cull_acceptance`、`tools/hzb-acceptance/run_d7.py` | B1-B3 |
| P5-C | `CB_HZB_BENCH` 定帧逐 pass 基准、`tools/hzb-acceptance/bench.py`、证据生成头、默认模式门禁、本总结 | C1-C4 |

## 2. 门禁逐项状态

| 证据项 | 状态 | 依据 |
|--------|------|------|
| `hzb_mip_match` | 未证明 | 无 Baseline 真值（D7 全 UNKNOWN） |
| `reference_identity_match` | 未证明 | 同上 |
| `zero_misculled` | **未通过** | `doc/phase5-d7-acceptance-report.md`：25/25 UNKNOWN |
| `dynamic_recovery_valid` | 未证明 | E3 场景可运行（exit 0），但无真值判定补画 |
| `performance_gain_valid` | **未通过** | `doc/phase5-performance-report.md`：single/two_phase 无 GPU 计时 |

因为五项没有一项被实测证明，`HZBProductionEvidenceBaseline.generated.h` 保持
五项全 `false`，`IsTwoPhaseDefaultAllowed()` 返回 false，`GPUCullSystem` 默认
`HZBMode::Single`（`TestHZBDiagnosticHistoryGate` 已钉住该行为）。

## 3. 实测通过的项（可复跑）

```powershell
# 台架：五场景定帧运行，全部 exit 0、无 [ERROR]
$env:CAF_FRAMES="4"; $env:ULRE_HZB_MODE="two_phase"
foreach ($s in "E1","E2","E3","E4","E5") {
    $env:CAF_SCENARIO=$s; & .\build\out\Windows_64_Release\CullAcceptanceFixture.exe
}

# 非法输入 fail-fast（exit 2）
$env:CAF_SCENARIO="E9";            & .\build\out\Windows_64_Release\CullAcceptanceFixture.exe
$env:CAF_SCENARIO="E2"; $env:CB_FRAMES="4"; $env:ULRE_CULL_FAULT="bogus_fault"
& .\build\out\Windows_64_Release\GPUModelChessboard.exe

# 判定器三态（实测 FAIL / PASS / UNKNOWN 三种返回）
python tools/hzb-acceptance/run_d7.py --frames 200   # 当前 gate=UNKNOWN, exit=2
python tools/hzb-acceptance/bench.py  --frames 60    # 当前 exit=2
```

## 4. 判定契约（CPU 侧口径，本轮修订）

- `CompareTwoPhaseVisibleToRejected` 新增缺观测统计：Baseline 可见但在决策集中
  找不到任何匹配观测（缺阶段、记录截断、不同代际）时不再被静默跳过，而是计入
  `missing_observation_count` 并使判定不成立——**缺观察 ≠ 通过**。
- `run_cull_acceptance` 相应返回 `UNKNOWN`（`reason="missing_observations"`），
  结果 JSON 新增 `missing_observation_count` 字段；`misculled_count > 0` 仍优先判
  FAIL（已观测到的错误不被证据不足掩盖）。同一身份重复 Early/Late 拒绝按聚合去重
  只计 1 条误剔除。

## 5. 阻塞项与后续

1. **`cull_identity` 离屏目标不建立**（D7 的真值来源）
   - 现象：`requested_mode` 从 `cull_identity` 复位为 `off`，`list_capture_targets`
     只有 swapchain；`GPUModelChessboard` 上同样复现。
   - 下一步：把 `DebugViewPass` 的错误串暴露到 `get_debug_view`，区分
     `unsupported_scene_batch` / `identity_format_unavailable`；再补齐材质程序
     变体对 `CullIdentity` interstage 语义的支持。
2. **HZB 模式下 profiler 历史不填充**（C2 的性能对照）
   - 现象：`[HZB_BENCH] unavailable mode=single|two_phase reason=no_gpu_history`，
     `off` 模式正常。
   - 下一步：核对 HZB 额外 compute 提交路径与 `ReadResults` 的回收顺序。
3. 以上两项修好后重跑 `run_d7.py` 与 `bench.py`，只有 `gate=PASS` 且
   `performance_gain_valid=true` 才允许把生成头对应位改为 `true`。

## 6. 实验性强制启用

证据补齐前，需要手工验证两阶段时可显式覆盖（不影响默认行为）：

```powershell
$env:ULRE_HZB_MODE="two_phase"
```

该覆盖只影响当前进程；`ULRE_HZB_MODE` 非法值仍 fail-fast（初始化失败）。
