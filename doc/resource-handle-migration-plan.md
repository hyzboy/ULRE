# 统一 ResourceHandle 基建迁移计划（P0 审计）

> **状态说明（R0-3 订正，2026-12-04）**
>
> 本文记录 P0–P5 第一轮实施的**历史过程与结果**，其中 §7.1 的「已交付」只表示
> 该步的**机制与单测**通过，**不表示**该资源类型已完成全链路迁移，也不表示生产
> 热卸载已打通。第一轮把 16 项任务全部标为完成，超出了实际覆盖范围，该结论作废。
>
> **第二次订正（2026-12-04，rh0-reconcile）**：紧随其后的 13 个提交同样没有一项
> 达到原验收，逐项结论与反例见 `doc/resource-handle-reaudit.md`。本文不再作为
> 任何「已完成」的证据来源。另须撤回一条错误的安全结论：**「域 Alive 检查可以
> 保证 owner 已销毁但内存仍可读时旧句柄必然安全」不成立**——通过悬空表/owner
> 指针调用成员函数本身已经是未定义行为，域检查发生在解引用之后，无法挽救。
>
> **第三次订正（2026-12-04，rh0-reconcile 复核）**：`doc/resource-handle-reaudit.md`
> 首轮总论与表项矛盾（总论称 13 项全未达标，表中 2 项为「满足」）已在同一文件
> 订正为「2 项满足、11 项部分/未满足」，并新增第二轮复核（其后 11 个提交）。
> 完成判定不再依赖本文任何「已完成」表述，而依赖：
> `doc/resource-handle-task-graph.json`（权威任务图）+
> `scripts/ci/check-resource-task-evidence.ps1`（前置/证据链门禁）+
> `doc/resource-handle-baseline.md` §7（当前 HEAD 重建基线）。
>
> 后续整改的**唯一范围真源**是：
> - `doc/resource-handle-inventory.md`（资源持有关系实测清单）
> - `doc/resource-handle-baseline.md`（双构建配置真实基线）
> - `doc/resource-handle-reaudit.md`（13 个提交的逐项复核）
> - `doc/resource-handle-evidence-gate.md`（完成证据门禁）
> - 会话计划 `plan.md`（13 阶段 / 115 步执行编排，含真实资源试点门禁）
>
> 本文中被替代的契约：**64-bit 布局**（原 §3.1）改为 128-bit 身份
> （`domain_id:64 | kind:8 | slot:24 | generation:32`，域记录独立保存完整
> `uint64` 设备代际）。原 `ToUint64/FromUint64` 与三参数 `Make` 将被删除，不再
> 作为对外契约。阅读本文时 §3.1 与 §5 的位宽描述仅作历史记录。
>
> **不保留兼容层**（用户 2026-12-04 确认）：本项目处于 0→1 开发阶段，全部调用者
> （引擎、示例、测试、诊断协议、工具）随新契约同步迁移；旧接口、别名、兼容重载、
> 适配 shim、双轨解析与旧版本 fallback 一律删除，不以「保留旧入口方便调用」作为
> 过渡方案。「未迁移类型继续禁止热卸载」是安全门禁，不是接口兼容。
>
> 第一轮遗留的具体缺口见 §7.4 与 §7.6；第二轮（13 个提交）的缺口见
> `doc/resource-handle-reaudit.md` §1–§2。

本文的结论全部来自当前分支 `feat/resource-handle-infrastructure` 的代码实测，
不引用历史报告。

---

## 1. 为什么必须做（三类现存缺陷）

### 1.1 裸指针：无失效感知

组件与批次直接持有资产指针，资产被销毁后指针仍可读，属于典型的悬空引用。
当前靠「运行期禁止单资产卸载（pin/quarantine）」规避，代价是**引擎实际上不
支持热卸载**，资源只能活到关闭静默点。

