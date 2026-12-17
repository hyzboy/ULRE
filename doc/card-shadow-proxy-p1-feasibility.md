# 竖轴卡片阴影代理：自身排除契约与 GPU 原型状态

当前状态（2026-12-18）：P1–P5 已完成并接入生产路径。稳定 owner 身份、GPU shader 每 tap 采样、生产 CSM 双层卡片接入、缓存/条带更新与失败/退休均已通过真实 GPU 验收；`SunFacingCard + exclude_self=true` 已公开启用，并通过 `TestCardShadowPublicExclusionGPU` 验证标准模型与可接收 Billboard 两条路径。仍待完成 P6 有限帧综合示例与 P7 实测证据/全量回归交接。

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

新增 `ShaderLibrary/module/vertex/transform_instance_sun_facing.glsl`，只读取主方向光方向，不读取观察相机：本地 +Y 取主光水平分量，+Z 保持世界向上；接近竖直的主光用固定水平轴保持有限几何和可预期的细/空投影。`InstanceRenderPipeline` 为带纹理的实例批次创建独立 Alpha Test depth-only 程序，卡片专用缓冲按配置的世界锚点偏移与宽高生成，不改颜色 pass 的朝向或实例数据；选择卡片后不再走本体 caster。配置无效、纹理不匹配或缓冲失败时明确跳过阴影，不回退本体；卡片可使用合法范围内的自定义 `alpha_cutoff`（非 0.5 时使用独立程序变体）。

`TestCardShadowGPU` 使用颜色为 `AxisLocked` 的 2D Billboard 批次，验证主光级联写入深度、透明纹理层不写、禁用清除旧深度、重启用恢复，以及配置宽高替代本体缩放；实际运行退出码 0，日志未发现 Vulkan validation 错误。现有实例阴影和 CSM 契约回归也通过。

当前范围限制：实例批次与普通实体 `ShadowProxy` 均可选择卡片表示。实例使用批次纹理数组和逐行 `texture_layer`；实体由 `InstanceRenderPipeline::SyncEntityCardProxies` 从存活实体变换、配置纹理与 `texture_layer` 自动生成仅参与阴影的内部批次，不进入颜色 pass；实体 `CanCastShadow` 返回 false 以抑制原本体 caster。实体销毁或配置变化会禁用/更新内部代理批次。卡片锚点是世界偏移，截断仅允许配置契约校验通过的范围，剔除对卡片保守跳过，内部代理批次目前共享上限与同步线性查找，尚无独立动态更新优化。

C4 基础缓存：卡片批次纳入静态阴影快照（实例数据、纹理就绪/内容版本、启用状态和卡片配置变化推进静态版本），卡片使用自己的缓冲与宽高并跳过小物体剔除；主光方向变化现在也失效静态级联，避免旧朝向或旧太阳方向的静态深度残留。`TestCardShadowGPU` 已验证禁用清空与重启用恢复；3D 模型实体路径和完整缓存矩阵仍待补齐。

## E1 已执行的真实光栅 GPU 原型与预算

在保留计算原型 `TestCardShadowLayersGPU`（GPU 按 CPU 候选扫描两层 owner 算法并与 CPU 参考一致）的基础上，新增 `TestCardShadowRasterGPU`（`src/ecs/tests/TestCardShadowRasterGPU.cpp`）：

- 使用独立离屏 Vulkan 光栅场景（64×64），真实渲染两个层：
  - Pass 1：D32F（Reversed-Z、clear 0、GREATER_OR_EQUAL）+ RGBA32UI 颜色身份附件，写入最近深度及 owner 身份（低/高 32 位）。
  - Pass 2：以 Pass 1 的 owner 图像为 storage image 输入，片元着色器丢弃与第一层 owner 相同的片元，再在独立 D32F + RGBA32UI 目标写入第二层最近的不同 owner 深度。使用独立目标与显式 image barrier 保证层间同步。
