# Billboard 观察视图相关阴影策略（2026-12-17）

## 决定

在无法等待额外策略确认的执行会话中，采用最小、可验证的 **单参考观察相机** 方案；不把该决定描述为每视图独立阴影。

1. 每个世界继续仅有一套主方向光 CSM 与 ShadowInfo。普通 `World + World` 本体阴影行为不变。
2. 视图相关实例（FaceCamera、ScreenParallel、AxisLocked、VelocityAligned 及任何 FixedPixelSize）默认不投影；必须显式选定一个参考观察视图后才允许提交为 caster。无有效参考相机、viewport 或投影时诊断并跳过该批 caster，禁止回退到光源相机或主视图之外的相机。
3. 参考观察视图提供位置、视图方向、up/right、投影和实际观察 viewport，用于求出实例世界几何；之后只用光源 view-projection 投影到级联深度。FixedPixelSize 使用参考 viewport，不使用阴影图分辨率。
4. 同世界的其他颜色视图共享这套阴影结果。它们可见的 Billboard 形状若与参考视图不同，不保证阴影匹配；文档和示例必须明确这一限制。需要各视图独立阴影属于后续扩展，不在本策略内宣称完成。
5. `SunFacingCard` 仍是显式 opt-in 的独立代理，不读取观察相机。AlphaBlend 默认不投射；其近似遮罩/代理未定义。AlphaTest/Dither 沿用主光 CSM 的遮罩与逐实例 layer 语义，但须在视图相关 caster 实现中逐模式验收。
6. 参考相机、投影、viewport、变换策略或资源状态改变都可能改变 caster 世界几何：视图相关 caster 不进入无条件静态缓存，按当前参考视图与资源状态刷新；原 World 静态缓存、滚动条带及失败回退不回归。

## 交付边界

- 第一实现应至少让显式指定的单参考视图端到端工作，并覆盖 `exclude_self` 不误删其他 caster、Texture2DArray 层一致、相机只变化时的更新和无效参考视图跳过。
- 本策略是最小垂直切片；若产品需要两个观察视图各自匹配，再另行设计视图级阴影资源、缓存预算与调度，不能仅增加一个相机列表就声称每视图正确。
- 当前代码尚未完成参考视图到 shadow shader 的相机行/viewport 传递及视图相关 shadow 变体；本文件是策略与验收依据，不代表该实现已完成。
