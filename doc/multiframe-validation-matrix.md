# 多帧渲染目标验证矩阵

本文件记录全局帧槽移除后的验证覆盖与边界，避免把未自动化场景误报为已验收。

## 已自动化（真实 Vulkan GPU）

| 能力 | 测试 | 覆盖点 |
|---|---|---|
| 同世界多视图隔离 | `TestMultiviewIsolationGPU` | 同一 `ECSContext` 两个相机 / 两个不同尺寸离屏 RT；视图交错、反序与重复提交、批次启停、相机矩阵更新、相机宿主销毁重建、单视图 RT resize 后与独立参考摘要比对；后一个视图/操作不得覆盖前一个视图 RT。 |
| 多帧附件隔离、超旧槽上限创建 | `TestMultiframeOffscreenGPU` / `TestOffscreenUsesGPU` | `slot_count=2` 的 PerFrame/Shared 真实清屏提交：不等待前槽即提交第二槽，等待各自提交凭据后逐槽读回颜色/深度（颜色+深度、纯颜色、纯深度），验证槽复用与另一槽保留；OS-4b/OS-4c 覆盖附件身份与超旧 4 槽创建。 |
| 离屏提交完成证明与槽复用 | `TestOffscreenUsesGPU` | 未手动收敛的提交通过完成凭据驱动用途收敛、槽复用与关闭收敛。 |
| 多窗口离屏/合成 | `TestMultiWindowOffscreenGPU` | 独立离屏世界绘制、resize 与主画面逐像素合成。 |
| 纯颜色离屏与世界依赖销毁 | `TestOffscreenColorOnlyGPU` | 无深度附件绘制、依赖销毁与退休时钟。 |
| 主交换链提交与关闭 | `TestMainDrawUsesGPU` | WSI acquire/失败/重建、用途登记与关闭证明。 |
| 全局帧槽契约删除 | `TestCSMIncrementalPass` Test 43 等 | 禁止复活 `HGL_FRAME_SLOT_TOTAL/MAIN`、槽带及旧取模路径。 |

## CTest 运行约束

新增 GPU 测试注册时统一：`WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}`、`RUN_SERIAL TRUE`、`TIMEOUT 180`、`SKIP_RETURN_CODE 77`；无可用设备返回 77，不视为通过。

## Review 整改后的补充覆盖与文档

- **失败语义（R0）**：`AppFramework::Init` 增加 `AppInitFailure` 分类（`EnvironmentUnavailable` / `InitializationFailed`）；新 GPU 测试仅对明确无图形会话/设备返回 77，其它 shader/GraphicsContext/ECS 初始化失败返回 1。
- **多槽验证（R1）**：`TestMultiframeOffscreenGPU` 显式使用 `slot_count=2` 与 `VK_FORMAT_R8G8B8A8_UNORM` 读回目标；覆盖 PerFrame 颜色+深度、纯颜色、纯深度及 Shared 多槽，直接录制清屏并在不等待前槽完成时提交下一槽，等待各自 token 后逐槽显式读回。
- **Debug Bridge（R2）**：`DebugCaptureQueue::UpdateFrameAttachments` 支持 PerFrame 槽轮转时刷新当前槽附件身份而不递增目标代次/不失败排队请求；`TestCaptureGroup` 覆盖该契约（Debug Bridge ON 的 `ULRE.Vulkan` 构建通过，`TestCaptureGroup` 通过）。为恢复 Debug Bridge ON 构建同时修正了 `CameraInfo` include、`CaptureErrorText` JSON 追加、`BufferAutoDelete` 丢弃和 `FramePassScheduler` 命名空间错误。
- **示例与基准（R3）**：`MultiframeTargets` 与 `MultiframeSubmissionBench` 显式 `slot_count=2`；基准新增 `wait_idle_calls`/`wait_idle_total_ms`/`wait_idle_avg_ms`、`post_wait_ms`、`inflight_max`、`tracked_objects_live` 输出。基线表和口径见 `doc/multiframe-submission-baseline.md`。当前 `RenderTo` 串行路径下 `inflight_max=1`，不把配置槽数误报为在途并发。
- **世界数据等待（R5）**：等待成本测量与按读者完成凭据退休/版本池方案对比见 `doc/world-data-wait-optimization.md`；本轮不切换默认生产路径。
- **URI 槽选择（R6，可选）**：当前 `rt:` 单附件槽 0 语义评估与未来显式槽选择 API 方案见 `doc/render-target-uri-slot-selection.md`，本轮不实现。

### 容量、生命周期与示例边界（仍沿用既有覆盖）

- 容量：`TestOffscreenUsesGPU` OS-4c 已验证 4 个与 CSM 级联同形的纯深度目标 + 2 个额外颜色离屏 RT 同时创建（超过旧 4 槽上限）；完整四级 CSM 逐级绘制与阴影输出联合压力未做成独立用例，由既有 CSM/阴影回归承担输出正确性。
- 异常与生命周期：`TestOffscreenUsesGPU` 覆盖未提交槽复用（OS-2）、幂等回报（OS-3）、未知凭据/零队列 fail-closed（OS-4）、PerFrame 双槽在途（OS-4b）、已提交未回报后销毁收敛与审计归零（OS-5）；交换链 acquire 失败/resize/重建由 `TestMainDrawUsesGPU` 覆盖。未另建重复的 `TestMultiframeLifecycleGPU` 二进制。
- 同世界多视图可运行示例 `example/Offscreen/MultiviewSharedWorld.cpp` 已提供（与 `TestMultiviewIsolationGPU` 同源，有限帧渲染并读回校验）；多帧目标示例 `example/Offscreen/MultiframeTargets.cpp` 支持 `MFT_FRAMES`，均显式 `slot_count=2`。

## R7 回归结果（Debug 构建，2026-12-17）

全部返回 0：`TestMultiviewIsolationGPU`、`TestMultiframeOffscreenGPU`、`TestOffscreenUsesGPU`、`TestOffscreenColorOnlyGPU`、`TestMultiWindowOffscreenGPU`、`TestMainDrawUsesGPU`、`TestCSMIncrementalPass`、`TestLineGrowthGPU`、`TestFrameSubmission`、`TestShadowUsesGPU`、`TestCardShadowGPU`；`MultiframeTargets`（`MFT_FRAMES=2`）与 `MultiframeSubmissionBench` 返回 0；Debug Bridge ON 下 `TestCaptureGroup` 返回 0。CTest 已可发现 `TestMultiviewIsolationGPU` 与 `TestMultiframeOffscreenGPU`。
