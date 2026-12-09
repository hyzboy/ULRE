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
2. **可追溯的最新内容来源**：CPU 镜像，或可验证的重建输入，并带能区分本内容的版本；
3. **明确的唯一 owner 与写权限**；若存在 GPU 侧写入，卸载必须 `allow_lossy` 或拒绝；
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

## 7. 正式选择（C10 结论）

按当前代码事实核实后，选择 **几何 IBO 作为纵向试点**，并把「补内容来源」列为试点第一步。

| 候选 | 是否符合第 3 节 | 结论 |
|---|---|---|
| IBO（`BufferManager::CreateIBO` → `BufferHandle`） | 分配独立 ✔；有真实生产调用方 ✔；唯一 owner = `buffer_slots` ✔；**内容来源 ✘**（`IndexBuffer` 只留 type/stride/count） | **选定**：先补 CPU 镜像与版本 |
| 独立 `DeviceBuffer`（`CreateDeviceBuffer` 句柄工厂） | 分配独立 ✔；但**当前没有任何生产调用方**（只有测试与工厂内部），且常见路径每帧重写 | 拒绝：为试点硬造消费方，等于先写一个新功能再验证机制 |
| GlobalSSBO 模板行 | 共享池内偏移，非独立分配；内容版本为池级 | 拒绝（见 §1、§2 修订） |
| VAB / StagedBuffer / ReBarBuffer | 池段复用未对账 | 拒绝：归 C16 |

### 试点必须先补的来源（C11/C12 的实施前提）

1. 在 IBO 的 owner 载荷（或紧邻的 `BufferContentSource`）保存**创建时提交的索引字节**与 `content_version`；`CreateIBO(..., const void *data, ...)` 提供数据时捕获，缺数据时明确标为 `NoSource`。
2. 任何后续写入/重传都必须推进版本；没有写入路径的 IBO 只读。
3. `ContentSource` 与 GPU 载荷分开记账：卸载只丢 GPU 分配，CPU 镜像与版本保留；恢复用同一版本重传。
4. 若上游几何能证明可确定性重建（C40），可把 `FromSource` 指向几何重建而不保留字节；这属于 C40 的证明，试点不预设。

### 明确不选的理由摘要

- 不选 `DeviceBuffer`：句柄工厂在生产中无人调用，选它会把「验证生命周期机制」变成「新增一条生产路径」。
- 不选模板行/池段：共享分配与池级版本无法支撑「同身份卸载→恢复最新内容」的判定。

### 试点仍缺的证据（不得宣称已完成）

- 真实 GPU 卸载/恢复与重绑定：C12。
- 索引内容上游来源与几何重建能力：C40。
- 多队列完成与无帧关闭：C11 + C03 的真实用途接线。

