# GPU 粒子直连首版（阶段三）

本文记录阶段三已落地的 GPU 粒子生产到绘制契约、同步方式、明确限制与验证范围。首版只接通
不透明固定像素粒子，不实现透明排序、纹理采样、阴影或跨队列族同步。

## 1. 生产者到消费者

```text
GPUParticleSimulation
  Spawn -> Update -> Compact (compute, 同一设备图形队列)
        │
        ├─ state A：紧凑 ParticleState[capacity]（128B，16B 对齐）
        └─ indirect：{ groupCountX = groups_x, groupCountY = alive, groupCountZ = 1 }
                │
                ▼
ParticleRenderPipeline::Render（直接消费，不读回 CPU、不经过 InstanceBatch）
  ParticleQuad mesh shader：1 个工作组处理 gl_WorkGroupID.y 对应的 1 个粒子
```

- 数据源真源仍是 `inc/hgl/scene/particle/ParticleAttributeContract.h` 的 `ParticleState`：
  `position/velocity/rotation/pixel_size/color/state_flags/texture_layer/stable_id` 等字段直接供渲染读取。
- 使用字段：`position`、`velocity`（作为速度对齐方向）、`pixel_size`、`color`（RGB 与 alpha）。
  `rotation`/`angular_velocity`/`texture_layer` 等在本首版绘制中不消费；`texture_layer` 保留在 ABI 中，
  但当前**不绑定也不采样纹理数组**。
- `GPUParticleSimulation::Initialize(graphics, capacity, groups_x)` 的 `groups_x` 必须为 `1`：
  间接命令参数按 `{groupCountX=1, groupCountY=alive, groupCountZ=1}` 解释，`Compact` 产出
  `{groups_x, alive, 1}`。`groups_x != 1` 被 `ParticleRenderPipeline` 明确拒绝为
  `ParticleRenderStatus::UnsupportedDispatch`，不会提交绘制。
- `ParticleRenderPipeline::Render` 在每次绘制前还会读取实际设备的
  `VkPhysicalDeviceMeshShaderPropertiesEXT`：要求 `groups_x <= maxMeshWorkGroupCount[0]`、
  `capacity <= maxMeshWorkGroupCount[1]`、`1 <= maxMeshWorkGroupCount[2]` 且
  `groups_x * capacity <= maxMeshWorkGroupTotalCount`。模拟器保证 `alive <= capacity`，因此只凭容量即可
  保证间接命令不超限，无需 CPU 读回活跃数；容量超出任一上限时返回 `UnsupportedDispatch`、记录日志且不提交
  绘制，不截断粒子。容量超过单次设备上限所需的分批绘制不在本首版。
- `state A` 与 `indirect` 缓冲以只读视图由 `GPUParticleSimulation::GetRenderStateBuffer()` /
  `GetRenderIndirectBuffer()` 暴露；所有权仍归模拟器。渲染管线只登记 Read 用途，不销毁它们。
- 正式绘制路径不调用 `Readback` / `ReadbackIndirect`，不逐粒子写实例行；诊断读回仍是显式 API。

## 2. 着色器与提交

- 新增 `MeshShaderMode::ParticleQuad`（4 线程/工作组，4 顶点/2 三角形）与固定拓扑
  `ShaderLibrary/topology/particlequad_4.mesh`。
- 主体 `ShaderLibrary/module/stage/particle_quad_body.glsl`：
  - `gl_WorkGroupID.y` 即粒子序号，不使用 `gl_DrawID`；
  - 将 `ParticleState` 转成实例变换数学所需输入，复用 `InstanceVelocityBasis` +
    `InstanceFixedPixelClipPos`，实现速度方向对齐与屏幕固定像素尺寸（参考 extent = 1×1）；
  - 顶点色直接写 `fragVertexColor = ParticleState.color`；首版不采样纹理；
  - 双面不剔除（`cull_mode=eNone`），`MakeSolid3DConfig()` 深度测试/写入、不透明合成。
- 材质复用 `MaterialDomain::VertexColor` 与 `vertex_color.frag`；配方仅作内部拓扑覆盖：
  `recipe.mesh_shader_mode = ParticleQuad` + 编译宏 `HGL_PARTICLE_QUAD` 作为变体身份，不新增材质域。
  `MaterialProgramAssembler` 对 `ParticleQuad` 像 `CharQuad` 一样跳过外部顶点 ABI 与
  `mesh_options.glsl` 发射，锁定工作组 4 线程并校验拓扑容量。
- 状态数据地址通过 `PushRootAddresses` 的 `addr_l2w` 槽传入（仅作为只读 `ParticleStateRef` 基址，
  不复用 L2W 语义）；不依赖 `MeshDrawParams` 行或 CPU 行数/空批判断。
- 提交命令为 `DrawMeshTasksIndirect(indirect_buffer, 0, 1, sizeof(VkDrawMeshTasksIndirectCommandEXT))`。
  间接缓冲在模拟器创建时带有 `STORAGE | SHADER_DEVICE_ADDRESS | TRANSFER_SRC | INDIRECT_BUFFER` usage。

## 3. 同步与生命周期

- `GPUParticleSimulation::Step()` 在设备图形队列（`Device::CreateQueue` 包装的同一图形队列）提交
  三个 compute pass，成功后保存本次 `GpuSubmissionToken`，并等待 fence；因此与渲染共享同一队列族，
  当前不涉及跨队列族所有权转移。
