# ResourceHandle 整改全链路交接文档（rh11-final-handoff）

本文是 ResourceHandle 生命周期整改的**最终交接结论**。它回答三个问题：

1. 这套机制现在是什么样（权威契约与数据流，逐层可验证）；
2. 每一条结论的证据在哪（节点 → 证据文件 → 真机日志）；
3. 还剩什么没做、为什么不做，以及接手的人第一步该跑什么。

配套权威文件：

| 文件 | 角色 |
| --- | --- |
| `doc/resource-handle-task-graph.json` | 任务图唯一权威（142 节点 / 568 边 / 141 推送前置） |
| `doc/resource-handle-r4-correction.md` | 逐节点实现记录与排错现场（§1..§112，约 9100 行） |
| `scripts/ci/evidence/*.json` | 每节点结构证据（提交 / 前置 / 验收 / 测试 / 构建） |
| `scripts/ci/check-resource-task-evidence.ps1` | 单节点结构门禁 |
| `scripts/ci/test-resource-task-evidence.ps1` | 全量自检（图完整性 + 图↔证据一致性 + 93 项门禁自测） |

---

## 1. 结论摘要

| 指标 | 数值 |
| --- | --- |
| 任务图节点 / 边 / 推送前置 | 142 / 568 / 141 |
| 已验收节点（status=done） | 141（本文档收尾后；收尾前 140） |
| 结构证据文件 | 146 份（含 6 份子轮次证据：`rh5-cull-history-r1..r4`、`rh5-wire-contract-w1/w2`） |
| 证据内测试条目累计 | 2827 条 ctest 记录 |
| 证据内验收条目累计 | 958 条 |
| 门禁自测项 | 93 项全通过 |
| 未完成节点 | `rh11-push-remotes`（唯一；需用户明确授权推送） |

阶段分布（节点数 / 全部 done 情况）：

| 阶段 | 节点 | 状态 |
| --- | --- | --- |
| `rhp-*` 缓冲与门禁基座 | 5 | 5 done |
| `rh0-*` 基线与工具源码 | 6 | 6 done |
| `rh1-*` 句柄与域权威 | 9 | 9 done |
| `rh2-*` 借用、退休预留与事务 | 12 | 12 done |
| `rh3-*` 关闭协议与多队列 | 5 | 5 done |
| `rh4-*` 消费者身份迁移 | 40 | 40 done |
| `rh5-*` 槽位、行池与模板 | 8 | 8 done |
| `rh6-*` 真机用途与覆盖门禁 | 12 | 12 done |
| `rh7-*` 生产退休接线 | 21 | 21 done |
| `rh8-*` 审计、快照与画像 | 6 | 6 done |
| `rh9-*` 遥测协议与构建矩阵 | 5 | 5 done |
| `rh10-*` MCP 工具读侧 | 4 | 4 done |
| `rh11-*` 真机收口与交接 | 9 | 9 done（含本文档） |

---

## 2. 权威契约（按层）

### 2.1 句柄布局：128 位、域内定位、代际不回绕

`inc/hgl/core/ResourceHandle.h` 的线格式恰好两个 `uint64`，**不用编译器位域**
（避免位域次序的实现定义行为）：

```text
low  (word 0): bit 63..32 slot_generation | bit 31..8 slot_index | bit 7..0 kind
high (word 1): bit 63..0  domain_id
```

- `domain_id` 进程内唯一且**永不复用**；`slot_generation` 为 32 位，耗尽时**封存槽位**、
  不回绕重用。
- **设备代际不在句柄内**：由注册域记录以完整 `uint64` 保存（`hgl/core/ResourceDomain.h`）。
  旧 64 位布局只留 16 位设备代际会截断高位，该布局及其 `ToUint64/FromUint64` 已删除。
- 默认构造 = 无效句柄（`domain == 0`）；存活判定必须经 `GenerationalSlotMap::IsAlive()`，
  取数据必须经 `ResourceBorrow`（租约）或显式诊断入口（计入 `unleased_peek`）。
- `ResourceKind` 目前 17 个具体大类（Geometry/Texture/MaterialRecipe/ModelTemplate/Pipeline/
  Font/Primitive/ModelAsset/RenderPass/Buffer/Sampler/RenderTarget/ShaderProgram/
  MaterialData/Level/Environment/SyncResource）。

