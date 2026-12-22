# 资产、世界与渲染改造基线（B00）

固定执行起点：提交 `b67845372`，分支 `refactor/asset-world-render-boundaries`。
配置环境：Windows x64、Visual Studio 18 2026、MSVC v145、CMake 4.4.4、Vulkan SDK 1.4.363.0。
生成器 ON/OFF 指 `ULRE_ENABLE_SHADER_PROGRAM_BUILD`，不是 MSVC 的 Release 配置。

## 采集方法

```powershell
python scripts\architecture\collect_baseline.py --build-dir build-architecture-baseline `
  --output baseline-on.json --configure
python scripts\architecture\collect_baseline.py --build-dir build-architecture-baseline-off `
  --output baseline-off.json --configure --cmake-arg=-DULRE_ENABLE_SHADER_PROGRAM_BUILD=OFF
```

脚本先写入 CMake file API `codemodel-v2` 查询，再读取生成的 JSON。它记录目标类型、构建产物、传递依赖、源文件和编译头目录，不把仅存在于 CMake 文件中的声明当成已构建结果。两次配置均通过现有模块边界和示例声明检查。实际 JSON 留在会话工件目录，比较时使用同一脚本重新采集，避免把本文件当成实时依赖表。

## 目标与规模

| 目标 | ON 源文件数（含头） | OFF 存在 | 基线观察 |
|---|---:|---|---|
| ULRE.Scene.Core | 76 | 是 | 依赖 Render.Contracts、ShaderMaterialData、CMMath |
| ULRE.Scene.Assets | 38 | 是 | 依赖 Scene.Core、Render.Contracts、ShaderMaterialData |
| ULRE.Scene.Vulkan | 214 | 是 | 另接 ShaderProgramBuild；关闭后对应实现按宏裁剪 |
| ULRE.ECS.Core | 93 | 是 | 同时承载实体、系统、空间、输入、物理和剔除诊断 |
| ULRE.ECS.Render | 36 | 是 | 依赖 ECS.Core、Scene.Core/Assets、材质数据 |
| ULRE.ECS.Render.Vulkan | 254 | 是 | 同时承载世界、组件、装配、剔除、批次、管线及执行 |
| ULRE.Work | 5 | 是 | 公共依赖包含 Scene/ECS Vulkan 目标 |
| ULRE.WorldAssembly | 递归收集 | 是 | 公开依赖 ECS.Render.Vulkan 与 Render.Vulkan |

该次配置中模块声明计数：Contracts 11、Render.Vulkan 212、Scene.Core 76、Scene.Assets 38、Scene.Vulkan 214、ECS.Core 93、ECS.Render 36、ECS.Render.Vulkan 254、ShaderRuntimeContract 12、ShaderCompiler 5、ShaderMaterialData 63、ShaderProgramBuild 32。

两种形态的 ULRE 系列目标数分别为 20 与 19，唯一缺失为 `ULRE.ShaderProgramBuild`。示例无 shader 生成能力时仍保留 7 个原本已验证的目标。`ULRE.Scene.Vulkan` 在 ON 形态链接生成器，OFF 形态不传递该目标；此差异必须保持。

## 资产格式与读写边界

下表按源码归属列出改造前的位置，不预先认定其文件版本或跨版本兼容性；A03 必须依据实际读取/写入实现补齐版本和兼容门槛。

| 内容 | 声明/读写入口 | 当前归属 | 需保留的独立能力 |
|---|---|---|---|
| 模型包 | ModelPackFormat、ModelPackView、ModelPackWriter | Scene.Core | 校验、枚举条目及引用，不建 GPU 资源 |
| 模型依赖与计划 | ModelDependencyExtractor、AssetLoadGraph、ModelLoadPlan | Scene.Vulkan | 输入包或资产来源，输出身份、去重任务、拓扑序及环 |
| 几何与图元 | GeometryAssetSpec/File/Object、PrimitiveAssetSpec/File | Scene.Vulkan | 原始规格可读；对象创建另归设备驻留 |
| 材质配方与数据 | MaterialDataBlockPacking、MaterialDataReferenceSet / File、MaterialRecipeRegistry | Scene.Assets 与 Scene.Vulkan | 配方和数据描述解析不要求着色器生成器 |
| 材质纹理配置和包摘要 | MaterialTextureConfigurationFile、PackSummaryRegistry | Scene.Assets | 文件读写与查询独立于 GPU |
| 关卡 | LevelAssetFile、LevelSpec、LevelAssetRegistry | Scene.Assets 与 Scene.Vulkan | 定义读取、校验与实例化分离 |
| 环境 | EnvironmentAsset、EnvironmentAssetSpec、EnvironmentAssetRegistry | Scene.Assets 与 Scene.Vulkan | 环境配置与运行时对象分离 |
| 纹理与数组 | TextureFileFormat、TextureArraySpec/Layout、TextureArrayLoad | Scene.Assets 与 Scene.Vulkan | 描述和布局读取独立于纹理上传 |
| 骨骼与碰撞 | SkeletalAsset、CollisionAsset | Scene.Assets | 数据定义不依赖世界 |
| Impostor | ImpostorAsset/Data | Scene.Assets | 数据定义与 GPU 批次分离 |
| 资产挂载与 URI | AssetSourceMount、TextureURI、ShaderLibrarySource | Scene.Assets | 逻辑来源与物理存储隔离；不修改外部资产子仓 |

## 现有所有权与关闭边界

| 所有方 | 持有内容 | 基线约束 |
|---|---|---|
| GraphicsContext | 设备资源管理器、几何/图元/材质/环境等注册表、资产准入与关闭协调 | 设备级共享，必须先于设备关闭；完成证据不足时报告 Blocked 并保留资源 |
| ECSContext | 每世界实体、组件、空间状态、渲染数据、环境、管线登记及执行器 | 世界持有资源使用权而不是重复拥有共享 GPU 对象 |
| 注册表与 ResourceManager | 资产及 GPU 对象最终寿命、代际、借用与退役 | 业务提出释放或退出请求，不直接销毁托管资源 |
| Work / AppFramework | 窗口、设备、帧驱动和退出仲裁 | 不通过等待所有外部操作完成来替代完成证据 |

## 已知现象与验收限制

延续 P15 记录的既有症状：CascadeShadowMap、RenderToTexture、ImpostorShowcase 自检退出 1；DualWorldShadows、GPUInstanceStaticParticles 访问冲突；LoadModelMeshletPipelineCheck 缺模型产物。B00 不将历史退出码当作问题根因或修复结论，后续分别记录原基线、实际比较内容及是否被本次迁移改变。任何 GPU 验证预设有限帧数、进程超时和自检触发帧，超时后终止对应 PID。

既定未覆盖范围仍有效：不修改 `CM*` 子仓库、ShaderLibrary、res 或第三方源码；不执行无证据的平台、优化配置或画面等价结论。
