# 竖轴卡片阴影代理：自身排除契约与 GPU 原型状态

当前状态：P1–P7 已实现并提交。稳定 owner 身份、GPU shader 每 tap 采样、生产 CSM 双层卡片接入、缓存/条带更新与失败/退休均已通过真实 GPU 验收；`SunFacingCard + exclude_self=true` 已公开启用，并通过 `TestCardShadowPublicExclusionGPU` 验证标准模型与可接收 Billboard 两条路径。P6 有限帧综合示例与 P7 实测证据/回归交接已完成。`TestMultiWindowOffscreenGPU` 在 Profiling ON 下的失败已定位为调试覆盖层 `profui` 污染主窗口像素对照，不是渲染回归；示例和多窗口测试已显式禁用覆盖层（`f76db5ce3`），两份契约测试已注册进 CTest（`75f18b73c`），刷新后的 27 项回归全部通过。

> 示例扩展（2026-12-17）：`CardShadowSelfExclusion` 保留既有 0–5 相位及历史证据不变，新增自动相位 6：地面与 Billboard 卡片代理及接收都切到 AlphaTest 镂空纹理层（layer 1），地面/Billboard 的 `exclude_self=true`，普通 caster 开启。RX 6700 XT 以 `CSSE_AUTO=1 CSSE_FRAMES=44` 实测退出 0，相位 6 读回均值 0.4555、中心均值 0.5123、digest `c0352d2f40274bbe`，日志无 VUID。此补充不改变 P1–P7 的原始 27 项历史记录。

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
3. **P3 `shadow-csm-layers`（已完成）**：P3A `00080a70c` 建立显式卡片 pass 路由；P3B `e4835b3ac` 实现独立两层 D32F+RGBA32F 光栅与屏障；P3C `386562257` 调度并发布生产 CSM 双层目标，普通 depth-only 不变，失败只允许完整 legacy 或显式不可用；P3D `c01e9ff56` 通过生产 caster/receiver GPU 闭环验收。
4. **P4 `shadow-csm-cache-life`（已完成）**：P4A `eaf98d913` 接回静/动态缓存、滚动条带、多级联与卡 owner 层；P4B `378429d4f` 通过 NotSubmitted/Failed/Unknown 注入验证失败与退休，真实目标计数与延迟退休队列收敛，未新增全设备等待。
5. **P5 `shadow-enable-exclusion`（已完成，`471ca4b7a`）**：已公开启用 `exclude_self=true`；标准模型接收者经 `ShadowProxy` 配置，2D 实例经 `SetBatchCardShadowProxy + SetBatchShadowReceive` 配置，显式诊断无效身份/缺失渲染能力，公开排除请求自动激活生产 CSM 卡片分区；`TestCardShadowPublicExclusionGPU` 验证模型/Billboard 遮挡矩阵。
6. **P6 `shadow-f1-example`（已完成，`049d7e741`）**：新增 `example/Shadow/CardShadowSelfExclusion.cpp`（`CardShadowSelfExclusion` 目标），同场包含标准地面模型、普通立方体 caster、可接收 Billboard 与公共 `SunFacingCard` 卡片代理；六个相位覆盖本体/卡片/禁用、`exclude_self` 开关、其他 caster 与高太阳角。有限帧自动演示退出码 0，逐相位 raw 读回、接收事实与分区发布日志一致，无 validation 错误。
7. **P7 `shadow-f1-evidence`（已完成）**：真实 GPU timestamp、资源实测与回归交接见下节。

在此之前不得声称卡片代理已支持严格自身排除；CPU 契约、Shader 编译、原型退出码或读回后由 CPU 计算 PCF 均不能替代 GPU 生产路径证据。

## P6 有限帧综合示例验收

- 目标：`CardShadowSelfExclusion`（`example/Shadow/CardShadowSelfExclusion.cpp`）。
- 场景：地面标准模型 `DualWorldShadows.Lit`（静态阴影接收者）、普通立方体 caster，以及带接收变体的 2D Billboard 批次（显式 `SunFacingCard` 公共卡片代理）；材质行来自 `mtldata:.../alpha_test_shadow`。
- 六个自动相位（每相位 6 帧）：0 地面 `SunFacingCard exclude=false` / Billboard 禁用 / 普通 caster 关；1 地面 `SunFacingCard exclude=true`；2 地面与 Billboard 全禁用；3 地面 `Inherit`、Billboard `Body`、普通 caster 开；4 高太阳角、两者 `SunFacingCard exclude=false`；5 高太阳角、两者 `exclude_self=true`。
- 环境变量：`CSSE_FRAMES=N` 有界退出，`CSSE_AUTO=1` 自动演示，`CSSE_PHASE_DUMP=<prefix>` 逐相位原始交换链读回，`CSSE_GPU=1` 输出 GPU 查询采样，`CSSE_PHASE_PIN=N` 固定相位采样，`CSSE_GPU_AT=N` / `CSSE_GPU_SAMPLE=N` 控制采样窗口。
- 实测：`CSSE_FRAMES=36 CSSE_AUTO=1 CSSE_PHASE_DUMP=build/p7-evidence/full` 退出码 0；相位 0→1（仅打开地面 `exclude_self`）`partition published` 从 0 变为 3，地面 `shadow_receive` 事实从 1 变为 3，中心区平均亮度从 0.5010 变为 0.5470，原始读回 digest 从 `017d0058b3b88a15` 变为 `5b9c255cb7740796`，地面自身卡片阴影消失；相位 4→5 digest 从 `58405e242ca1f9fd` 变为 `f01b28aa8793beeb`，同样观察到亮度变化与分区发布。相位 1、5 中地面 `fallback=0 unavailable=0`。
- 读回日志与验证：`full_auto.log` 未出现 VUID/Validation Error；读回文件为真实交换链 RGB10A2 像素，未以 CPU 逻辑尺寸冒充 GPU 证据。Profiling ON 时 `ULRE_DEBUG.toml` 的 `profui` 通道会在主窗口绘制调试覆盖层；示例在初始化后显式调用 `ProfOverlaySystem::Disable()`，刷新后的 6 张原始读回中覆盖层黄色标题文本像素数均为 0。