### 2.2 借用与退休：三态 + 唯一退休入口

`inc/hgl/core/ResourceDomain.h` 与 `rh2-*` 九个节点共同确立：

- 槽位状态机为 **Unpublished → Active → Retired**；只能从 Active 退休，
  Retired 幂等，不可回到 Active，不可从 Unpublished 直接跳到退休。
- 退休必须持有**预留**（reserve）与**事务**（transaction）：`rh2-retire-reserve` /
  `rh2-retire-transaction` 把「借用在飞」与「退休已受理」分开记账，互相阻塞。
- 借用期内的销毁整体被拒（fail-closed），拒绝**不影响**任何代际或计数。

### 2.3 完成凭据：凭据时钟而不是帧计数

- 退休阈值一律取 **成功提交计数**（`DeviceQueue::GetSubmitCount`），
  经 `WorldRenderEnvironment::GetGraphicsSubmitSerial()` 暴露；
  **禁用帧计数**（该口径由 `rh7-unpin-gate`、`TestRetirementCredentialClock` 等源码契约钉住）。
- 已证明完成水位取 `DeviceQueue::GetProvenCompletedSerial()`；有界退休的回收泵只认它。
- 无凭据（序号 0）时阈值退化为 `UINT64_MAX` ⇒ 永久 pin，由关闭期静默收敛。
  **这是设计口径，不是缺陷。**

### 2.4 在飞退役：accept 不等于销毁

`rh11-gpu-geometry` / `-texture` / `-pipeline` 三条真机链共同确认：

- **受理**只让句柄失效（`Resolve*` 返回 nullptr）并把记录排入延迟退休队列；
  物理 Vk* 对象仍由设备持有，设备跟踪对象数**不变**。
- **泵走**必须由完成证明驱动（`DeviceQueueCompletionOracle` / `MultiQueueCompletionOracle` /
  设备级 `TrackerCompletionOracle`）。`Pump*(nullptr)` 在有在飞记录时返回 0。
- **三级泵覆盖面**：资源自身泵 → 管理器泵 → 生产帧边界泵
  （`GraphicsContext::PumpAssetRetirement()`）。第三级是生产唯一常驻驱动点。

### 2.5 关闭协议：状态机 + 唯一静默点 + 贡献者逆序

`rh3-close-protocol` 与 `src/Vulkan/VKDeviceClose.cpp` 确立：

- 阶段固定为 `StopAdmissions → StopProducers → ResolveRecorded → DrainSubmitted →
  Quiesce → RetireResources → CloseDomains → DestroyDependents → DestroyDevice`。
- **全生命周期唯一静默点**在 `Quiesce` 阶段（`vkDeviceWaitIdle`）；
  ECS 层的裸 `WaitIdle` 已删除（缺陷 N1）。
- 贡献者按**逆注册序（LIFO）**退休与清域；失败时**不摘表**，允许重试。
- 未达终态一律 `leak_and_report`（保活 + 审计日志），绝不静默丢弃；
  `GraphicsContext` / `ECSContext` 析构遇到未终态会 `fatal + abort`（契约违约不隐藏）。

### 2.6 宿主销毁次序：依赖方向决定顺序

`rh11-multiworld-close` 修正并锁定：

- `AppFramework::Close` 的 `DestroyDependents` 必须 **先拆 ECSContext → 再放 RenderContext →
  最后删 GraphicsContext**。旧次序（GC → ECS）会让世界析构路径踩悬垂宿主指针。
- `ECSContext::Close` 的终态出口必须解除对宿主的四个借用（`render_target` /
  `render_context` / `graphics_context` / `gpu_device`），否则关闭期仍可能解引用已释放对象。

### 2.7 遥测：三协议 + 快照一致性 + 悬垂四层判据

`rh8-*` / `rh9-*` / `rh10-*` 合计 15 个节点确立：

- 资源遥测有三条协议入口与固定 schema/version/字段清单 hash；
  `rh9-schema` 要求「输出键与登记清单双向一致」。
- 数据必须来自**帧边界一致快照**（`ResourceReferenceBook::Publish` + `sequence`），
  跨调用只比结构签名，不比数值。
- 悬垂审计 schema `/3` 有 **8 项 suspect 字段**与**四层判据**（Live / DanglingSlot /
  AuthorityAbsent / KindMismatch），只有 Live 与 InvalidReference 不算悬垂。
