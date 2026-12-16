# 实例阴影、可见性与 HISM 契约（阶段 A）

本文件记录阶段 A 核对的调度事实和执行约束；不代表阴影、剔除或 HISM 已经实现。

## 已核对的当前路径

- `InstanceBuildSystem` 处于 `RenderBatch`，调用 `InstanceRenderPipeline::RunBuild()`；`InstanceRenderSystem` 处于 `RenderDrawSubmit`，调用 `Render()`。两者由 `EnsureCoreEcsSystems()` 注册。
- `MainLightShadowSystem` 以光源相机为 `req.camera`、设置 `is_shadow_pass` 和 `shadow_reference_camera`，调用 `context->RenderTo(req)`。
- `WorldRenderRunner::RenderDrawOnly()` 经 `FramePassScheduler` 的 `ForwardPass` 回调执行 `RenderCollect` 到 `RenderStat` 区间，包含 `RenderBatch` 和 `RenderDrawSubmit`，因此 shadow 绘制路径包含实例 `RunBuild()`/`Render()`；仍需在 B 包用实际 GPU 用例验证。
- 当前 `RenderTo()` 用 `req.is_shadow_pass || foreign_target` 设置 `PassScope::BeginShadow`。因此 `IsShadowPass()` 不是 CSM 的专属证据，纯颜色外来 RT 与普通 depth-only pass 也不能被误当成 CSM。
- `Render()` 当前对 `GetColorCount()==0` 直接返回，所以实例不会写入阴影深度；仅删除该判断没有实现阴影。
- `stage_common_head.glsl` 把 `gl_InstanceIndex` 定义为 `first_instance + gl_WorkGroupID.y`；实例变换读取原始行，`interDataIndexID` 和纹理数组 provider 也读取同一原始行。筛选后不能只减少任务组数量，必须携带原始实例身份映射，并让所有消费者一致使用。

## 批次和数据版本契约

- `InstanceBatch::Configure()`、`AddInstance()`、`SetInstance()`、`Clear()` 是当前允许的变更入口；它们递增 `data_revision`。`Configure()` 和 `Clear()` 同时递增 `generation`，用于识别清空后复用的行索引。
- 已移除可写的 `InstanceBatch::GetRows()`；只读访问返回 const 指针。后续若需要批量编辑，应通过显式提交并递增版本的接口，不能让外部长期持有裸指针写回。
- `InstanceTransformBatchConfig::mobility` 属于批次，默认 `Static`；动态批次不得进入静态缓存/HISM 静态树。
- 行索引只在当前 generation 内有效，不承诺跨 `Clear`、销毁或未来删除操作永久稳定。

## 可见性结果契约

- `InstanceVisibilityKind` 区分颜色与 shadow cascade；`InstanceVisibilityKey` 记录世界、批次槽与 generation、数据版本、视图、pass 序号、级联、目标 generation 和帧槽。仅帧槽或只读批次索引都不足以区分同帧多 pass。
- `visible_slot -> source_instance_id` 映射必须非越界且无重复；空映射合法并要求绘制 0 个实例。具体映射表或紧凑行方案在 B/C 实现，同版本绑定原始实例数据。
- 保守世界 AABB 仅覆盖 World 朝向/尺寸：局部 AABB 经行旋转基与缩放的绝对值计算。视图相关模式、无法证明或非有限输入必须保留/诊断，不得据此剔除。
- 所有数据变更、材质/覆盖和资源可用性变化须在 CSM 决定更新前使相关缓存失效；实例 revision 不会自动推进 ECS 的空间 revision。

## 同步与所有权审计清单

| 产物 | 生产者 → 消费者 | 必须绑定的身份 |
|---|---|---|
| 原始实例行 | `InstanceBatch` staging → upload → mesh/fragment | generation、data revision、frame slot |
| 静态层级 | 实例数据/几何边界 → 各视图遍历 | 构建版本、失效、回退、退休 |
| 可见映射/计数 | 剔除 → draw/mesh/fragment | 世界、批次、pass、视图、级联、slot、提交 |
| draw 参数/命令/绑定 | build → pass draw | 原始地址与映射同版本；同槽多 pass 不覆盖 |
| CSM 深度 | shadow pass → 采样/条带更新 | 级联、物理偏移、脏区域、写读完成 |