已在 S1/S4 证明：pin 是保守但**正确**的（不会 UAF），但它把「能不能卸载」
锁死成「永远不能」，并且一旦未来放开 unload，第一处遗漏的裸指针就会变成
UAF。因此句柄化是**放开热卸载的必要前置**，不是可选的整洁度改造。

### 1.2 裸 uint32 行号：ABA

行池（`GlobalSSBOBufferRegistry`）归还行号后会重新分配给新资源。持有旧行号的
组件/模板链并不知道行号已经换了主人，于是**静默画错对象**——不报错、不崩溃，
只是画面错了。这类缺陷比崩溃更难定位。

### 1.3 语义分散：同一概念多种表达

`Texture` 有三条身份路径（`texid:<n>` / `texfile:<path>` / `rtex:<target>:<attachment>`，
见 `RenderResource.h`），几何有 `Geometry*` + `GeometryAsset*` + `geometry_id` 三种，
模型有 `template_id`。每种都需要各自的失效判断，且判断标准不一致。

---

## 2. 待替换点清单（P0 审计结果）

### 2.1 A 类：裸指针持有非拥有资源（P2 逐类型替换）

| 位置 | 字段 | 现类型 | 所有者 | 风险 |
| :--- | :--- | :--- | :--- | :--- |
| `inc/hgl/ecs/components/GeometryData.h` | `primitiveAsset` | `const PrimitiveAsset*` | `PrimitiveAssetRegistry` | 资产销毁后仍被每帧收集读取 |
| `inc/hgl/scene/vulkan/assets/PrimitiveAsset.h` | `geometry_` | `Geometry*` | `GeometryAsset` / `GeometryManager` | 双重入口，无代际 |
| `inc/hgl/scene/vulkan/assets/PrimitiveAsset.h` | `geometry_asset_` | `const GeometryAsset*` | `GeometryAssetRegistry` | 句柄销毁后仍被判就绪 |
| `inc/hgl/ecs/components/Sprite2DComponent.h` | `texture` | `graph::Texture*` | `TextureManager` | 热替换/异步读盘竞态 |
| `inc/hgl/ecs/components/Sprite2DComponent.h` | `texture_asset` | `TextureAsset*` | `TextureAssetTable` | 句柄表清空后悬空 |
| `inc/hgl/ecs/components/ModelRefComponent.h` | `asset` | `graph::ModelAsset*` | `ModelAssetRegistry` | 异步装配跨帧持有 |
| `inc/hgl/ecs/components/TextComponent.h` | `font_source` | `graph::FontSource*` | 字体管理器 | 字体释放后仍绘制 |
| `inc/hgl/ecs/core/render/MaterialBatch.h` | `depth_prepass_pipeline` | `graph::Pipeline*` | 管线缓存 | 管线重建后失效 |
| `inc/hgl/ecs/core/render/ModelTemplateRenderItem.h` | `pipeline` / `cached_pass` | `Pipeline*` / `RenderPass*` | 管线缓存 / 渲染通道 | 每帧缓存跨帧失效 |
| `inc/hgl/ecs/core/render/ShaderProgramPipelineKey.h` | `shader_program` / `pipeline` / `depth_prepass_pipeline` | 裸指针 | 管线缓存 | 合批键内嵌裸指针，作废判断不一致 |

### 2.2 B 类：裸行号 / 裸 ID（P2 逐类型替换）

| 位置 | 字段 | 现类型 | 池 | ABA 后果 |
| :--- | :--- | :--- | :--- | :--- |
| `inc/hgl/ecs/components/GPUModelRefComponent.h` | `template_id` | `uint32_t` | `ModelTemplatePool` | 旧实体画到新模板（错模型） |
| `inc/hgl/ecs/components/GPUModelRefComponent.h` | `custom_data_index` | `uint32_t` | `InstanceCustomData` 池 | 颜色/材质微调错位 |
| `inc/hgl/ecs/core/render/RenderItem.h` | `draw_key.geometry_id` | `uint32_t` | `MeshDrawParams` | 绘制参数错位 |
| `inc/hgl/scene/ssbo/ModelPartRow.h` | `geometry_id` | `uint32_t` | `MeshDrawParams` | 部件指向旧几何 |
| `inc/hgl/scene/ssbo/ClusterWorkItem.h` | `geometry_id` / `cluster_first` | `uint32_t` | 多池 | LOD cut 索引错位 |

