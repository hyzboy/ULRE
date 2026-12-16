# 竖轴卡片阴影代理：自身排除契约与 GPU 原型状态

当前状态：C1 已修正 Reversed-Z 契约。严格自身排除仍是待验证的 GPU 工作包（E1），不是已经证明不可行；基础卡片代理（C2–C4）不等待 E1。此前把“尚未开发”当作 P1 阻塞的结论已撤销。

## 已确定的契约

`inc/hgl/scene/render/CardShadowExclusionContract.h` 定义候选两层“不同所属对象”的参考契约：

- 引擎深度为 **Reversed-Z**：深度越大越近，0 为清屏/无样本。同一对象多个片元保留其最大深度，不占用第二层。
- 第一层为最近有效样本及所属对象；第二层为另一所属对象的最近有效样本。合法第二层深度不得超过第一层。
- 接收者身份无效或不同时使用第一层；仅当第一层属于接收者自身时跳过它，使用第二层；第二层也不存在时结果为“无其他遮挡样本”，不是伪造的深度或静默错误。
- 损坏的层数据（孤立的深度/身份、非法范围、重复身份、第二层比第一层更近等）返回显式 `Invalid`；调用方不能把它当成无阴影。空数据返回 `Empty`。
- 插入规则为 CPU 参考，与插入顺序无关；GPU 片元到达无序，原型不能假设按深度顺序写入。PCF 每个 tap 都必须按接收者解析。

`TestCardShadowExclusionContract` 是 CPU-only 契约测试，验证 reversed 排序、空/非法状态、同对象多片、等深度和排列对拍。它不构成 GPU 渲染或性能证据，也没有接入生产接收路径。

## 为什么需要独立 GPU 原型

现有单层 D32F 级联只保留最近深度，无法知道最近遮挡者属于谁，也无法在它属于自身时找回其后其他所属对象的遮挡；bias 或仅关闭全部阴影接收都不能满足语义。候选方向是保留两层不同所属对象的深度及身份，但必须实际验证写入、同步、资源预算以及 PCF 每样本读取。

## 场景元素配置与所属身份（C2）

`inc/hgl/scene/render/CardShadowProxyContract.h` 定义 `Inherit / Body / Disabled / SunFacingCard` 投影选择、世界尺寸卡片参数（锚点、宽高、Alpha 截断、纹理句柄和层）以及显式错误状态。未配置时沿用 `cast_shadow` 的原本体行为；`cast_shadow` 仍是最外层开关。卡片选择替代本体投影，需要合法纹理；失败配置不会写入。

`ShadowProxy::SetCardShadowProxy` 为普通模型实体提供配置入口并触发相关失效；`InstanceRenderPipeline::SetBatchCardShadowProxy` 保存批次配置并推进静态阴影版本；`InstanceBatch::GetShadowOwnerId()` 为批次生命周期提供不复用的 63 位身份，实体身份使用独立高位命名空间，无效世代不映射。GPU 接受配置不代表已经绘制，C3 才消费这些参数并实现合法渲染。

## 基础卡片阴影绘制（C3 已落地的实例路径）

新增 `ShaderLibrary/module/vertex/transform_instance_sun_facing.glsl`，只读取主方向光方向，不读取观察相机：本地 +Y 取主光水平分量，+Z 保持世界向上；接近竖直的主光用固定水平轴保持有限几何和可预期的细/空投影。`InstanceRenderPipeline` 为带纹理的实例批次创建独立 Alpha Test depth-only 程序，卡片专用缓冲按配置的世界锚点偏移与宽高生成，不改颜色 pass 的朝向或实例数据；选择卡片后不再走本体 caster。配置无效、纹理不匹配、非 0.5 截断或缓冲失败时明确跳过阴影，不回退本体。

`TestCardShadowGPU` 使用颜色为 `AxisLocked` 的 2D Billboard 批次，验证主光级联写入深度、透明纹理层不写、禁用清除旧深度、重启用恢复，以及配置宽高替代本体缩放；实际运行退出码 0，日志未发现 Vulkan validation 错误。现有实例阴影和 CSM 契约回归也通过。

