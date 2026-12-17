# GPU 实例 Billboard：阴影与多视图需求和交接

## 1. 目的与边界

本文件交接给独立会话，目标是在现有通用 GPU 实例变换基础上，明确并实现 Billboard 的多视图渲染与阴影支持。适用对象包括内置 Square、Circle、Cube，以及未来可能接入的模型和粒子；不应把能力绑定为粒子专用实现。

**既定约束：**

- 面向相机和固定屏幕尺寸是两个独立的批次级策略；任一功能可以单独启用，也可以组合，不能隐式强制另一个功能。
- 在 GPU 求值实例变换；不要为每个实例建立 CPU 实体或逐实例生成世界矩阵。
- Vulkan、右手系、世界 Z-up、NDC ZO；当前正高度 viewport 下投影 X 不翻转、Y 翻转。
- 本次不实现粒子发射/模拟、Blender 导入、通用模型资产接入、透明排序或 GPU 粒子间接绘制。需要它们时作为独立依赖报告，不以这些工作完成为交接验收前提。
- 本文件是需求和交接，不代表相关能力已经实现；除明确标注的用户要求外，方案和默认值均为建议，跨视图阴影策略尤其需要先确认。

## 2. 当前状态及证据

> 时效说明（2026-12-17）：本节保留交接时的历史快照，其中“实例绘制不进入 shadow pass”“遮蔽阴影未接入”等已被后续工作包完成。接手前请先读第 10 节的最新进度、阻塞决策与未完成清单。

| 项目 | 可确认的现状 | 后续需验证或补齐 |
|---|---|---|
| 实例变换 | `inc/hgl/scene/ssbo/InstanceTransform.h` 定义五种朝向、两种尺寸和 64B 实例行；批次级组合在 GPU 求值 | 多个视图和阴影 pass 各使用哪套输入 |
| 着色器输入 | `ShaderLibrary/module/vertex/helpers/instance_transform_helpers.glsl` 根据相机及 viewport 求朝向和固定像素缩放 | 不能默认阴影光源相机就是观察相机 |
| 实例绘制 | `src/ecs/support/instance/InstanceRenderPipeline.cpp` 的 `Render()` 对无颜色附件的 pass 返回；不进入当前 depth-only 绘制 | 显式接入深度及阴影 pass，不能仅删除该判断就宣称完成 |
| 相机寻址 | 实例 `Render()` 使用 `GetActiveCameraRow()`，通过 push constant 传相机行 | 核验不同视图、光源 pass 的行发布及所有相关输入的来源 |
| 帧槽 | 实例、命令和纹理绑定表按帧槽分区；同一批次的 `draw_param_row_id` 被反复写入 | 分别核验同帧多视图和跨帧在途访问，不能只以 ring 存在证明安全 |
| 阴影框架 | `doc/csm-mechanism.md` 描述主光 CSM、级联更新和静态缓存；`example/Shadow/AlphaTestShadow.cpp` 是已有遮罩阴影参考 | 实例路径是否接入，以及如何处理视图相关 caster 和缓存失效 |
| Masked 阴影 | `src/Vulkan/VKRenderPass.cpp` 的 recipe 重载按 alpha-test/dither 语义决定 depth-only 是否保留片元；当前实例使用的 config 重载不能传递该语义 | 接入时复用现有材质语义，逐级验证采样、discard、深度图及资源就绪处理 |

已有 `doc/gpu-instance-transform-contract.md` 可用于了解 ABI，但其固定像素及帧安全措辞不能替代本任务的实际验证。尤其是斜向平面和有深度的 3D 几何，现有中心深度换算不保证实际投影包围盒恰好等于 `pixel_size`。

## 3. 需要先明确的阴影语义

Billboard 的世界形状依赖观察视图，而阴影贴图通常从光源视图绘制；多观察相机可能看到同一实例的不同朝向和世界尺寸。**一个共享的普通阴影贴图一般不能同时精确表示所有观察视图对应的不同几何。** 不得把「阴影面向光源」当成「与主视图几何一致」。

实现前需与需求方确认支持范围、默认值和共享策略；以下为设计候选，而非已决定行为：

