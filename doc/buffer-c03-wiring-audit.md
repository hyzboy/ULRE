# Buffer C03 生产用途接线审计（第四轮）

本文是 `doc/buffer-c03-closure-contract.md` 第 12.9 节「生产接线的最小证明」的
输入：逐路径记录**谁能拿到本体身份**、**在哪一点录制**、**现在缺什么**。
所有行号按当前 `fix/buffer-c03-closure` 分支复核。

结论先行：

1. **VAB 并非没有身份。** `BufferManager::CreateVAB` 经
   `CommitManagedRegistration` → `CommitBufferRegistration` 调
   `payload->BindHandle(handle)`，因此 `VAB`（`BufferOwner` 派生）自身就带
   `GetHandle()` 与 `GetObjectHandle()`（`inc/hgl/vk/buffer/BufferOwner.h:281,301`）。
   第三轮文档「VAB 没有可用的本体身份映射」的断言**不成立**，无需改分配器签名
   即可取得本体身份。
2. **真正的缺口是「绘制时看不见几何」。** 绘制只带 `RenderItem::draw_key.
   geometry_id`（`inc/hgl/ecs/core/render/RenderItem.h:74`）与
   `MeshDrawParams` 行里的设备地址（`src/SceneGraph/geo/VKGeometry.cpp:903-929`）；
   本体身份要经 `geometry_id → Geometry → GetVAB()/GetIBOHandle()` 才能取到。
3. **GPU 驱动的间接绘制在 CPU 侧无法枚举实际访问。** 接管后命令与实例由 GPU
   剔除输出生成，CPU 不知道这一帧读了哪些几何 ⇒ 逐命令登记**原理上不可行**。
   这类路径必须改为**装配期持有份额**（CPU 权益），由份额阻止退休，而不是假装
   逐条登记。

## 分类

| 类别 | 判定 | 处理方式 |
|---|---|---|
| A. CPU 已知每条命令访问哪些 Buffer | 可逐命令登记 | 录制前登记，失败即不发命令 |
| B. GPU 侧按 BDA 取资源、CPU 无法枚举 | 不可逐命令登记 | 装配期持有份额 + 批次退休归还 |
| C. 无托管身份（原生 `VkBuffer`） | 无法登记 | 保守阻断或改为持有份额 |

## 逐路径清单

### 1. 上传（A，已接线）

`GpuUploadQueue.cpp:1360/1373` 在拷贝命令前 `RecordResourceUse` /
`RecordResourceUseWithDeps`（源 Read + 目标 Write）。身份来自托管句柄的载荷。
用例：`TestBufferUploadUsesGPU`。

### 2. compute / cull（A，已接线）

`CullComputeUse.cpp:12-47`（`RecordComputeUse` 按句柄取借用后登记）、
`GPUCullSystem.cpp:1281,2428-2455`、`ClusterCutProbe.cpp:660-669`、
`ClusterWorkItemGen.cpp:336-338,760-762`。用例：`TestComputeUsesGPU`。

### 3. 间接绘制 ICB（A，已接线但失败不阻断）

`PipelineMaterialRenderer.cpp:230` 登记 ICB 读用途；但 `:233-239` 在登记失败时
只告警一次并**继续** `DrawMeshTasksIndirect`。按契约 §12.6 必须改为不发该命令。
同一文件的 `:417` 对 model data 用途也是「被拒只告警一次，不阻断绘制」。

### 4. 几何 IBO / VAB（B，已接线：装配期份额）

- 写入点：`VKGeometry.cpp:903-929` 把 `GetVkBuffer(attr->semantic)` 与
  `GetIBO()->GetVkBuffer()` 的 BDA 写进 `MeshDrawParams`。
- 身份可得：`Geometry::GetVAB(semantic)`（`inc/hgl/graph/geo/VKGeometry.h:216`）
  返回的 `VAB*` 自带 `GetHandle()`/`GetObjectHandle()`；`Geometry::GetIBOHandle()`
  （`VKGeometry.cpp:773`）直接给托管句柄。
- 不可得的环节：绘制侧只有 `geometry_id`。`MaterialBatch::items` 保留
  `RenderItem*`（`MaterialBatch.h:59`），装配期能拿到几何，绘制期在
  `gpu_driven_override` 之后不再逐项遍历。
