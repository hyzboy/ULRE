# C10：Buffer 试点选择与依赖分析

本文只做选择与依据记录，**不含实现**。结论用于 C11/C12 的落地顺序，不代表任何路径已经完成迁移。

## 1. 已核实的事实

| 事实 | 依据 |
|---|---|
| IBO/VAB/DeviceBuffer 共用同一张 `BufferSlotMap` 与同一个 `BufferRetireRing`，释放与带凭据退休都走句柄 | `inc/hgl/graph/module/BufferManager.h`（`ReleaseIBO/RetireIBO/PumpIBORetirement` 等） |
| `IndexBuffer` 只保留 `index_type/stride/count`，**不保留 CPU 索引内容** | `inc/hgl/vk/buffer/IndexBuffer.h` |
| IBO 的 usage 已含 `TRANSFER_SRC`，具备可交接的 copy 源能力 | `IndexBufferUsage()` 同上 |
| `CreateIBO(..., const void *data, ...)` 只表达“上传这份数据”，不证明 CPU 侧持久保存 | `BufferManager.h` 注释 + 上面两条 |
| 登记失败会回滚 GPU 缓冲，不留半登记（身份与计数不变） | `BufferManager.h` 的 `CreateIBO` 契约 |
| `GlobalSSBOBufferRegistry` 的 host-backed 支点只用于离屏测试，生产走真实 GPU 池 | `GlobalSSBOBufferRegistry::InitializeHostBackedForTest` 注释 |

由第 2、4 条可得：**任何以 IBO/VAB/DeviceBuffer 载荷自身为“可重建来源”的设计都是错的**。无损卸载必须由外部持有最新字节（CPU 镜像或可验证的重建输入），这与 `ResourceResidency` 的 `has_source/source_version/mirror_valid` 判定一致。

## 2. 候选比较

| 候选 | 最新内容在哪 | 身份与代际 | 消费方 | 判定 |
|---|---|---|---|---|
| 几何 IBO | 上游几何构建输入（可能由 Meshlet/Cluster 生成，不一定有文件源） | 句柄 + 几何池段 | 索引绘制、SSBO 顶点查表、BDA | **拒绝作试点**：内容来源归 C40 几何迁移，试点会被上游耦合拖长 |
| VAB/顶点池 | 顶点流构建输入 + 池段 | 句柄 + 池段代际 | 顶点装配 | **拒绝**：池段共享与复用（C16）未先证明，单独迁移无法对账 |
| 独立 `DeviceBuffer`（UBO/SSBO，单次分配） | 调用方结构体，通常每帧重写 | 句柄 + 设备代际 | UBO/SSBO 绑定 | **保留作回退**：结构简单，但“每帧重写”让卸载-恢复几乎不可观测，无法证明恢复了**最新**内容 |
| GlobalSSBO 行（模板/材质/部件行） | 资产侧 CPU 规格（`ModelTemplateMaterialTable`、`MaterialDataBlock*`） | 行号 + 注册表实例代 + 句柄 | 模板装配、材质解析、渲染 | **推荐试点候选**：内容由 CPU 规格权威持有、写入门控清晰、已有真实消费方 |
| `StagedBuffer`/`ReBarBuffer`/BufferView 区间 | 由上层持有 | 视图 + 底层分配 | 大量绑定路径 | **拒绝**：区间/复用对账属 C16，风险与试点目标不匹配 |

## 3. 推荐试点：单条 GlobalSSBO 模型模板行

理由：

1. **内容权威在 CPU 侧**：模板行内容来自构建期规格，卸载 GPU 载荷后仍可由规格重建，符合 `RebuildCapability::FromSource`。
2. **身份可追溯**：行号 + 注册表实例代已用于“旧代退休必须停止归还并报错”（`GetOwnerGeneration` 口径），天然满足“同一逻辑身份下安全卸载与恢复”。
3. **消费方明确且有既有门禁**：`TestTemplateBindingIdentity` 已覆盖模板→几何依赖边、`ModelTemplateMaterialTable::Clear` 等真实路径。
4. **依赖面窄**：单行试点不涉及池段复用（C16）、不涉及 bindless 描述符（C23）、不涉及几何来源（C40）。

### 进入实现前必须先在真机确认（否则不得声称试点成立）

- 该行是否有独立可释放的 GPU 分配，还是会落在共享池段里（若共享，必须先做 C16 的段复用对账）。
- 行内容是否有**写入版本**可用（不能拿“行号没变”当内容未变）。
- 谁是该行的唯一 owner、谁有写权限、是否存在 GPU 侧写入（若存在，卸载时必须 `allow_lossy` 或拒绝）。
- 关闭路径（注册表 Release / 上下文关闭）是否已有完成证据可复用。

## 4. 试点验收的纵向链（C12 目标）

创建 → 持有份额 → 真实消费（模板绑定 + 渲染使用）→ 无依赖后受理退休 → GPU 载荷无损卸载（保留 CPU 规格与版本）→ 同身份恢复并重新上传 → 业务继续使用 → 关闭收敛。

每步都要：身份代际校验、失败保权（不丢责任）、Unsupported/Unknown 明确报告、设备不可用时记为 SKIP 而非通过。

## 5. 明确不做的事

- 不在本试点引入通用 copy/sync/readback 能力（阶段 D）。
- 不改 profile/stat 协议或 UI（阶段 E）。
- 不为了试点通过而放宽 `ResourceResidency` 判定，也不把模拟完成当 GPU 证据。

## 6. 若真机确认不成立

如果第 3 节任何一条不满足（例如行无法独立释放、或内容无版本），则按计划要求**先设计必要来源**：

- 为行引入显式内容版本与“最近一次写入者/写入凭据”；
- 或退回到“单独分配的 DeviceBuffer + 调用方显式 CPU 镜像与版本”，并把“每帧重写”的情况排除在无损卸载范围外（只能 `allow_lossy`）。
