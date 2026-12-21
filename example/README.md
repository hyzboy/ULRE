# 示例分类

示例按主要功能归属组织；实现手段（如 GPU、实例化、异步）不单独决定归属。
同一示例只有一个源码位置，跨领域能力通过用途说明补充。
目录调整不改变可执行目标名、运行参数或场景行为。

| 目录 | 主要功能 |
|---|---|
| GettingStarted | 三角形、立方体、球体等入门示例 |
| 2D | 精灵、二维层级、排序与裁切 |
| Transform | 空间变换、静态/动态变换与父子层级 |
| Interaction | Gizmo 与射线拾取 |
| Geometry | 几何生成、线段、动态网格、Spline 与 Cluster Cut |
| Material | PBR、覆盖模式、材质参数与切换 |
| Texture | 纹理显示、数组、异步加载与 Mip 流送 |
| Environment | 天空、大气、太阳方向与 IBL |
| Shadow | CSM、遮罩、实例阴影与卡片代理 |
| Instancing | 自动合批、数据行、多网格与 GPU 模型模板 |
| Billboard | 朝向、尺寸策略与覆盖模式 |
| Particles | 静态粒子、GPU 动态粒子渲染与模拟 |
| Culling | GPU 剔除展示与验收场景 |
| Impostor | Impostor 生成、对照、LOD 与预烘焙加载 |
| Offscreen | 离屏目标、多帧、多视图与多世界 |
| Text | 字体、文字绘制、排版、SDF 与实时编辑 |
| DebugDraw | 坐标轴、网格、包围盒、调试线框与曲线 |
| Assets | 几何/模型加载、文件管理与资产格式验证 |
| Animation | 骨骼动画、蒙皮渲染与 Morph Target |
| Physics | 刚体、复合体、运动学、查询与碰撞资产 |
| ApiValidation | 独立 API/算法验证 |
| Diagnostics | 渲染诊断台架与 Vulkan 格式能力查询 |
| Benchmark | 大场景、实例 churn 与多目标提交基准 |
| Shared | 公共框架、资产探测与读回工具；不是独立示例 |

## 用途与运行方式

目录表示功能，不表示所有程序都适合交互学习。检索时可补充两个独立标签：

- 用途：入门、功能展示、综合展示、验证、基准、诊断。
- 运行方式：交互窗口、有限帧窗口、无头、控制台。

| 示例 | 功能归属 | 用途 / 运行方式 |
|---|---|---|
| DrawTriangle | GettingStarted | 入门 / 窗口 |
| GPUModelMultiMaterial | Instancing | 综合展示，带自检 / 窗口 |
| GPUInstanceStaticParticles | Particles | 功能展示；无模拟 / 窗口 |
| GPUInstanceDynamicParticles | Particles | 功能展示；模拟直连渲染 / 窗口 |
| GPUParticleSimulation | Particles | 数值验证 / 有限步 GPU 计算 |
| SkinRenderExample | Animation | 功能展示 / 窗口 |
| SkinAnimExample、MorphTargetExample | Animation | 验证 / 无头 |
| PhysicsCollisionExample | Physics | 验证 / 无头 |
| LoadedFileManagerTest、VerifyAssetPipeline | Assets | 验证 / 控制台 |
| CullAcceptanceFixture | Culling | 验收场景 / 窗口，依赖诊断工具 |
| RenderDiagnosticsFixture | Diagnostics | 诊断 / 窗口，依赖 DebugBridge 与 DebugView |
| TextureFormat | Diagnostics | 能力查询 / 控制台 |
| LargeSceneBaselineExample | Benchmark | 基准 / 窗口 |

已有有限帧环境变量的窗口示例也可交互运行或有界运行，具体以各示例参数为准。
