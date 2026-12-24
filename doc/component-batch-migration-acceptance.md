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

## 第三轮收口验收（2026-12-24，`feat/platform-layer`）

基线为 `feat/platform-layer` 上完成 `sc-shader`、`sc-cache`、`sc-editor`、`sc-sdemo`、`sc-stest`、`sc-dseal`、`sc-seal` 后的当前提交。以下命令与结果均为本机 Debug、真实 Vulkan 设备（AMD Radeon RX 6700 XT，Khronos validation）重新实测。

### 通过

- **构建**：`cmake --build build --config Debug --target ... -- /m` 覆盖 `ULRE.ECS.Render.Vulkan`、`TestSplineMeshBake/Contract/LocalCache/InstanceBinding/CollisionHull/MeshGPU/RenderCandidateGPU/RenderBatchDrawGPU/CandidateJoinGPU/CandidateShaderGPU/PhysicsChain`、`TestCollisionProxySink`、`TestWorldDomainQuery`、`TestDynamicMeshContract/GPU/MountPublication`、`TestDefaultSystemAssembly`、`TestProductionRetireWiring`、`TestProfileF7Fixture/Measure`、`SplineMeshShowcase/SplineCurveEditor/DynamicMeshShowcase`，全部成功。
- **CPU/GPU 契约矩阵**：`ctest --test-dir build -C Debug -R "^(module_boundary_check|example_dependency_check|TestSpline|TestWorldDomainQuery|TestDynamicMesh|TestCollisionProxySink|TestProductionRetireWiring|TestExample|TestImpostorObservationContract|TestProductionBoundaryGuardGPU)" --output-on-failure`：**23/23 通过**（含 7 项真实 GPU 测试）。未注册 ctest 的 `TestDynamicMeshMountPublication`（45 checks）与 `TestProfileF7Fixture` 直接运行退出 0。
- **有界示例回归**：
  - `SplineCurveEditor`：`SCE_SELF_TEST=1 SCE_FRAMES=120` 退出 0，末帧 `selected=P3 edits=4 reset=1 drawable=1 revision=8 sections=64`；覆盖层已从旧手动 API 迁到 `DynamicMeshComponent`，Gizmo 四次拖拽与重置保持。
  - `DynamicMeshShowcase`：`DMS_SELFTEST=1 DMS_FRAMES=120` 退出 0，`[DMS][TEST] PASS auto=1->6->0->1 manual=6->auto5 pause=0 clear=1 reset=1 revision=25`。
  - `SplineMeshShowcase`：`SMS_MODE` 为 `pipe`/`cube`/`road`/`ribbon`、`SMS_FRAMES=90` 四种模式均退出 0，末帧均为 `sections=48 ranges=3 blocks=1 live_versions=1 retired=2 collision_segments=48`。
- **例程与公开头门禁**：
  - `scripts/ci/test-example-lifecycle-gate.ps1`：门禁负例自测全部通过（新增验证 `ulre_example_project` 与旧 `CreateProject` 声明都计入目标清单，SOURCES 段可解析）。
  - `scripts/ci/check-example-lifecycle.ps1`：**115 个构建目标 / 124 个源文件 / 0 命中**（完整示例清单；含 `EnvSunPicker` 运行期工具与独立 `BufferCaptureFixture`）。
  - `scripts/ci/check-module-boundaries.ps1`：通过；`module_boundary_check` 与 `example_dependency_check` ctest 通过。
  - `TestExampleObservationContract`：覆盖普通示例完整清单（含 `DynamicMeshShowcase`、`SplineMeshShowcase`、`SplineCurveEditor`、`ImpostorShowcase`、`InstanceShadowShowcase`、`CardShadowSelfExclusion`）；普通路径无具体管线方法写入，Spline 只读管线调用仅在 `UpdateHud` / `OnTick` / `GetRoadMeshStats` 函数白名单内，管线获取仅在 `OnInit` 存在检查；`ImpostorShowcase` 无 `pipeline_->` 调用。
  - 后续清理：`DebugCaptureQueue` 缓冲捕获夹具已从 `RenderToTextureColorDepth` 移至独立 `Diagnostics/BufferCaptureFixture.cpp`（`DEBUG_BRIDGE` 门控），普通示例不再直接提交原始 Vulkan 命令；`GPUCullSystem::ReadbackBatchMaterialRows` 提供只读材质地址行查询，`GizmoUsage` / `Shared/InstancingReadback.h` / `GPUModelMultiMaterial` 自检不再直接 Map 材质输出缓冲；`Benchmark/01_ChessboardStress.cpp` 的自定义色行改走 `WorldRenderData::AcquireSharedCustomColor` / `ReleaseSharedCustomColor`。
  - `TestExampleSelfCheckGate`、`TestImpostorObservationContract`、`TestProductionBoundaryGuardGPU` 全部通过。