同一帧同槽多个视图/条带需要独立区域或有完成证据的复用；不得用 CPU 顺序或 `WaitIdle` 代替屏障、阶段与退休证据。

## 阶段 B：基础 Opaque 阴影接线

- `RenderPassScopeState::IsShadowMapPass()` 仅对应显式 `req.is_shadow_pass`；旧的 `IsShadowPass()` 为兼容继续覆盖外来目标。实例管线只在显式 shadow map 的 depth-only pass 绘制，普通 depth-only/颜色离屏 pass 保持跳过。
- 实例管线建立 `ShadowDepth` + `ShadowCasterOpaque` 程序，使用光源相机的 VP 与 depth-only RenderPass；当前仅支持内置几何的 `World + World` Opaque 批次，其他变换模式在 shadow pass 记录一次不支持并跳过。
- 阴影 pass 使用现有 `PassScope::mobility_filter`：静态批次作为静态 caster，动态批次按现有 CSM 过滤。`GetShadowCasterRevision()` 扫描批次数据版本/generation/启停及纹理绑定，`MainLightShadowSystem` 在控制更新前消费变化并使静态级联缓存失效。
- `TestInstanceShadowGPU` 在真实 Vulkan 主窗口路径验证：静态 Cube 实例写入级联深度；禁用后旧深度清除；重新启用后深度恢复；同时运行 `TestOffscreenColorOnlyGPU` 验证纯颜色离屏实例回归。

## 阶段 C：线性小物体可见性

- `SmallObjectCullingConfig` 的颜色/阴影开关及阈值独立，默认均关闭；阈值必须有限且严格大于 0。颜色按当前观察相机与 viewport 的保守投影像素上界判断；阴影按当前 shadow pass 光源相机与级联目标分辨率的保守投影像素上界判断，属于明确的质量近似（不保证低角度接收面阴影视觉等价）。
- 仅 World 朝向 + World 尺寸批次启用尺寸剔除；近裁剪/背向/无效矩阵等无法证明的投影保守保留。阈值使用单阈值，暂不提供时序迟滞/淡变。
- 筛选结果为紧凑实例行并写入本帧槽的独立 buffer，draw 参数与纹理绑定共享同一紧凑地址，避免 `gl_InstanceIndex` 与原始行错位；空结果不绘制，容量/分配失败时回退原全量缓冲。
- GPU 测试 `TestInstanceVisibilityGPU` 以非连续的“小实例 0 + 大实例 1”验证仅剔除小实例、大实例仍显示；关闭颜色关联合法阈值不影响颜色；同时覆盖非法阈值拒绝。

## 阶段 D：静态 HISM 层级

- `InstanceStaticHierarchy` 是批次内 CPU 静态空间层级的实例适配器。底层使用 `CMMath` 的通用 `hgl::math::spatial::StaticBVH`：它自持紧凑有限包围盒、原始 ID 与节点数组，按最长质心跨度做确定性堆排序后均分；相同质心以原始 ID 决胜，因此重复输入不会退化成单侧划分。节点存保守聚合 AABB 与子树实例数，叶子保存原始实例索引（不修改外部行身份/纹理层）。
- 仅当 HISM 启用、culling 启用、批次为 `Static` 且 `World + World` 时建树；树的尝试键包含 data revision、generation 与图元类型。实例增改清空后下一次查询重建；动态批次、构建失败/空数或无效边界走线性路径。`SetHISMEnabled` 可切换线性基准与层级路径。
- 节点只有在其整体保守投影上界低于阈值时才剪枝（足以证明节点内所有实例均低于阈值）；否则下钻叶子并复用同一逐实例投影判据。沿用的同一阈值仍无量下迟滞。
- `CullingStats` 记录透/影 pass 数、节点访问、叶子实例测试、线性实例测试、提交/剔除数量与层级构建/重建/回退；`ResetCullingStats` 用于基线对拍。GPU 测试验证线性与层级图像一致、实例编辑触发重建、动态批次线性回退，以及 40 个小实例簇节点剪枝使叶测试从 40 降到 0。