## P7 真实 GPU 成本、资源实测与回归交接

### 采样环境与方法

- 设备：AMD Radeon RX 6700 XT，Vulkan 1.4（device property `timestampPeriod=10.000 ns`）；构建：`RelWithDebInfo`，`ULRE_ENABLE_PROFILING=ON`。
- 方法：对 P6 示例每个相位分别固定采样（`CSSE_AUTO=1 CSSE_PHASE_PIN=p CSSE_GPU=1 CSSE_FRAMES=44 CSSE_GPU_AT=40 CSSE_GPU_SAMPLE=16`），重复 3 次；每相位取 16 个完整 GPU 历史帧，全部样本 `complete=16 partial=0 dropped=0`。
- 表内口径：`GpuQueryProfiler` 的真实 Vulkan timestamp 差值；各 `pass` 的 `gpu_ms` 为 16 帧内该 pass 所有出现次数累计时间除以完整帧数（即每帧贡献）；`total_gpu_ms` 是整帧查询总时间。下表为 3 次运行的中位数（括号内为最小–最大）；各 pass 中位数之和与 total 中位数在运行噪声内接近，个别相位存在单次掉频离群点（已在括号范围中体现）。
- 说明：这些数值只代表本机、本场景、1280×720、该构建配置下的 GPU timestamp 成本；不把 CPU 提交等待、逻辑字节大小或世界数据并发当作 GPU 证据，也不外推为一般带宽测量。示例已禁用 `ProfOverlaySystem`，因此表内 ForwardPass 不再包含调试覆盖层文本绘制的额外开销。

| 相位 | 配置摘要 | total GPU ms | ForwardPass | ShadowCull | shadow_csm | card_layer1 | card_layer2 | MainCull | HZBSingleBuild |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 0 | 地面 SunFacingCard exclude=false，Billboard 关，普通 caster 关 | 1.0461 (1.0156–1.0805) | 0.5990 | 0.1177 (2 次/帧) | 0.0342 | — | — | 0.1125 | 0.1787 |
| 1 | 地面 SunFacingCard exclude=true（公开触发卡片分区） | 1.9995 (1.9973–1.9999) | 1.3879 | 0.2312 (4 次/帧) | 0.0156 | 0.0426 | 0.0435 | 0.1120 | 0.1666 |
| 2 | 地面/Billboard/普通 caster 全关 | 1.0152 (1.0041–1.1717) | 0.6034 | 0.1188 (2 次/帧) | 0.0152 | — | — | 0.1133 | 0.1626 |
| 3 | Inherit + Body + 普通 caster 开 | 1.0793 (1.0661–1.0816) | 0.6013 | 0.1659 (2 次/帧) | 0.0285 | — | — | 0.1191 | 0.1631 |
| 4 | 高太阳角，两者 SunFacingCard exclude=false | 1.1263 (1.0802–1.2865) | 0.5998 | 0.1634 (2 次/帧) | 0.0324 | — | — | 0.1122 | 0.1762 |
| 5 | 高太阳角，两者 SunFacingCard exclude=true | 2.0983 (2.0952–2.1214) | 1.3867 | 0.3203 (4 次/帧) | 0.0278 | 0.0413 | 0.0428 | 0.1123 | 0.1671 |

- timestamp 细分：相位 1 的卡片层 GPU 成本为每帧 `0.0426 + 0.0435 ms`；`shadow_csm` 为每帧 `0.0156 ms`；ShadowCull 因普通+两层卡片路径从 2 次/帧变为 4 次/帧，但其单次/总计数均来自真实查询；ForwardPass 从约 0.60 ms 升至约 1.39 ms 是同场景打开卡片分区后的实测差，不能只归因为某一条 shader 指令。
- 统计计数：例如相位 1 `ForwardPass` 约 558,675 fragment invocations/帧、`ShadowCull` 约 163,840 compute invocations/帧（4 次调用合计，见 `build/p7-evidence/gpu_p*_r*.log`），均来自 pipeline statistics 查询，未用 CPU 估算替代。

