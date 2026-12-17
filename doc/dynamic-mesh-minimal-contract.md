# 最小非 Meshlet 动态网格契约（阶段一、二）

本文记录已批准的可变模型计划中阶段一、二的落地范围、使用方式、一致性保证与明确限制。
GPU 粒子直连（阶段三）和文本扩容核实（阶段四）不在本次实现内。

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
| `RemoveMesh(id)` | 立即失活并停止绘制；已有 GPU 资源进入按完成水位退休。重复移除或向已移除网格发布返回 false。 |
| `GetStats(id, out)` | 返回版本、脏位、可绘制/剔除状态、有效数量、容量、组数、退休队列长度与包围盒。 |
| `IsShutdownDeferred()` | Shutdown 时 `WaitIdle()` 失败会保留资源并返回 true。 |

发布是整体快照替换，不提供增量三角形更新。非法发布不会改变旧 GPU 绘制；后续 Build 继续绘制上一有效版本。

## 4. GPU 同步、提交与生命周期

- Build 阶段 `SyncRecord()`：容量不足时先创建候选 Geometry 并写完整数据/绘制参数，再替换记录；候选失败会清理候选，旧记录不动。容量足够时原地写顶点/索引并更新有效数量、bounds 与 draw groups。
- 每条记录的 `MeshDrawParams` 行设置 `is_indexed=1`、实际索引/顶点数量以及 `index_base`/`vertex_base`；`Geometry::SetBoundingVolumes` 同步 AABB/OBB/球。
- 每条记录通过**单命令 `DrawMeshTasksIndirectCount`**（共享计数缓冲恒为 1）提交，使 `stage_body.glsl` 读取的 `gl_DrawID` 恒为 0；不使用单次直接 `DrawMeshTasks` 可能残留的驱动批次序号。
- `Render()` 对每条记录用 CPU 快照球体做视锥剔除；该剔除不写入全局 GPU 剔除缓冲。
- 扩容/移除替换下的 Geometry 以 `当前图形提交序号 + 3` 作为有限退休阈值；`PrepareFrame()` 用 `GetProvenCompletedSerial()` 推进，设备静默或丢失时全量放行；未知/未证明完成时保留，不放行。
- 到期释放时先通过 `Geometry::RetireDynamicDrawRow(ready_epoch)` 把 `MeshDrawParams` 行（以及同号的 GeometryAABB 行）交给池的有界退休队列，再销毁 Geometry。证明水位越过阈值后由 `CollectRetiredRowPools` 回收行；证明不足时留到设备关闭静默点，不提前重用。
- 管线命令、间接任务、单位 L2W/索引以及 draw-count 缓冲都有资源用途登记；关闭时 `WaitIdle()` 后释放，失败则保留并标记延迟。

### 重要边界

- 首版沿用引擎**串行世界提交**的基线：不证明多视图/多帧同时绘制时同一记录原地更新的安全性，也不支持把增加 ring 槽当作并发证明。若未来并发提交，需要双版本/真实完成凭据设计。
- 原地更新写同一 Geometry 缓冲；若多流写入中途失败，返回 false 并保持脏位重试，但没有发布混合版本的强事务回滚保证。候选扩容路径有先建后换保护。
- 扩容候选的创建/映射/写入失败会走拒绝与清理路径，但未做故障注入自动化测试；整组合并累计溢出与分配失败也未注入验证。
- 材质固定为不受光照的顶点色，不剔除双面；无纹理/UV、无独立外部材质选择、无透明排序、无阴影输出/接收。
- 顶点坐标是世界/模型空间；不提供实体 Transform 或实例化输入。单位 L2W/索引仅用于当前普通网格 shader 的身份变换适配。

## 5. 验收与回归

新增自动化：

- `TestDynamicMeshContract`（CPU，CTest 标签 `dynamic_mesh;contract;fast`）：格式、非法输入原子性、空快照、合并平移/属性/索引、非零局部索引基址、平移溢出、空指针非零部件数、单个部件元素上限等。
- `TestDynamicMeshGPU`（真实 GPU，需要可用 Vulkan 环境，CTest 标签 `dynamic_mesh;gpu;lifecycle`）：
  - 两三角形合并着色并逐像素核对红/绿区域；
  - 同容量更新仅保留绿色、空网格清零、390 顶点/索引扩容到 3 组；
  - 旧包围盒视野外剔除与更新回视野内重新可见；
  - 同帧多条动态网格分别显示红/绿/蓝，移除后仅保留未移除记录；
  - 189/192/195 索引组边界与同容量不重分配；
  - 非法索引发布保留上一有效版本；
  - 移除停止绘制，并由后续帧证明水位推动旧资源退出退休队列。
- 本次本机（AMD Radeon RX 6700 XT，Debug，Khronos validation 已加载）结果：
  `TestDynamicMeshContract` 41 项通过、`TestDynamicMeshGPU` 140 项通过。

相关既有回归本次通过：`TestLineGrowthGPU`、`TestInstanceTransformGPU`、`TestOffscreenUsesGPU`、
`TestMultiWorldCloseGPU`、`TestGeometryIBOWindow`、`TestGeometryStagingUploadGPU`。

同批回归中 `TestCSMIncrementalPass` 因既有源码锚点字符串与
`src/MtlData/MaterialResolver.cpp` 当前日志格式不一致失败；`TestGeometryRetireGPU`
在“绘制参数行在回收之前不得被改写”断言失败。两者均不涉及本次新增/修改路径，
本文仅如实记录，不声称它们通过。