| 候选策略 | 语义 | 代价与限制 |
|---|---|---|
| 不投射阴影 | 不提交该批实例的 shadow caster | 语义最明确，适合无稳定投影定义的效果；可作为待确认前的保守建议 |
| 参考观察相机 | 明确指定观察相机，用它的朝向和 viewport 算出实例世界几何，再由光源 VP 投影到阴影图 | 单一参考相机的影子匹配该视图；其他相机可能不匹配 |
| 每观察视图独立阴影 | 每个观察视图用自己的相机和 viewport 求几何，并绑定对应阴影数据和贴图 | 可各自匹配，显存、绘制及 CSM 缓存开销增加；须明确资源上限与调度 |
| 光源朝向或其他代理几何 | 明确以光源视图朝向或指定世界空间代理投影 | 可用于艺术控制，但不保证与观察视图几何一致，不能静默替代其他策略 |

**建议最小垂直切片**：单观察相机 + 主光 CSM + 明确选择「参考观察相机」；无有效参考相机时诊断并跳过该 caster，不能偷用光源相机。是否作为默认、是否启用投影，必须由需求方确认。多视图先验证各视图颜色绘制的隔离；阴影共享/独立的最终策略不得由实现者自行当作既定需求。

### 3.1 相机角色必须分离

一次 shadow draw 至少区分：

1. **参考观察视图**：为 FaceCamera、ScreenParallel、AxisLocked 和需要相机回退的 VelocityAligned 提供观察相机位置/方向/基向量；为 FixedPixelSize 提供观察投影与该视图实际 viewport。
2. **光源绘制视图**：提供 shadow pass 的 light view-projection、阴影目标尺寸和光栅状态。

先按参考观察视图求世界空间实例几何，再使用光源 VP 投影。不得用阴影贴图的尺寸计算观察视图的像素尺寸，也不得把 light VP 同时作为观察投影。World 朝向与 World 尺寸不应被改变；零速度等退化输入按明确契约处理。

FixedPixelSize 仅继承当前参考尺度算法的能力，并非承诺任意 3D 模型投影包围盒精确恒定。参考相机近裁剪面、背向、无效 viewport 的行为须明确、可诊断；不能输出 NaN 或产生无界几何。更精确的固定尺寸算法属于独立依赖，不在本交接中假定已解决。

### 3.2 阴影缓存与生命周期

- 观察相机或 viewport 改变后，即使实例记录未变，视图相关 caster 的世界几何也可能改变。不能把它当作无条件静态 caster 留在 CSM 缓存中：必须接入正确的动态更新或缓存失效机制，覆盖实例、参考相机、投影、viewport、覆盖纹理及策略变化。
- 若阴影按观察视图隔离，相机、级联贴图、ShadowInfo、更新状态和缓存身份均须与该视图匹配；共享时明确唯一参考视图和消费者。尤其验证原有 CSM split、屏蔽级联及滚动缓存不变量，不为新能力破坏已有场景。
- 实例缓冲、纹理、pipeline、draw 参数及每视图数据使用现有资源登记/退休与 GPU 完成证据。明确谁写、谁读、何时复用；不能用 CPU 相位顺序替代 Vulkan 内存依赖或在途完成证据。

## 4. 多视图功能需求

1. **独立视图上下文**：同一批实例可在两个不同相机/viewport 中绘制，各次 draw 必须读取属于该视图的相机行、投影、viewport 和必要的 draw 参数。不得用最后一次写入覆盖前一个仍在途的视图数据。
2. **朝向正确**：透视 FaceCamera 按各自相机位置，正交按各自平行视线；ScreenParallel 随各自相机方向变化；AxisLocked 和 VelocityAligned 遵循各自策略及退化规则。World 模式不随视图改变。
3. **尺寸独立**：World 尺寸不受 viewport 像素尺寸影响；FixedPixelSize 使用对应视图的投影和 viewport，且不隐式启用 facing。精确像素断言仅用于已定义且可证明的几何和投影情形。
4. **同帧与跨帧隔离**：覆盖两个视图在同一帧先后记录、多个帧槽在途、视图重排、viewport resize 和相机删除/重建。相机行、命令、draw 参数、绑定表和 shadow 数据都要检查；索引不同不等于已证明内容和生命周期正确。
5. **错误处理**：无效视图或必要资源不可用时显式报告并跳过受影响绘制，不静默借用其他视图的数据；其他有效视图继续工作。
6. **可见性**：如果现有剔除/包围盒被用于该路径，应按实际视图相关变换保守处理；不得因用另一个视图的结果导致漏绘。无剔除时不要声称已实现视图剔除。

