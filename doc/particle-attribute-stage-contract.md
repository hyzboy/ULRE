# 粒子属性流与执行阶段契约

本契约是 GPU-first 粒子模拟的数据与顺序边界，不包含 GUI 节点图编辑器。CPU 参考类型位于 `inc/hgl/scene/particle/ParticleAttributeContract.h` 与 `ParticleStageContract.h`。

## 1. 状态行与渲染 ABI 分离

- `ParticleState` 为 128B、16B 对齐的 GPU 模拟行，字段与 GLSL 镜像逐字段对应；`InstanceTransformRow` 保持 64B 渲染行不变。
- 模拟只写 `ParticleState`。每帧/每步结束时由渲染准备阶段把状态转换为 `InstanceTransformRow`：position、velocity 方向/旋转、pixel_size、texture_layer，以及模拟属性中的颜色/尺寸。新增影响器不修改实例渲染 ABI。
- 属性可分别由 `ParticleAttributeLayout` 查询偏移、分量数和类型；当前采用固定的结构化布局，后续 SOA 拆分必须保留同一属性语义和字节 parity 检查。

| 属性 | 偏移 | 类型/分量 | 说明 |
|---|---:|---|---|
| Position | 0 | float3 | 世界空间位置 |
| Velocity | 16 | float3 | 世界空间速度 |
| Age | 28 | float | 已存活秒数 |
| Rotation | 32 | float4 | 四元数 (x,y,z,w) |
| AngularVelocity | 48 | float3 | 世界空间 rad/s |
| Lifetime | 60 | float | 寿命秒数，>0 |
| PixelSize | 64 | float2 | 渲染像素宽高 |
| TextureLayer | 72 | uint | Texture2DArray 层 |
| StateFlags | 76 | uint | Alive / JustSpawned / DeadPendingRecycle |
| Color | 80 | float4 | RGBA |
| Seed | 96 | float | 确定性随机种子 |
| StableID | 100 | uint | 稳定粒子身份 |

## 2. 身份与生命周期

- `StableID` 创建后随粒子状态一起搬运，不因数组下标变化而改变；压缩/swap-remove 后旧下标不再代表原粒子。
- 数组下标是存储槽位（由活跃计数与 Compact 管理），外部事件或用户逻辑只能通过 StableID 识别粒子。回收后再出生必须分配新 StableID。
- 活性由活跃计数决定，`StateFlags::Alive` 用于调试/状态机校验；死亡粒子不得进入绘制。`Seed` 在出生时确定，后续每步随机数由 Seed 与阶段/步序确定生成，不依赖数组下标或全局原子顺序。

## 3. 阶段与顺序

固定执行阶段：`EmitterSpawn → EmitterUpdate → ParticleSpawn → ParticleUpdate → ParticleCompact → RenderBuild`。

- 用户模块只能位于前四个阶段；Compact 与 RenderBuild 是引擎内部阶段。
- 同一阶段内按模块数组顺序执行，前一个模块写入后一个模块可读取；同一属性多次写入合法且顺序确定，以后写覆盖前写为准。
- `ParticleUpdate` 模块必须为 Particle 域；`EmitterSpawn/Update` 为 System 或 Emitter 域。
- 粒子更新推荐顺序：初始化 → 力的影响器（Gravity / Wind / PointAttractor / Drag / Vortex / CurlNoise）→ VelocityClamp → **唯一的 IntegrateMotion** → AgeCurves。
- 一个计划中最多一个 `IntegrateMotion`。所有力只修改速度，统一积分模块只根据速度/角速度更新位置/旋转，避免多模块重复积分。

## 4. 最小模块种类与属性

| 种类 | 阶段（默认） | 读 | 写 |
|---|---|---|---|
| SpawnDefaults | ParticleSpawn | — | 全部粒子属性（出生初始化） |
| Gravity / Wind / Drag / Vortex / CurlNoise | ParticleUpdate | Velocity | Velocity |
| PointAttractor | ParticleUpdate | Position, Velocity | Velocity |
| VelocityClamp | ParticleUpdate | Velocity | Velocity |
| IntegrateMotion | ParticleUpdate | Position, Velocity, Rotation, AngularVelocity | Position, Rotation |
| AgeCurves | ParticleUpdate | Age, Lifetime | PixelSize, Color, TextureLayer |

影响器参数使用固定 8 float 的 `ParticleModuleDesc::params`；后续新类型通过扩展描述符显式加入，不允许匿名修改属性掩码。CPU/GPU 执行计划均按同一描述顺序遍历，GPU 侧由 Compute 实现，CPU 参考实现只用于验证。

`AgeCurves` 的 8 float 参数固定为：`[0..1]` 起始像素宽高、`[2..3]` 结束像素宽高、`[4..5]` alpha 起止、`[6]` 起始图层、`[7]` 图层数量。尺寸起止宽高均需 >0 才启用；alpha 任一端 >0 则启用（RGB 不变）；图层数量 >=1 时启用离散序列。全零为 no-op，不改变粒子。

## 5. 本契约不做

- 不做 GUI 节点图可视化、脚本图解释器或事件系统。
- 不在本文件实现模拟；生命周期与积分在后续 `p2-gpu-sim-lifecycle` 工作包落地，影响器与外观曲线分别在后续工作包实现。
