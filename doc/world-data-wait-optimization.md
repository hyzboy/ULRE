# 世界数据等待成本与优化可行性（R5）

## 现状与基线

`WorldRenderRunner::PrepareRenderPassSetup` 在每次准备 CPU 可见的单版本世界数据（GlobalAddresses / WorldAddresses / 相机行 / L2W / 提交地址等）前执行 `vkDeviceWaitIdle`（经 `RunRawQueueOp` 记账）。该等待保证在途提交不再读取这些单版本 GPU 表，但会排空整个设备，使多视图、CSM、离屏 pass 之间无法保持 CPU/GPU 重叠。

基线来自 `example/Benchmark/MultiframeSubmissionBench.cpp`（Debug、30 帧、每个 RT `slot_count=2`，每次 `RenderTo` 都走串行准备路径）：

| RT 数 | 模式 | WaitIdle 次数/30 帧 | WaitIdle 总耗时 (ms) | WaitIdle 平均 (ms) | 每帧 CPU (ms) |
|---:|---|---:|---:|---:|---:|
| 1 | Shared | 30 | 5.8 | 0.19 | 0.78 |
| 4 | Shared | 120 | 21.5 | 0.18 | 2.93 |
| 8 | Shared | 240 | 43.9 | 0.18 | 6.01 |
| 8 | PerFrame | 240 | 46.2 | 0.19 | 6.82 |

等待次数随 `RenderTo` 调用数线性增长，平均单次等待虽短，但在多离屏目标/多视图场景会把所有 GPU 工作串行化；`WaitIdle` 的成本会在驱动侧 GPU 有实际负载时进一步放大。`MultiframeSubmissionBench` 当前报告的 `inflight_max=1` 正是该串行路径的结果，不能代表多槽能力上限。

## 候选方案对比

### A. 完成凭据驱动的按读者退休（推荐先做设计原型）

- 思路：为单版本世界数据的每个 GPU 读者登记真实提交 token；CPU 更新前只等待仍持有该数据版本读取凭据的提交，而不是设备静默。
- 正确性前提：所有 GPU 读取必须经统一登记入口（draw/cull/compute 路径不得绕过），提交失败/未知必须保持冻结直至可判定；新提交在旧读者未退休前不得复用会被重写的版本。
- 收益：不同队列/无关 RT 的提交不需要互相等待；多槽在途可以真正重叠。
- 成本与风险：需要审计所有读取入口（GlobalAddresses、WorldAddresses、Camera rows、L2W、Meshlet 地址等），漏登记会造成读取旧/被覆盖数据的静默错误；需要失败注入（NotSubmitted/Failed/Unknown）回归和保守回退开关。

### B. 版本化世界数据池

- 思路：单版本表改为按在途提交/视图上下文分配的版本槽（例如 2–3 份），提交完成后由 token 退休槽；CPU 写入新槽，提交记录旧槽并在完成凭据到达后回收。
- 正确性前提：同一版本不可被同时在途写入；全局/世界地址、相机行、L2W 的索引偏移按版本一致，GPU 侧地址解析必须绑定提交对应版本。
- 收益：在 N 份预算内可消除等待；正确性较易通过版本隔离证明。
- 成本与风险：每个版本线性放大世界表、相机行与相关 SSBO/显存；需要版本预算、耗尽策略（等待或阻塞）与地址表 ABI 调整；跨世界/多视图共享关系复杂。

### C. 分阶段混合（只版本化高频/小表）

- 思路：先对相机行、L2W 等小表做版本化，GlobalAddresses/WorldAddresses 仍单版本并只等待相关读者；或对没有 GPU 读取的更新路径快速跳过等待。
- 收益：较小改动即可减少部分等待；风险是可变的混合规则需要清晰不变量，容易出现“部分路径仍在等待、部分路径漏等”的维护负担。

## 建议决策（暂不切换默认生产路径）

1. 保留当前 `WaitIdle` 路径作为默认与故障回退；本次不把任何实验性优化切入生产。
2. 下一步首先做 A 的**度量原型**：在隔离分支记录每个提交的读者令牌，比较“按读者等待”与 `WaitIdle` 的实际等待时间差，并注入 NotSubmitted/Failed/Unknown 验证冻结与回退。
3. 若 A 的审计覆盖成本过高或收益受限，再评估 B 的 2 槽版本池原型并测量显存/对象增量；不在缺少数据时直接扩容全局表。
4. 验收标准：所有现有回归（FrameSubmission、MainDraw、OffscreenUses、MultiviewIsolation、MultiframeOffscreen、CSM、LineGrowth、Shadow/CardShadow）在优化开关开启/关闭下均通过，零 validation 错误；优化开关开启时没有绕过登记入口的读取。

## 当前结论

当前可复现基线已经记录（见上表及 `doc/multiframe-submission-baseline.md`）。在完成 A 的读取入口审计与失败注入原型前，不修改默认渲染路径；R5 的交付是测量与决策记录，不是生产切换。
