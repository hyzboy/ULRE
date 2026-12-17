# 最小非 Meshlet 动态网格契约

本文记录可变模型计划中动态网格路径的落地范围、使用方式、一致性保证与明确限制。
当前版本采用完整 GPU 版本化与基于 `ResourceUseIndex` 的用途证据退休，取代早期原地写与提交水位方案。
GPU 粒子直连与文本原子发布见各自文档。

## 1. 接入路线

选择**独立最小动态网格绘制路径**，不接入现有实体/Meshlet 批处理缓存：

- 绘制复用现有非 Meshlet 的 `tri_192.mesh` / `stage_body.glsl` / `DrawMeshTasks` 网格着色器路径与 `MaterialDomain::VertexColor` 材质域，不新增传统 VS/IBO 管线。
- 不参与 `RenderBatchPipeline`、材质/模板批缓存、GPU 剔除、CSM 阴影 pass。
- 管线由 `EnsureCoreEcsSystems()` 默认注册为 `DynamicMeshRenderPipeline`，配套
  `DynamicMeshBuildSystem`（`RenderBatch`）与 `DynamicMeshRenderSystem`（`RenderDrawSubmit`）。
  仅调用 `CreateMesh()` 不分配 GPU 资源；首次有活动且脏的记录在 Build 阶段惰性初始化。

## 2. 数据契约

头文件：`inc/hgl/scene/render/DynamicMesh.h`。

- 固定顶点布局 `DynamicMeshVertex { float position[3]; float color[4]; }`。
  对应两条顶点流：`Position=R32G32B32_SFLOAT`、`Color=R32G32B32A32_SFLOAT`。
- 仅支持 **uint32 索引三角形列表**；索引数必须是 3 的倍数，且在 `[0, 有效顶点数)` 内。
- 顶点坐标已经是模型/世界空间坐标，不经过 ECS `Transform`。首版只支持部件平移合并，不做旋转、缩放、法线变换或镜像绕序修正。
- 有效数量与容量分离：`DynamicMeshData` 的有效顶点/索引数决定实际绘制范围；GPU 的 VAB/IBO 分配容量按 256 顶点、384 索引粒度增长（不足时翻倍，向上取整）。
- 每个 mesh 组处理 192 个元素（索引路径按有效索引数），所以 189/192 个索引为 1 组，195 个索引为 2 组。
- 空快照 `(0,0)` 合法并递增版本，不绘制且不残留上一版图形。

### 状态与失败

`DynamicMeshData::Set()` 与 `Merge()` 对非法输入返回明确状态，**保留旧快照与版本**：

`NullVertices`、`NullIndices`、`OrphanVertices`、`IndexCountNotTriangleMultiple`、
`NonFiniteVertex`、`IndexOutOfRange`、`TooManyElements`、`PartOverflow`。

`Merge()` 逐部件校验并复制属性，将 `translation` 加到位置，再将部件自身索引加上输出
顶点基址；首个部件之后参与合并的源索引若本身非零也能正确叠加，不重复加引擎的
`index_base`/`vertex_base`。合并包围盒覆盖所有平移后的有效顶点；平移溢出为 Inf 时拒绝并保留旧快照。

## 3. 管线 API 与发布语义

头文件：`inc/hgl/ecs/support/dynamic/DynamicMeshRenderPipeline.h`。

| API | 行为 |
|---|---|
| `CreateMesh(name)` | 分配从 1 起稳定 ID；不分配 GPU 资源。 |
| `Publish(id, data)` | 校验并替换完整 CPU 快照，递增管线记录版本，标脏；下一次 Build 同步。 |
| `PublishMerged(id, parts, count)` | 在 CPU 内合并多个同格式部件后走同样的发布流程；`count=0` 产生空快照。 |
| `RemoveMesh(id)` | 立即失活并停止新绘制；所有活动 GPU 版本进入按用途证据退休。待退休期间记录仍可按 ID 查询；全部版本退休后记录消失，此后 `GetStats`/发布返回 false。重复移除返回 false。 |
| `GetStats(id, out)` | 返回当前已发布版本的容量、有效数量、组数、包围盒，以及该 ID 待退休版本数；`culled` 反映最近一次渲染按已发布 bounds 的剔除结果。 |
| `GetPipelineStats(out)` | 只读返回记录数、活动记录数、存活版本数、待退休版本数、已拥有/空闲参数行数，用于对账退休收敛而不依赖已消失的单记录。 |
| `IsShutdownDeferred()` | Shutdown 时 `WaitIdle()` 失败会保留资源并返回 true。 |

发布是整体快照替换，不提供增量三角形更新。非法发布不会改变 CPU/GPU 快照；Build 候选准备失败会保留上一已发布 GPU 版本、已发布 bounds 和 `published_revision`，并保持 dirty 供下一帧重试。

## 4. GPU 同步、提交与生命周期