> 说明：本清单是 P0 的**审计结果**，不是 P2 的完成定义。P2 每一步只替换其中
> **一个资源类型**（见 §4），并在该步内把该类型的全部持有点改完。

### 2.3 C 类：已在正确的方向上，作为参照实现

- `PrimitiveRenderItem`：已用 `EntityID` + `TransformAccessor` + `MaterialRuntimeRowID`，
  证明「句柄/行号化」在本代码库是可行且已被接受的。
- `SyncResourceHandle`（`inc/hgl/vk/SyncResourceRegistry.h`）：已有
  `(index, generation, device_generation)` 三元组，**本计划的 `ResourceHandle`
  必须与它语义对齐**，不得造出第二套代际定义。
- `GpuSubmissionToken`：已有不可变提交凭据与 `SubmissionTracker` 判定。

---

## 3. 设计：`ResourceHandle<Tag>` 与 `GenerationalSlotMap<T>`

### 3.1 句柄布局（64-bit，与 `SyncResourceHandle` 语义对齐）

> **R0-3 订正：本小节布局已被 128-bit 方案替代，保留仅作历史记录。**
> 现行契约见计划 §3.1：`domain_id:64 | kind:8 | slot_index:24 | slot_generation:32`，
> 设备代际由域记录以完整 `uint64` 保存。原 16 位 `device_gen` 会截断设备代际。

```
 bit 63..40    39..24      23..8      7..0
 [ device_gen ][ generation ][ index ][ kind ]
      24            16          16       8
```

- `kind`：资源大类枚举，用于**运行时类型防护**（跨类型误用即无效）。
- `index`：槽位序号（16 位 ⇒ 每类型 65535 个活动槽；超出必须显式分片，不静默回绕）。
- `generation`：槽位代际，**每次分配与释放都 +1**；回绕阈值 65536，与
  `EntityID` 的 32 位不同——本类句柄受 64-bit 总宽限制，回绕判据必须在
  测试里显式钉住（见 §5 P1-3 的 G 系列断言）。
- `device_gen`：设备代际，`VulkanDevice` 重建/丢卡时整体失效。

> 布局是**契约**：`static_assert` 固定 `sizeof == 8`，并断言每个字段的位宽与
> 偏移。测试必须覆盖 `ToUint64()/FromUint64()` 的往返一致。

### 3.2 `GenerationalSlotMap<T>`

职责（只做这些，不掺业务）：

1. `SlotHandle Acquire(T *payload)`：取空闲槽（或增长），代际 +1 后写入 payload。
2. `T *Resolve(SlotHandle)`：**唯一**的安全解引用入口。条件全满足才返回指针：
   `kind` 匹配、`index` 在范围内、`generation` 与槽内一致、`device_gen` 与当前一致。
   任一不满足 ⇒ 返回 `nullptr` 并递增「代际失配拦截计数」。
3. `void Release(SlotHandle)`：代际 +1（立即让所有旧句柄失效），把 payload 交给
   延迟退役队列（P3），**不立即析构**。
4. `void InvalidateDeviceGeneration()`：设备代际 +1，全部旧句柄失效。
5. 只读统计：活动槽数、历史分配数、失配拦截数、代际回绕次数。

实现约束：

- 严禁 STL。使用 `<hgl/type/ValueArray.h>` 做槽数组、`<hgl/type/ValueArray.h>`
  或空闲栈做 free list、`<hgl/sync/Mutex.h>` 做线程保护（若需）、
  `<hgl/log/Log.h>` 做诊断。
- `Resolve` 必须是**无分配、无锁内分配、O(1)**。
- 不引入 `std::atomic`；需要原子性处使用 `<hgl/sync/Atomic.h>` 的 `hgl::atom<T>`。