- 工具侧（`tools/ulre-mcp-server`）六条读侧工具与引擎方法结构签名一致，
  实机端到端由 `rh10-tool-e2e` 的 `ulre.resource-e2e/1` 载体证明。

---

## 3. 全链路数据流（一条纹理的完整生命周期）

```mermaid
flowchart TD
    A["创建: TextureManager::CreateTexture2DAsync"] --> B["上传队列 GpuUploadQueue<br/>Completed 回调交付 Texture*"]
    B --> C["包装: WrapTextureAsset → TextureHandle<br/>(domain_id + slot + generation)"]
    C --> D["使用: ResourceBorrow 租约<br/>借用期禁止销毁"]
    D --> E["提交: DeviceQueue::SubmitDetailed<br/>→ GpuSubmissionToken"]
    E --> F["受理: RetireTextureAsset(handle, token)<br/>句柄立刻失效，记录入延迟队列"]
    F --> G["泵走: PumpTextureRetirement(oracle)<br/>仅凭已证明完成才归还壳体"]
    F --> H["物理: TextureManager::Destory(Texture*)<br/>自动 ParkTextureAsset 进凭据簿"]
    H --> I["派发: DispatchCredentialRetires(token)"]
    I --> J["帧泵: PumpAssetRetirement()<br/>生产帧边界的唯一常驻驱动"]
    J --> G
    G --> K["物理销毁: UpdateUploadQueue<br/>epoch 证后 delete VkImage"]
    K --> L["关闭期: Close 的资产收敛泵<br/>→ Release() 稳定快照兜底"]
```

关键分界（易错点，全部有证据）：

| 易错点 | 正确理解 | 证据节点 |
| --- | --- | --- |
| 资产退役 = 销毁 VkImage？ | **否**。`TextureAsset::OnUnloadPayload()` 只清指针 | `rh11-gpu-texture` §109.5 |
| 管理器析构会兜底销毁集合内资源？ | **否**。兜底在 `Release()`，不在 `~TextureManager()` | §109.5 / §110 |
| `GetTextureRetirementStats()` 是环的统计？ | **否**。是延迟队列的 12 字段 Stats；环 Stats 无公共出口 | §109.3 |
| 关闭期兜底在宿主还是设备？ | 两者都有，但**次序**决定成败：世界先解除借用 | §110.2 |
| 同名包装对象归谁销毁？ | 归登记它的 wrapper 注销，但物理销毁可能归别人（交换链图像） | §110.5 |

---

## 4. 证据导航（按阶段）

每份 `scripts/ci/evidence/<id>.json` 的结构固定：
`task / kind / status / commit / prerequisites[] / acceptance[] / tests[] / sources[] /
deliverables[] / build{...} / notes[]`。

- **验收语义记录**在 `doc/resource-handle-r4-correction.md` 的对应 §NN 小节；
  `rh11-*` 段集中在 §107..§112。
- **真机日志**在会话目录 `<session>/files/*-run*.txt` 与
  `build/evidence-logs/`、`build-bridge/evidence-logs/`。
- 每份证据的 `notes[]` 记录当轮踩到的坑（口径错、工具误用、环境差异），
  这些是排错时最省时间的信息。

真机用例清单（GPU 类，全部 `RUN_SERIAL TRUE`）：

| 用例 | 断言 | 覆盖 |
| --- | --- | --- |
| `TestGeometryRetireGPU` | 134 | 几何凭据退休 + 三处静默泄漏修复 |
| `TestPipelineRetireGPU` | 152 | 图形管线在飞退休（生产为零调用点，只验证据链） |
| `TestTextureRetireGPU` | 125 | 纹理资产凭据退休 + 两套 Stats 口径 |
| `TestMultiWorldCloseGPU` | 55 | 多世界关闭次序与借用解除 |
| `TestResourceRetirePerfGPU` | 16 | 退休链性能回归（自相对判据） |
| `TestOffscreenUsesGPU` | 157 | 离屏完成回报与用途收敛 |
| `TestMainDrawUsesGPU` / `TestComputeUsesGPU` / `TestShadowUsesGPU` | 见各自证据 | `rh6-*` 各用途链 |

---

## 5. 已修复的生产缺陷（跨节点汇总）