## 5. 覆盖模式和阴影要求

| 材质模式 | 本任务要求 |
|---|---|
| Opaque | 在选定阴影策略下投射实心几何；正确深度测试和写入 |
| AlphaTest | 复用已定义的 alpha 来源和 cutoff；阴影深度不能把镂空区域填成完整方块 |
| DitherMask | 明确 alpha、阈值及屏幕/阴影图采样空间；阴影应遵循选定的覆盖语义，不能承诺主视图和阴影图逐像素相同或运动时完全不闪烁 |
| AlphaBlend | 不得默认当成 Opaque caster；是否不投影或转换为明确的近似遮罩策略需单独确认。本任务不实现透明排序、彩色/半透明阴影 |

实例材质模式和 coverage 接入可能正在其他工作包建设。如果接口尚不存在，先与该工作包对齐输入及依赖；不要私自另造不兼容材质系统。不能用缺少实例材质接口作为理由宣称 masked 阴影已验收，也不要求本任务完成完整 AlphaBlend 渲染链。

纹理数组逐实例 layer 必须在 shadow 和 color 路径读取同一实例身份与预期 layer；不同覆盖模式按兼容状态拆批/拆 draw，同一覆盖状态内不同 layer 不应要求额外拆批。纹理未就绪、非法 layer 的行为要与现有资源策略一致并可诊断。

## 6. 建议工作拆分

1. **接线和语义审计**：追踪实例 build/draw、视图请求、camera row、viewport、CSM caster 调度和静态缓存；记录所有输入的生产者、消费者与寿命。列出必须确认的阴影策略和上游材质依赖。
2. **多视图颜色绘制**：建立显式视图输入及必要隔离，保持五种朝向与两种尺寸独立；检查同帧覆盖、帧槽复用和资源登记。
3. **单视图 opaque 阴影垂直切片**：在确认策略后，分离参考观察视图和光源视图，接入现有 shadow pass，并处理视图相关 caster 的缓存失效。
4. **Masked 阴影**：在材质依赖具备后接入 AlphaTest、DitherMask 与纹理数组 layer，验证 shader、depth-only pipeline、资源和覆盖结果。
5. **多视图阴影策略**：按已确认的共享参考相机或每视图独立方案实现；覆盖缓存身份、贴图和 ShadowInfo 绑定。若选择不支持独立阴影，应显式限制并诊断，而非报告已支持。
6. **回归与交接**：运行目标测试、有限帧 Vulkan 场景，保存可复现参数和颜色/深度证据；记录未支持的策略及已知限制。

每个工作包应可单独验证；具体接口和文件修改以接手会话复核后的代码为准。若其他会话同时修改同一区域，先检查工作区并协调接口，禁止覆盖已有工作。

## 7. 验收场景

以下要求的是可观测结果，不要求采用特定实现。测试需包含正反例，记录实际相机矩阵、viewport、frame slot 和所选策略；GPU 样例必须设置有限帧数或超时，超时检查并终止对应进程。

| 场景 | 验收判据 |
|---|---|
| 双透视相机，同批次 | 使用明显不同的位置/朝向和分辨率；FaceCamera 各自朝对应相机，World 朝向不变；互换绘制顺序结果不应互相污染 |
| 透视与正交 | 正交 FaceCamera 的实例方向平行，透视按实例到相机方向；各自 viewport 缩放不串用 |
| 固定尺寸单独启用 | World + FixedPixelSize 不变成 facing；选择屏幕平行参考平面，在未裁剪区域测量，静态和 resize 后目标跨度误差不超过 1 像素；斜向/3D 情况只按已确认的参考尺度语义验收 |
| 仅朝向，不固定尺寸 | FaceCamera + World 随距离产生正常透视变化，Cube 保持实际 3D 形状，不退化成屏幕 quad |
| 阴影参考相机 | 固定光源，移动/旋转参考相机；shadow depth 和接收面对应参考视图计算出的世界几何，不能跟随光源相机错误转向；FixedPixelSize 使用参考 viewport 而非 shadow map 分辨率 |
| 两观察视图阴影 | 对所选共享或独立策略，分别验证绑定、参考相机和预期差异；独立策略须证明两张不同视图结果不被覆盖，共享策略须证明消费者明确使用指定参考视图 |
| 遮罩与纹理层 | 对同一数组选两个显著不同 alpha 图层；检查实际级联深度图及接收面，AlphaTest 孔洞正确，Dither 具有约定覆盖效果，不能退化为不透明整块 |
| 动态与静态缓存 | 不修改实例数据，仅改变参考相机或 viewport，再移动实例/改变纹理就绪状态；相应阴影按策略更新，无陈旧影子；已有静态场景的 CSM 行为不回归 |
| 资源和时序 | 多帧在途、视图重排、resize、销毁重建；检查数据身份和完成证据，Vulkan validation 无新增错误；无法执行时明确报告，不以单帧成功代替验证 |
| 失败和退化 | 无效相机/viewport、近裁剪、零速度及资源未就绪时不产生 NaN、不借用其他视图；按契约诊断并隔离故障 |

