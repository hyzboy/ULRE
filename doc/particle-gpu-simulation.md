# GPU-first 粒子模拟基础（生命周期与积分）

`inc/hgl/scene/particle/ParticleSimulation.h`、`src/Scene/particle/ParticleSimulation.cpp` 与 `ShaderLibrary/compute/particle_{spawn,update,compact}.glsl` 实现粒子模拟的 GPU 执行底座；CPU 参考实现位于 `ParticleSimulationCPU.cpp`，仅用于数值对拍。

## 数据与所有权

- 状态行 `ParticleState` 为 128B、16B 对齐，驻留 GPU 的 `state A` / `state B` 两个 storage buffer；控制区 `ParticleSimulationControl`（32B）保存 active_count/spawn_base/reserved_count/overflow_count/dead_count 等 GPU 原子计数；`indirect` 缓冲由 Compact 写入 `{groups_x, alive_count, 1}`。
- 模块计划按 `ParticleModuleDesc`（64B，含 8 float 参数）上传到 GPU 模块缓冲。`ValidateParticleModulePlan` 与 `ValidateComputeParticlePlan` 在执行前拒绝非法阶段顺序、重复的 IntegrateMotion 或尚未实现的模块种类，不静默跳过。
- `GPUParticleSimulation::Shutdown` 等待本模拟队列 fence 与 `Device::WaitIdle` 后，先归还 `ShaderProgramManager` 的 compute pipeline，再经 `vk::BufferLifecycleAccess::Destroy` 释放 GPU buffer；compute command buffer 与 queue wrapper 由自身 RAII 持有并在关闭时释放。`Shutdown(false)` 仅用于「提交完成与图形完成证据均已证明」的退休路径，不做设备级等待；证据不足时保留资源并返回。
- `ParticleSimulationPush` 为 104B：前 64B 为三个 compute shader 共用的基础字段，后 40B 承载出生参数（`spawn_position[3]`、`spawn_spread`、`spawn_velocity[3]`、`spawn_velocity_spread`、`spawn_seed`）。默认参数保持与原硬编码分布完全一致，非默认值由正式发射器组件经 push 传入。

## 单步与固定步批次

单步 `GPUParticleSimulation::Step(dt, spawn_count, spawn_step_id, plan, spawn_params)` 保持同步语义（数值探针/诊断使用）：`SubmitSteps` 记录固定步子序列并异步提交（不等待 fence），`WaitLastSubmit` 等待最近提交，`IsLastSubmitComplete` 提供非阻塞完成查询。每个固定步在同一 compute command buffer 内按顺序记录：

1. **Spawn**：确定性串行 GPU pass（当前基础版为单 invocation；后续可替换为并行前缀分配）。按 `spawn_base + reserved_count` 预留槽，达到容量后 `overflow_count` 累加且不写越界；稳定 ID 为 `spawn_step_id * capacity + spawn_index + 1`，初始位置/速度与随机数使用整数哈希（可叠加发射器 seed）在 CPU/GLSL 两端同式生成。
2. **Update**：并行 dispatch（64 线程/组）读取 `state A` 写入 `state B`。`age += dt`；按模块顺序执行（当前支持 Gravity 等影响器与唯一的 IntegrateMotion）；IntegrateMotion 做 `position += velocity * dt` 及角速度四元数更新；`age >= lifetime` 标记死亡。
3. **Compact**：串行单 invocation 从 `state B` 顺序收集 Alive 行到 `state A`，保持稳定顺序并设置 `active_count/spawn_base/reserved_count/dead_count`，同时写出 `indirect = {groups_x, alive_count, 1}`。

阶段之间使用 `BufferMemoryBarrier2`：Spawn 写 state A/control 后对 Compute Shader Read 可见；Update 写 state B 后对 Compact Read 可见；批次内固定步之间建立 compute 阶段 RAW/WAR 依赖；最后一步 Compact 后 state A/control/indirect 对 Host Read 与图形间接/网格阶段可见。`Readback` 只在诊断/对拍时映射控制区与活跃状态行，不参与正式每帧路径。

`dt` 必须有限且位于 `(0, 0.25]` 秒，非法值由 CPU 入口拒绝。Update 使用 `capacity` 个槽的范围派发并按 `active_count` 早退，保证尾部越界线程不读写。

## 正式发射器组件与世界 Tick

- `ParticleEmitterComponent`（`ComponentType::ParticleEmitter`，CPU-only）承载 capacity、seed、burst、rate、fixed_dt、max_substeps、模块计划、出生位置/速度/spread、enabled/paused、requested/published revision 与 status；不持有 GPU 对象或裸指针。
- `ParticleEmitterScheduler` 按组件身份保存独立累积时间、burst 剩余、分数出生计数与步号；单 Tick 最多执行 `max_substeps`（上限 16），剩余时间保留到下一 Tick。暂停保留累积时间、步号与 GPU 状态；隐藏实体不跳过模拟；禁用立即撤发布并释放。
- `ParticleSimulationSystem` 在 `TickTransform` 相位由世界 `Tick` 驱动；`ParticleRenderPipeline::AdvanceWorldTick` 为每个已发布发射器独立生成固定步子序列并通过 `SubmitSteps` 异步提交。前一提交尚未完成时只累积时间、不阻塞其他发射器也不复用命令缓冲。
- `ParticleRenderPipeline::RunBuild` 只同步组件发布/撤发布（身份校验 `(实体, 类型, 挂载代际)`），不推进模拟；`Render` 对每个已发布发射器绑定各自 state A/indirect 并提交一次 `DrawMeshTasksIndirect`。多视图重复 `RenderTo` 不会重复模拟。
- 禁用或组件身份失效（同实体替换/卸载/销毁）时撤发布并提交世界退休队列；只有本模拟提交完成且相关图形提交已被已证明完成水位覆盖后才调用 `Shutdown(false)` 释放，不逐发射器 `WaitIdle`。
- `ParticleGroupInstaller` 随 `ComponentType::ParticleEmitter` 的 `SystemGroupID::Particle` 按需安装管线与 Tick/Build/Render 系统，不隐式强开 Primitive 组。