| 缺陷 | 症状 | 修复 | 节点 |
| --- | --- | --- | --- |
| 通用 `BufferManager::Release` 不按 kind park | 设备销毁残留 | 拒绝分支按 kind park | `rh11-gpu-geometry` |
| `GraphicsContext::Close` 只 `Clear` 不兑现派发簿 | 关闭期残留 | `drain_parked` 兑现 | `rh11-gpu-geometry` |
| 泵的 oracle 只登记两条上传队列 wrapper | 接受面大于证明面 | 新增设备级 `TrackerCompletionOracle` | `rh11-gpu-geometry` |
| 宿主销毁次序与依赖方向相反 | 关闭期 AV `0xC0000005` | 先世界后 GC | `rh11-multiworld-close` |
| 世界终态不解除宿主借用 | 析构路径解引用已释放 RT | 四个借用指针置空（fail-closed） | `rh11-multiworld-close` |
| `Texture` 注销不对称（`owns_image=false`） | 关闭清单恒报 3 个假阳性 VkImage | 注销与登记对齐 | `rh11-multiworld-close` |
| ECS 层裸 `WaitIdle`（缺陷 N1） | 无界静默、无报告 | 只在 `Quiesce` 阶段静默 | `rh3-close-protocol` |
| 退休阈值用帧计数 | 早退/误退 | 统一改成功提交计数 | `rh7-unpin-gate` |
| 材质数据块行永久 pin | 行池耗尽 | 阈值统一 fail-closed | `rh7-unpin-gate` |

---

## 6. 已知边界与「不声称」

以下边界是**有意保留**的，不是遗漏。接手者不应据此判缺陷：

1. **图形管线的生产退役入口仍是零调用点**（`RenderPass::RetirePipeline` /
   `ReleasePipeline`）。引擎走 `BeginRendering` 动态渲染，图形管线是通道生命周期缓存，
   随通道销毁而非按帧退役；同族的 `RetireShaderProgram` 亦然。证据只验在飞退役链本身。
2. **借用中拒绝退役的真机负例不可构造**：`TextureAssetTable` / `TextureManager` 没有公共
   Borrow 入口，`slot_map` 私有。该判据由离线台架覆盖。
3. **bindless 槽回收不在真机用例内**：bindless 是能力型子系统，真机用例不自建；
   槽位判据由 `rh5-bindless-slots` 的离线台架承担。
4. **不声称逐字节回读正确性**（除 `TestTextureUploadRetireGPU` 等专门的回读用例）。
5. **关闭后对象数不需要回到 init 后基线**：世界初始化会懒创建设备级共享设施，
   世界持有的缓冲按完成凭据延迟退休。权威判据是设备销毁清单为空。
6. **不含绝对时间预算**：性能节点用自相对退化判据（p95/p50 与前后半程比值），
   因为绝对值随机器与驱动漂移。
7. **不含跨设备矩阵**：全部真机证据来自 AMD Radeon RX 6700 XT 单机。
8. **`rh11-push-remotes` 未执行**：需用户明确授权；本次会话不做任何推送。

---

## 7. 接手第一步：验证手册

全部命令在仓库根 `E:\ULRE` 执行。

```powershell
# 1) 单节点结构门禁（改完任一节点后必跑）
powershell -NoProfile -File .\scripts\ci\check-resource-task-evidence.ps1 `
    -Evidence scripts/ci/evidence/<节点>.json

# 2) 全量自检（约 30 分钟；注意 PASS 行数 143 不是项数，只认末尾总结行）
powershell -NoProfile -File .\scripts\ci\test-resource-task-evidence.ps1
#   期望末尾三行：
#   OK  G1 任务图结构完整性   G1 142 节点 / 568 边 / 无环 / 推送依赖 141
#   OK  G2 图↔证据一致性      G2 N 个 status 节点与 N 份证据互不矛盾
#   === 门禁自测：93 项全部通过 ===

# 3) 双目录取证矩阵（新用例在 build-bridge 必须先真实构建一次触发 CMake 重配）
$env:MSBUILDDISABLENODEREUSE = "1"
cmake --build build-bridge --config Debug --target <目标> -- /m:1 /nologo /v:m
& .\scripts\ci\run-evidence-matrix.ps1 -Task <节点> `
    -Sources <源文件清单> -Tests <用例清单> `
    -Dirs build,build-bridge -Configs Debug -Parallel -SkipBuild `
    -Device "AMD Radeon RX 6700 XT" -Timeout 300

# 4) 真实计时构建（-SkipBuild 的矩阵没有 build 段，必须补）
cmake --build build --config Debug --target <目标> -- /m:1 /nologo /v:m
```