- 每个非空 GPU 版本独立拥有一套资源：Position VAB、Color VAB、U32 IBO、`MeshDrawParams` 行、同号 `GeometryAABB` 行、单条 `MeshDrawCommand` 与单条 `VkDrawMeshTasksIndirectCommandEXT`。版本在可见前完整准备并写入，不使用原地覆写或通用 staging 上传，因此不存在“新旧版本共享缓冲被下一帧覆盖”的路径。
- 版本缓冲区以 `BufferAllocPolicy::CPUVisible` 创建；只有尚未发布的候选被 CPU 写入或映射。发布后版本内容与 bounds 不再改变。`MeshDrawParams`/AABB 行通过全局行池取得并完整写入后才切换；`index_base`/`vertex_base` 为 0，有效数量写实际顶点/索引数。
- 版本创建完成后对 Position VAB、Color VAB、IBO、command 与 task 缓冲分别声明 `ResourceUseIndex` 完整覆盖。`Render()` 在 draw 前逐项登记这五个资源的 Read 用途（以及共享 draw-count 缓冲），任一登记失败就放弃本次绘制。几何通用读取入口也登记 VAB 与 IBO。
- 每条记录仍通过**单命令 `DrawMeshTasksIndirectCount`**（共享计数缓冲恒为 1）提交，使 `stage_body.glsl` 读取的 `gl_DrawID` 恒为 0；indirect 任务缓冲在每个版本中独立，不再复用正在被读取的任务缓冲。
- `Render()` 的视锥剔除只读取当前已发布版本的 bounds；尚未成功发布的 CPU 快照及其 bounds 不参与剔除。该剔除不写入全局 GPU 剔除缓冲。
- 替换或空版本只关闭旧版本的用途准入并移入待退休队列；`RemoveMesh` 同样将当前版本移入队列并立即停止新绘制。`PrepareFrame()` 每帧调用退休泵：先对五个资源身份执行 `CloseIdentity`，再用 `ResourceUseIndex::Query` 汇合所有已录制、未提交、在途、已丢弃/重置的命令证据。只有五项都返回 `Empty`/`Complete` 且覆盖完整时，才 `Forget` 身份、销毁直接缓冲对象并回收版本。
- 任何 `Unindexed`、`Unknown`、`Pending`、遗漏覆盖或关闭失败都会让版本继续保留并下次重试，不会提前销毁。这里**不比较提交序号或已证明完成水位**：每个资源身份按用途集合汇总，`Queue` wrapper / 帧槽不同也不会发生跨域比较。
- 只有旧版本五类资源证据全部收敛后，其 `MeshDrawParams`/AABB 行才返回管线自有空闲行集合，供之后的新版本覆盖写入；因此行和记录数随存活版本而不是更新/移除次数增长。`Shutdown()` 在 `WaitIdle()` 后将管线拥有的行以 `ReleaseID(..., UINT64_MAX)` 归还全局池（闸门关闭时由全局关闭静默点回收），并释放单位 L2W/索引及 draw-count 缓冲。

### 重要边界

- 管线 API 仍是单渲染线程契约：`Publish`/`RemoveMesh` 不应与同管线的 `RunBuild`/`Render` 并发调用。版本发布与退休证据可在多帧在途时保持正确，但这不等于线程安全接口。
- 候选准备失败会通过统一的 discard 路径释放已创建缓冲并归还已取得的参数行。自动化故障注入只覆盖缓冲创建后、参数行取得后和覆盖声明前三个逻辑阶段；真实 Vk 分配失败、Map 失败、命令提交失败/设备丢失未逐一注入。分配失败清理路径与正常/故障恢复共用同一实现。
- `Shutdown()` 仍以 `WaitIdle()` 作为关闭前 GPU 完成前提（失败则延迟并保留）；引擎关闭阶段须先解决已录制未提交命令，退休泵在正常运行时不以 `WaitIdle()` 代替用途证据。
- 材质固定为不受光照的顶点色，不剔除双面；无纹理/UV、无独立外部材质选择、无透明排序、无阴影输出/接收。
- 顶点坐标是世界/模型空间；不提供实体 Transform 或实例化输入。单位 L2W/索引仅用于当前普通网格 shader 的身份变换适配。

## 5. 验收与回归

新增自动化：

- `TestDynamicMeshContract`（CPU，CTest 标签 `dynamic_mesh;contract;fast`）：格式、非法输入原子性、空快照、合并平移/属性/索引、非零局部索引基址、平移溢出、空指针非零部件数、单个部件元素上限等。
- `TestDynamicMeshGPU`（真实 GPU，需要可用 Vulkan 环境，CTest 标签 `dynamic_mesh;gpu;lifecycle`）：
  - 两三角形合并着色并逐像素核对红/绿区域；
  - 同容量更新生成独立版本，旧版本在切换后待退休；空网格立即清零并在证据收敛后退休旧版本；
  - 390 顶点/索引扩容到 3 组；
  - 已发布包围盒视野外剔除与更新回视野内重新可见；
  - 同帧多条动态网格分别显示红/绿/蓝，移除后只保留未移除记录；移除待退休期间可查询，退休完成后记录消失；
  - 189/192/195 索引组边界与固定容量粒度；
  - 非法索引发布保留上一有效版本；
  - 手工保留一个**已录制未提交**命令读取旧版本资源：移除后旧版本和 tombstone 必须继续等待，提交/证明完成/释放用途后下一帧才退休；
  - 三种版本候选逻辑故障注入：失败帧仍显示旧版本并保持 dirty/未发布版本，下一帧重试成功；
  - 16 轮创建/发布/移除与故障恢复后记录、存活版本、待退休项和自有参数行不线性增长。
- `TestProductionRetireWiring`：源码契约钉住用途覆盖声明、身份闭入/索引查询，并禁止动态管线再使用 `GetGraphicsSubmitSerial`/`GetProvenCompletedSerial`/`MakeRetireEpoch` 跨 wrapper 水位。跨 wrapper 的用途证据本身由 `ResourceUseSet`/`ResourceUseIndex` 及其既有 CPU/GPU 回归覆盖。
- 本次本机（AMD Radeon RX 6700 XT，Debug，Khronos validation 已加载）验证通过：
  `TestDynamicMeshContract`、`TestDynamicMeshGPU`、`TestProductionRetireWiring`、`TestLineUseGateGPU`。
  `TestDynamicMeshGPU` 的验证无 Vulkan validation 错误输出；精确检查项数见运行日志。

既有非本次路径的回归失败仍不声称通过（如几何 retire/上传审计中的既有断言）。