### 3.3 与现有资产的桥接方式

不推翻现有注册表（`GeometryAssetRegistry` / `PrimitiveAssetRegistry` /
`TextureAssetTable` / `ModelTemplateManager`）。做法是**在注册表内部增加槽位表**，
对外暴露 `Resolve(handle)`：

```
Registry 内部:  GenerationalSlotMap<Payload>  ← 句柄真源
                 ├─ 按名字查（文件名/URI/target+attachment）→ handle   （保持现状）
                 └─ Resolve(handle) → Payload*                        （新增安全入口）
```

这样「按名字查」的既有调用点不必改动，只把**跨帧持有**的那部分改成持句柄。

---

## 4. 执行拆分（每步一个独立提交）

| 步骤 | 内容 | 交付物 | 验证方式 |
| :--- | :--- | :--- | :--- |
| P1-1 | `ResourceHandle` 模板 + 类型标签 + 哈希适配 | `inc/hgl/core/ResourceHandle.h` | 独立 TU 编译 + 断言 |
| P1-2 | `GenerationalSlotMap` | `inc/hgl/core/GenerationalSlotMap.h` | 独立 TU 编译 + 语义 |
| P1-3 | 核心单测 | `src/ecs/tests/TestResourceHandleCore.cpp` | 代际/ABA/跨设备/回绕/往返 |
| P2-1 | Texture 句柄化 | `Sprite2DComponent`、`Sprite2DSyncSystem`、`TextureAssetTable` | 结构契约 + 空表失效 |
| P2-2 | Geometry/Primitive 句柄化 | `GeometryData`、`PrimitiveAssetRegistry` | 内联语义不变 + 无注册表 fail-closed |
| P2-3 | ModelTemplate 句柄化 | `GPUModelRefComponent`、`GlobalSSBOBufferRegistry` | ABA：同槽换模板后旧句柄必失效 |
| P2-4 | Material/Recipe 句柄化 | `MaterialRecipeRegistry`、`PrimitiveVariant` | 变体等值含 handle + 失效即 nullptr |
| P2-5 | Pipeline 句柄化 | `RenderPass`、`MaterialRuntimePipelineTable` | 缓存值经句柄校验，无登记时语义不变 |
| P3-1 | 延迟退役队列 | `DeferredRetirementQueue` + `DeviceQueueCompletionOracle` | 三态纪律（只有 Complete 释放） |
| P3-2 | 延迟退役真机验收 | `TestDeferredRetirementGPU` | 多帧 + fence 环复用 + 伪造凭据 |
| P3-3 | 单资产热卸载闭环 | `ResourceRetirementRing` + `TestHotUnloadStressGPU` | 真机压力：失效即时、销毁延后且恰好一次 |
| P4-1 | `ResourceTelemetryLedger` | 全局账本 | 聚合语义 / 峰值 / 安全指标 |
| P4-2 | `DebugBridge` 协议 | `resource.get_metrics` / `audit_dangling` | 可测的协议序列化 |
| P4-3 | 协议字段契约测试 | `TestResourceTelemetryJson` | 字段齐全 + 类型 + healthy 一致 |
| P4-4 | 注册表接入账本 | 5 处注册点上报 | 协议返回真实数据 |
| P5-1 | 文档收尾 | 本文 §7 | — |

**硬性纪律**：每一步独立可编译、独立测试通过、独立提交；禁止把两个类型合并进
同一个提交。任何一步失败即停在该步，不向下推进。

---

## 5. P1-3 断言清单（代际语义必须被钉死）

- G1 `sizeof(ResourceHandle<Tag>) == 8`，且与 `SyncResourceHandle` 的三元组语义一致。
- G2 新句柄 `IsValid()` 为假；`Acquire` 后 `Resolve` 成功。
- G3 `Release` 后同一句柄 `Resolve` 必须返回 `nullptr`，且拦截计数 +1。
- G4 **ABA**：`Release` → `Acquire` 复用同槽后，旧句柄仍必须 `Resolve` 失败。
- G5 **回绕**：对同一槽复用 65536 次后，代际回绕必须被计数并显式可见；
  测试断言「回绕次数 > 0」，而不是假装不会发生。
