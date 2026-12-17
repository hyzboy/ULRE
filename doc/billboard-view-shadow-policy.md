# Billboard 观察视图相关阴影策略（2026-12-17）

## 决定

采用最小、可验证的 **单参考观察相机** 方案；不把该决定描述为每视图独立阴影。

1. 每个世界继续仅有一套主方向光 CSM 与 ShadowInfo。普通 `World + World` 本体阴影行为不变。
2. **`FixedPixelSize` 无论朝向策略为何都永不投影。** 固定屏幕空间尺寸的 Billboard 是视图特效，不代表世界中的实体几何；它不进入阴影资格检查、阴影变换、阴影缓存或参考相机 viewport 计算。
3. 只有 `World` 尺寸的 Billboard 具有投影资格。其中 `World + World` 保持既有本体阴影路径；视图相关朝向（FaceCameraLocalY、ScreenParallel、AxisLocked、VelocityAligned）必须显式启用投影，并显式指定一个参考观察视图后才允许作为 caster。资格不等于默认投影。
4. 参考观察视图提供位置、视图方向、up/right 和投影，用于求出世界尺寸实例的世界空间几何；之后只用光源 view-projection 投影到级联深度。无需为 FixedPixelSize 传观察 viewport，也不得用阴影图分辨率替代观察 viewport。无有效参考相机、相机行不属于当前 World 或投影无效时，诊断并跳过该批 caster；禁止回退到光源相机。
5. 同世界的其他颜色视图共享这套阴影结果。它们可见的 Billboard 形状若与参考视图不同，不保证阴影匹配。
6. `SunFacingCard` 仍是显式 opt-in 的独立代理，不读取观察相机。AlphaBlend 一律不投射且不得静默进入阴影 pass；其近似遮罩/代理未定义。AlphaTest/Dither 沿用主光 CSM 的遮罩与逐实例 layer 语义，并须在视图相关 caster 实现中逐模式验收。
7. 参考相机视图/投影、变换策略或相关实例/纹理资源状态改变都可能改变 caster 世界几何：视图相关 caster 不进入无条件静态缓存，按当前参考视图与资源状态刷新；首版允许参考相机变化时使受影响的静态级联失效，不提前做每视图缓存。原 World 静态缓存、滚动条带及失败回退不回归。

## 相机数据传递

- `RootAddresses::camera_row` 继续表示当前 pass 的活动相机。在阴影 pass 中它是光源相机，继续负责最终的投影。
- `RootAddresses::reference_camera_row` 保存同一 World 中显式参考相机的相机行，只供视图相关 Billboard 朝向求世界几何；不是第二个投影相机，也不替代 `ShadowOrigin` 的剔除用途。
- 参考行通过 `RenderPassScopeState` 从 pass 请求传递到实例绘制；普通颜色路径或未指定参考视图时保持明确的无效状态，不隐式取自另一视图。
- 这是最小垂直切片；每视图独立阴影资源、缓存预算与调度需要另行设计，不能仅增加一个相机列表就声称每视图正确。

## 交付边界

- 实现应至少让显式指定的单参考视图端到端工作，并覆盖 `exclude_self` 不误删其他 caster、Texture2DArray 层一致、相机只变化时的更新、无效参考视图跳过，以及所有 FixedPixelSize 朝向均不投影。
- AlphaBlend 阴影、每视图独立 CSM 和真正并发的多视图/多帧实例数据不属于本策略交付范围。
- 本文件是策略与验收依据；实现状态以代码、测试与交接文档的最新校准为准。

## 当前实现边界

- `InstanceRenderPipeline::SetBatchCastShadow` 只接受 World 尺寸且朝向依赖观察相机的显式 opt-in 批次；FixedPixelSize、World+World、AlphaBlend、shadow-only、Disabled/SunFacingCard 代理批次对启用返回 false。FixedPixelSize 不编译为阴影程序、不进入阴影缓存，也不读取参考 viewport。
- `FixedPixelSize` 也不得通过 `SunFacingCard` 代理投影：公共配置入口拒绝该组合并保留原配置；若批次重配为 FixedPixelSize，Build、Render、卡片 caster/自排除查询与静态阴影快照统一排除其投影，恢复 World 尺寸后按当前有效配置重新参与。内部实体卡片代理仍使用 World 尺寸，行为不变。
- 视图相关阴影使用已有的 Opaque/AlphaTest/Dither 阴影程序，并由参考相机行和活动光源相机行分别驱动世界几何与深度投影。纹理数组层在颜色和阴影中读取同一条实例记录；视图相关 caster 不参与缩小物体剔除或紧凑重排，阴影身份不依赖颜色排序下标。
- 静态缓存比较显式参考相机的视图、投影、位置、朝向派生量与 up/right 等签名，并继续跟踪实例数据、覆盖、纹理就绪与内容修订；关闭或不存在启用的视图相关静态 caster 时，参考相机变化不会使普通 World+World 静态缓存失效。
- 这里的本体投影写入普通 CSM depth map，不提供逐实例 owner 级自身排除。`exclude_self` 仍只属于显式 `SunFacingCard` 代理及独立 owner layer 路径；视图相关本体 caster 不能据此宣称自己支持卡片式自身排除，但也不会删除代理路径的其他 caster 或接收者。
- 专用可见示例为 `InstanceShadowShowcase` 的 `ISS_VIEWSHADOW=1` 模式；有界 GPU 行为/缓存/遮罩验证见 `TestBillboardReferenceShadowGPU` 与 `TestInstanceShadowGPU`。
