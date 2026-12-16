# 多帧渲染目标验证矩阵

本文件记录全局帧槽移除后的验证覆盖与边界，避免把未自动化场景误报为已验收。

## 已自动化（真实 Vulkan GPU）

| 能力 | 测试 | 覆盖点 |
|---|---|---|
| 同世界多视图隔离 | `TestMultiviewIsolationGPU` | 同一 `ECSContext` 两个相机 / 两个不同尺寸离屏 RT；视图交错与重复提交后读回比对，后一个视图不得覆盖前一个视图像素。 |
| 多帧附件隔离、超旧槽上限创建 | `TestOffscreenUsesGPU` OS-4b/OS-4c | `PerFrame` 附件逐帧访问；同时创建 6 个离屏 RT，不再受旧 4 槽带限制。 |
| 离屏提交完成证明与槽复用 | `TestOffscreenUsesGPU` | 未手动收敛的提交通过完成凭据驱动用途收敛、槽复用与关闭收敛。 |
| 多窗口离屏/合成 | `TestMultiWindowOffscreenGPU` | 独立离屏世界绘制、resize 与主画面逐像素合成。 |
| 纯颜色离屏与世界依赖销毁 | `TestOffscreenColorOnlyGPU` | 无深度附件绘制、依赖销毁与退休时钟。 |
| 主交换链提交与关闭 | `TestMainDrawUsesGPU` | WSI acquire/失败/重建、用途登记与关闭证明。 |
| 全局帧槽契约删除 | `TestCSMIncrementalPass` Test 43 等 | 禁止复活 `HGL_FRAME_SLOT_TOTAL/MAIN`、槽带及旧取模路径。 |

## CTest 运行约束

新增 GPU 测试注册时统一：`WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}`、`RUN_SERIAL TRUE`、`TIMEOUT 180`、`SKIP_RETURN_CODE 77`；无可用设备返回 77，不视为通过。

## 仍待补齐的场景

- 多帧离屏连续两帧不同内容：`TestMultiframeOffscreenGPU` 已覆盖 PerFrame/Shared 连续帧不同背景读回、帧间变化与跨目标不覆盖；图案级细节仍由既有离屏与合成测试覆盖。
- 容量：`TestOffscreenUsesGPU` OS-4c 已验证 4 个与 CSM 级联同形的纯深度目标 + 2 个额外颜色离屏 RT 同时创建（超过旧 4 槽上限）；完整四级 CSM 逐级绘制与阴影输出联合压力未做成独立用例，由既有 CSM/阴影回归承担输出正确性。
- 异常与生命周期（已完成覆盖）：`TestOffscreenUsesGPU` 覆盖未提交槽复用（OS-2）、幂等回报（OS-3）、未知凭据/零队列 fail-closed（OS-4）、PerFrame 双槽在途（OS-4b）、已提交未回报后销毁收敛与审计归零（OS-5）；交换链 acquire 失败/resize/重建由 `TestMainDrawUsesGPU` 覆盖。未另建重复的 `TestMultiframeLifecycleGPU` 二进制。
- 基准 `example/Benchmark/MultiframeSubmissionBench.cpp` 已提供 1/4/8 RT、Shared/PerFrame 的 CPU 提交耗时基线；在途数细分与持久化基线报告仍待补。
- 同世界多视图可运行示例 `example/Offscreen/MultiviewSharedWorld.cpp` 已提供（与 `TestMultiviewIsolationGPU` 同源，有限帧渲染并读回校验）；多帧目标示例 `example/Offscreen/MultiframeTargets.cpp` 支持 `MFT_FRAMES`。
