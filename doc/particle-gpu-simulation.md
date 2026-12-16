# GPU-first 粒子模拟基础（生命周期与积分）

`inc/hgl/scene/particle/ParticleSimulation.h`、`src/Scene/particle/ParticleSimulation.cpp` 与 `ShaderLibrary/compute/particle_{spawn,update,compact}.glsl` 实现粒子模拟的 GPU 执行底座；CPU 参考实现位于 `ParticleSimulationCPU.cpp`，仅用于数值对拍。

## 数据与所有权

- 状态行 `ParticleState` 为 128B、16B 对齐，驻留 GPU 的 `state A` / `state B` 两个 storage buffer；控制区 `ParticleSimulationControl`（32B）保存 active_count/spawn_base/reserved_count/overflow_count/dead_count 等 GPU 原子计数；`indirect` 缓冲由 Compact 写入 `{groups_x, alive_count, 1}`。
- 模块计划按 `ParticleModuleDesc`（64B，含 8 float 参数）上传到 GPU 模块缓冲。`ValidateParticleModulePlan` 与 `ValidateComputeParticlePlan` 在执行前拒绝非法阶段顺序、重复的 IntegrateMotion 或尚未实现的模块种类，不静默跳过。
- `GPUParticleSimulation::Shutdown` 等待本模拟队列 fence 与 `Device::WaitIdle` 后，先归还 `ShaderProgramManager` 的 compute pipeline，再经 `vk::BufferLifecycleAccess::Destroy` 释放 GPU buffer。独立 compute queue 由 `Device` 管理，不在业务层裸 delete。

## 单步流程

每步 `GPUParticleSimulation::Step(dt, spawn_count, spawn_step_id, plan)` 在同一 compute command buffer 内按顺序记录：

1. **Spawn**：确定性串行 GPU pass（当前基础版为单 invocation；后续可替换为并行前缀分配）。按 `spawn_base + reserved_count` 预留槽，达到容量后 `overflow_count` 累加且不写越界；稳定 ID 为 `spawn_step_id * capacity + spawn_index + 1`，默认状态和随机数用整数哈希在 CPU/GLSL 两端同式生成。
2. **Update**：并行 dispatch（64 线程/组）读取 `state A` 写入 `state B`。`age += dt`；按模块顺序执行（当前支持 Gravity 与唯一的 IntegrateMotion）；Gravity 修改速度，IntegrateMotion 做 `position += velocity * dt` 及角速度四元数更新；`age >= lifetime` 标记死亡。
3. **Compact**：串行单 invocation 从 `state B` 顺序收集 Alive 行到 `state A`，保持稳定顺序并设置 `active_count/spawn_base/reserved_count/dead_count`，同时写出 `indirect = {groups_x, alive_count, 1}`。

阶段之间使用 `BufferMemoryBarrier2`：Spawn 写 state A/control 后对 Compute Shader Read 可见；Update 写 state B 后对 Compact Read 可见；Compact 后 state A/control/indirect 对 Host Read 可见。每步提交后等待 queue fence；`Readback` 只在诊断/对拍时映射控制区与活跃状态行，不参与正式每帧路径。

`dt` 必须有限且位于 `(0, 0.25]` 秒，非法值由 CPU 入口拒绝。Update 使用 `capacity` 个槽的范围派发并按 `active_count` 早退，保证尾部越界线程不读写。

## 验证

- `TestParticleSimulation`（CPU 参考）覆盖出生、线性/重力积分、年龄死亡、容量溢出、Compact 回收、新 StableID 与非法计划拒绝。
- `example/Instancing/GPUParticleSimulation.cpp` 为 Vulkan 实机有限帧探针（`GPSIM_FRAMES`，默认 4 帧）：执行 100 步 GPU Spawn/Update/Compact，验证死亡回收、活跃数/溢出数/indirect 参数与 CPU 参考一致，位置/速度/年龄/四元数在容差内对拍。实机测试结果：cpu/gpu active 与 overflow 完全一致，`max_pos=3.9e-5`、`max_vel=4.8e-6`、`max_rot=5e-7`。

## 外观曲线、诊断与动态演示

- `AgeCurves`（Update 阶段）将 `t=clamp(age/lifetime,0,1)` 映射到：`pixel_size` 起止绝对宽高线性插值、`color.a` 起止插值（RGB 保留）、`texture_layer` 从起始层开始的离散序列（`floor(t*layer_count)` 限幅）。全零参数为 no-op。
- `ParticleSimulationControl.invalid_count` 为累计 NaN/Inf 诊断计数；Update 检测到非法属性后原子累加并把该粒子标记死亡，不再传播到后续阶段；CPU 参考实现同步检查。
- 验证探针 `GPUParticleSimulation` 对全影响器+AgeCurves 计划输出 FNV-1a `replay digest`。相同设备、相同二进制连续两次运行得到相同 digest（实测两次均为 `55719799e8432bd6`，active=38、overflow=32、dead=1）。
- 动态渲染演示 `GPUInstanceDynamicParticles`（`GCDP_FRAMES=90`）每帧在 GPU 执行 Spawn/Update/Compact（含 AgeCurves），将当前状态对拍桥接写入 `InstanceBatch` 动态 ring，使用 `VelocityAligned + FixedPixelSize` 与内置 Square 绘制。90 帧有限运行 rc=0、无 VUID；实测 step 90：active=190、overflow=37、dead=2，texture_layer 随年龄步进。该演示的 CPU 读回是当前阶段 GPU 模拟到通用实例渲染的桥接路径，不把该读回称为正式无停顿渲染路径。

## 明确边界

- 当前 Spawn/Compact 为串行 invocation，Update 并行；并行前缀紧凑与并行出生槽分配留给性能优化任务。
- 当前 GPU/CPU 模块支持全部契约内的模拟模块：Gravity、Wind、PointAttractor/Repulsor、Drag、Vortex、CurlNoise、VelocityClamp、IntegrateMotion 与 AgeCurves。
- 影响器参数约定（`ParticleModuleDesc::params`）：Gravity/Wind 使用 `[0..2]` 加速度；Drag 使用 `[0]` 阻尼系数；PointAttractor 使用 `[0..2]` 世界中心、`[3]` 强度（负值排斥）、`[4]` 半径（<=0 无截断），衰减为 `1-dist/radius`；Vortex 使用 `[0..2]` 中心、`[3]` 强度、`[4]` 半径、`[5..7]` 轴向；CurlNoise 使用 `[0]` 频率、`[1]` 加速度幅度、`[2]` 相位；VelocityClamp 使用 `[0]` 最大速度和 `[1]` 最小速度。
- AgeCurves 使用 `[0..1]` 起始像素宽高、`[2..3]` 结束像素宽高（按 `t=clamp(age/lifetime,0,1)` 线性插值；起始宽高均 >0 时启用），`[4..5]` alpha 起止（任一 >0 时启用，RGB 保留），`[6]` 起始图层、`[7]` 图层数量（>=1 时按 `floor(t*count)` 限幅取整序列）。全零参数为 no-op。
- 诊断：`ParticleSimulationControl` 提供 active_count、overflow_count、dead_count、invalid_count；Update 对任何 NaN/Inf 属性执行原子计数并标记粒子死亡，`invalid_count` 为累计诊断值。GPU/CPU 参考均检查。
- Indirect 参数已由 GPU Compact 生成并验证；将其直接绑定到图形间接绘制命令属于后续渲染集成工作。
- 当前实机探针包含 60 步全影响器+AgeCurves 组合对拍，记录 FNV-1a replay digest 供相同设备/二进制重复运行比较；NaN/Inf 检测计数应为 0。