- **着色器与发布形态**：`shader_resource_schema_regression_gate` 9/9 通过；`scripts/ci/verify-release-form.ps1 -DevBuildDir build -ProdBuildDir build_probe_nosg -FixtureDir build/release-cache-fixture -Jobs 2 -SkipConfigure` 通过（`RuntimeFormProbe` 在无 `ULRE.ShaderProgramBuild` 产物树中解析四类烘焙变体、阻断未知 ambient 并拒绝旧代清单）；`BufferGen --check` 通过（31 个 GLSL 文件 + `BufferToml.gen.h` + `buffer_schema.fbs`）。
- **动态网格入口收口**：`DefaultSystems.cpp` 不再预装 DynamicMesh 管线或系统，`DynamicMeshComponent` 挂载按需安装 `DynamicMesh` 组；`DynamicMeshRenderPipeline` 已删除 `CreateMesh`/`Publish`/`PublishMerged`/`RemoveMesh`/`GetStats(uint32_t)` 与裸 ID 展示事实查询，只保留挂载身份发布、状态查询、逐项版本退休与 `PerItem` 默认路径；`SplineCurveEditor` 使用正式组件覆盖层。

### 已知失败（非本轮引入）

- `TestShaderProgramOwnership` 阶段 9 的既有源码日志格式契约失败（源码使用 `{}` 占位而断言仍匹配旧 `%u` 文本），与本次样条/动态网格改动无关，未修改该测试或源文件。核对依据：失败断言匹配 `RenderPassManager.cpp` 的"关闭时仍有 %u 条管线退役"文本，而该文件在本计划起点 `0eee50191` 之前已改用 `{}`，本计划期间未再改动该文件。

### 缺资产

- 预烘焙 Impostor 资产在当前用户工作区 `res` 中缺失，示例按既有策略回退到模型；不把回退路径计为预烘焙资产加载通过。`res`、`src/Tools/GLSLCompiler`、`src/Tools/TexConv` 为用户既有状态，未纳入本轮提交。

### 未验证与限制

- 未执行全部 GPU 型号/芯片的完整矩阵、全量资源显存归零长稳基线或像素级视觉回归；上述为构建、契约、真机测试、函数白名单门禁与代表示例有界运行证据。
- 未重新生成完整 Release 打包矩阵；发布形态以无生成器 `build_probe_nosg` 探针与开发树烘焙夹具验证，完整 Release 安装包未在本轮重跑。
- 自动化故障注入覆盖候选逻辑阶段（缓冲分配后、行取得后、覆盖声明前），真实 `vkAllocateMemory` 失败、Map 失败与设备丢失未逐一注入。
- Spline/动态网格的公开旧写口已删除；仍保留的只读诊断/统计调用按 `TestExampleObservationContract` 的函数白名单限定，不允许出现在普通示例写入路径。
- Spline 批次 pass 契约中 `vertex_layout`（恒为 `1u`）与阴影 pass 的 program key（沿用 forward program 摘要）仍是保守占位：引擎没有按 pass 区分的阴影 program 查询接口，二者仅参与 `pass-source-mismatch` 一致性比较，不驱动管线状态；在引入按 pass 的 program 解析前不应被解读为反射结果。
