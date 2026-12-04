# 统一 ResourceHandle 基建迁移计划（P0 审计）

本文是「统一代际句柄」重构的**审计基线**与**执行规范**。目标是把渲染链路中
历史上以**裸指针**或**裸 uint32 行号**表达的资源引用，统一收敛到 64-bit 强类型
代际句柄 `ResourceHandle<Tag>`，并把资源回收接到已有的 `GpuSubmissionToken`
完成证明上，同时把健康度暴露给 `DebugBridge` / `ulre-render`。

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
| `inc/hgl/graph/asset/PrimitiveAsset.h` | `geometry_` | `Geometry*` | `GeometryAsset` / `GeometryManager` | 双重入口，无代际 |
| `inc/hgl/graph/asset/PrimitiveAsset.h` | `geometry_asset_` | `const GeometryAsset*` | `GeometryAssetRegistry` | 句柄销毁后仍被判就绪 |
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
| `inc/hgl/graph/ssbo/ModelPartRow.h` | `geometry_id` | `uint32_t` | `MeshDrawParams` | 部件指向旧几何 |
| `inc/hgl/graph/ssbo/ClusterWorkItem.h` | `geometry_id` / `cluster_first` | `uint32_t` | 多池 | LOD cut 索引错位 |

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
| P1-1 | `ResourceHandle` 模板 + 类型标签 + FNV1a 适配 | `inc/hgl/core/ResourceHandle.h` | 编译期 `static_assert` + P1-3 |
| P1-2 | `GenerationalSlotMap` | `inc/hgl/core/GenerationalSlotMap.h` | P1-3 |
| P1-3 | 核心单测 | `src/ecs/tests/TestResourceHandleCore.cpp` | 代际/ABA/跨设备/回绕/往返 |
| P2-1 | Texture 句柄化 | `Sprite2DComponent`、`Sprite2DSyncSystem`、`TextureAssetTable` | 组件行 + 解析失效 |
| P2-2 | Geometry/Primitive 句柄化 | `GeometryData`、`PrimitiveAsset` | 收集期解析、卸载后失效 |
| P2-3 | ModelTemplate 句柄化 | `ModelRefComponent`、`GPUModelRefComponent` | ABA 用例：同槽换模板后旧句柄必失效 |
| P2-4 | Material/Recipe 句柄化 | 材质运行时行引用 | 行号失效拦截 |
| P2-5 | Pipeline 句柄化 | `MaterialBatch`、`ShaderProgramPipelineKey` | 管线重建后旧句柄失效 |
| P3-1 | 延迟退役队列（绑 `GpuSubmissionToken`） | `DeferredRetirementQueue` | P3-2 |
| P3-2 | 延迟退役单测 | 多帧/Fence 环复用/未完成不回收 | 行为测试 |
| P3-3 | 单资产热卸载 | 把 pin 升级为受凭据保障的释放 | 压力测试 + 真机 |
| P4-1 | `ResourceTelemetryLedger` | 活跃/峰值/拦截/内存 | 单测 |
| P4-2 | `DebugBridge` 协议 | `resource.get_metrics` / `resource.audit_dangling` | P4-3 |
| P4-3 | 协议测试 | JSON-RPC 契约 | 单测 |
| P5-1 | 文档收尾 | 本文更新 + 迁移指南 | — |

**硬性纪律**：每一步必须独立可编译、独立测试通过、独立提交；禁止把两个
类型合并进同一个提交。任何一步失败即停在该步，不向下推进。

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

`TestGeometryRetirement` 的 3 项失败全部是**源码文本契约**断言（`SegmentContains`
对 `GeometryAssetRegistry.cpp` 的既有段落做字面匹配），生产源码在本轮之前已经
重排（`record.ready_epoch` 赋值与 `SetBit(RB_POOL_RELEASED_ALL)` 的先后位置
改变），导致断言失配。行为断言（350 项）全部通过。

**处置**：这是**先于本计划存在的**失败，不属于本次重构引入，本计划不修改它
（避免把无关修复混进句柄化提交）。本计划引入的每个新测试都必须是绿的。
若后续要对它做修复，必须单独成步、单独提交。
