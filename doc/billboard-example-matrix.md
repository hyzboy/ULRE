# Billboard 示例覆盖矩阵

## 目的与边界

本矩阵规划面向使用者的 Billboard 可见示例，不新增渲染能力。2D 指内置 `Square`/`Circle` 图元，3D 指内置 `Cube`（不是任意模型导入）；不与屏幕空间 UI 混用。每个场景使用紧凑 GPU 实例批次，有限帧后自动退出，可用固定环境变量选择投影和帧数便于留证。

当前材质覆盖为 **Opaque、AlphaTest、Dither、AlphaBlend**。AlphaBlend 已接入逐批 CPU 中心深度排序基线，支持颜色混合与相机变化重排；不参与阴影投影，跨批透明不自动归并，同一模型相互穿透不保证逐片元正确。不同覆盖模式通过独立批次展示，不能假定同一普通 draw 只换纹理数组图层即可混用状态。

## 场景矩阵

| 编号 | 几何与覆盖 | 朝向 / 尺寸 | 相机与观察点 |
|---|---|---|---|
| B1 | Square、Circle；Opaque 纹理 | World / World | 透视 + 正交；固定世界基准，调相机时位置随透视变化 |
| B2 | Square；Opaque 纹理 | FaceCamera / World | 透视离中心摆放（各实例朝相机，屏幕轮廓可不同）；正交下平行且不退化成固定像素 |
| B3 | Square、Circle；Opaque 纹理 | World / FixedPixelSize | 透视 + 正交，包含 resize；尺寸保持目标像素但朝向不自动面向相机 |
| B4 | Square、Circle；Opaque 纹理 | FaceCamera / FixedPixelSize | 透视中心实例验证精确像素跨度；离中心或斜向实例只验证参考尺度/有界，不承诺包围盒恒像素 |
| B5 | Cube；Opaque 纹理 | FaceCamera、World / World | 透视、正交；仅朝向时保持立体形状，World 固定旋转可对照 |
| B6 | Cube；Opaque 纹理 | FaceCamera / FixedPixelSize | 透视 + 正交；确认三轴缩放/厚度、可见性和裁剪，不把 Cube 当纯四边形 |
| B7 | Square、Circle；AlphaTest 纹理 | World、FaceCamera / World | 透视 + 正交；半透明/全透明镂空和裁切阈值可辨，检查 UV/翻转 |
| B8 | Square、Circle；Dither | World、FaceCamera / FixedPixelSize | 透视 + 正交；使用有序/渐变 alpha 纹理，观察抖动镂空及相机移动时的采样变化；允许阈值近似而非逐像素稳定 |
| B9 | Square、Cube；Opaque 或 AlphaTest | ScreenParallel、AxisLocked、VelocityAligned / World | 透视 + 正交；对照各自相机朝向和锁定/速度方向，含相机变化后不同行为的观察 |
| B10 | Square、Circle；Opaque/AlphaTest | 上述新朝向 / FixedPixelSize | 选取代表性组合，验证固定像素与其他朝向独立；不为十种组合全部单独做程序 |

B1–B10 可由一个覆盖展示程序按批次组织，避免重复基础设施；不要求完整笛卡尔积。每个批次使用明显不同的颜色/纹理/alpha 轮廓，并带有限帧数、超时和自退出。正交/透视切换与相机运动由环境变量或程序内确定性相位驱动，不能只截单帧作为完整验收。

## 现有示例与复用