- G6 **跨设备**：`InvalidateDeviceGeneration()` 后全部旧句柄失效。
- G7 **类型防护**：`ResourceHandle<TextureTag>` 的原始值塞进
  `ResourceHandle<GeometryTag>` 必须 `Resolve` 失败。
- G8 `ToUint64()` / `FromUint64()` 往返一致（含无效句柄）。
- G9 哈希（`hgl::hash::FNV1aHasher64`）对 index/generation/device_gen 全部敏感。

---

## 6. 基线（P0-1 实测记录）

> **R0-2/R0-3 订正：本节为第一轮基线。现行基线见
> `doc/resource-handle-baseline.md`（含双构建配置、失败原文与 git 归属确认）。**

- 分支：`feat/resource-handle-infrastructure`（自 `feat/meshlet-lod-device-lifecycle` 切出）。
- 构建目录：`E:\ULRE\build`，配置 `Debug`，CTest 共 290 项。
- 本次改动前运行的相关子集（`ctest -C Debug -R ...`）：

| 测试 | 结果 |
| :--- | :--- |
| `TestEntityHandleGeneration` | PASS |
| `TestComponentRows` | PASS |
| `TestGPUModelComponents` | PASS |
| `TestMaterialRuntimeTable` | PASS |
| `TestPrimitiveAssetFile` | PASS |
| `TestGeometryRetirement` | **FAIL（既有）** |
| `TestTextureArraySpec` | **FAIL（既有）** |

`TestTextureArraySpec` 的失败原因是它引用的示例源码 `example/Material/PBRSpheres.cpp`
**早已被删除**（删除提交 `27daf948d`，是本分支基线的祖先），测试未同步更新，属于
先于本计划存在的失败；与本轮句柄化无关，本轮不修改（同样的理由：不把无关修复混进
句柄化提交）。

`TestGeometryRetirement` 的 3 项失败全部是**源码文本契约**断言（`SegmentContains`
对 `GeometryAssetRegistry.cpp` 的既有段落做字面匹配），生产源码在本轮之前已经
重排（`record.ready_epoch` 赋值与 `SetBit(RB_POOL_RELEASED_ALL)` 的先后位置
改变），导致断言失配。行为断言（350 项）全部通过。

**处置**：这是**先于本计划存在的**失败，不属于本次重构引入，本计划不修改它
（避免把无关修复混进句柄化提交）。本计划引入的每个新测试都必须是绿的。
若后续要对它做修复，必须单独成步、单独提交。

---

## 7. 交付结果（P1–P5 实测）

### 7.1 已交付的机制与单测（**不代表**资源类型迁移完成）

| 步骤 | 提交 | 新增/关键测试 | 结果 |
| :--- | :--- | :--- | :--- |
| P1-1 | `a76eadfc0` | 独立 TU（sizeof/往返/类型防护/哈希） | 通过 |
| P1-2 | `5db9a4f08` | 独立 TU（Acquire/Resolve/Release/复用/失配计数） | 通过 |
| P1-3 | `d34957d0e` | `TestResourceHandleCore`（64 项） | Passed |
| P2-1 | `80cfdceca` | `TestTextureHandleLifecycle`（3 编译期契约 + 行为） | Passed |
| P2-2 | `5ce976553` | `TestPrimitiveHandleLifecycle` | Passed |
| P2-3 | `fb36999b9` | `TestModelTemplateHandleLifecycle`（含 ABA 判据） | Passed |
| P2-4 | `c81025a71` | `TestMaterialRecipeHandleLifecycle` | Passed |
| P2-5 | `2af65a9ad` | `TestPipelineHandleLifecycle` | Passed |
| P3-1 | `80880940f` | `TestDeferredRetirementQueue`（43 项） | Passed |
| P3-2 | `b19439fd6` | `TestDeferredRetirementGPU`（51 项，真机） | Passed |
| P3-3 | `892044cd3` | `TestHotUnloadStressGPU`（21 项，真机压力） | Passed |
| P4-1 | `f178c40fd` | `TestResourceTelemetryLedger`（22 项） | Passed |
| P4-2 | `b6ac565d0` | 协议序列化抽出（可测） | 编译通过 |
| P4-3 | `d13c00330` | `TestResourceTelemetryJson`（43 项） | Passed |
| P4-4 | `81bfbbf11` | 5 处注册点上报 | 15 项回归通过 |