可以复用 `src/ecs/tests/TestInstanceTransformContract.cpp` 的 CPU 数学与契约测试，补充 GPU 对拍和实际 pass 端到端证据；CPU 单测、shader 编译或进程正常退出都不能单独证明图像、阴影或同步正确。

## 8. 推荐阅读入口

- 实例管线与 ABI：`inc/hgl/ecs/support/instance/InstanceRenderPipeline.h`、`src/ecs/support/instance/InstanceRenderPipeline.cpp`、`inc/hgl/scene/ssbo/InstanceTransform.h`。
- 变换：`ShaderLibrary/module/vertex/helpers/instance_transform_helpers.glsl`、`ShaderLibrary/module/vertex/transform_instance_*.glsl`、`inc/hgl/scene/render/InstanceTransformMath.h`。
- 调度和视图：`src/ecs/support/render/WorldRenderRunner.cpp`、`doc/world-addresses-and-camera-model-plan.md`。
- 阴影：`doc/csm-mechanism.md`、`src/ecs/systems/render/light_shadow/MainLightShadowSystem.cpp`、`example/Shadow/CascadeShadowMap.cpp`、`example/Shadow/AlphaTestShadow.cpp`。
- 遮罩及管线：`src/Vulkan/VKRenderPass.cpp`、`example/Material/CoverageVariants.cpp`、`doc/archive/alpha-test-shadow-masked-caster-fix-chain-2026-09-26.md`（历史档，已删符号不可直接照搬）。

## 9. 交付时须报告

- 最终选定的阴影策略、默认值、支持的光源和视图范围，以及共享/独立阴影的限制。
- 哪些材质覆盖模式真正接通，哪些依赖其他工作包；固定像素实际保证的范围。
- 关键资源的视图/帧槽身份、同步和退休证据；CSM 缓存如何更新。
- 可复现测试命令、有限帧运行参数、结果及未验证项目；不要把已有历史运行记录当作本次验收。

## 10. 交接未完成内容整理（2026-12-17）

### 10.1 已落地、可依赖的基线

以下能力已经实现并有 CPU/GPU 回归，不再属于待做项；但它们只覆盖明确写出的范围，不能外推为 Billboard/多视图阴影已经完成：

- 纯颜色离屏 RT、独立离屏世界与多窗口 RT 合成（`MultiWindowRT`、`TestOffscreenColorOnlyGPU`、`TestMultiWindowOffscreenGPU`）已有示例和测试；这是多视图颜色工作的基础，不是同一世界同一批次多视图隔离的证明。
- `InstanceRenderPipeline` 已进入显式 CSM depth-only shadow pass，支持 **World 朝向 + World 尺寸** 的 Static/Dynamic 批次。视图相关模式仍在 `Render()` 中被明确跳过并诊断，见 `SupportsShadowCasting()`。
- Opaque、AlphaTest、Dither 三种实例覆盖模式已接入颜色和阴影；纹理数组逐实例 layer、纹理就绪、覆盖切换、静态→动态层和阴影小物体剔除已有测试。Dither 的既定证据只是“相对 Opaque 明显减少透明层写入”，并非透明层绝对零深度，见 10.2。
- `SmallObjectCullingConfig` 的颜色/阴影阈值独立且默认关闭；线性剔除、静态 HISM、线性/HISM 逐 ID 对拍及失败回退可用。HISM 已迁移到 `CMMath` 通用 `StaticBVH`，当前仅用于静态、World+World 且启用阴影/颜色剔除的查询路径。
- 静态阴影缓存已按实际可绘制状态失效：纹理不可用/恢复、非 Opaque 纹理内容修订、静态实例数据/开关/层数/覆盖/有效阴影剔除变化会触发更新；动态实例逐帧变化和仅颜色剔除不会失效静态级联。
- 相关边界与回归命令见 `doc/instance-shadow-hism-contract.md`；综合演示为 `example/Instancing/InstanceShadowShowcase.cpp`，通用 BVH CPU 演示为 `example/ApiValidation/StaticBVHQuery.cpp`。

