# 实例、Impostor、Spline 与粒子组件化收口验收

## 已落地边界

- 场景实例由 `InstanceBatchComponent` 描述；Billboard 是配置预设，静态粒子复用同一组件和托管纹理数组。`InstanceRenderPipeline` 的批次创建、销毁、行/配置/贴图/阴影/间接写入及可变批次查询已从公开接口移除，仅内部授权与只读诊断可见。
- 动态粒子由 `ParticleEmitterComponent` 和世界 Tick 调度推进，保留 GPU 状态与间接 mesh 绘制；旧 `BindSimulation/UnbindSimulation` 已删除。
- Impostor 组件系统不再每次 Build 清空绑定，使用挂载身份、策略隔离、候选扩容、祖先可见性，并接管 Baked/Generated、模型 LOD、森林需求协调与展示迁移。
- Spline 双向互斥在组件创建前拒绝；运行时图元资源由注册表拥有；碰撞自动同步且只清理本源代理；Spline 渲染按需安装并携带资源流送依赖。
- 实例测试已迁移到受管组件夹具，没有通过测试友元或兼容入口保留旧公开写接口。

## 本次实际验证（Debug，Windows）

构建：`ULRE.ECS.Render.Vulkan`、粒子/Impostor/Spline/实例关键测试目标及迁移示例编译通过。

限时运行的测试退出码均为 0：

- `TestSplineMeshContract`（44 checks）、`TestTextureArraySpec`
- `TestParticleContract`、`TestParticleSimulation`、`TestParticleRenderGPU`（代理报告 211 项真机通过）
- `TestSplineMeshGPU`、`TestImpostorAssetLoadGPU`、`TestImpostorViews`（860 checks）、`TestImpostorLod`
- `TestInstanceTransformGPU`、`TestCardShadowCsmRetirementGPU`
- `TestDefaultSystemAssembly`、`TestSystemReplaceAndPoolLiveness`

并行代理另记录：`GPUInstanceDynamicParticles` 65 帧、`GPUParticleSimulation` 100+60 步对拍、静态粒子无纹理 10 帧，以及 Billboard/Instance/Shadow 多项目标和示例限帧通过。预烘焙 Impostor 示例因当前 `res` 中缺少对应资产按策略回退到模型，不视为预烘焙资产加载已通过。

## 未宣称与注意事项

- 未执行全部芯片/全部 GPU 目标的完整矩阵、全量资源显存归零基线和像素级视觉回归；上述为编译、契约、真机测试及代表示例证据。
- Impostor 的导出命令、导出后回载以及 Generated 从 `GeometryData` 构建捕获代理尚未完成专项验证；当前 Generated 模型引用通过 `ModelRefComponent::uri` 解析。
- 旧低层批次能力保留在引擎内部以服务正式系统、Impostor 适配和内部验证；不再作为场景业务写入口。
- 既有未跟踪目录 `res` 与 `src/Tools/TexConv` 未纳入改动。