### 7.2 真机证据（AMD Radeon RX 6700 XT，Vulkan 1.4）

- `TestDeferredRetirementGPU`：提交 `fence_count + 4` 次触发槽位复用后，
  每条退役记录各释放**恰好一次**；释放时刻均在该条自己的提交被证明完成之后；
  队列身份不符的 token 一直保留（Unknown）直到关闭点 Drain。
- `TestHotUnloadStressGPU`：24 轮 × 3 笔热卸载压力，退役后句柄立即失效，
  载荷在完成前绝不析构，完成后恰好销毁一次；销毁数增量 == 退役数增量。

### 7.3 本轮的缺陷修复（由测试与真机发现，不是设计推断）

1. **`GPUCullSyncValidation.cmake` 复现性**（前一轮）：缺少 `VK_LOADER_DEBUG`
   会把「日志没打印」误报成「validation 未启用」。
2. **`DeviceQueueCompletionOracle` 永久泄漏**（P3-2 真机发现）：只读
   `GetProvenCompletedSerial()` 时，该水位在没有任何等待/查询发生的帧里恒为 0，
   导致记录永远 Pending、资源永不回收。修正为「已证明水位 ∪ 单次完成证明」取并集。

### 7.4 明确的未完成项（不得声称已完成）

> R0-3 订正：本表原有「为什么不做」列中，凡以「pin 已覆盖」「收益/风险不划算」
> 「当前无生产写入路径」为理由的项目，都是**执行范围收缩**，不是外部阻塞。第二轮的
> 完成定义见 `doc/resource-handle-inventory.md` 与计划 §7：旧入口必须删除，
> 不允许保留隐式回退。

| 项 | 现状 | 真实原因（R0-3 订正） |
| :--- | :--- | :--- |
| 几何资产运行期退休门禁 | **仍是 pin**（`BeginRetire` 拒绝单资产卸载） | 生产提交点尚未把真实 token 交给 `GeometryAssetRegistry`；`+3` 启发式不是完成证明。第一轮只交付了机制，**接线属于架构工作，不是独立小步** |
| `GeometryAssetRegistry` 接入 `DeferredRetirementQueue` | 未接 | 同上：需要提交侧 token 落地，且需要资源的完整使用集合，不能靠事后拼装单枚 token |
| `PrimitiveAsset` 的 `geometry_` / `geometry_asset_` | 仍是裸指针 | 第一轮以「pin 覆盖」替代了迁移；与本计划「彻底移除旧入口」冲突，必须迁移 |
| `custom_data_index` | 仍是裸行号 | 以「无生产写入路径」延期，但未从完成范围正式划出；必须删除危险的公开裸行入口 |
| 管线句柄的跨通道聚合 | 账本记最后一次发布 | 账本以 `kind` 为唯一键导致覆盖；需要「按 source 注册/注销 + 一致快照」，不是加发布点能解决 |
| `resource.audit_dangling` 的实体级扫描 | 只报账本计数 | 需要世界提供不可变引用快照；仅靠累加计数无法发现**从未被解析**的悬挂持有者 |

### 7.6 第一轮机制层的已知缺陷（R0-3 补充）