### 可测资源成本

- `CSSE` 示例 `OnTick` 资源日志（`[CSSE][RES]`）实测：基线（相位 0/2/3/4）`rt_alive=2 rt_live=2`、卡片目标 0、卡片纹理字节 0；相位 1/5 打开公开 `exclude_self` 后 `rt_alive=6 rt_live=6`、`card_cascades=2 card_targets=4 card_tex_bytes=5393280`，`rt_retire_pending=0 rt_retire_req=0`。
- 每级联两层目标，每层 256×256：1 张 D32F（4 B/px）+ 1 张 RGBA32F（16 B/px）；4 个目标即 8 张附件纹理。原始像素载荷为 2×2×256×256×(4+16)=5,242,880 字节；驱动 `Texture2D::GetMemory()->GetSize()` 实测合计 5,393,280 字节（约多 150,400 字节对齐/平铺需求）。
- 关闭 `exclude_self`/切回禁用后，相位 2 日志回到 `rt_alive=2`、卡片目标 0、待退休计数 0；再次在相位 5 重建得到同样的 6/4/5,393,280，说明本示例的创建→退休→重建没有遗留目标。更细的提交故障注入与延迟退休证据见 `TestCardShadowCsmRetirementGPU` 与 `TestCardShadowCsmCacheLifeGPU`。

### 回归测试与修正记录

- `TestMultiWindowOffscreenGPU` 失败根因（已关闭）：`ULRE_ENABLE_PROFILING=ON` 时 `ULRE_DEBUG.toml` 的 `profui` 通道会创建 `ProfOverlaySystem`，其黄色标题行（255,220,60）等文本覆盖在主交换链左上角，污染了 MW-4 的像素逐点对照（间隙 59 个文本像素、三个窗口形状区域分别 2218/1057/1977 个不匹配）。这不是多窗口合成或卡片阴影渲染回归；仅回退 P7 pass 命名仍失败，Profiling OFF 构建则通过 42 checks，均符合该原因。修复：多窗口测试与 `CardShadowSelfExclusion` 示例初始化后显式调用 `ProfOverlaySystem::Disable()`（`f76db5ce3`），与现有像素自检示例做法一致；修复后 Profiling ON 下 `TestMultiWindowOffscreenGPU` 42 checks passed，示例读回不再含覆盖层像素。
- 增补 P7 的 CTest 注册缺口（`75f18b73c`）：`TestCardShadowProxyContract` 与 `TestCardShadowExclusionContract` 现注册为 CTest；`TestCardShadowPublicExclusionGPU` 的双注册已保留。
- 当前 `RelWithDebInfo` + `ULRE_ENABLE_PROFILING=ON` 刷新重跑 27 项 CTest（`ctest --test-dir build -C RelWithDebInfo -R "^($names)$" -j1`）：
  - **通过（27 项，100%）**：`TestCSMIncrementalPass`、`TestFrameSubmission`、`TestAppFrameworkClose`、`TestOffscreenColorOnlyGPU`、`TestMultiWindowOffscreenGPU`、`TestMultiviewIsolationGPU`、`TestMultiframeOffscreenGPU`、`TestCardShadowGPU`、`TestCardShadowLayersGPU`、`TestCardShadowRasterGPU`、`TestCardShadowGpuPcf`、`TestCardShadowProductionPcf`、`TestInstanceShadowGPU`、`TestInstanceShadowReceiveGPU`、`TestCardShadowLayerRasterProductionGPU`、`TestCardShadowCsmPartitionGPU`、`TestCardShadowProductionGpuGate`、`TestCardShadowCsmCacheLifeGPU`、`TestCardShadowCsmRetirementGPU`、`TestCardShadowPublicExclusionGPU`、`TestBareRenderCloseGPU`、`TestMainDrawUsesGPU`、`TestShadowUsesGPU`、`TestOffscreenUsesGPU`、`TestFramePrepareOncePerFrame`、`TestCardShadowExclusionContract`、`TestCardShadowProxyContract`。
  - **失败（0 项）**；**跳过（0 项）**。
- 之前记录在案的多窗口失败已由本修复关闭，不再作为遗留回归；`instance-billboard-shadow` 等范围外阻塞不变。
- P7 刷新后的证据文件保存在本机 `build/p7-evidence/`（不纳入源码提交）：`full_auto.log`、`full_p0..p5_*.raw`、`gpu_p{0..5}_r{1..3}.log`、`ctest.log`。所有示例/测试日志扫描未发现 VUID/Validation Error；`full_p0..p5_*.raw` 中覆盖层黄色标题文本像素数均为 0。

### 范围外/阻塞项

`instance-billboard-shadow`（观察相机驱动的 Billboard/FixedPixelSize 阴影及多视图阴影归属策略）仍为 blocked，不在本期范围。本期结论仅覆盖主光 CSM 生产路径、公开 `exclude_self` 模型/Billboard 接入与上述实测成本。