## 验证

- `TestParticleSimulation`（CPU 参考）覆盖出生、线性/重力积分、年龄死亡、容量溢出、Compact 回收、新 StableID、非法计划拒绝与 104B push/出生参数默认值对拍。
- `TestParticleContract` 覆盖发射器 CPU 行/配置校验与多身份独立调度（burst/rate 分数累积、max_substeps、暂停保留、禁用/非法配置、步号重置）。
- `example/Particles/GPUParticleSimulation.cpp` 为 Vulkan 实机有限帧探针（`GPSIM_FRAMES`，默认 4 帧）：执行 **100 步基础对拍 + 60 步全影响器+AgeCurves 组合对拍（共 160 步）**，验证死亡回收、活跃数/溢出数/indirect 参数与 CPU 参考一致，位置/速度/年龄/四元数在容差内对拍。本次 push 改造后实机复跑：cpu/gpu active=33、overflow=32 完全一致，`max_pos=3.8e-5`、`max_vel=4.8e-6`、`max_rot=5e-7`，全影响器 active=38/invalid=0，replay digest 保持 `55719799e8432bd6`；默认出生参数下 CPU/GPU 数值路径保持同式。
- `TestParticleRenderGPU` 已迁移为正式组件路径（真实 GPU）：覆盖空状态绘制、CPU/GPU 数值对拍与像素颜色/alpha/面积、设备 mesh 派发上限拒绝、暂停/无 Tick 继续绘制最后状态、溢出、死亡/重生、双发射器独立记录与出生位置/种子 push、多视图不重复模拟、隐藏实体继续模拟、禁用释放（完成证据后退休）、同实体组件替换的身份失效退休与 NoSource；实机 211 项检查通过。

## 外观曲线、诊断与动态演示

- `AgeCurves`（Update 阶段）将 `t=clamp(age/lifetime,0,1)` 映射到：`pixel_size` 起止绝对宽高线性插值、`color.a` 起止插值（RGB 保留）、`texture_layer` 从起始层开始的离散序列（`floor(t*layer_count)` 限幅）。全零参数为 no-op。
- `ParticleSimulationControl.invalid_count` 为累计 NaN/Inf 诊断计数；Update 检测到非法属性后原子累加并把该粒子标记死亡，不再传播到后续阶段；CPU 参考实现同步检查。
- 验证探针 `GPUParticleSimulation` 对全影响器+AgeCurves 计划输出 FNV-1a `replay digest`（比较同一设备/二进制重复运行的一致性；本次复跑 `55719799e8432bd6`，active=38、overflow=32、dead=1）。
- 动态渲染演示 `GPUInstanceDynamicParticles`（`GCDP_FRAMES=90`）已迁为正式 `ParticleEmitterComponent`：实体只挂 CPU 描述行，世界 Tick 由 `ParticleSimulationSystem` 推进，`RenderBuild` 同步发布，管线直接消费 GPU state A/indirect 绘制；示例不再持有 `GPUParticleSimulation` 或调用 `BindSimulation`，正式路径无 CPU 读回；运行期发射器/管线失败调用 `RequestExit(1)`。

## 明确边界

- 当前 Spawn/Compact 为串行 invocation，Update 并行；并行前缀紧凑与并行出生槽分配留给性能优化任务。
- 当前 GPU/CPU 模块支持全部契约内的模拟模块：Gravity、Wind、PointAttractor/Repulsor、Drag、Vortex、CurlNoise、VelocityClamp、IntegrateMotion 与 AgeCurves。
- 影响器参数约定（`ParticleModuleDesc::params`）：Gravity/Wind 使用 `[0..2]` 加速度；Drag 使用 `[0]` 阻尼系数；PointAttractor 使用 `[0..2]` 世界中心、`[3]` 强度（负值排斥）、`[4]` 半径（<=0 无截断），衰减为 `1-dist/radius`；Vortex 使用 `[0..2]` 中心、`[3]` 强度、`[4]` 半径、`[5..7]` 轴向；CurlNoise 使用 `[0]` 频率、`[1]` 加速度幅度、`[2]` 相位；VelocityClamp 使用 `[0]` 最大速度和 `[1]` 最小速度。
- AgeCurves 使用 `[0..1]` 起始像素宽高、`[2..3]` 结束像素宽高（按 `t=clamp(age/lifetime,0,1)` 线性插值；起始宽高均 >0 时启用），`[4..5]` alpha 起止（任一 >0 时启用，RGB 保留），`[6]` 起始图层、`[7]` 图层数量（>=1 时按 `floor(t*count)` 限幅取整序列）。全零参数为 no-op。
- 诊断：`ParticleSimulationControl` 提供 active_count、overflow_count、dead_count、invalid_count；Update 对任何 NaN/Inf 属性执行原子计数并标记粒子死亡，`invalid_count` 为累计诊断值。GPU/CPU 参考均检查。
- Indirect 参数已由 GPU Compact 生成并直接绑定到图形 `DrawMeshTasksIndirect`；不透明固定像素首版限制见 `doc/gpu-particle-direct-render.md`。
- 当前实机探针共 100+60 步：100 步基础对拍 + 60 步全影响器+AgeCurves 组合对拍，记录 FNV-1a replay digest 供相同设备/二进制重复运行比较；NaN/Inf 检测计数应为 0。