- 屏障（Sync2，`BufferMemoryBarrier2`）：
  - **每步开始**：对 `state A` 做 `MESH_SHADER Read -> COMPUTE Write`，对 `indirect` 做
    `DRAW_INDIRECT Read -> COMPUTE Write`，覆盖上一帧图形读取后的 WAR 依赖；
  - `Spawn -> Update`、`Update -> Compact` 之间有 compute 内部 state/control 屏障；
  - **Compact 之后**：`state A` 从 compute write 可见到 `HOST_READ | MESH_SHADER Read`，
    `indirect` 可见到 `HOST_READ | DRAW_INDIRECT Read`，`control` 可见到 HOST read。
- `ParticleRenderPipeline::Render()` 在提交前登记：pipeline Read、state 缓冲 Read、indirect 缓冲 Read；
  任一失败不发出绘制。首版只渲染颜色 pass，跳过 card shadow layer 与无颜色附件 pass。
- `BindSimulation` 不接管所有权。**必须先 `UnbindSimulation()` 再 `GPUParticleSimulation::Shutdown()`**
  （或先关闭管线）。模拟停止 `Step` 时继续绘制最后有效 GPU 状态；解绑后状态变为 `NoSource` 且不再提交。
- 模拟器 `Shutdown()` 等待 fence / `Device::WaitIdle()` 后，使用最近一次成功提交 token 调
  `RetireComputePipeline` 退役 3 条 compute 管线；无有效 token 时退回既有释放路径。图形管线在
  `ParticleRenderPipeline::Shutdown()` 中 `WaitIdle()` 后释放；等待失败置 `shutdown_deferred_` 并保留资源。
- 状态/间接缓冲由模拟器按“已等待完成”后销毁，不依赖 `frame_slot` / `serial % N` 作为安全证明。

## 4. 明确支持与不支持

| 项 | 首版状态 |
|---|---|
| 0 个存活粒子 | 支持：间接命令 `{1,0,1}`，不产生像素、无幽灵粒子 |
| 1..capacity 个存活粒子、GPU 计数 | 支持：graphics 直接消费 `alive`；CPU 只用于测试对拍/诊断 |
| 连续更新、死亡回收、死后重生 | 支持；`Step` 同队列串行并带 WAR/RAW 屏障 |
| 溢出 | Compute 统计 `overflow_count` 且活跃数不超容量；渲染仍只画容量内粒子 |
| 颜色 RGB、alpha | `ParticleState.color` 直接进入顶点色；alpha 直写目标（无混合） |
| 固定屏幕像素尺寸、速度方向对齐 | 支持（24×40 等 `pixel_size` 经实例变换数学投影） |
| `groups_x != 1` | 明确拒绝（`UnsupportedDispatch`），不提交绘制 |
| 容量超过设备 mesh 单次 workgroup 上限 | 明确拒绝（`UnsupportedDispatch`），不提交、不截断；不支持分批 |
| 纹理数组采样 / `texture_layer` 选择 | **不支持**：字段保留但不绑定纹理 |
| AlphaBlend、透明排序、跨批排序 | **不支持**：首版仅不透明输出 |
| 阴影、卡片代理、GPU 剔除、逐粒子 CPU 裁剪 | **不支持** |
| 多生产者/一个管线同时多个模拟 | **不支持**：首版每管线绑定一个模拟器 |
| 真正独立 compute 队列族、跨队列 semaphore/所有权转移 | **未验证/未支持**：当前队列共享图形队列 |
| 多帧并行同时读写同一模拟缓冲 | **不宣称支持**：依赖同队列提交顺序与 fence |

## 5. 示例与验证

- `example/Instancing/GPUInstanceDynamicParticles.cpp` 已改为 `ParticleRenderPipeline::BindSimulation`
  直接绘制；删除了逐帧 `Readback`、CPU 实例转换和 `InstanceBatch` staging 路径。
  该窗口示例已编译通过，本次未在窗口环境运行性能/人工验收。
- 新增 `TestParticleRenderGPU`（真实 GPU，CTest 标签 `ecs;render;particle;gpu;lifecycle`）：
  通过（AMD Radeon RX 6700 XT，Debug，Khronos validation 已加载）。覆盖：
  - 可控设备上限：容量等于 Y/total 上限允许绘制；超过 Y 上限或 total 上限返回 `UnsupportedDispatch`、不提交命令、无像素；解除限制后恢复绘制；
  - `groups_x=2` 明确拒绝且不产生像素；
  - 未 Step 的空模拟 `alive=0` 不产生像素；
  - 1 粒子：与 CPU 参考逐字段对拍；`24x24` 固定像素经速度对齐投影面积与 CPU 几何预期一致；
    像素平均 RGB 与 `ParticleState.color` 一致（误差 ≤8/255）；alpha 按 A2B10G10R10 的 2-bit 量化匹配；
  - 2 粒子连续更新：间接命令 `{1,2,1}`，总投影覆盖面积符合两个粒子之和；
  - 生产者停止 Step 后仍继续绘制最后有效状态；
  - 容量满后继续出生：`overflow_count` 与 CPU 参考一致，`alive` 不超过容量且绘制不消失；
  - 全部死亡：间接参数归零、无残留像素；用新 `spawn_step_id` 重生后重新可见；
  - 解绑后立即停止提交、`NoSource` 且无残留；`Unbind` 后模拟器关闭与 `AppFramework::Close()` 终态成功。
- 既有 CPU/契约回归：`TestParticleContract`、`TestParticleSimulation` 全部通过；
  `TestDynamicMeshGPU` 回归通过。

### 未覆盖/未验证

- 分配失败、提交失败、fence 超时、设备丢失下的粒子同步与资源回收未做故障注入自动化。
- 透明/AlphaTest 覆盖、纹理采样、阴影/剔除未实现，故未验证。
- 真正独立 compute 队列族与跨队列 semaphore 所有权未实现；当前 `CreateQueue` 共享图形队列。
- 未做性能/GPU 带宽测量；首版每粒子一个 4 线程工作组，优先正确性而非吞吐。