## 阶段 E（遮罩部分已完成，Billboard 待策略确认）

- 新增 `InstanceCoverageMode`（Opaque / AlphaTest / Dither）与 `SetBatchCoverage`：仅对已绑定 Texture2DArray 的批次允许遮罩模式，AlphaTest 固定使用引擎默认 cutoff 0.5；纹理更换/清空自动回到 Opaque。
- UnlitTexture3D 领域增加 depth-only 固定着色器：`shadow_caster.frag`（空覆盖）和 `shadow_caster_masked.frag`（通过 `HGL_INSTANCE_TEXTURE_ARRAY` 读取逐实例纹理层并按 `HGLApplyAlpha` discard）。遮罩深度 pipeline 使用 recipe 重载保留片元阶段并保持双面剔除。
- 前向遮罩程序按需构建；`TestInstanceVisibilityGPU` 验证透明层在颜色路径被丢弃、不透明层显示；`TestInstanceShadowGPU` 验证透明层 AlphaTest 不写深度、不透明层写深度、Dither 对透明层只留下少量阈值覆盖（非整块）且级联缓存随覆盖/层变化更新。
- Billboard / FixedPixelSize 与多视图阴影策略仍未确认，未修改其参考相机或共享/独立阴影语义；AlphaBlend 仍不默认作为 Opaque 阴影投射体。

## 阶段 F：最终回归记录

- 构建配置：`cmake --build build --config Release --target TestInstanceTransformContract TestInstanceShadowGPU TestInstanceVisibilityGPU TestOffscreenColorOnlyGPU TestMultiWindowOffscreenGPU ShaderResourceSchemaRegressionGate -- /m:2`。
- 实测退出码：上述 6 个目标均为 0（包括 `ShaderResourceSchemaRegressionGate` 全部门禁）。GPU 用例日志未见 `Validation Error` / `VUID-`。
- `TestInstanceShadowGPU` 覆盖：Opaque World Cube 写级联深度、禁用清陈旧深度、启用恢复；shadow 小物体剔除；AlphaTest/Dither 逐实例纹理层遮罩深度及覆盖切换后的静态缓存更新。
- `TestInstanceVisibilityGPU` 覆盖：颜色小物体非连续实例身份映射、颜色/阴影阈值独立、线性与 HISM 输出一致、层级实例编辑重建、动态批次线性回退、40 实例簇节点剪枝（叶测试 40→0）、前向 AlphaTest 纹理层透明/不透明。
- `TestInstanceTransformContract` 覆盖 ABI、批次 generation/revision、世界保守 AABB、投影尺寸与不可证明投影保留、可见性 key 与 ID 映射。既有 `TestOffscreenColorOnlyGPU` 与 `TestMultiWindowOffscreenGPU` 通过。
- 原基线问题 `TestCSMIncrementalPass` Test 27 已修复：`LoadModel` 的取景/环境覆盖辅助函数改经 `GetOrCreateCamera` 取得相机，不再在示例源码中拼出组件类型名。完整运行（含 Test 28 及之后）退出码为 0，末尾输出 `All CSM Incremental Pass Contract Tests PASSED`。

## Review 修复记录（R1-R8）

