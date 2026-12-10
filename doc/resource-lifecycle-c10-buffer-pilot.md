# C10：Buffer 试点选择与依赖分析

本文只做选择依据记录，**不含实现，也不代表试点已选定**。

> 修订（C10 复核）：早先版本推荐「单条 GlobalSSBO 模板行」作为试点。按实际池实现核实后，
> 该推荐不成立——行不是独立 GPU 分配，内容版本也只有池级计数。下面保留原始比较结论
> 并标注被推翻的依据，正式选择仍待 C06 之后重新评估。

## 1. 已核实的事实

| 事实 | 依据 |
|---|---|
| IBO/VAB/DeviceBuffer 共用同一张 `BufferSlotMap` 与同一个 `BufferRetireRing`，释放与带凭据退休都走句柄 | `inc/hgl/graph/module/BufferManager.h`（`ReleaseIBO/RetireIBO/PumpIBORetirement` 等） |
| `IndexBuffer` 只保留 `index_type/stride/count`，**不保留 CPU 索引内容** | `inc/hgl/vk/buffer/IndexBuffer.h` |
| IBO 的 usage 已含 `TRANSFER_SRC`，具备可交接的 copy 源能力 | `IndexBufferUsage()` 同上 |
| `CreateIBO(..., const void *data, ...)` 只表达“上传这份数据”，不证明 CPU 侧持久保存 | `BufferManager.h` 注释 + 上面两条 |
| 登记失败会回滚 GPU 缓冲，不留半登记（身份与计数不变） | `BufferManager.h` 的 `CreateIBO` 契约 |
| GlobalSSBO 行池按 **(行距 × 容量) 创建一个** `CreateArenaBuffer`，行是池内偏移，经 `ActiveIDManager` 发号 | `src/Vulkan/buffer/ActiveRowPool.cpp` 的 `ActiveRowPool::Create`；`RowCPU/RowGPU` 只是基址加偏移 |
| 行池的内容序号是**池级**单调计数；`CommitRow/CommitRun` 各自 `++content_version`，没有逐行版本 | `inc/hgl/vk/buffer/ActiveRowPool.h` 的 `content_version` 与 `src/Vulkan/buffer/ActiveRowPool.cpp` |
| 模板行写入走 `WriteRowRange`/`Write` → `RowCPU` + `CommitRow`，内容来自 CPU 侧规格 | `src/SceneGraph/asset/ModelTemplateManager.cpp`、`inc/hgl/graph/module/GlobalSSBOBufferRegistry.h` |

由第 2、4 条可得：**任何以 IBO/VAB/DeviceBuffer 载荷自身为“可重建来源”的设计都是错的**。无损卸载必须由外部持有最新字节（CPU 镜像或可验证的重建输入），这与 `ResourceResidency` 的 `has_source/source_version/mirror_valid` 判定一致。

由第 6、7 条可得：**模板行不能作为“独立分配”试点**。它无法单独释放底层 Vulkan 分配（释放只归还行号），也无法用池级 `content_version` 判断“这一行的内容是否变了”——该计数被任何其他行的写入推进。要求“同身份安全卸载再恢复”时，卸载的粒度只能是整个池，这已经属于 C16 的池段/分配对账范围。

## 2. 候选比较

| 候选 | 最新内容在哪 | 身份与代际 | 消费方 | 判定 |
|---|---|---|---|---|
| 几何 IBO | 上游几何构建输入（可能由 Meshlet/Cluster 生成，不一定有文件源） | 句柄 + 几何池段 | 索引绘制、SSBO 顶点查表、BDA | **待评估**：内容来源归 C40，试点可能被上游耦合拖长；需先证明存在可追溯来源 |
| VAB/顶点池 | 顶点流构建输入 + 池段 | 句柄 + 池段代际 | 顶点装配 | **拒绝作首个试点**：池段共享与复用（C16）未先证明，单独迁移无法对账 |
| 独立 `DeviceBuffer`（UBO/SSBO，单次分配） | 调用方结构体，通常每帧重写 | 句柄 + 设备代际 | UBO/SSBO 绑定 | **首选待验证**：分配独立、可单独释放；但“每帧重写”让卸载-恢复不可观测，须挑一个内容稳定且有明确写入者的路径 |
| GlobalSSBO 行（模板/材质/部件行） | 资产侧 CPU 规格 | 行号 + 注册表实例代 + 句柄 | 模板装配、材质解析、渲染 | **拒绝（修订）**：行池只有一个底层 `DeviceBuffer`，行不是独立分配；内容版本为池级，无法定位本行变更 |
| `StagedBuffer`/`ReBarBuffer`/BufferView 区间 | 由上层持有 | 视图 + 底层分配 | 大量绑定路径 | **拒绝**：区间/复用对账属 C16，风险与试点目标不匹配 |

