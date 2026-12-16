# 多帧离屏提交基线（MultiframeSubmissionBench）

工具：`example/Benchmark/MultiframeSubmissionBench.cpp`（Debug 构建，本机真实 Vulkan 设备运行）。

运行命令（工作目录为仓库根）：

```
build/out/Windows_64_Debug/MultiframeSubmissionBench.exe
```

## 测试口径

- 离屏 RT 数量：1 / 4 / 8；每个 RT 的 `slot_count=2`，分别运行 `Shared` 与 `PerFrame`。
- 每项固定 30 帧，每帧按顺序调用一次 `WorldRenderTo`；每个 RT 均为 64x64 颜色+深度目标。
- 当前 `WorldRenderRunner::PrepareRenderPassSetup` 在每次准备前执行设备静默等待（单版本世界数据保护）。因此 `RenderTo` 路径是**串行基线**：`inflight_max=1`（每 RT 配置 2 槽，但当前串行路径不会同时在途提交）。
- `cpu_total_ms` / `cpu_avg_ms` 包含记录、提交与等待；`wait_idle_calls` / `wait_idle_total_ms` / `wait_idle_avg_ms` 来自 `WorldRenderRunner` 的累计观测（仅统计该等待，不参与渲染决策）；`post_wait_ms` 为总耗时扣除该等待后的部分；`tracked_objects_live` 为设备当前活跃追踪对象数（进程级资源数量代理，不是显存字节数；受前序用例退休/缓存影响）。
- 不设置耗时门限；仅作为后续等待成本优化（R5）的可重复对照。

## 本机基线（Debug，30 帧）

| RT 数 | 槽数/RT | 模式 | 每帧总 CPU (ms) | WaitIdle 次数 | WaitIdle 总耗时 (ms) | WaitIdle 平均 (ms) | 等后耗时 (ms) | 活跃追踪对象 |
|---:|---:|---|---:|---:|---:|---:|---:|---:|
| 1 | 2 | Shared | 0.781 | 30 | 5.766 | 0.192 | 17.656 | 116 |
| 1 | 2 | PerFrame | 0.746 | 30 | 5.189 | 0.173 | 17.200 | 123 |
| 4 | 2 | Shared | 2.926 | 120 | 21.502 | 0.179 | 66.264 | 150 |
| 4 | 2 | PerFrame | 3.083 | 120 | 21.587 | 0.180 | 70.908 | 178 |
| 8 | 2 | Shared | 6.008 | 240 | 43.855 | 0.183 | 136.378 | 206 |
| 8 | 2 | PerFrame | 6.818 | 240 | 46.211 | 0.193 | 158.324 | 262 |

数值随机器、Debug 构建和缓存状态波动，重点看 WaitIdle 次数与 RT 数量线性增长的等待成本，而不是绝对值本身。