### 10.2 必须先确认的策略（阻塞后续实现）

| 编号 | 待决定事项 | 当前行为/缺口 | 需要给出的决定 |
|---|---|---|---|
| D1 | 视图相关批次如何投射阴影 | FaceCameraLocalY、ScreenParallel、AxisLocked、VelocityAligned，以及 FixedPixelSize 均不进入 shadow pass，首帧告警后跳过 | 在“不投射 / 指定参考观察相机 / 每观察视图独立阴影 / 光源或代理几何”中选择；明确哪些模式与组合支持、默认是否投影 |
| D2 | 多视图阴影共享还是独立 | 当前每个世界仅一套主光 CSM/ShadowInfo，尚无观察视图阴影归属或独立资源调度 | 共享时指定唯一参考观察视图及消费者；独立时确定视图数量上限、资源预算、缓存和降级策略。不得把 D2 留给实现者静默假定 |
| D3 | AlphaBlend 阴影策略 | 实例覆盖枚举只有 Opaque/AlphaTest/Dither；AlphaBlend 未默认作为 Opaque caster | 明确不投影，还是定义近似遮罩/代理；透明排序、彩色阴影不在本交接范围 |
| D4 | Dither 与 FixedPixelSize 的验收口径 | Dither 对不同采样空间是近似覆盖，完全透明层仍可能有少量阈值像素；FixedPixelSize 仍是中心深度参考尺度，不保证斜向/有深度 3D 模型投影包围盒精确恒像素 | 接受现有近似并写明范围，还是要求更严格算法/阈值；明确阴影 Dither 采样空间与“透明”的允许误差、近裁剪/背向/无效 viewport 的期望 |

D1–D4 未确认前，不要把现有 World+World 支持改名为 “Billboard 阴影完成”，也不要先选定某一种策略作为生产默认。

### 10.3 待实施的功能工作包

| 编号 | 工作 | 当前缺口/落点 | 依赖 | 完成判据摘要 |
|---|---|---|---|---|
| U1 | 多视图颜色输入隔离 | `BatchRecord` 每批只有一个 `draw_param_row_id`；命令表/纹理绑定表按 `[frame_slot][batch]` 索引，没有 view/pass 维度。同帧第二视图的 `RunBuild` 可覆盖首视图仍在执行的 draw 行/命令数据；`InstanceVisibilityKey` 仅定义契约，未成为实际存储键 | 无，可与 D1 并行 | 同批实例在不同观察相机/viewport 下各自读取正确相机行、投影、viewport、draw 参数和缓冲；覆盖同帧多视图、跨帧在途、重排、resize、相机删除/重建与 validation |
| U2 | 视图相关阴影的参考观察视图接入 | 即使 `MainLightShadowSystem` 传入 `req.shadow_reference_camera`，实例 shadow 路径当前也不消费它来求 billboard/FixedPixelSize 世界几何；必须先按参考观察相机与 viewport 求几何，再用光源 VP 投影 | D1（若选择不投影，则只需完成明确诊断与跳过验收） | 固定光源移动/旋转参考相机时，cascade 深度和接收面对应参考视图几何，不错误跟随光源相机；FixedPixelSize 使用参考 viewport 而非 shadow map 分辨率；无有效参考视图时不偷用光源相机 |
| U3 | 视图相关 caster 的缓存与调度 | 当前静态快照不跟踪参考相机/投影/viewport/策略；World 静态缓存机制不可直接套给视图相关几何。若选每视图独立，还需视图级 ShadowInfo、级联目标/贴图、更新状态、缓存身份和生命周期隔离 | D1、D2 | 参考相机或 viewport 变化、实例/纹理/策略改变后无陈旧影子；World 静态缓存不回归；独立方案下两视图结果互不覆盖，共享方案下消费者明确使用参考视图；满足资源同步/退休证据 |
| U4 | 视图相关模式下的遮罩与逐实例 layer | 当前 AlphaTest/Dither 阴影只覆盖 World+World；视图相关几何接入后需保证颜色与阴影读取同一原始实例身份/layer，并沿用遮罩/覆盖状态语义 | U2、D3、D4 | 透明/不透明 layer 的颜色与阴影相符；AlphaTest 孔洞正确；Dither 满足确认后的近似覆盖；AlphaBlend 按 D3 明确拒绝或投影，不静默变实心 |
| U5 | 失败路径与退化诊断 | 视图相关模式目前直接整批跳过阴影；尚无参考视图缺失/无效/近裁剪/无效 viewport/退化朝向在阴影路径中的专项验收 | U2、D4 | 无效视图仅跳过受影响绘制并给出可诊断原因，不产生 NaN/无界几何/跨视图借用；其他有效视图继续工作 |
| U6 | 视图相关可见性剔除（优化项） | 颜色/阴影小物体剔除和 HISM 均以 World+World 为前提，对其他朝向/尺寸保守跳过优化但仍全量绘制；没有视图相关保守 AABB/投影尺寸 | U1、U2、D4；若保持“不剔除”可登记为已知限制 | 若实现：每个观察视图按自己的参考变换保守剔除，不漏绘、不跨视图复用结果；若不做，文档和统计必须明确未启用，不得声称支持 |