## 3. 试点必须满足的条件（尚未选出）

正式选择需同时满足：

1. **可独立释放**的 GPU 分配（不是共享池内偏移），使“卸载→恢复”可观测且可对账；
2. **可追溯的最新内容来源**：CPU 镜像，或可验证的重建输入，并带能区分本内容的版本。
   捕获入口（`BufferOwner::CaptureContent`）现为 fail-closed 的唯一权威，必须同时满足：
   ① 载荷能证明内容是**整条独占分配**的逻辑全量（`BufferContentRange`，含偏移 0 与精确字节数，
   分配器 padding 不计入内容）；② 载荷声明**写入全部受管**（`BufferContentWriteAuthority::CpuManaged`）。
   可能被着色器/原始指针写的缓冲（带 `STORAGE_BUFFER` 能力位的通用 `DeviceBuffer`）一律拒绝，
   不靠调用方记得手工 `InvalidateContent()`；`ReBarBuffer::MarkDirty/MarkDirtyRanges` 也会通知
   所有者失效，持久映射写入不再被忽略；
3. **明确的物理 owner 与写权限**：只有一处可以物理释放；消费方以借用/用途集合/缓存份额记录，
   而不是各自持可销毁指针。若存在 GPU 侧写入，卸载必须 `allow_lossy` 或拒绝；
4. **窄而真实的消费方**，可验证重绑定，不牵动 C23 描述符或 C40 几何来源；
5. 关闭路径有可复用的完成证据。

反例（不可作为试点）：GlobalSSBO 行池——违反第 1、2 条；池内 UBO/SSBO 区间——违反第 1 条。

## 4. 试点验收的纵向链（C12 目标）

创建 → 持有份额 → 真实消费 → 无依赖后受理退休 → GPU 载荷无损卸载（保留 CPU 镜像与版本）→ 同身份恢复并重新上传 → 业务继续使用 → 关闭收敛。

每步都要：身份代际校验、失败保权（不丢责任）、Unsupported/Unknown 明确报告、设备不可用时记为 SKIP 而非通过。

## 5. 明确不做的事

- 不在本试点引入通用 copy/sync/readback 能力（阶段 D）。
- 不改 profile/stat 协议或 UI（阶段 E）。
- 不为了试点通过而放宽 `ResourceResidency` 判定，也不把模拟完成当 GPU 证据。
- 不把池级内容版本当作逐行版本，也不把“行号未变”当作“内容未变”。

## 6. 若真机确认无合格路径

如果独立 `DeviceBuffer` 与 IBO 都无法满足第 3 节条件，则按计划要求**先设计必要来源**：

- 为候选引入显式内容版本与“最近一次写入者/写入凭据”；
- 或退回“单独分配的 DeviceBuffer + 调用方显式 CPU 镜像与版本”，并把“每帧重写”的路径排除在无损卸载范围外（只能 `allow_lossy`）。

## 7. 候选复核（C06 前，正式选择仍待 C10）

本节替换早先「正式选择几何 IBO」的结论。复核按**真实调用链**重新核对，结论是：
**C06 前需要的「最小真实生产接线」不必由同一个资源类别同时提供**，因此不先宣布试点，
只确定每条接线的落点；正式 Buffer 试点在 C06 之后由 C10 决定。

### 7.1 已核实的生产事实