- **字体所有权**：`Register()` 的槽位/键登记失败不再销毁已交给调用方的聚合体；键登记回滚使用无分配的 `ReleaseSlotGuaranteed`。直连源在聚合体包装销毁前撤销其独占权，重复标签、槽位取得失败、键登记失败（含释放预留失败注入）均由计数源证明精确析构一次。`TestFontSourceRegistry` 69 通过，`TestFontSourceOwnership`、`TestFontSourceRetirement`、`TestMonoBitmapFontSource` 通过。
- **公共数学与包围体**：`CMMath/inc/hgl/math/NumericValidity.h` 统一标量、向量、四元数、矩阵和定长浮点数组的有限值检查；粒子契约和实例契约复用。`CMMath/inc/hgl/math/geometry/Bounds3.h` 提供轻量有限 `Bounds3f` 与保守仿射 AABB 变换，`ComputeWorldBounds` 不再复制四元数基转换。实例投影尺寸对 Vulkan RH_ZO 的 `clip.z<0` 跨近裁剪面及非有限矩阵返回不可判定（保留），测试改用 RH_ZO 投影并覆盖跨近面/overflow。
- **静态 BVH**：`CMMath/inc/hgl/math/spatial/StaticBVH.h` 为独立静态 CPU 结构，节点紧凑、原始 ID 稳定、空/非法/非有限输入原子失败，支持 AABB 相交遍历。旧 `BVH.h` 未作为新实现基础；当前不提供动态 refit、射线或 GPU 遍历。堆排序加平衡划分的构建上界为 `O(n log² n)` 比较、`O(n)` 辅助空间，树高 `O(log n)`；10 万相同质心、单调输入、零体积及与线性参考的查询对拍通过。
- **HISM 迁移**：`InstanceStaticHierarchy` 仅保留实例行到世界包围盒转换、`kLeafCapacity=4` 和失败清空；实例数据版本、静态/动态判断、线性回退、逐 ID 保守剔除及 GPU 输出由原管线负责。4097 个同质心实例验证原始 ID 恰一次、子树聚合包含及非法行原子失败；`TestInstanceVisibilityGPU` 通过。
- **纹理实际状态**：`vk::Texture` 新增内容修订号，只在成功同步提交上传/内容修改后推进；`TextureManager` 的 2D/数组变更和相关生成路径发布它。实例管线在 CSM `Update` 前比较静态 caster 的启停、数据版本/代际、覆盖模式、实际阴影剔除阈值、纹理句柄/唯一 ID/可用性/层数及遮罩内容修订，Opaque 不因颜色纹理内容变化失效。级联 1 GPU 用例验证：就绪→不可用→恢复各仅失效一次且陈旧深度清除；原始数组内容透明→不透明→透明重写会清除/恢复深度；静态层切换与覆盖变化更新深度；稳定帧失效与全量更新计数不增长。
- **动静隔离**：只有 Static 且支持阴影的批次进入实例静态阴影版本；动态批次逐帧修改、启停及仅颜色剔除配置变化不增长失效/级联 1 全量更新计数，级联 1 深度像素数不变。当前公开 API 只在 `CreateBatch` 配置 `mobility`，没有运行时 Static↔Dynamic 迁移入口；若未来增加迁移，必须同时清除迁出静态批次的旧深度并纳入此快照。
- 本轮最终回归（Debug，先分别构建/重建相关目标）实际退出码均为 0：`TestMathBounds`、`TestStaticBVH`、`TestInstanceTransformContract`、`TestFontSourceRegistry`（69 通过）、`TestFontSourceOwnership`、`TestFontSourceRetirement`、`TestMonoBitmapFontSource`、完整 `TestCSMIncrementalPass`（Test 27 扫描 126 个示例文件零命中并执行到末尾全通过）、`TestInstanceVisibilityGPU`、`TestInstanceShadowGPU`、`TestOffscreenColorOnlyGPU`、`TestMultiWindowOffscreenGPU`。GPU 日志未命中 `Validation Error` / `VUID-`，未发生跳过；GPU 测试均使用有限帧数。

## 当前范围与未完成项

- 阶段 A 只落契约、版本化修改边界和测试；B 接入 Opaque World 实例阴影；C 落线性小物体剔除；D 已迁移到通用静态 BVH；E 的 Opaque/AlphaTest/Dither 及纹理状态失效已完成，Billboard / FixedPixelSize 多视图阴影策略仍未确认。