- `example/Instancing/BillboardShowcase.cpp`（本次新增并扩展）：`BBS_SCENE=0` 展示 2D/3D 的 FaceCamera、World 和 FixedPixelSize 对照；`BBS_SCENE=1` 展示 Opaque、AlphaTest 镂空和 Dither；`BBS_SCENE=2` 展示 ScreenParallel、AxisLocked、VelocityAligned；`BBS_SCENE=3` 展示 Cube 的 World/FaceCamera 与固定像素对照；`BBS_SCENE=4` 展示 Opaque Circle 与 AlphaBlend Square/Cube 共场景、相邻重叠及相机绕场景旋转重排；`BBS_SCENE=5` 以固定种子随机摆放 80 个静态实例（16 Opaque Circle、16 AlphaTest Square、16 Dither Circle、32 AlphaBlend Square），纹理数组逐实例图层、动态实例批次、相机轨道运动和逐批透明排序，不运行粒子模拟。`BBS_ORTHO=1` 切正交，`BBS_FRAMES=N` 有界退出，默认 1280×720。示例使用五层程序生成纹理数组（layer 3/4 为半透明颜色层）。已在 RX 6700 XT 上以 `BBS_FRAMES=4` 运行场景 0–3 的透视/正交共 8 次、以 `BBS_FRAMES=18` 运行场景 4、以 `BBS_FRAMES=24` 运行场景 5 的透视/正交，均返回 0 且无 VUID/验证错误；这是可运行性检查，实际混合颜色与深度关系由 `TestInstanceAlphaBlendGPU` 数值验收。场景 5 **未包含 CSM/显式代理阴影**，阴影投射/接收/自身排除仍由独立 `CardShadowSelfExclusion` 示例展示，两示例尚未合并为带阴影的透明粒子场景。
- `example/Instancing/BillboardSpiralShowcase.cpp`：50 个 freepik 图标经两段式异步加载逐层写入同一张 512×512×50 `Texture2DArray`；6 个 `ScreenParallel` 批次沿 X 排开，按**以世界 Z 轴为中心、平铺在 XY 平面**的等弧长阿基米德螺旋（蚊香）各排列 50 个 2D Square billboard，面片中心位于 z=0.34（底边贴 z=0 的 plane grid 地板），共享图元与数组纹理句柄，仅 `texture_layer`/尺寸策略不同：左侧 3 群为 World 尺寸（无固定屏幕空间尺寸），右侧 3 群为 `FixedPixelSize`（24px 固定屏幕像素），两组各自覆盖 Opaque / Dither / AlphaBlend。地面由普通 ECS 线框平面网格（`RayPicking.PlaneGrid` + `geo:builtin:plane_grid_pick`）构成；相机为 `ViewModel` 手动轨道控制（左键旋转 / 右键平移 / 滚轮缩放 / F 聚焦），初始约 -65° 俯视视角，`BSS_DIST/BSS_YAW/BSS_PITCH/BSS_TARGET_X/Y/Z` 可覆盖初始相机，`BSS_FRAMES=N` 有界退出，默认 1600×800；场景无可用 Hi-Z 剔除的实体；历史上为规避 6 批 ForwardPass 用途集合触顶 48 项曾在此初始化关闭 HZB，现用途集合硬上限已提升至 128（`BillboardShowcase` 场景 0–5 在开启 HZB 下验证退出 0 且无 `use-capacity-exhausted`/`AcquireSwapchainImage FAILED`）。为固定像素 ScreenParallel 正确显示标准 UV，`InstanceFixedPixelClipPos` 与 CPU 参考新增 `scale[0] < 0` 本地 X 镜像约定。Debug 实机加载 50/50（300 个 billboard）、退出 0 且无 validation 错误；回读核对 6 群呈 XY 平面蚊香环绕 Z 轴、地面网格位于其下、World 群随距离近大远小、FixedPixel 群保持 24px、图标无水平镜像；`TestInstanceTransformContract` 与 `TestInstanceTransformGPU` 通过。
- `example/Instancing/GPUInstanceBatch.cpp`：十种模式基础演示，已有 `GIB_MODE`、`GIB_ORTHO`、`GIB_FRAMES` 一类入口；作为矩阵所需命令行/相机约定的参考。
- `example/Instancing/GPUInstanceStaticParticles.cpp`：静态随机粒子与纹理数组参考；本阶段不修改粒子运动。
- `example/Instancing/GPUInstanceTextureArray.cpp`：逐实例纹理数组图层参考。
- `example/Shadow/CardShadowSelfExclusion.cpp`：现有主光 `SunFacingCard` 代理、接收与自身排除的有限帧参考；见独立代理示例任务，不在本矩阵中重复算法。
- `example/Instancing/InstanceShadowShowcase.cpp` 的 `ISS_VIEWSHADOW=1` 专用模式：在固定主光与地面接收面上并排展示三个实例：左侧 World 尺寸 `FaceCameraLocalY` Cube 显式启用投影并在绕场景移动参考相机时改变世界朝向/阴影轮廓；中间 World 尺寸 `FaceCameraLocalY` Cube 显式关闭投影；右侧 `FaceCameraLocalY + FixedPixelSize` Circle 保持屏幕空间尺寸且拒绝显式投影设置，不产生任何阴影。该模式使用单参考观察相机共享现有 CSM；其它颜色视图若使用不同相机，共享的阴影结果不保证与各自轮廓匹配。`ISS_FRAMES=N` 提供有界退出；在 RX 6700 XT 上以 `ISS_VIEWSHADOW=1 ISS_FRAMES=24` 运行退出 0 且无 VUID，原默认模式 `ISS_FRAMES=4` 也退出 0。详细 GPU 数值验收见 `TestBillboardReferenceShadowGPU` 与 `TestInstanceShadowGPU`。
- `example/Instancing/InstanceShadowShowcase.cpp` 的 `ISS_PARTICLES=1` 静态批量粒子模式（与 `ISS_VIEWSHADOW=1` 互斥）：固定种子生成 80 个静态实例，分为 5 个每批 16 个的 GPU 实例批次，共用 5 层运行时 `Texture2DArray`；不运行粒子模拟，参考相机沿确定性轨道移动。
  - 显式投影的 World 尺寸批次：`Opaque + FaceCameraLocalY`（Circle，layer 0）、`AlphaTest + FaceCameraLocalY`（Square，layer 1/3 交替）、`Dither + ScreenParallel`（Circle，layer 2）。
  - 仅颜色可见、不投影的对照批次：`Opaque + FaceCameraLocalY + FixedPixelSize`（Circle，layer 0）与 `AlphaBlend + FaceCameraLocalY + World`（Square，径向半透明 layer 4）。示例初始化断言 FixedPixelSize 与 AlphaBlend 批次均拒绝 `SetBatchCastShadow(true)`，并核对 `castEnabled=3 castRejected=2 fixedRejected=1 alphaBlendRejected=1`。
  - 复用现有主光 CSM、地面与单参考观察相机；其它颜色视图共享阴影结果但不保证轮廓匹配，AlphaBlend 不投影，也没有每视图独立 CSM。`ISS_FRAMES=N` 控制有界运行；本次 `ISS_PARTICLES=1 ISS_FRAMES=24` 退出 0 且无 VUID，`ISS_PARTICLES=1 ISS_VIEWSHADOW=1` 初始化被拒绝；`TestInstanceShadowGPU`、`TestBillboardReferenceShadowGPU` 与 `shader_resource_schema_regression_gate` 通过。本次环境的主循环在默认、`ISS_VIEWSHADOW=1`、`ISS_PARTICLES=1` 及既有 `BillboardShowcase` 均出现既有 `use-capacity-exhausted`/`ForwardPass` 记录失败，故尚未完成新增模式的可视帧验收。详细边界见 `doc/billboard-shadow-multiview-handoff.md` 第 13 节。