### 10.4 尚缺的验证与交付证据

- **多视图颜色 GPU 端到端**：尚无验收证据证明同一世界同一批次在两个不同相机/viewport 同帧绘制、交换绘制顺序、跨帧在途、resize、视图重排及相机删除/重建时互不污染。现有 `GPUInstanceBatch` 的历史单视图/模式冒烟结果和 `MultiWindowRT` 的独立离屏世界结果不能替代此验收。
- **视图相关阴影 GPU 端到端**：尚无参考观察相机驱动 billboard/FixedPixelSize 阴影的深度图、接收面、viewport 变化、缓存失效测试；没有双观察视图共享/独立策略的实际证据。
- **遮罩与缓存扩展到视图相关模式**：现有 `TestInstanceShadowGPU` / `TestInstanceVisibilityGPU` / `InstanceShadowShowcase` 只验证 World+World。不要将它们已有的静态级联、纹理内容修订、动态隔离或 HISM 结果直接算作视图相关模式验收。
- **AlphaBlend、Dither 允许误差与 FixedPixelSize 近似范围**：需按 D3/D4 的决定形成可复现判据；当前没有相应验收结论。
- **资源时序与错误隔离**：多帧在途、多视图命令/draw 参数/阴影绑定、无效相机/viewport、资源未就绪/销毁重建需在 Vulkan validation 下保存有限帧运行参数和结果；CPU 单测、着色器编译或进程退出码 0 均不能单独证明图像、阴影或同步正确。

### 10.5 建议推进顺序

1. 先完成 D1–D4 决策记录，尤其是：是否需要 billboard 阴影、共享参考相机还是每视图独立、支持哪些朝向×尺寸组合、AlphaBlend 与 Dither/FixedPixelSize 的接受口径。
2. 在策略讨论并行推进 U1（多视图颜色隔离）及可在纯 CPU/单视图验证的输入身份/生命周期设计；它不以阴影策略为前置。
3. 按 D1 选择最小垂直切片：若选参考观察相机，先落 U2+U5+U3（单视图参考相机与缓存失效）再扩 U4；若选不投影，落明确诊断并保持 U1、完整记录不支持项。
4. 只有 D2 选择每视图独立且预算明确后，才实施视图级阴影资源与 U3 独立绑定；否则实现并测试共享参考视图的显式消费者约束。
5. 最后按 10.4 补端到端 GPU/validation 证据。U6 若不在本次范围，在交接和文档中继续列为保守跳过/未实现，不阻塞前五项的正确性验收。

### 10.6 相关但非本交接核心的基建缺口

- 当前公开 API 只在 `CreateBatch()` 时固定批次 `mobility`，没有运行时 Static↔Dynamic 迁移或销毁批次接口。现有静态阴影快照已限定仅 Static 阴影批次参与；未来若增加迁移/删除入口，必须先清除迁出/删除批次的旧深度并纳入快照测试。
- `doc/gpu-instance-transform-contract.md` 部分历史验证段落（如旧的粒子示例能力描述）可能早于后续模式扩展；以当前代码与新鲜测试为准，不能直接作为本交接的验收记录。