- 覆盖 alpha discard（0.25 丢弃、0.75 通过）、同 owner 多片（只保留最近）、不同 owner 遮挡、等深度按绘制顺序决胜、无样本 clear 0。
- 4096 像素两层深度/owner 读回与 CPU 线性参考逐像素一致（深度容差 1e-4，owner 精确匹配）。
- PCF 每 tap 选择的验证方式：先将 GPU 两层深度/owner **读回 CPU**，由 CPU 参考按接收者 owner 逐 tap 选择第一层或第二层深度后做 3×3 过滤；4 组接收者（含无身份接收者）与 CPU 参考一致，统计到 6885 次自身 owner 跳过、6804 次结果与单层 naive 不同。这只证明两层数据与逐 tap 选择算法，不是 GPU shader 内生产 PCF 路径的验收。
- 原型开销口径（AMD Radeon RX 6700 XT，Vulkan 1.4 validation 开启）：64×64 四附件逻辑字节数合计 163840 字节、2 个 render pass、18 次 draw；0.38–0.49 ms 是 CPU 提交命令并等待结果的单次耗时，不是 GPU timestamp 或吞吐测量，也不是完整显存/带宽测量。
- `TestCardShadowRasterGPU` 退出码 0，日志无 Vulkan validation 错误；同时保留 `TestCardShadowLayersGPU` 计算原型。

该原型只验证了“整数身份颜色附件 + 深度附件、两次真实光栅化、两层深度/身份数据”可作为技术候选；尚未验证 GPU 片元着色器内整数 bindless 读取/每 tap PCF、生产模型/实例接收路径、真实 CSM 布局、滚动条带、静态/动态缓存与失败退休。

## 当前剩余工作包（详见会话计划）

1. **P1 `shadow-owner-identity`（已完成）**：逐实例 owner 改为每次 `AddInstance` 单调分配的 bit-62 身份，`SetInstance` 更新保持身份；`Clear/Configure` 使旧身份失效，复用行号得到新身份；生成号溢出饱和为无效，不回绕。批次级 owner 与实体 owner 原语义保留。
2. **P2 `shadow-gpu-pcf`（已完成采样路径与接收身份行）**：采用无需新增全局 descriptor binding 的等价整数通道：owner 以四个 16 位块无损存入 RGBA32F，通过现有浮点 bindless `texture2DArray` 的 `texelFetch` 精确读取；R32F 深度层在 `shadow_owner_sampling.glsl` 中按接收者 owner 逐 tap 选层并与 CPU 参考对拍。`TestCardShadowGpuPcf` 在真实 RX 6700 XT（Vulkan validation 开启）上覆盖 6 组接收者/模式（自身、其他、无身份、抖动、wrap），1536 像素与 CPU 参考一致，记录自身跳过 6128 次、与单层 naive 不同 822 像素，无 validation 错误。生产 per-draw `MaterialInstanceAddresses` 行扩展 `shadow_owner_lo/hi`，GPU 剔除写实体 slot+generation owner，`shadow_pcf` 读取到 `ShadowReceiveParams`；CSM 生产目标、组合普通遮挡和最终 ABI 接入属于 P3。
3. **P3 `shadow-csm-layers`**：生产 CSM 目标与 caster 输出普通深度和卡片身份/多层；普通无身份 caster 仍保留遮挡；PCF 接入生产 `ShadowInfo`，此时尚不公开启用 `exclude_self`。
4. **P4 `shadow-csm-cache-life`**：静/动态缓存失效、滚动条带、多级联、多帧在途与资源退休。
5. **P5 `shadow-enable-exclusion`**：已公开启用 `exclude_self=true`；标准模型接收者经 `ShadowProxy` 配置，2D 实例经 `SetBatchCardShadowProxy + SetBatchShadowReceive` 配置，显式诊断无效身份/缺失渲染能力，并完成 `TestCardShadowPublicExclusionGPU` 模型/Billboard 遮挡矩阵。
6. **P6/P7**：有限帧综合示例，以及真实 GPU timestamp、实测资源/带宽、全量回归与最终文档交接。

在此之前不得声称卡片代理已支持严格自身排除；CPU 契约、Shader 编译、原型退出码或读回后由 CPU 计算 PCF 均不能替代 GPU 生产路径证据。