实现时应优先扩展现有示例的共享构造/纹理生成，或增加一个覆盖场景程序；不得复制粘贴多份相同实例调度逻辑。若现有示例已经包含部分 B 项，以复用和补齐可观察对照为准。

## 显式代理阴影的独立示例范围

`SunFacingCard` 不是观察相机驱动的 Billboard 本体阴影。后续示例使用固定主方向光、普通地面接收面和可辨别的投影，分为：

| 编号 | 配置 | 观察点 |
|---|---|---|
| S1 | 普通 World 模型/地面投射并接收 | 基线 |
| S2 | Billboard 显式 `SunFacingCard` 投射，地面接收 | 代理为世界尺寸、竖轴固定并朝主光；与观察相机朝向无关 |
| S3 | 同一实例分别仅接收、仅投射、两者独立开关 | 接收与投射可独立配置，不默默互推 |
| S4 | `SunFacingCard + exclude_self=true` | 自身不遮挡自己，其他物体/卡片仍投影；需要合法实例身份和接收路径 |
| S5 | AlphaTest 代理纹理两个明显不同 alpha 图层 | 孔洞正确，阴影/颜色按同层身份读取；不使用透明混合或彩色阴影承诺 |
| S6 | 主光接近竖直或代理尺寸无效 | 有明确退化行为或诊断；无 NaN/无界几何，不静默回退本体或另一层 |

实现结果（本次基于现有 `CardShadowSelfExclusion` 扩展）：S1–S4 复用既有地面、普通 caster、Billboard 接收和 0–5 自动相位；新增自动相位 6（`CSSE_AUTO=1 CSSE_FRAMES=44` 内）展示 S5 的 AlphaTest 镂空图层：纹理数组 layer 0 为实心，layer 1 为边缘不透明/中心透明，地面和 Billboard 卡片代理、接收实例统一切到 layer 1，并保留 `exclude_self=true`。S6 由既有高太阳角相位 4/5 和无效配置契约测试覆盖。实测相位 6 退出 0 且无 VUID；未增加透明彩色阴影或观察相机本体阴影。

## 后续阶段的接口预留

- **AlphaBlend 示例**：契约已定稿并实现 `BBS_SCENE=4`，覆盖相邻重叠 2D/3D、透明与不透明共场景、相机运动重排及透视/正交。当前是逐批 CPU 中心深度排序基线，跨批透明不自动归并、同一模型相互穿透不保证逐片元正确，投影阴影不支持；详见 `doc/instance-alpha-blend-contract.md`。
- **观察相机阴影示例**：已由 `InstanceShadowShowcase` 的 `ISS_VIEWSHADOW=1` 模式交付（World 尺寸 FaceCamera 投影/关闭与 FixedPixelSize 永不投影）。`SunFacingCard` 代理示例仍独立，不因该模式被改称为观察相机本体阴影；每视图独立 CSM 与 AlphaBlend 阴影仍不在范围内。
- **静态粒子阴影示例**：已由 `InstanceShadowShowcase` 的 `ISS_PARTICLES=1` 模式提供 80 个静态粒子的纹理数组批量渲染与单参考视图阴影整合；仅 World 尺寸 Opaque/AlphaTest/Dither 组显式投影，FixedPixelSize 与 AlphaBlend 组仅可见。保持无粒子模拟、无每视图独立 CSM、无 AlphaBlend 阴影；详见上节与 `doc/billboard-shadow-multiview-handoff.md` 第 13 节。

## 验证要点

1. 每个可运行示例控制帧数并自动退出，验证层无新增错误。
2. 覆盖模式用可辨纹理/轮廓，不能只改变透明度数值而看不出差异。
3. 透视与正交均实际进入 GPU；相机/viewport 变化有可观察预期。
4. 记录运行命令、帧数、帧范围、预期图和未覆盖项；历史测试或截图不作为本次新示例实测。