## 11. 最新校准（2026-12-17，第 10 节过时项以此为准）

本节对照 `c7b48c1f4` 及之前的卡片阴影提交校准第 2、10 节；不覆盖其他会话尚未提交的编辑。校准过程未重新运行 GPU 测试，下列测试结果均为现有代码与文档证据。

- **同世界多视图颜色已有串行 GPU 证据**：`TestMultiviewIsolationGPU` 在同一 `ECSContext`、`ScreenParallel + World` 批次下覆盖两个不同相机和不同尺寸 RT、交错/逆序提交、批次启停、相机矩阵更新、销毁重建及单视图 resize。它不能证明全部朝向/尺寸组合、真正同时多帧在途或并发世界数据安全，但第 10.4 节“尚无任何验收证据”已过时。详见 `doc/multiframe-validation-matrix.md`。
- **卡片代理已实现并公开**：主方向光 CSM 可为显式 `SunFacingCard` 发布世界尺寸、固定世界竖轴、绕竖轴朝向主光的 AlphaTest 代理，支持逐实例纹理和主光近竖直退化。独立配置的阴影接收变体及 `exclude_self=true` 可用；自身排除使用逐 PCF tap 的不同 owner 双层深度数据，不等同于无差别删除整个阴影图。实现与边界见 `inc/hgl/scene/render/CardShadowProxyContract.h`、`ShaderLibrary/module/vertex/transform_instance_sun_facing.glsl`、`doc/card-shadow-proxy-p1-feasibility.md`。
- **代理不等于观察相机 Billboard 阴影**：`SunFacingCard` 不读取观察相机；FaceCamera/ScreenParallel/AxisLocked 等观察视图驱动的本体几何仍不进入阴影。World 本体和该代理不支持的效果不能通过配置名称外推。透明投影、彩色/半透明阴影仍未定义。
- **历史验证记录**：`doc/card-shadow-proxy-p1-feasibility.md` 记录 RelWithDebInfo + Profiling ON、RX 6700 XT 上 27 项 CTest 通过且无跳过，包括 `TestCardShadowPublicExclusionGPU`、`TestCardShadowCsmCacheLifeGPU`、`TestCardShadowCsmRetirementGPU` 和 `TestMultiviewIsolationGPU`。这是其他会话的历史运行记录，不是本次文档校准的实测结果。
- **多视图资源仍有边界**：当前 draw 参数已按 pass kind 分离，命令和绑定表已有 `[frame_slot][pass_kind][batch]` 维度，但尚无通用 view/cascade 身份分区，某些槽位与状态仍不是每视图/每帧独立。`WorldRenderRunner::PrepareRenderPassSetup()` 改写单版本世界数据前仍等待空闲；`doc/multiframe-submission-baseline.md` 记录生产 `RenderTo` 为串行 `inflight_max=1`。RT 多槽在途不能替代实例世界数据的并发证据。
- **透明与变换仍是后续工作**：`InstanceRenderPipeline` 当前覆盖为 Opaque、AlphaTest、Dither，没有 AlphaBlend，`RunSort()` 为空。FixedPixelSize 仍按实例中心参考深度换算，不保证倾斜/有深度模型投影包围盒恒定；AxisLocked 的 GPU 与 CPU 近水平退化阈值仍分别使用 `1e-6` 与 `1e-12`，需在变换基线任务中统一并验证。
- **当前实施顺序**：先校准文档与变换基线，再补 Opaque/AlphaTest/Dither 的 2D/3D 示例及现有显式代理示例；随后定稿并实现 AlphaBlend 与逐视图排序；参考观察相机或每视图独立阴影仍须先作策略决定；真正并发的视图/帧资源隔离仅在明确需要时实施，最后整合纹理数组、排序透明实例和显式代理阴影做有限帧粒子展示。

## 12. 世界尺寸 Billboard 阴影定稿（2026-12-17，覆盖前文冲突项）