| 路径 | 创建入口（生产） | 创建时内容 | 后续写入者 | 所有权 |
|---|---|---|---|---|
| 几何 IBO（BufferManager 变体） | `GeometryDataPrivateBufferBM::CreateIBO`（`src/SceneGraph/geo/VKGeometryData.cpp:281`）→ `BufferManager::CreateIBO(..., nullptr, ...)` | **无**（传 `nullptr`） | `GeometryLoader::ReadIndicesData` 的 `ibo->Write(...)`（`src/SceneGraph/geo/GeometryLoader.cpp:455`），写入成功后按 `NextVersion()` 捕获镜像；`GeometryCreater::WriteIBO` 仅在「整条缓冲一次写完」时捕获 | 句柄表（`ibo_handle`）+ 观察借用 |
| 几何 IBO（device 直连变体） | `GeometryDataPrivateBuffer::CreateIBO`（`VKGeometryData.cpp:216`）→ `device->CreateIBO(..., nullptr, ...)` | **无** | 同上 | 原始指针，`DestroyIBO` 自行销毁 |
| 顶点管理器 IBO | `VertexDataManager.cpp:159` → `device->CreateIBO(index_type, ibo_size)`（allocator 变体走 `CreateAllocatorIBO`） | **无** | 由使用方的写入路径决定 | 分配器句柄或原始指针 |
| DeviceBuffer（句柄登记） | `BufferManager::RegisterDeviceBuffer`（`src/SceneGraph/module/BufferManager.cpp:486`） | 由调用方创建时决定 | 调用方写入（多为 GPU 计算写入） | 调用方持有 `DeviceBuffer*` + 句柄 |
| 字体数据源 | `AcquireFontSourceHandle` → `FontSourceCache` | 字体对象 | 数据源自身 | 缓存长期保留身份；`FontSource` 聚合体借用，可多方共享 |

### 7.2 被撤回的结论

- **「DeviceBuffer 句柄路径没有生产调用方」不成立**：`RegisterDeviceBuffer` 在
  `src/ecs/support/cull/` 有 33 处生产调用（`GPUCullSystem.cpp` 17、`ClusterCutProbe.cpp` 9、
  `ClusterWorkItemGen.cpp` 6、`PartHistoryVisibilityBuffer.cpp` 1）。没有生产调用方的是
  `BufferManager::CreateDeviceBuffer`（管理器侧创建），两者不是一回事。
- **「几何 IBO 是唯一有生产调用方的句柄路径」不成立**：见上表，IBO 之外还有 33 处
  `RegisterDeviceBuffer`；而且 IBO 自身有 3 条独立创建路径。
- **「唯一 owner」不成立（作为试点判据）**：生产上 IBO 与 DeviceBuffer 都由一个管理器持句柄，
  但消费方通过用途集合/借用读取；字体缓存则明确是「缓存保活 + 多方借用」。判定试点
  不能只看「创建者唯一」，必须看真实消费方的记录方式。

### 7.3 对 C06 的意义（拆成三条最小接线）

| 需要的证据 | 落点 | 依据 |
|---|---|---|
| 持有份额与最后归还事务 | 字体缓存 + `FontSource` 聚合体（缓存保活一份份额，聚合体各持一份借用/份额） | 真实多方共享，且已有借用/释放路径 |
| 逐资源用途与队列完成 | 一条既有 `FrameSubmission`/`ResourceUseSet` 命令路径（上传队列已在使用） | 生产链路已存在，只需把资源键接上 |
| 内容版本与可恢复来源 | IBO 创建后写入路径（`ReadIndicesData` → `Write`） | 内容权威在写入者，不在创建者 |

这些落点**不要求**先完成 C11/C12/C20 的整类迁移，也不要求同一路径同时覆盖三项。

### 7.4 内容版本已接入真实写入路径（c04-real-version）

- `IndexBuffer::Write`/`Map`/`Flush` 成功后立即作废镜像：CPU 写入让旧镜像不再代表
  缓冲区字节，不能拿它声称「可无损恢复」。作废保留版本水位，重捕获必须用更高版本。
- `BufferContentSource::NextVersion()` 给调用方取版本，避免自行维护计数与水位脱节。
- 真实捕获点在写入者处：`GeometryLoader::ReadIndicesData` 写完后捕获全量索引；
  `GeometryCreater::WriteIBO` 只在「起始偏移 0 且写满整条」时捕获，分段写入保持
  NoSource（局部捕获会让镜像看起来像全量）。
- 门禁：`TestBufferRetireGPU` 新增内容写入轮（真实设备），验证写入即作废、版本前移、
  旧版本不得重新入册、新版本可捕获且字节一致。

## 8. 正式选择（C10，C06 之后）

C10 在 C06 完成后按下节条件重新比较并记录正式结论。当前**没有**正式试点：
早先的「选择几何 IBO」只是在当时可见证据下的初步倾向，且「内容来源」一步已被证明
不能靠创建期捕获解决（生产路径创建时传 `nullptr`）。

