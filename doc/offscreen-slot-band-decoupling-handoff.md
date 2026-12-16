# 离屏 RT 多帧基建现状与剩余性能问题交接

**更新时间**：2026-12-17  
**基线**：`feature/gpu-sim-foundation`，合并后的 HEAD `41ad7a664`  
**性质**：多帧 RT/帧槽基建已合入后的现状交接；不再是待实施旧槽带方案。

---

## 1. 当前结论

旧的“离屏 RT 与主帧共享 4 条全局帧槽带”硬限制已解除。多帧 RT 基建与 review 整改已随 `feature/multiframe-review-remediation` 合入当前分支：

- 全局 `HGL_FRAME_SLOT_*` 槽带及其分配器已移除，RT 使用自己的提交槽、命令缓冲、队列/围栏和 timeline 车道；`slot_count` 只决定该 RT 私有在途槽数量，不再占用全引擎共享数据槽带。
- 支持 PerFrame 附件集；Debug Capture 在槽轮转时刷新当前附件身份，不把槽切换误判为目标重建。
- 剩余主要基建问题不是“最多只能有 4 个离屏 RT”，而是单版本世界数据在 CPU 改写前仍执行设备级 `WaitIdle`，使多视图/多 RT 提交被串行化，尚未证明生产路径上的跨 RT GPU 重叠。

---

## 2. 已合入能力与验证边界

详细测试矩阵、示例和命令见 `doc/multiframe-validation-matrix.md`，本文件只列关键证据与边界：

1. **槽带硬限制解除**：`TestOffscreenUsesGPU` 的 OS-4c 覆盖 4 个与 CSM 级联同形的纯深度目标 + 2 个额外颜色离屏 RT 同时创建，超过旧 4 槽上限；既有 `TestMultiWindowOffscreenGPU`、`TestOffscreenColorOnlyGPU` 保持运行。
2. **多槽附件隔离**：`TestMultiframeOffscreenGPU` / `TestOffscreenUsesGPU` 使用 `slot_count=2` 覆盖 PerFrame/Shared 附件集、颜色/深度/纯颜色/纯深度提交、不等待前槽即提交下一槽、逐槽等待真实完成凭据后读回，以及槽复用与关闭收敛。
3. **多视图颜色隔离（原 U1）**：`TestMultiviewIsolationGPU` 已覆盖同世界同批次双相机/双 RT 的交错与反序提交、批次启停、相机矩阵更新、相机宿主销毁重建和单视图 resize；现有证据支持颜色数据隔离语义，但不能替代并发性能验收。
4. **联合 CSM 压力边界**：OS-4c 是 CSM 同形深度目标与额外 RT 的创建验证；没有单独的“完整四级 CSM 逐级绘制 + 额外多个 RT”联合压力用例。既有 CSM/阴影回归负责输出正确性，不应外推为联合并发验收。
5. **契约防回归**：测试矩阵记录 `TestCSMIncrementalPass` 等已断言禁止复活旧 `HGL_FRAME_SLOT_TOTAL/MAIN`、槽带和旧取模路径。

---

## 3. 剩余问题：世界数据等待（原 R5）

`WorldRenderRunner::PrepareRenderPassSetup` 在准备 CPU 可见的单版本世界数据（全局/世界地址、相机行、L2W、提交地址等）前执行 `vkDeviceWaitIdle`。这保证在途提交不再读取单版本表，但会排空整个设备。

- 测量基线、方案对比见 `doc/world-data-wait-optimization.md` 与 `doc/multiframe-submission-baseline.md`：Debug 30 帧、每 RT `slot_count=2` 时，8 个 RT（Shared）记录 240 次、总计 43.9 ms 的 `WaitIdle`/每帧 CPU 约 6.01 ms，8 个 PerFrame 为 240 次、46.2 ms/每帧 CPU 约 6.82 ms（具体数值以基线文档为准）；这是 CPU 等待账本，不是 GPU timestamp。
- 当前 `RenderTo` 串行路径下基线的 `inflight_max=1`；配置多个槽不等于生产路径已实现多个在途提交。
- 候选方案（按读者完成凭据等待、世界数据版本池、混合方案）仍只有设计/测量，未切换默认路径；实现前必须审计所有 GPU 读取入口、失败/未知/设备丢失语义、预算与稳定 BDA。

**独立支线任务**：

1. `infra-worlddata-reader-audit`：盘点所有单版本世界/全局地址、相机行、L2W 等的 GPU 读取入口与现有 `WaitIdle` 路径，形成读者凭据/版本化设计与回归清单，不改默认行为。
2. `infra-worlddata-overlap-prototype`：以可选开关做按读者等待或版本池原型，注入延迟/NotSubmitted/Failed/Unknown，测量真实 GPU 重叠与显存成本；默认保留 `WaitIdle` 与保守回退。

---

## 4. 其他相关事项

- **Bindless 整数纹理采样**：当前 `ShaderLibrary/module/descriptor/bindless_textures.glsl` 只有浮点 `texture2DArray`/`textureCubeArray` 声明，整数 `utexture2DArray` 等通用通道仍缺失。卡片阴影精确自身排除的 GPU 采样由当前工作包 `shadow-gpu-pcf` 验证/实现；若形成通用能力，再按描述符生命周期与关闭退休测试补文档和契约。
- **观察视图相关阴影（U2）**：观察相机驱动 Billboard/FixedPixelSize 阴影及多视图阴影归属策略仍待用户决定，不属于多帧 RT 基建或本期卡片代理范围。
- **卡片阴影主线**：C1–C4 为基础能力；E1 只是读回后 CPU 参考对拍的两层光栅原型，不构成 GPU 生产 PCF 验收。当前拆分见 `doc/card-shadow-proxy-p1-feasibility.md` 与会话计划，生产 `exclude_self=true` 在 P5 完成前仍显式拒绝。

---

## 5. 执行约束

- 严禁引入非 `src/Tools/TexConv` 子树的 STL；使用 HGL 容器、字符串、日志与管理侧资源生命周期。
- GPU 测试限定有限帧和外部超时，超时后按具体 PID 终止；保存 validation 证据，不以跳过（77）当作通过。
- 每个任务独立验证并独立提交（带 `Co-authored-by` trailer）；保留工作区既有用户改动，不自动 push。