- **尺寸资格**：FixedPixelSize 一律不投影，任何朝向均不例外。只有 World 尺寸 Billboard 有投影资格；视图相关朝向（FaceCameraLocalY、ScreenParallel、AxisLocked、VelocityAligned）需显式启用投影并指定有效参考观察视图。不再为 FixedPixelSize 传参考 viewport 或求阴影几何。
- **策略已定**：每个 World 维持一套 CSM，采用显式单参考观察视图；其他颜色视图共享结果，不承诺轮廓匹配。每视图独立阴影资源退出当前范围，不作为首轮阻塞项。
- **数据通路**：活动 `camera_row` 仍由光源相机负责投影；新增参考 `reference_camera_row` 供 Billboard 朝向求世界空间几何。参考行必须属于当前 World，缺失/无效时诊断并跳过，不回退到光源相机。
- **覆盖与缓存**：AlphaBlend 不投影；Opaque、AlphaTest、Dither 的视图相关路径需独立验收。视图相关 caster 的缓存输入不与普通 World+World 静态快照混同；首版允许参考相机变化时静态级联失效，不实现每视图缓存。
- **交付范围**：实现、缓存、遮罩/身份、GPU 验证和专用示例按会话计划分步提交；AlphaBlend 阴影、多视图独立阴影、并发重构和粒子展示整合不在本轮。第 10/11 节中“AlphaBlend 不存在”“D1/D2 待决定”“FixedPixelSize 使用参考 viewport”等旧陈述由本条与 `doc/billboard-view-shadow-policy.md` 覆盖。

## 13. 静态批量粒子与参考视图阴影示例（2026-12-17，后续工作）

- **示例入口**：`example/Instancing/InstanceShadowShowcase.cpp` 新增 `ISS_PARTICLES=1`，与 `ISS_VIEWSHADOW=1` 互斥；同时启用时在初始化阶段明确报错并失败。默认模式与 `ISS_VIEWSHADOW=1` 行为保持不变。
- **静态布局**：固定种子生成 80 个静态实例，分配到 5 个 GPU 实例批次（每批 16 个），共用 5 层运行时 `Texture2DArray`；不运行粒子发射、运动或模拟。相机按确定性轨道移动以改变参考视图。
- **投影分组**：前 3 批为 World 尺寸且显式启用参考视图本体阴影：`Opaque + FaceCameraLocalY`（Circle，layer 0）、`AlphaTest + FaceCameraLocalY`（Square，layer 1/3 交替）、`Dither + ScreenParallel`（Circle，layer 2）。第 4 批 `Opaque + FaceCameraLocalY + FixedPixelSize`（Circle，layer 0）与第 5 批 `AlphaBlend + FaceCameraLocalY + World`（Square，半透明径向 layer 4）仅颜色可见、不投影；示例初始化时检查二者对 `SetBatchCastShadow(true)` 的请求被拒绝且状态保持关闭。
- **边界**：继续使用单参考观察视图共享现有主光 CSM；其它颜色视图不保证与各自 Billboard 轮廓匹配。世界尺寸 Dither 仍为近似覆盖；AlphaBlend 不投影；没有新增每视图独立 CSM、并发重构、粒子模拟或显式 `SunFacingCard` 代理合并。
- **本次验证**：`cmake --build build --config RelWithDebInfo --target InstanceShadowShowcase` 成功；`TestInstanceShadowGPU`、`TestBillboardReferenceShadowGPU`、`shader_resource_schema_regression_gate` 全部通过（RX 6700 XT）。`ISS_PARTICLES=1 ISS_FRAMES=24` 退出码 0，初始化日志确认 `instances=80 batches=5 layers=5 castEnabled=3 castRejected=2 fixedRejected=1 alphaBlendRejected=1`；`ISS_PARTICLES=1 ISS_VIEWSHADOW=1` 初始化被拒绝；默认模式 `ISS_FRAMES=4` 与 `ISS_VIEWSHADOW=1 ISS_FRAMES=24` 退出码 0；未观察到 VUID/验证错误。
- **验证限制**：本次构建运行示例主循环时，默认模式、`ISS_VIEWSHADOW=1`、`ISS_PARTICLES=1` 及既有 `BillboardShowcase` 均出现既有 `use-capacity-exhausted` 与 `FramePassScheduler failed to record ForwardPass`，因此未取得新增模式的可视帧截图；该阻塞不是本示例引入，也不由本计划修改。投影资格、阴影深度和参考相机行为以通过的 GPU 测试及初始化断言为证据，后续应在该既有主循环阻塞解决后补可视验收。
