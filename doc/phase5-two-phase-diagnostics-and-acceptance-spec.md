# Phase 5: 两阶段诊断与实机验收技术规范 (P5-A ~ P5-C)

## 1. 架构目标与背景

随着 P1~P4 各阶段顺利落地，ULRE 引擎已具备完整的 8 步两阶段主帧调度（`EarlyCull -> EarlyDepth -> HZBearly -> LateCull -> LateDepth -> HZBfinal -> UnifiedOpaque EQUAL -> Translucent`）、Reversed-Z 纯深度/只读深度 Dynamic Rendering、GPU 常驻双缓冲部件级历史位图、以及两阶段双时机 HZB 归约。

然而，现有的 **剔除诊断系统与比较器（`CullDiagnosticController` / `CullDiagnosticComparator`）** 仍沿用单阶段剔除假设：
1. **GPU 诊断缓冲覆盖风险**：`GPUCullSystem::RecordCullToCommandBuffer` 在每次 dispatch 前无条件清零诊断缓冲头（`FillBuffer count = 0`），导致同帧 LateCull 派发直接覆盖 EarlyCull 写入的诊断记录。
2. **记录缺少相位元数据**：`CullDiagnosticGPURecord` / `cull_diagnostic_record.glsl` 未在 GPU 端记录是由 `Early` 还是 `Late` 剔除所产生，主机端只能根据全局请求静态赋值。
3. **比较器假阳性误判**：现有 `CompareVisibleToRejected` 简单比对 Baseline 与 Rejected；在两阶段模式下，一个历史不可见的有效物体在 Early 阶段被拒绝是符合预期的，只要它在 Late 阶段被正确通过并补画，就属于**正常两阶段调度行为**，旧比较器会将其误报为误剔除（Misculled）。

Phase 5 的核心任务是：
- **P5-A**：升级两阶段诊断契约、同帧安全追加收集机制与联合判定比较器语义。
- **P5-B**：在 D7 五类真实工况（静态多部件、高遮挡边缘、动态恢复、相机急转与镂空透明）下实现零误剔除实机门禁，并验证真实故障注入 100% 检出。
- **P5-C**：通过 GPU Timestamp 基准实测核验三模式性能净收益，贯通 `HZBProductionEvidence` 生产门禁，正式默认启用两阶段 Hi-Z 模式。

---

## 2. P5-A 两阶段诊断契约与比较器升级技术设计

### 2.1 GPU 诊断记录与 GLSL 结构升级

#### 2.1.1 结构字段与 ABI 对齐
`CullDiagnosticGPURecord` 在 C++ 与 GLSL（`cull_diagnostic_record.glsl`）中严格保持 64 字节与 16 字节对齐。
在现有字段中，`uint32_t geometry_id` 当前在实体粗剔除与部件剔除中恒传 `0u`，且 `hzb_sampled` 仅占用低 1 位。为了在不改变 64B 结构尺寸与破坏既有偏移的前提下携带相位信息：

方案：在 `CullDiagnosticGPURecord` 增加 `cull_phase` 标识，或将 `hzb_sampled` 高 16 位定义为 `cull_phase`：
```cpp
// inc/hgl/ecs/support/cull/CullDiagnosticContract.h
struct alignas(16) CullDiagnosticGPURecord
{
    uint32_t entity_index = 0;
    uint32_t entity_generation = 0;
    uint32_t template_id = 0;
    uint32_t part_row = kCullDiagnosticInvalidRow;
    uint32_t geometry_id = 0;
    uint32_t evaluated_stage_mask = 0;
    uint32_t rejected_stage_mask = 0;
    uint32_t meshlet_row = kCullDiagnosticInvalidRow;
    uint32_t hzb_mip = 0;
    uint32_t screen_texel_min_x = 0;
    uint32_t screen_texel_min_y = 0;
    uint32_t screen_texel_max_x = 0;
    uint32_t screen_texel_max_y = 0;
    float nearest_depth = 1.0f;
    float hzb_extreme_depth = 0.0f;
    uint32_t hzb_sampled_and_phase = 0; // [0..7]: hzb_sampled, [8..15]: cull_phase (0=Single, 1=Early, 2=Late)
};
```
在 GLSL 端 `cull_diagnostic_record.glsl` 中：
```glsl
// 打包与解包宏
#define CULL_DIAGNOSTIC_PHASE_SINGLE 0u
#define CULL_DIAGNOSTIC_PHASE_EARLY  1u
#define CULL_DIAGNOSTIC_PHASE_LATE   2u

uint pack_hzb_sampled_phase(uint sampled, uint phase) {
    return (sampled & 0xFFu) | ((phase & 0xFFu) << 8u);
}
uint unpack_cull_phase(uint packed) {
    return (packed >> 8u) & 0xFFu;
}
```
`entity_gpu_cull.glsl` 在调用 `make_cull_diagnostic_record` 时，传入 `cull_push_constants.cull_phase_mode`。