| 缺陷 | 位置 | 影响 |
| :--- | :--- | :--- |
| 句柄无注册表实例身份 | `GenerationalSlotMap` 默认 `device_generation = 0`，解析只校验类型/索引/槽代际/设备代际 | 同类型不同表的相同分配序列会产生**相同句柄**；注册表销毁重建也可复用身份。单表 ABA 测试不能证明跨表/跨上下文安全 |
| 设备代际被截断 | 原 64-bit 布局只剩 16 位设备代际 | 完整 `uint64` 设备代际不可表达 |
| 退役环先失效后入队 | `ResourceRetirementRing::Retire` 先 `slots->Release` 再 `Enqueue` | 入队被拒时句柄已失效且环内无恢复记录，调用方需另行持有裸指针 |
| 队列只有单枚 plain token | `DeferredRetirementQueue::Record` | 无法表达「资源的全部使用都完成」，某次提交完成 ≠ 该资源可释放 |
| 完成判定接受裸水位 | `DeviceQueueCompletionOracle` 的 `serial <= proven` 分支 | 身份相同但 fence/serial 组合伪造时可能被判 `Complete` |
| 保留裸回退 | `MaterialRuntimePipelineTable::ValidatePipeline`、`GPUModelRefComponent::GetTemplateID` | 句柄失效仍可能返回旧缓存/旧行号，与 fail-closed 目标相反 |
| 遥测按 kind 覆盖 | `ResourceTelemetryLedger::Publish` | 多 pass / 多上下文互相覆盖；峰值不是同时存活峰值 |
| 机制测试用假载荷 | `TestHotUnloadStressGPU` 提交空命令、载荷为 CPU 计数结构 | 只证明回调时机，不证明真实 GPU 资源热卸载 |
| **借用租约持有裸槽表**（第二轮） | `ResourceBorrow.h:37,103` | 表先销毁时归还访问悬空指针；域 Alive 检查无法挽救，因为解引用已发生 |
| **借用与退休所有权冲突**（第二轮） | `ResourceRetirementRing.h:123-136` + `GenerationalSlotMap.h:452` | 有借用时 `Release` 返回空，环已入队却报失败；队列可因 GPU 完成销毁仍被 CPU 借用的载荷，槽表还会再次交出同一指针 |
| **依赖图只校验域存活**（第二轮） | `ResourceDependencyGraph.h:329-331` | 域活即接受任意伪造/陈旧句柄；无跨设备策略，且未接入任何卸载准入 |
| **关闭无租约准入**（第二轮） | `GenerationalSlotMap.h:177-190` | `CloseDomain` 不检查借用、不返回 Blocked，与计划要求的关闭协议冲突 |

### 7.5 迁移指南（给后续调用点）

> R0-3 订正：以下第 1–3 条仍然有效；第 4–5 条的目标正确，但**触发条件**被第一轮
> 低估——没有完整使用集合与真实证据时不得调用 `Retire` 解除 pin。第二轮以计划
> §3 的借用/依赖/提交证据契约为准。

1. **跨帧持有**资源引用时，**不要**存裸指针或裸行号，存 `ResourceHandle<Tag>`。
2. 每次使用前经注册表 `Resolve(handle)`；返回 `nullptr` 就 skip，**不要回退到缓存指针**。
3. 内联/调用方自持的对象（示例里的成员 `PrimitiveAsset`、局部 `MaterialRecipe`）
   必须走**显式拥有注册工厂**，不再以「借用语义 + 注释」替代身份。
4. 运行期卸载走 `ResourceRetirementRing::Retire(handle, token)`：句柄立即失效，
   物理销毁交给 `Pump()` 与完成证明。**该接口必须先满足** §3.3 的事务前置条件
   （依赖为空、准备成功），否则应返回 `BlockedByDependents` 而不改状态。
5. 新资源类型需要：在 `ResourceKind` 登记 + 定义 `Tag` + `ResourceKindOf` 特化 +
   注册表加槽表并在创建/销毁点调用 `Acquire`/`Release`，最后按 **source** 上报账本
   （不是按 kind 覆盖）。

