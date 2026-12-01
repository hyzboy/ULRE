# Phase 5: 两阶段诊断与实机验收执行计划 (任务清单)

本文档为另一会话执行 Phase 5（P5-A、P5-B、P5-C）全部工作的精准步骤清单。每个小步骤均定义了目标文件、实现内容、验证命令及提交规范。

---

## 阶段一：P5-A 两阶段诊断记录归并与比较器升级

### 步骤 1.1：设计与升级两阶段诊断契约 (refine-a0)
- **目标**：在 GPU 诊断记录与 GLSL 结构中引入剔除相位元数据（Single / Early / Late），保持 64B ABI 兼容。
- **涉及文件**：
  - `inc/hgl/ecs/support/cull/CullDiagnosticContract.h`
  - `ShaderLibrary/module/cull/cull_diagnostic_record.glsl`
  - `ShaderLibrary/module/descriptor/ecs/entity_gpu_cull.glsl`
- **具体操作**：
  1. 在 `CullDiagnosticContract.h` 中，将 `CullDiagnosticGPURecord::hzb_sampled` 改为打包字段 `hzb_sampled_and_phase`（高位存放 `cull_phase`：`0=Single, 1=Early, 2=Late`）。保持 64 字节对齐。
  2. 在 `cull_diagnostic_record.glsl` 中，增加打包辅助函数 `pack_hzb_sampled_phase`，结构对应更新。
  3. 在 `entity_gpu_cull.glsl` 调用 `make_cull_diagnostic_record` 时，传入 `cull_push_constants.cull_phase_mode`。
- **验收验证**：
  - 静态断言通过：`sizeof(CullDiagnosticGPURecord) == 64`。
  - `ctest --test-dir build -C Release -R TestCullDiagnosticContract`
- **独立提交**：
  `refactor(cull): encode cull phase mode into diagnostic GPU record (refine-a0)`

---

### 步骤 1.2：实现同帧双阶段安全追加采集 (refine-a1)
- **目标**：解决 LateCull 覆盖 Early 诊断记录问题，同帧双阶段安全追加。
- **涉及文件**：
  - `src/ecs/support/cull/GPUCullSystem.cpp`
- **具体操作**：
  1. 定位 `GPUCullSystem::RecordCullToCommandBuffer` 中的诊断缓冲区清零逻辑（约 2412 行）：
     - 当 `active_output_stream == CullOutputStream::MainEarly` 或 `cull_phase_mode == CullPhaseMode::SinglePhase` 时：执行 `FillBuffer` 清零 `count` 与 `overflow`。
     - 当 `active_output_stream == CullOutputStream::MainLate` 时：**跳过清零**，保留已有计数，使 Late 的 `atomicAdd` 从当前偏移追加。
  2. 插入 Compute-to-Compute 屏障确保 Early 写入对 Late 可见。
  3. 在 `ProcessCullDiagnosticCapture` 中，读取解包出 `temporal_phase`，正确赋值给 `CullDiagnosticDecision`。
- **验收验证**：
  - 编写/运行双阶段诊断记录单测，验证同帧产生 Early 与 Late 混合记录，且总数正确。
  - `ctest --test-dir build -C Release -R TestCullDiagnosticController`
- **独立提交**：
  `feat(cull): support append recording for two-phase cull diagnostics (refine-a1)`

---

### 步骤 1.3：实现联合判定比较语义 (refine-a2)
- **目标**：升级比较器，消除 Early 剔除但 Late 补画被误判为 Misculled 的假阳性。
- **涉及文件**：
  - `inc/hgl/ecs/support/cull/CullDiagnosticComparator.h`
  - `src/ecs/support/cull/CullDiagnosticComparator.cpp`
  - `src/ecs/tests/TestCullDiagnosticComparator.cpp`
- **具体操作**：
  1. 在 `CullDiagnosticComparator` 中实现联合判定逻辑：
     - 若图元在 Early 中通过或在 Late 中通过，均计入 `Accepted_Union`。
     - 仅当 Baseline 可见且未在 `Accepted_Union` 中出现时，才判定为 `Misculled`。
  2. 在 `TestCullDiagnosticComparator.cpp` 补充单测用例：
     - 用例 A：Early Rejected + Late Passed $\implies$ Misculled 为 0（通过）。
     - 用例 B：Early Passed + Late Not Evaluated $\implies$ Misculled 为 0（通过）。
     - 用例 C：Early Rejected + Late Rejected + Baseline Visible $\implies$ 正确检出 Misculled。
- **验收验证**：
  - `ctest --test-dir build -C Release -R TestCullDiagnosticComparator` 全部通过。
- **独立提交**：
  `feat(cull): implement union acceptance semantics in comparator for two-phase culling (refine-a2)`

---

### 步骤 1.4：贯通诊断接口与真实故障注入验证 (refine-a3)
- **目标**：MCP / DebugBridge 端到端连接，验证 `wrong_z_comparison` 真实负例能 100% 触发报警。
- **涉及文件**：
  - `src/ecs/tests/TestFrameDebugger.cpp`
  - `tools/ulre-mcp-server/mcp_server.py`
  - `tools/ulre-mcp-server/test_mcp_review_fixes.py`