### 2.2 同帧两阶段诊断追加协议

#### 2.2.1 缓冲区头清零控制
在 `GPUCullSystem::RecordCullToCommandBuffer` 中：
- 当 `active_output_stream == CullOutputStream::MainEarly` 或 `cull_phase_mode == CullPhaseMode::SinglePhase` 时：
  清零 `count` 与 `overflow`，初始化 `capacity` 与 `frame_serial`。
- 当 `active_output_stream == CullOutputStream::MainLate` 时：
  **严禁清零** `count` 与 `overflow`！仅更新 `frame_serial`（若需要），保留 Early 写入的 `count`。
  由于 GPU 诊断记录使用 `atomicAdd(diagnostic_buffer.count, 1u)`，Late 剔除着色器将自动从 Early 结束处的下标继续追加记录。
- 插入精确的 Buffer Memory Barrier：
  确保 Early 阶段的 Compute 写入对 Late 阶段的 Compute `atomicAdd` 与写操作可见。

### 2.3 联合比较判定语义（Union Comparison）

#### 2.3.1 核心数学模型
在单阶段模式下：
$$\text{Misculled} = \{ x \in \text{BaselineVisible} \mid x \in \text{Rejected} \}$$

在两阶段模式（TwoPhase）下：
每个实体/部件/Meshlet 在同帧会产生独立的决策路径：
- $R_{\text{early}}$：Early 阶段生成的拒绝记录集合；
- $A_{\text{early}}$：Early 阶段通过的发射图元（历史可见命中）；
- $R_{\text{late}}$：Late 阶段生成的拒绝记录集合；
- $A_{\text{late}}$：Late 阶段通过的发射图元（本帧补画）。

**联合存活集合**：
$$\text{Accepted}_{\text{union}} = A_{\text{early}} \cup A_{\text{late}}$$
$$\text{Rejected}_{\text{final}} = \{ x \in (R_{\text{early}} \cap R_{\text{late}}) \lor (x \in R_{\text{late}} \land x \notin A_{\text{early}}) \}$$

**误剔除（Misculled）判定契约**：
一个在 Baseline（离屏全绘制真值）中可见的图元 $x \in \text{BaselineVisible}$，**仅当** $x \notin \text{Accepted}_{\text{union}}$ 时，才被判定为误剔除！
如果 $x$ 满足：
- Early 被剔除（$x \in R_{\text{early}}$），但在 Late 中通过并成功补画（$x \in A_{\text{late}}$） $\implies$ **合法的遮挡补画，非误剔除**。
- Early 命中（$x \in A_{\text{early}}$），在 Late 中不发射 $\implies$ **合法的历史命中，非误剔除**。
- Early 被剔除，且 Late 亦被 HZB 剔除（$x \in R_{\text{late}}$），但 Baseline 中实际该图元被绘制 $\implies$ **真实误剔除（Misculled），触发断言/报警**。