- 决策：**采用 B 类方案（装配期 CPU 权益）**，不以逐命令登记假装覆盖。
  - IBO 早已由 `GeometryDataPrivateBufferBM::ibo_share` 在创建时取得、在
    `DestroyIBO` 归还；这条路径的 BDA 读取因此始终受份额阻塞。
  - VAB 此前**没有**份额：`CreateVAB` 只返回裸 `VAB*`，行参数里的地址没有任何
    CPU 权益兜底。现已按同一模式补齐：装配期对每个 `vab_index` 取得
    `ResourceHolderShare<BufferTag>`（固定 8 槽，与顶点语义同序），取不到即拒绝
    发布该 VAB 并回滚本次创建；析构时先归还份额、再请求释放。
  - 保活窗口 = 几何 `Active` 期间，正好覆盖「行里的地址仍可能被 GPU 读到」的
    全部时间，包括 GPU-driven 间接绘制与多帧在飞。
- 仍未覆盖的几何子路径（不得计入「覆盖完整」）：
  1. `GeometryDataVDM`（共享顶点池）：VAB/IBO 由 `VertexDataManager` 池持有，
     归还经块分配节点而非 `ReleaseXXX`；池级退休需要自己的一套账，属
     `p5-test-bda-holds` 的后续范围。
  2. `GeometryDataPrivateBuffer`（device 直连、无托管句柄）：创建出的
     `VAB/IBO` 没有本体身份，属于 C 类，必须显式阻断或迁移，不得声明覆盖。


### 5. 线条 / 简单线条（A，待迁移后接线）

`LineRenderPipeline.cpp:732-742`、`SimpleLineRenderPipeline.cpp:676-687` 把
`geometry->GetVAB(semantic)` 的地址写进行。它们由管线自持
`line_buffer_.geometry`，CPU 明确知道用了哪些 VAB ⇒ **本可**逐命令登记。

**但当前无法直接接线：** 这些几何由 `LineBufferCandidate::Create(dev, ...)`
走 `GeometryDataPrivateBuffer`（device 直连）创建，VAB/IBO 没有
`BufferManager` 本体身份，既不能登记用途也拿不到份额。因此顺序必须是
**先把这个几何迁移到托管创建路径**（`GeometryDataPrivateBufferBM` 或 VDM 池），
迁移完成后在发命令前按已知 VAB 登记 Read 用途、失败即不发命令。在此之前
不得把它算作已覆盖路径。

### 6. 文本（A，待迁移后接线）

`TextRenderPipeline.cpp:1000-1007` 写地址行，与线条同因：几何来自未托管创建
路径，必须先迁移再登记。

### 7. 回读（C + A 混合，待隔离）

`VKBufferReadback.cpp:83` 接受裸 `VkBuffer`，无法得到本体身份；暂存缓冲由
`device->CreateBuffer` 直接创建（非托管）。因其在提交前 `WaitQueue()` 且
同步等待完成，风险窗口有限，但正确做法仍是：托管来源的缓冲走句柄入口并登记；
原生入口显式标「未覆盖」并计入诊断，不得计入完整覆盖。

### 8. 间接缓冲 / DeviceBuffer（A，已接线）

`icb_mesh_tasks_handle`、`mesh_draw_params_buffer`、`l2w_index_buffer`、
`material_data_index_rows_buffer` 均经 `BufferManager` 托管，已按 §3 登记。

### 9. 阴影 / 离屏附件（纹理域，不在本专项）

`ShadowPassUse.cpp` 登记的是附件身份（纹理），不属于 Buffer 本体用途。

## 覆盖声明的判定

`BufferManager::DeclareFullUseCoverage` 当前**没有任何生产调用**
（`src/SceneGraph/module/BufferManager.cpp:300`，全仓仅定义处命中）。因此：

- 不得对任何 Buffer 声明覆盖完整；
- 因此 `Empty` 在生产上不可达，免静默退休不可达——这是功能未完成，不是安全
  取舍；
- 只有某类 Buffer 的 A 类路径全部接线、且 B 类路径都有装配期份额后，才可以
  成对调用 `DeclareFullUseCoverage` / `Forget`。

## 任务映射

| 路径 | 任务 |
|---|---|
| ICB / model data 失败阻断 | `p4-fix-wiring` |
| 几何 IBO/VAB 装配期份额 | `p4-fix-mapping`、`p4-fix-wiring` |
| 线条/文本逐命令登记 | `p4-fix-wiring` |
| 回读原生入口标注 | `p4-fix-wiring`、`p4-fix-legacy` |
| 覆盖声明前置条件 | `p4-fix-index`（闭入）、`p4-verify`（证据） |