- **具体操作**：
  1. 运行带故障注入的离屏诊断捕获，确认 `wrong_z_comparison` 注入时比较器返回非零 misculled 且 MCP 诊断输出违规报警。
  2. 确认在无故障注入时正常场景返回零 misculled。
- **验收验证**：
  - `python tools/ulre-mcp-server/test_mcp_review_fixes.py` (全部 PASS)
  - `ctest --test-dir build -C Release -R "(TestFrameDebugger|Comparator)"` (全部 PASS)
- **独立提交**：
  `test(diagnostic): verify two-phase comparator with real fault injection (refine-a3)`

---

## 阶段二：P5-B D7 真实场景零误剔除门禁验收 (refine-e0 ~ refine-e6)

> ⚠️ 所有实机测试必须传入环境变量 `CB_FRAMES="4"`，严禁无界启动！

### 步骤 2.1：建立 D7 真实测试台架 (refine-e0)
- 验证 `GPUModelChessboard` 及各场景测试驱动具备指定帧数、固定相机轨迹与可重复参数。
- 确认基线离屏真值（Baseline Bypass）与待测帧能够按 frame/world/camera 对齐。

### 步骤 2.2：E1~E5 场景实机零误剔除逐项验收
按计划运行下列场景，记录实测数据：
1. **E1 静态多部件**：FlightHelmet 静态与绕转，验证部件/Meshlet 级零误剔除。
2. **E2 高遮挡边缘**：遮挡墙与棋盘格，验证遮挡边界深度与 HZB Mip 零误剔除。
3. **E3 动态移开遮挡**：动态物体移开后，验证遮挡后方几何在同帧由 Late 零延迟补画。
4. **E4 相机切镜/急转**：瞬移或大角度旋转，验证历史重置与零黑影。
5. **E5 镂空与半透明**：验证 AlphaTest 镂空正确剔除且半透明不写坏深度。

### 步骤 2.3：E6 真实故障注入全检出门禁
逐项注入四种真实 GPU 故障并执行实机捕获：
```powershell
# 1. 深度比较符号反转
$env:CB_FRAMES="4"; $env:ULRE_CULL_FAULT="wrong_z_comparison"; .\build\out\Windows_64_Release\GPUModelChessboard.exe
# 2. 包围盒收缩
$env:CB_FRAMES="4"; $env:ULRE_CULL_FAULT="shrink_bounds"; .\build\out\Windows_64_Release\GPUModelChessboard.exe
# 3. 锥体朝向反转
$env:CB_FRAMES="4"; $env:ULRE_CULL_FAULT="reverse_cone"; .\build\out\Windows_64_Release\GPUModelChessboard.exe
# 4. 强制 HZB 漏采
$env:CB_FRAMES="4"; $env:ULRE_CULL_FAULT="force_hzb_miss"; .\build\out\Windows_64_Release\GPUModelChessboard.exe
```
- **验收标准**：四种注入均 100% 触发检出并报警，未注入时误剔除率严格为 0。
- **独立提交**：记录验收报告或提交台架更新：
  `test(cull): complete D7 zero-miscull and fault injection gate acceptance (P5-B)`

---

## 阶段三：P5-C GPU 性能基准实测与生产默认启用 (refine-f0 ~ refine-f3)

### 步骤 3.1：核实 GPU 性能指标采集 (refine-f0)
- 运行有限帧，通过 `ulre-render-get_pass_metrics` 读取 `EarlyCull`、`EarlyDepth`、`HZBearly`、`LateCull`、`LateDepth`、`HZBfinal`、`UnifiedOpaque` 各子 Pass 的精确微秒数。

### 步骤 3.2：三模式性能对拍基准实测 (refine-f1)
在固定 1280x720 分辨率与高遮挡场景下对比：
1. `ULRE_HZB_MODE="off"`
2. `ULRE_HZB_MODE="single"`
3. `ULRE_HZB_MODE="two_phase"`
- **计算净收益**：确认高遮挡下 `two_phase` 的总 GPU 时间优于 `single` 与 `off`，且片元调用数大幅下降。

### 步骤 3.3：贯通生产门禁与正式启用 (refine-f2, refine-f3)
- 检查 `HZBProductionEvidence` 5 项条件全部满足：
  1. `hzb_mip_match == true`
  2. `reference_identity_match == true`
  3. `zero_misculled == true`
  4. `dynamic_recovery_valid == true`
  5. `performance_gain_valid == true`
- 将 `GPUCullSystem` 默认模式由 `Single` 切换为 `two_phase`：
  ```cpp
  // inc/hgl/ecs/support/cull/GPUCullSystem.h
  HZBMode hzb_mode_ = HZBMode::TwoPhase;
  ```
- **验收验证**：
  - 全套 CTest 100% 通过。
  - 默认模式有限帧运行 `GPUModelChessboard`，验证无报错。
- **独立提交**：
  `feat(cull): enable two-phase Hi-Z occlusion culling by default in production (P5-C)`