当前范围限制：实例批次与普通实体 `ShadowProxy` 均可选择卡片表示。实例使用批次纹理数组和逐行 `texture_layer`；实体由 `InstanceRenderPipeline::SyncEntityCardProxies` 从存活实体变换、配置纹理与 `texture_layer` 自动生成仅参与阴影的内部批次，不进入颜色 pass；实体 `CanCastShadow` 返回 false 以抑制原本体 caster。实体销毁或配置变化会禁用/更新内部代理批次。卡片锚点是世界偏移，截断当前只接受 0.5，剔除对卡片保守跳过，内部代理批次目前共享上限与同步线性查找，尚无独立动态更新优化。

C4 基础缓存：卡片批次纳入静态阴影快照（实例数据、纹理就绪/内容版本、启用状态和卡片配置变化推进静态版本），卡片使用自己的缓冲与宽高并跳过小物体剔除；主光方向变化现在也失效静态级联，避免旧朝向或旧太阳方向的静态深度残留。`TestCardShadowGPU` 已验证禁用清空与重启用恢复；3D 模型实体路径和完整缓存矩阵仍待补齐。

## E1 已执行的真实光栅 GPU 原型与预算

在保留计算原型 `TestCardShadowLayersGPU`（GPU 按 CPU 候选扫描两层 owner 算法并与 CPU 参考一致）的基础上，新增 `TestCardShadowRasterGPU`（`src/ecs/tests/TestCardShadowRasterGPU.cpp`）：

- 使用独立离屏 Vulkan 光栅场景（64×64），真实渲染两个层：
  - Pass 1：D32F（Reversed-Z、clear 0、GREATER_OR_EQUAL）+ RGBA32UI 颜色身份附件，写入最近深度及 owner 身份（低/高 32 位）。
  - Pass 2：以 Pass 1 的 owner 图像为 storage image 输入，片元着色器丢弃与第一层 owner 相同的片元，再在独立 D32F + RGBA32UI 目标写入第二层最近的不同 owner 深度。使用独立目标与显式 image barrier 保证层间同步。
- 覆盖 alpha discard（0.25 丢弃、0.75 通过）、同 owner 多片（只保留最近）、不同 owner 遮挡、等深度按绘制顺序决胜、无样本 clear 0。
- 4096 像素两层深度/owner 读回与 CPU 线性参考逐像素一致（深度容差 1e-4，owner 精确匹配）。
- 每 tap PCF 原型在 GPU 读回层上按接收者 owner 选择第一层或第二层深度后再 3×3 过滤，4 组接收者（含无身份接收者）全部与 CPU 参考一致；统计到 6885 次自身 owner 跳过、6804 次结果与单层 naive 不同，证明每 tap 选择确有必要且已生效。
- 预算实测（AMD Radeon RX 6700 XT，Vulkan 1.4 validation 开启）：64×64 四附件合计 163840 字节，2 个 render pass、18 次 draw，提交+等待约 0.38–0.49 ms（单次测量，仅作原型量级参考，不构成生产性能承诺）。
- `TestCardShadowRasterGPU` 退出码 0，日志无 Vulkan validation 错误。

该原型验证了“整数身份颜色附件 + 深度附件、两次真实光栅化、PCF 每 tap 解析”的技术路线可行；尚未接入生产模型/实例材质、真实阴影 CSM 布局、滚动条带、静态缓存与退休链路，这些属于 E2。

## 接下来要验证的内容

E1 先构建最小真实 GPU 场景，用两层不同所属对象深度及身份等候选方案验证设备格式、附件/资源、深度写入、读回、PCF 和实际成本。优先尝试最小资源方案，不把尚未实现的附件或身份支持直接判为阻塞；只有设备限制、原型失败或实测预算无法接受时，记录具体证据再调整方案。CPU 契约、Shader 编译或进程退出码不能替代图像和深度对拍。

生产接入还须覆盖普通模型、2D 实例、卡片 caster 和接收者共享身份，静态/动态 CSM、增量条带、资源销毁重建与多帧在途。未完成前不得声称卡片代理已支持严格自身排除。