#### 2.3.2 比较器接口升级
在 `CullDiagnosticComparator` 中扩展接口：
```cpp
static bool CompareTwoPhaseVisibleToRejected(
    const hgl::ValueArray<CullDiagnosticIdentity> &baseline_visible,
    const hgl::ValueArray<CullDiagnosticDecision> &decisions,
    hgl::ValueArray<CullDiagnosticIdentity> &out_misculled);
```
算法步骤：
1. 遍历 `decisions`：
   按 `identity`（`entity_index, entity_generation, template_id, part_row, meshlet_row`）建立决策索引表。
2. 识别每个身份的最终状态：
   - 若存在任一 `outcome == Passed`（无论来自 Early 还是 Late），标记该身份为 `Passed`。
   - 若所有阶段均为 `Rejected`，记录其首个被剔除的阶段与原因。
3. 将 `baseline_visible` 与最终状态比对：
   仅将未在 `Passed` 集合中且命中 `Rejected` 规则的图元加入 `out_misculled`。

---

## 3. P5-B D7 真实工况零误剔除门禁

### 3.1 真实场景矩阵
| 工况标识 | 测试场景 | 核心验证重点 | 门禁判定指标 |
|---------|---------|-------------|-------------|
| **E1** | FlightHelmet 静态与绕转 | 多部件层次模板、深层 Meshlet | 零误剔除、闭包校验 100% |
| **E2** | 遮挡墙与棋盘格高遮挡 | 遮挡边缘、HZB Mip 跨越 | 深度交界处零破面与零误剔除 |
| **E3** | 动态移开遮挡 | 遮挡物移开后同帧 Late 恢复补画 | 零延迟复原、无黑影/空洞 |
| **E4** | 相机瞬移/快速切镜 | 历史失效、Generation 更新 | 切镜首帧安全回退全量 Late 补画 |
| **E5** | 镂空与半透明工况 | AlphaTest 深度预通道不写坏深度 | 透明物体不进 HZB，镂空正确剔除 |

### 3.2 真实故障注入检出（E6）
必须在真实渲染与剔除管线中验证四种注入故障能被比较器 100% 捕获：
1. `wrong_z_comparison`：反转 HZB 比较符号（Reversed-Z 下用小于等于代替大于等于），必须触发大面积 `Misculled` 报警。
2. `shrink_bounds`：包围盒缩小 50%，视锥边缘物体必须检出误剔除。
3. `reverse_cone`：Meshlet 锥体朝向反转，背面与正面朝向判断颠倒导致误剔除。
4. `force_hzb_miss`：强行将采样深度置为 0，导致遮挡剔除误杀可见物体。

---

## 4. P5-C GPU 性能基准与生产默认启用

### 4.1 采集能力校验（F0）
通过 `GpuQueryProfiler` 采集各子 Pass 时间戳：
- `EarlyCull` (CS)
- `EarlyDepth` (VS/FS)
- `HZBearly` (CS)
- `LateCull` (CS)
- `LateDepth` (VS/FS)
- `HZBfinal` (CS)
- `UnifiedOpaque` (VS/FS)

### 4.2 三模式性能实验（F1）
在固定相机轨迹与相同分辨率（如 1280x720）下，运行 Chessboard 场景（高遮挡）：
- `Off` 模式：无 Hi-Z，前向全量绘制。
- `Single` 模式：单阶段 Hi-Z，每帧全量片元着色。
- `TwoPhase` 模式：两阶段 Hi-Z + UnifiedOpaque `EQUAL` 零 Overdraw。

**收益判定公式**：
$$\text{NetGain} = T_{\text{gpu}}(\text{Single}) - T_{\text{gpu}}(\text{TwoPhase}) > 0$$
高遮挡下，片元调用数（Fragment Shader Invocations）应下降 40% 以上，主着色阶段耗时显著收缩。

### 4.3 生产门禁贯通与默认切换（F2, F3）
核验 `HZBProductionEvidence`：
1. `hzb_mip_match == true`
2. `reference_identity_match == true`
3. `zero_misculled == true`
4. `dynamic_recovery_valid == true`
5. `performance_gain_valid == true`

全部条件具备时，将引擎默认剔除模式置为 `two_phase`，保留环境变量 `ULRE_HZB_MODE` 供回退调试。