### 7.1 硬规则（违反会让自检伪红）

1. **先提交再自检**：漂移判据是 `git diff --quiet HEAD -- <source>`；
   未提交的共享 source 编辑会让所有声明它的历史节点 REJECT。
   `src/ecs/CMakeLists.txt` 被 40+ 个证据节点共享，尤其不能在改动未提交时跑自检。
2. **矩阵声明的每个目标都要在该目录构建过**，不只是新增的那个；
   否则旧可执行文件仍链接修复前的静态库，会给出假失败。
3. **不 amend / 不 rebase / 不 reset**；门禁 FAIL 一律用新的小修正提交。
4. 证据 JSON 内**不得出现** `...`、`<占位符>`、`TODO/FIXME/TBD/XXX`；
   ctest 汇总行的 `............` 也会触发占位符正则。
5. 提交主题必须**以任务 id 开头**，并附
   `Co-authored-by: Copilot App <223556219+Copilot@users.noreply.github.com>`。

### 7.2 环境事实

- 生成器 `Visual Studio 18 2026`；`build`（BRIDGE=OFF / DEBUG_VIEW=ON / PROFILING=OFF）、
  `build-bridge`（BRIDGE=ON / PROFILING=ON）。
- 真机测试的**工作目录必须是仓库根**（ctest 已设 `WORKING_DIRECTORY`）。
- LNK1235 规避：`$env:MSBUILDDISABLENODEREUSE = "1"` + 一次一个目标串行（`/m:1`）。
- 已存在且与本整改无关的构建失败（**不作放行依据**）：
  `WasmCScriptHost_codegen`、`CMAudio/src-evaluate`、`TestMonoBitmapFontSource.cpp` C2665、
  `LoadModel.cpp` C2882/C2530、vcpkg `z-applocal` exit 32、`TestCSMIncrementalPass`、
  `TestModelStreamingSystem` LNK1235、`TestTextureArraySpec`。

---

## 8. 剩余动作

**唯一剩余节点**：`rh11-push-remotes`（142 节点中其余 141 个全是它的前置）。

- 它要求「全部节点 done」后才成立，且**推送必须由用户明确授权**。
- 本会话到本文档为止**没有执行任何推送**；`git log` 停在
  `feat/resource-handle-infrastructure` 分支的本地提交上。

接手者若要推进该节点，需要：

1. 确认 141 个前置全部 `done` 且有证据（跑第 7 节第 2 条自检，期望 `G2 141 141`）；
2. 确认目标远端与期望提交（`expected_sha` 必须是完整 40/64 位十六进制）；
3. 获得用户明确授权后，按任务图要求逐个远端推送并写该节点的证据。

---

## 9. 一页速查

```text
句柄         128 位：(kind, slot_index, slot_generation, domain_id)；设备代际在域记录里
存活判据     GenerationalSlotMap::IsAlive()；取数据走 ResourceBorrow
退休三态     Unpublished → Active → Retired；只能从 Active 退，Retired 幂等
凭据时钟     DeviceQueue::GetSubmitCount；水位 GetProvenCompletedSerial；禁用帧计数
无凭据       阈值 UINT64_MAX ⇒ 永久 pin ⇒ 关闭期静默收敛（设计口径）
受理         只让句柄失效 + 入延迟队列；物理对象仍在 ⇒ 跟踪对象数不变
泵走         必须由完成证明驱动；三级泵：资源 → 管理器 → 生产帧边界
物理销毁     TextureManager::UpdateUploadQueue 的 epoch 门 / Release() 的快照兜底
关闭次序     StopAdmissions→StopProducers→ResolveRecorded→DrainSubmitted→Quiesce
             →RetireResources→CloseDomains→DestroyDependents→DestroyDevice
唯一静默点   仅 Quiesce 阶段
宿主次序     先 ECSContext → 再 RenderContext → 最后 GraphicsContext
世界终态     解除 render_target/render_context/graphics_context/gpu_device 借用
交接判据     设备销毁打印 No live objects at device destruction
```
