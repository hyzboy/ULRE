# 生产证据门禁验证（C06 production-evidence）

> 本文件是 `c06-production-evidence` 的验收记录：**哪些用例构成生产链的证据**、
> **它们各自证明什么**、以及**哪些路径尚未被覆盖**（诚实边界）。
>
> 结论先行：真实上传 / 回读 / 渲染 / 多世界关闭 / 字体·纹理·Buffer·管线协同
> 六条链的证据用例全部通过；**未发现绕行路径**。仍未覆盖的部分见 §4。

---

## 1. 证据分组与结论

| 链路 | 用例 | 结论 |
|---|---|---|
| 上传 → 落位 | `TestGeometryStagingUploadGPU`、`TestBufferUploadUsesGPU`、`TestTextureUploadRetireGPU` | 通过 |
| 回读 | `TestReadbackTrackedGPU` | 通过 |
| 渲染用途登记 | `TestMainDrawUsesGPU`、`TestModelIndirectUsesGPU`、`TestShadowUsesGPU`、`TestOffscreenUsesGPU`、`TestComputeUsesGPU`、`TestLineUseGateGPU` | 通过 |
| 扩容 / 关闭收敛 | `TestLineGrowthGPU`、`TestTextBufferCoverageGPU`、`TestPipelinePassTeardownGPU` | 通过 |
| 退休证据 | `TestBufferRetireGPU`、`TestGeometryRetireGPU`、`TestTextureRetireGPU`、`TestPipelineRetireGPU`、`TestVDMPoolLifecycleGPU`、`TestGeometryPoolCloseGPU`、`TestDeferredRetirementGPU` | 通过 |
| 多世界关闭 | `TestMultiWorldCloseGPU` | 通过 |
| 字体 | `TestFontSourceRetirement`、`TestFontSourceOwnership` | 通过 |
| 边界 / 压力 | `TestProductionBoundaryGuardGPU`、`TestHotUnloadStressGPU`、`TestSubmissionEvidenceGPU`、`TestBufferTransferCapGPU`、`TestGeometryHoldsGPU`、`TestRowRangeAllocationGPU`、`TestWireContractGPU`、`TestResourceRetirePerfGPU` | 通过 |
| 模型装配 | `TestGPUModelComponents`、`TestGPUModelTemplate`、`TestGPUModelExpansionParity`、`TestGPUModelExpansionAggregation`、`TestGPUModelStress` | 通过 |

执行方式与结果：

```
ctest -C Debug -R 'GPU|World|Font|MultiWorld' --output-on-failure
→ 100% tests passed out of 36
```

全量基线见 §3。

---

## 2. 跨资源一致性（为什么「都通过」不等于「没有绕行」）

单点用例只能证明各自路径正确；「某条路径绕过了证据门」必须靠**跨资源契约**兜住。
本阶段落地的三份契约，任何一处退化都会立刻红灯：

| 契约用例 | 钉住的事实 |
|---|---|
| `TestPipelineUseRegistrationContract` | 每处 `BindPipeline(` 之前必须有同块的 `RecordPipelineReadUse(`；门本身四条拒绝路径；句柄必须在建管线处取得 |
| `TestC03CrossCategoryIdentityContract` | Buffer / Texture / Pipeline 三类共用同一套闭环：身份单点派生、覆盖声明 + 在飞查询 + 释放后遗忘、裁决显式 |
| `TestCrossResourceFaultInjection` | 槽表分配/释放失败不改变所有权、闭入容量耗尽不得假冒已闭入、多消费者份额、类间隔离 |

其中 `TestC03CrossCategoryIdentityContract` 在落地时**当场抓出**一个真实缺口：
纹理销毁从未 `Forget` 用途索引键（索引容量 1024 且跨类别共享，最终会把全类别退休
压回 `Unindexed`）。该缺口已修复（`TextureManager::ReleaseTextureIdentity`）。

---

## 3. 全量基线

```
Build  (cmake --build build --config Debug, 串行 /m:1)
       → 仅剩 1 处与本阶段无关的既有失败：WasmCScriptHost 缺 wasm_export.h
         （CMScript 不在本阶段范围）
ctest -C Debug  → 393/393 通过
```

无 `Not Run`、无 `Skip` 误判（环境缺失走 `SKIP_RETURN_CODE 77`，不计通过）。

> 构建提示：并行 `/m` 下曾出现大批 `LNK1235: corrupt or invalid COFF symbol table`，
> 是**多个链接器同时读同一 .lib** 的产物（此前残留的并发构建所致），串行 `/m:1`
> 重建后消失，不是代码问题。

---

## 4. 诚实边界（未被本记录覆盖）

1. **采样用途未逐次登记** ⇒ 纹理仍不声明「覆盖完整」，只做
   `Pending`/`Unknown` 拒绝与释放后遗忘（`Unindexed` 过渡放行）。补齐归 `c24-texture`。
2. **`shutdown_deferred_` 的两条置位路径**（无设备 / `WaitIdle` 未证明完成）在真机
   正常路径不会发生，`TestLineGrowthGPU` 断言的是「不得进入推迟态」，推迟分支本身
   由源码契约钉住，未做行为注入。
3. **`TestLineGrowthGPU` 用离屏 `RenderTo` 而非主窗口 `Render`**：这是**实现选择**而不是
   缺口——主帧路径的关闭收敛已由 `TestBareRenderCloseGPU` 覆盖（§5），
   该用例仍保留离屏驱动以便逐帧证明扩容时序。
4. 渲染目标 / 描述符 / Material / ModelAsset / Level / Environment 的迁移尚未完成
   （`c33`、`c23`、`c41`–`c45`、`c51`、`c52`），它们的证据门不在本记录范围内。

---

## 5. 主帧（交换链）驱动后关闭未收敛（`c06-bare-render-path`）—— 已收口

### 5.0 结论（2026-12-12，已修复并回归）

**根因**：交换链主帧的命令单元（`Swapchain_RenderCmdBuffer_0/1/2`）只在**帧边界**
收敛——`NextFrame()` 等 fence 后 `TxRetireSubmittedSlots` 退休事务引用，image
复用时 `ConfirmReset` 收回用途槽。不走进取图/提交/等待节奏的驱动方式
（裸 `world->Render`）永远到不了那里，于是关闭时用途集仍是
`Submitted + live=1 + accepting_submits`，退休侧只能报「缓冲没收敛」——归因完全错位。

**修复**：`SwapchainRenderTarget::ConvergeCommandUsesForClose(why)` 由**所有者**
收敛（复用 `TxRetireAll` + `TxConvergeUseSet` + `ConfirmUseReset`，无平行实现），
`GraphicsContext::Close` 在缓冲生命周期门**之前**、设备级静默已证明时驱动它。

**关键补充事实**：此前「关闭前收敛交换链命令用途仍报 pending」的尝试之所以无效，
是因为它**只证明了在飞提交，没有收回用途槽**。可重提交集合即使全部提交已证明完成，
用途仍由所有者持有（`accepting_submits`）⇒ 判定依旧 `Pending`。因此 5.2 中「主帧
命令单元持有这些身份」一栏的**排除结论是错误的**，持有者恰恰就是主帧命令单元。

**回归门**：`TestBareRenderCloseGPU`（BR-1..BR-3）。实测 `AppFramework::Close` 报
`status=Closed stage=DestroyDevice rt_refs=0 rt_discards=0`。

### 5.1 现象（修复前，可稳定复现）

以 `world->Render`（交换链主帧）在 `AppFramework` 世界里连续出帧（≥5 帧）后关闭：

```
GraphicsContext::Close：Buffer 生命周期未收敛，未销毁任何模块（可重试）：
  buffer lifecycle not converged: pending=27 shares=0 retire_pending=0 retire_waiting=0
  [ ... verdict=Pending covered closed=1 ... ]
[AppFramework] 关闭未达终态，保留依赖树与设备（leak_and_report，可重试）
→ 之后 GraphicsContext 析构判定「关闭未成功」并 abort
```

离屏 `RenderTo` 路径**不复现**（`TestOffscreenUsesGPU`、`TestLineGrowthGPU` 全绿）——
因为 `RenderTo` 每帧自带 `WaitFence`，用途集在下一帧 image/slot 复用时必然收敛。

### 5.2 归因与实测证据（2026-12-12）

`ResourceUseIndex::DescribeHolders` 逐集合打印后，27 个 Pending Buffer 的持有者
**全部**是：

```
[label="Swapchain_RenderCmdBuffer_0" state=Submitted present=1 live=1 rec=0 resub=1 acc=1 ...]
[label="Swapchain_RenderCmdBuffer_1" ...]
[label="Swapchain_RenderCmdBuffer_2" ...]
```

| 假设 | 验证方式 | 结果 |
|---|---|---|
| 世界自身关不掉 | 看 `ECSContext::Close` 报告 | **排除**：`status=Closed stage=DestroyDependents` |
| 持有者不是主帧命令单元 | 实现收敛入口后仍 pending | **结论作废**：当时只证明提交未收回用途槽（见 §5.0），持有者就是主帧命令单元 |
| 剔除 compute / 阴影离屏 / 上传队列持有 | 归因打印 | **排除**：三者在本次复现中均未出现在持有者列表 |


| 假设 | 验证方式 | 结果 |
|---|---|---|
| 世界自身关不掉 | 看 `ECSContext::Close` 报告 | **排除**：`status=Closed stage=DestroyDependents`，世界侧成功 |
| 主帧命令单元的用途集持有这些身份 | 实现 `IRenderTarget::ConvergeUseSetsForClose()`，在 `ECSContext::Close` 的 `RetireResources` 起点（设备已静默）对交换链**排空全槽 + 逐 image `TxConvergeUseSet` + 退休槽事务**，然后重跑复现 | **排除**：收敛入口返回成功、无任何未收敛日志，`GraphicsContext::Close` 仍报 `pending=27` ⇒ 持有者不是主帧命令单元 |

该尝试已回退（不留半成品接线）；复现用例随之删除，结论保留在此。

### 5.3 仍需注意的其它所有者（本次未出现，但同属「只在帧边界收敛」）

主帧已由所有者关闭入口覆盖。下面三类同样「持有用途、只在下次 `Begin()`/帧边界
收敛」，目前各自的关闭路径**已有**收敛点，若未来新增驱动方式仍需核对：

1. **剔除 compute 命令单元**（`GPUCullSystem`：主剔除 + HZB 归约）；
2. **阴影离屏目标**的命令单元（`MainLightShadowSystem` 的 pass）；
3. **上传队列**的 transfer/graphics 命令单元（`GpuUploadQueue`）。

新增帧驱动方式时的检查清单：该路径是否走到「证明在飞提交 → 所有者收回用途槽」
这两步。只做前者不够（见 §5.0）。

### 5.4 后续约定

1. 新增用例若要驱动主帧，用 `TestBareRenderCloseGPU` 的方式即可（已被回归门覆盖）。
2. 关闭期阻塞诊断必须能说出持有者：`DescribePendingLifecycleBlockers` +
   `ResourceUseIndex::DescribeHolders` 已是标准输出，新增资源类别接入索引后自动生效。
3. 命令单元用途集的可读标签由创建点经 `VulkanCmdBuffer::SetUseLabel` 注入；
   新增命令单元创建点时一并注入，否则归因只会显示 `label="cmd"`。

---

## 6. RenderTarget 生命周期验收（`c33-render-target`，2026-12-12）

结论：**不需要新增实现**。目标侧的托管语义已由既有任务全部落地，本节点只做核对，
避免为「已经正确的形状」再加一层平行机制。

| 不变量 | 落点 | 覆盖用例 |
|---|---|---|
| 创建即发代际身份；`Destroy` 后旧句柄解析失败 | `RenderTargetSlotMap` + `HandleOf`/`IsHandleAlive` | `TestRenderPassOwnership` RP-9 |
| 借用中拒绝销毁（身份与设备资源都不动） | `RenderTargetManager::Destroy` 的 `BorrowCountOf` 门 | RP-9 |
| 借用中拒绝重建（否则借用方的附件立刻失效） | `Resize` 的同款门 | RP-9 |
| 关闭：关闭身份域 → 取走无借用载荷 → 归还数据槽带 → 解绑并销毁附件 → 上报残余 | `Release()` | RP-9 |
| 推迟回收（销毁与借用竞态） | `DrainDeferredTargets()` | RP-9 |
| 重建前按**本 RT 的帧槽 fence** 精确等待，再释放旧附件 | `RebuildOffscreenRT` 第 2 步 | `TestOffscreenUsesGPU`、`TestShadowUsesGPU` |
| 退休时钟随渲染目标变化重绑（交换链重建后同域） | `WorldRenderRunner::BindRetirementClockQueue`（每帧读当前目标） | `TestRetirementCredentialClock`、`TestGeometryRetirement` |

两处**刻意不改**的地方，记录理由以免后来者"顺手优化"：

1. `Destroy()` 用设备级静默（`RunRawQueueOp` + `WaitIdleResult`）而不是逐槽 fence：
   目标销毁是低频操作，且必须让「未提交命令」也获得丢弃证据；逐槽 fence 只证明
   已提交部分。`RebuildOffscreenRT` 才用逐槽等待（那里是高频 resize 路径）。
2. `RenderTargetManager` **不**接 `SyncObjectLedger`：它名下的 fence 属于
   `DeviceQueue` 的 tracker 环（由 tracker 统一登记/回收），不是管理器自建自销的对象。
   自建自销的 fence/semaphore 已在 `c17-native-sync-objects` 收口。

## 7. MaterialData 生命周期核对与身份层收口（`c42-material-data`，2026-12-12）

结论：**注册表层原本已合规，缺口在「身份」一层；该缺口已在本节点补齐**。§7.1 记录
核对到的不变式（不要重写），§7.2 记录这次补了什么、刻意没做什么。

### 7.1 已合规的部分（不要重写）

`mtl::MaterialDataBlockRegistry` 与 `GlobalSSBORowRangeLease` 已把
`c42` 的清单 #2、#3 落地：

| 不变量 | 落点 | 覆盖用例 |
|---|---|---|
| 准入闸门（关闭后不再受理新建/Clear） | `MaterialDataBlockRegistry : AssetAdmissionGate`，`GraphicsContext` 关闭序列 `CloseAdmissions(false)` → `SetGPURetireOpen(true)` → `Clear()` | `TestUnpinGateContract` |
| 退休凭据时钟只进不退，由帧边界派发喂入 | `NoteSubmitSerial`（`GraphicsContext` 凭据派发点） | `TestUnpinGateContract` |
| 有界退休（阈值 = 成功提交序号 + 余量，0 凭据 ⇒ 永久 pin） | `MaterialDataRowRetireEpoch` + `GlobalSSBORowRangeLease::RetireBounded` | `TestMaterialDataBlockAsset`、`TestMaterialDataRowBinding` |
| 行区间回收与闸门 pin **同 owner 域** | `ReleaseRun(…, epoch)` 以 `retire_gate` 为 owner；`CollectRetiredRowPools` 用 `&retire_gate` 收割 | `TestUnpinGateContract` |
| 关闭时先按凭据退休行、再摘句柄；收不掉的按 O1=leak_and_report 计入残留 | `Clear()` | `TestUnpinGateContract` |
| 顺序不变式「先交出 GPU 层行区间，身份才不会指向已回收行」 | `Clear()` 内 `RetireRows()` 早于 `DetachByValue` + `delete` | `TestUnpinGateContract`（`OrderedAfter`） |

### 7.2 已收口：`MaterialDataTag` 不再是零生产用途（2026-12-12）

核对时的真实缺口是身份层（`ManagedArray` + 裸观察指针 ⇒ 无 ABA 防护、无份额、
无身份级准入）。该缺口已按 FontSource 那一列补齐，机制全部复用现成件：

| 层 | 落点 | 覆盖用例 |
|---|---|---|
| 身份 | `GenerationalSlotMap<MaterialDataTag, MaterialDataBlockAsset> slot_map` + `ResourceRegistryTransaction` 两阶段登记（失败回滚所有权） | `TestMaterialDataBlockLifecycle`（MDL-1/6/…、MDL-C13/C14） |
| 准入 | `ResourceRetireBook<MaterialDataTag> retire_book_`（`Bind` 恒空边图；绑定失败 ⇒ `RequestRelease` 一律 `RejectedUnavailable`） | MDL-3/4/7 |
| 份额 | `ResourceHolderRegistry<MaterialDataTag> *holders_`（`GraphicsContext::material_data_holders_`）+ 最后归还钩子 | MDL-2、MDL-C10 |
| 句柄出入口 | `Borrow` / `Resolve` / `HandleOf` / `IsHandleAlive` / `GetOrLoadURIHandle` / `FindHandleByName` / `FindHandleByPath` / `HandleAt` / `SnapshotHandles` | MDL-1 |
| 借用期载荷推迟 | `OnExecuteRetirement` 走 `ReleaseSlot` 三态，`DeferredUses` 由槽表扣留到归还 | MDL-5 |

**刻意没做**：数据块与纹理 / 配方之间**不加份额**。数据块只拥有自己那段 SSBO
行区间，不引用任何别的资产身份；加反向份额会把「行区间何时可回收」绑到无关资源
的寿命上，破坏 `MaterialDataRowRetireEpoch` 的有界退休。MDL-C15 用反向断言钉住。

**保留裸指针入口的理由**：`GetOrLoadURI` / `FindByName` / `FindAssetByPath` /
`GetAssetAt` 仍在，只给**同帧诊断与用例**用（`WorkObject::GetRowBinding` 只取
bool，无需迁移）。生产侧跨帧持有必须改持 `MaterialDataHandle`，整表遍历只许走
`SnapshotHandles`（MDL-C17）。

> 迁移中发现的一个连带修正：`Clear()` 原来用 `blocks.DeleteAt(i)`（让析构走
> `Release()`，即永久 pin 行）。现在改为 `RetireRows()` 成功 ⇒ `DetachByValue` +
> `delete`，失败 ⇒ `DetachAt` + 计入残留；`TestUnpinGateContract` 的对应断言已
> 按新形态更新（销毁仍是硬要求，只是不再借道 `DeleteAt`）。

### 7.3 迁移面（已落地，留作后续同类迁移的参照）

| 样板 | 身份层 | 准入层 | 份额层 |
|---|---|---|---|
| Buffer | `BufferSlotMap`（`GenerationalSlotMap<BufferTag, …>`） | `BufferLifecycleBook : ResourceLifecycleCore<BufferTag>` | `ResourceHolderRegistry<BufferTag>`（`GraphicsContext::buffer_holders_`） |
| FontSource | `FontSourceSlotMap` | `ResourceRetireBook<FontSourceTag>` + `ResourceDependencyGraph` | `ResourceHolderRegistry<FontSourceTag>`（`FontDataSourceManage.cpp`） |
| **MaterialData**（本节） | `GenerationalSlotMap<MaterialDataTag, …>` | `ResourceRetireBook<MaterialDataTag>`（无跨资源边） | `ResourceHolderRegistry<MaterialDataTag>`（`GraphicsContext::material_data_holders_`） |

改动面：注册表（句柄化 + 退休簿 + 份额 + `Clear()` 顺序）、`GraphicsContext` 接线、
5 个示例改持句柄（`GPUInstancedDataRows` / `GPUInstancedMultiMesh` / `PBRAdvanced` /
`PBRMatrix` / `PBRMeshTextureArrayGrid`）。

## 8. 纹理采样站点证据审计（`c24b`）+ 消费者份额（`c24c`，2026-12-12）

结论：纹理退休判据是**三个来源取并集**；`Unindexed` 必须继续放行。本节的清单已变成
可执行门禁 `TestTextureUseCoverageAudit`（新增未分类站点即失败）。

### 8.1 为什么 `Unindexed` 不能收紧

`Unindexed`（「这一张不在用途索引里」）不是「未知」，而是「由另两个来源覆盖」。
把它判成阻塞，所有材质贴图与天空贴图都会永久滞留。真正的完整性判据是 §8.3 的
TUC-2/TUC-3：**任何资产背书的采样站点都必须在三个来源之一里**。

另外还有一个历史约束：本次审计当时 `ResourceUseSet` 的用途槽（以及事务 refs）是编译期内联数组，硬上限 128（§8.5），
纹理这种一帧可能上百的类别仍不适合逐个登记 —— 所以「全都登记进用途集合」这条路从
一开始就不通。R2 后集合本身已改为按需增长（详见 §8.5 更新注记）；本节保留当时选择
行可达性而非逐次用途登记的证据链，不把旧容量上限当作当前 API 契约。

### 8.2 全部 bindless 消费者与其证据来源

| 站点 | 铸造/消费 | 证据来源 |
|---|---|---|
| `src/Vulkan/VKBindlessTextureManager.cpp` | 铸造点本身 | 不适用（唯一 mint 入口） |
| `inc/hgl/vk/VKBindlessTextureManager.h` | 声明 | 不适用 |
| `src/ecs/systems/render/buffer/RenderSceneUBOSystem.cpp` | 资源 ID → 句柄缓存 | **行可达性**（句柄随后写进材质纹理行，c24d） |
| `inc/hgl/ecs/systems/render/buffer/RenderSceneUBOSystem.h` | 取句柄声明 | 同上 |
| `src/ecs/systems/render/collect/RenderCollect_Materialize.cpp` | 写材质纹理行 | **行可达性**（c24d） |
| `src/ecs/support/cull/GPUCullSystem.cpp` | HZB 深度纹理 | **用途集合**（c24a 的 `RecordComputeTextureUse`） |
| `src/ecs/support/text/TextRenderPipeline.cpp` | 文本图集 | **用途集合**（c24a 的 `RecordTextResourceUse`） |
| `src/ecs/systems/render/light_shadow/EnvironmentSystem.cpp` | 天空/IBL 贴图（env profile 直送） | **消费者份额**（c24c，`AcquireTextureShare`） |
| `src/ecs/systems/render/light_shadow/MainLightShadowSystem.cpp` | 级联阴影深度图（push constant 直送） | **`non-asset`**：该纹理由 `RenderTarget` 拥有、**不进纹理资产表**，寿命由 RT 身份 + 借用门 + 逐槽 fence 等待管（§6） |
| `inc/hgl/scene/render/CardShadowLayerTargets.h` | 双卡片阴影层 owner/depth 附件 | **`non-asset`**：RT 附件由 `RenderTargetManager` 拥有、不进纹理资产表 |
| `src/ecs/support/instance/InstanceRenderPipeline.cpp` | 实例批次 `Texture2DArray` bindless 采样（Impostor / 卡片代理） | **消费者份额**：Impostor 预烘焙通道由 `ImpostorAssetLoader` 的 `channel_shares` 持份额；管线只把已解析资产注册成 bindless 句柄 |
| `src/ecs/tests/TestCardShadowGpuPcf.cpp`、`src/ecs/tests/TestCardShadowProductionPcf.cpp` | PCF 用例自建纹理数组 | **`test-bench`**：用例专用，不参与生产判据 |

### 8.3 门禁怎么钉住它

`TestTextureUseCoverageAudit`：

- **TUC-0**：清单不得为空、分类取值合法、路径不重复。
- **TUC-1**：每个站点必须仍含有其证据来源的锚点（来源被换掉就必须同步更新分类）。
- **TUC-2**：递归扫描 `src/` 与 `inc/`（跳过 `src/Tools/TexConv`），任何含
  `RegisterTexture(` / `GetBindlessHandle(` 的文件**必须**在清单里 —— 新加一条采样
  路径却忘了声明证据来源，测试立刻失败。
- **TUC-3**：**反向**断言「`ownership-only` 一个都不能有」。它表示「资产背书的采样
  站点却没有证据」，正是 c24c 要消灭的形态；仍出现 ⇒ 份额改造漏了一处。
  `ownership-only` 已从合法分类里移除，所以新站点无法再退化成这一类混过去。

### 8.4 三个证据来源与 `Unindexed` 的正确理解

纹理退休判据是**三个来源取并集**，不是「一个索引说了算」：

1. **用途索引**（`HasUnprovenUses`）：命令单元登记的在飞用途（附件 / 回读 / compute / 文本）。
2. **材质行可达性**（c24d）：材质纹理引用行还指着这张图。
3. **消费者份额**（c24c）：某个消费者（天空/IBL）声明要长期持有它。

因此 `Unindexed`（「这一张不在用途索引里」）**必须继续放行** —— 它不是「未知」，
而是「由另两个来源覆盖」。把它收紧成阻塞，只会让所有材质贴图与天空贴图永久滞留。
真正的完整性判据是 TUC-2/TUC-3：**任何资产背书的采样站点都必须在三个来源之一里**。

### 8.5 顺带发现的架构事实（记录以便复用）

审计当时 `ResourceUseSet` 的用途槽是编译期内联数组 `Use uses[kResourceUseSetMaxUses]`，
`kResourceUseSetMaxUses = kFrameSubmissionMaxRefs = 128`，是硬上限、不可配置
（`SetUseSetCapacity` 只影响 `max_uses` 检查；旧的 48 槽会令 4 批实例 + 主剔除 +
HZB 的 BillboardShowcase 在 `hzb-reduce` 处 `use-capacity-exhausted`）。因此当时凡是
「一帧内可能上百个实例/纹理」的资源类别（纹理采样就是），仍不适合走逐次用途登记
—— 这是 c24d 改走行可达性的直接原因。

> **R2/R4 更新注记**：`ResourceUseSet` 已改为动态 HGL 存储（稳定逻辑槽 + free list +
> 身份哈希索引）。默认 options 无硬预算、按需增长；`initial_reserve` 是预留提示，
> `hard_budget` 是可选显式预算；旧 `Open(max_resources)` / `SetUseSetCapacity()`
> 保留硬上限兼容语义，超过可表示范围时拒绝而不截断。`FrameSubmission` 的 refs 也已
> 改为按需增长，与 `kResourceUseSetMaxUses` 解耦；显式正预算仍作为测试/调用方硬预算
> 保留，默认事务无 128 硬上限。设备级 `ResourceUseIndex` 容量已由 R3 动态化；因此
> 历史容量结论只代表审计时的实现，不再代表当前集合或事务上限。

**异步加载不另设份额**：`RetireTextureAsset` 已用 `IsAsyncRequested()` 拒绝「上传回调
尚未回来」的壳体，再叠一份份额只会是第二套同义机制。份额补的是「回调已回来、消费者
长期持有」这个此前完全不可查的窗口。





## 9. 环境资产生命周期（`c52-environment`，2026-12-12）

结论：`EnvironmentAssetRegistry` 原本是 `ManagedArray<EnvironmentAsset>` + 裸观察
指针（零句柄、零份额、零单条淘汰）。现已按 `MaterialDataBlockRegistry` 同一形状
补齐身份层。

### 9.1 域边界（**最容易搞错的一处**）

| 侧 | 所有者 | 内容 | 与另一侧的关系 |
|---|---|---|---|
| CPU 参数 | `EnvironmentAssetRegistry`（`EnvironmentSystem` 值成员） | `EnvironmentSpec`（`schema` / `visual` / `ibl` / `sh9` / `ldr`） | 无份额 |
| GPU profile | `graph::EnvironmentManager`（`GraphicsContext` 模块） | `ambient_env` 参数块、`EnvProfileID`、天空贴图句柄 | 无份额 |

两者**之间不加份额**。理由不是「懒得加」，而是：`SetupSkyEnvironment(uri)` 在
**同一次调用内**把 spec 拷进 `SkyEnvironmentConfig`（`ApplyEnvironmentSpec`），
之后 profile 的输入与资产表再无关系。加份额只会把「还有多少份天空配置登记着」这种
无关事实绑到 profile 寿命上，并让 profile 的销毁多一条外部否决路径。ENV-C14 用反向
断言钉住。

`[ibl]` 里的贴图是**路径/URI 文本**，不是贴图身份 —— 装载发生在
`EnvironmentSystem::LoadSkyTexture()`，那里的消费者份额已经由 `SkyTextureBinding`
持有（`c24c`）。所以环境资产侧不需要也不允许再持纹理份额。

### 9.2 落地内容

| 层 | 落点 | 覆盖用例 |
|---|---|---|
| 身份 | `GenerationalSlotMap<EnvironmentTag, EnvironmentAsset>` + `ResourceRegistryTransaction` 两阶段登记（失败回滚所有权） | `TestEnvironmentLifecycle`（ENV-1/6、ENV-C11） |
| 准入 | `ResourceRetireBook<EnvironmentTag>`（`Bind` 恒空边图；绑定失败 ⇒ `RejectedUnavailable`） | ENV-3/4/8 |
| 份额 | `ResourceHolderRegistry<EnvironmentTag>`（`EnvironmentSystem::environment_holders`，构造时 `SetHolders`）+ 最后归还钩子 | ENV-2、ENV-C12/C13 |
| 句柄出入口 | `Borrow` / `Resolve` / `HandleOf` / `IsHandleAlive` / `GetOrLoadURIHandle` / `FindHandleByName` / `FindHandleByPath` / `HandleAt` / `SnapshotHandles` | ENV-1 |
| 借用期载荷推迟 | `OnExecuteRetirement` 走 `ReleaseSlot` 三态；`Clear()` 同样按三态分流 | ENV-5、ENV-7 |
| 批关闭顺序 | `Clear()`：逐条 `ReleaseSlot` → `DetachByValue` → `delete` / 扣留 → `InvalidateAll` → `ForgetShares` | ENV-6、ENV-C10 |

### 9.3 外壳（`AssetFactory` 观察者）已迁到身份 + 份额（`c52b`）

`EnvironmentAssetObject` 与 `MaterialDataBlockObject` 都是清单里的 `L`（跨帧长期
观察），此前只存裸指针。现在它们持 `ResourceHandle<Tag>` + 一份
`ResourceHolderShare<Tag>`：外壳在世 ⇒ `RequestRelease()` 必须等待，外壳析构 ⇒
最后一份归还把退休请求重新泊回簿里。载荷改为**按次解析**（`Resolve`），指针不外存。

取不到份额时外壳 `IsValid()` 为假，加载器据此返回 `false` 让 `AssetFactory` 走
降级路径 —— 不允许「先把裸指针存下来，份额有没有以后再说」。
`RegisterXxxAssetLoader(registry)` 因此要求 registry 已经 `SetHolders`
（`EnvironmentSystem` 在构造时接线；用例同样显式接线）。

`GeometryAssetObject` 仍持裸指针：几何侧还没有 `ResourceHolderRegistry`
（退休走 `CredentialRetireBook` + 借用），份额化与 `GeometryAssetRegistry` 的
退休机制一起做更合适，留给 `c43b`/`c45`。

## 10. 模型模板消费者份额（`c44-model-template`，2026-12-12）

结论：模板的**身份层与退休机制原本就完整**，缺的只有「还有谁在用」。本次只补份额，
不动身份、不动行回收。

### 10.1 已合规的部分（不要重写）

| 不变量 | 落点 |
|---|---|
| 行号代际身份（ABA 防护） | `GenerationalSlotMap<ModelTemplateTag, ModelTemplateSlot>` + 两阶段登记；`InvalidateModelTemplateIdentity` 是身份失效**单点** |
| 退休受理即失效身份 | `RetireModelTemplateDeferred` → `ReleaseDeferred` 成功后才 `InvalidateModelTemplateIdentity` |
| 有界退休（已证明完成水位线 + owner 域） | `ActiveRowPool::ReleaseDeferred` / `CollectRecyclable`；owner 由 `RetireModelTemplate` 显式传入，无默认值 |
| 跨资源依赖（模板 → 几何） | `GlobalSSBOBufferRegistry::BindModelTemplateGeometry`，与几何/图元表**同一张图** |
| 绑定侧 ABA 防护 | `TemplateRenderBinding::IsCurrent`（缺身份 fail-closed）+ `RegisterBinding` 拒绝缺身份/不匹配 |
| 所有权跨代际隔离 | `owns_gpu_rows` 只在同一代际身份间继承 |

### 10.2 补的是什么

模板池是**全局**的，但「这个模板还挂在哪个世界的材质绑定上」此前不可查。后果不是
UAF（`FindBinding` 会 fail-closed），而是**可见的功能丢失**：另一个拥有者退休模板后，
本世界的绑定静默变成陈旧绑定，该模型的部件全部不画，只在
`GetStaleBindingRejects()` 上留一个计数。

| 层 | 落点 |
|---|---|
| 份额注册表 | `GraphicsContext::model_template_holders_`（声明在注册表类成员之前 ⇒ 逆序析构时活得久），`Initialize()` 里 `SetModelTemplateHolders` |
| 发行 | `GlobalSSBOBufferRegistry::AcquireModelTemplateShare`（未注入 / 身份不可解析 ⇒ fail-closed） |
| 判据 | `RetireModelTemplateDeferred` 在**任何提交之前**问 `ModelTemplateHasShares`；被拒时**完全无副作用**（身份仍可解析，调用方可重试） |
| 消费者 | `TemplateRenderBinding::share`；`RegisterBinding` 取不到份额就拒绝登记 |
| 交份额 | `ModelTemplateMaterialTable::ReleaseTemplateShare`（幂等），`Clear` 与 `DestroyMultiMaterialModelTemplate` 在退休前调用 |

### 10.3 两处顺序硬约束

1. **判据必须早于任何提交。** `ModelTemplateManager::RetireModelTemplate` 会先把
   每个部件行 `ReleaseDeferred` 出去，那一步不可回滚；只有模板行那一跳会问到份额。
   因此份额判据必须提到函数开头（部件行提交之前），否则会出现「部件行已退休、模板行
   没退」的半退休态。直接调 `RetireModelTemplateDeferred` 的路径同样保留判据（纵深防御）。
2. **交份额必须早于退休。** 表自己的绑定就持着份额，不先 `ReleaseTemplateShare`
   就等于被自己挡住 —— 而份额机制不区分「谁」在用，只区分「还有没有人」。

### 10.4 刻意没做

**不装最后归还钩子。** 模板退休是**调用方驱动**的（`DestroyMultiMaterialModelTemplate`
/ `Clear`），它们才能拿到正确的 owner 域与凭据水位。让份额注册表在最后一份归还时代为
发起退休，会造出第二条退休轨道，且这条轨道拿不到 owner ⇒ 行会进一个没人收割的域
（永久 pin）。最后一份归还留下的 `pending_return` 由 `ReapStalePendingReturns` 在身份
已死之后清掉。

**模板不持纹理/几何份额。** 模板行里只有行号和代理 id，没有其它资产的身份；跨资源
关系由依赖图表达（模板 → 几何），这两套机制不是同义词。

## 11. 图元 IBO 的裸指针借用窗口（`c43a-primitive-ibo-window`，2026-12-12）

结论：**不存在「窗口外解引用」的站点**（不是漏查，而是这条路径本来就把裸指针当写死的一次性
取值用了）。真正的问题是那个地址**在窗口外仍然留在结构体里**。本次把它消掉，并把
「哪些地方允许碰 `ibo`」变成可执行门禁。

### 11.1 窗口的边界

| 时机 | `ibo` 可否解引用 | 依据 |
|---|---|---|
| 构造 / `Update()` 那一次调用 | 可以 | 调用方正持有 `Geometry`（或其 `GeometryData`），`ibo_borrow` 仍在 |
| 持有 `GeometryDataPrivateBufferBM` 期间 | 可以 | 载荷由 `ibo_borrow` 保活 |
| `DestroyIBO()` 之后 | **不可以** | 第一步就是 `ibo_borrow.Reset()`，载荷随时可被退休环回收、地址被复用 |

窗口外的唯一入口是 `ibo_handle`：要对象就 `Geometry::GetIBO()`（每次经 `ibo_borrow`
重新取得）或经 `BufferManager` 按句柄重新借用。

### 11.2 改法：让悬垂地址根本不存在

`GeometryDataBuffer::WindowPointer(ib, handle)` —— **有托管句柄就不存裸指针**。

- 有句柄时 `ibo` 恒为空：`CompareIBO` 本来就走身份分支，裸指针从不参与，留着它只会
  留下一个「窗口外仍然存在」的地址；
- 无句柄（VDM / device 直连）⇒ 原样保留：那里指针就是唯一身份，行为与改造前逐字一致；
- `Update()` 改为**先定句柄、再按句柄取舍裸指针**（顺序反了就会先存下再被否定）。

`CompareIBO` 的等价关系不受影响：同一句柄相等、同址重建（代际不同）不等、托管与非托管
永不相等 —— 都在 `TestGeometryIBOWindow` 的 GIW-2 里钉住。

### 11.3 门禁

`TestGeometryIBOWindow`：
- **GIW-1/2** 行为（窗口取舍 + 比较语义不因置空而改变）；
- **GIW-3** 顺序不变式（`ibo_borrow.Reset()` → 份额归还 → `ReleaseIBO`；销毁末尾句柄与
  裸指针成对清空；创建期先有句柄再借载荷；刷新期先定句柄再取舍指针）；
- **GIW-4** 站点清单：每个触碰 `ibo` 的站点都要写明「为什么安全」；
- **GIW-6** 递归扫描 `src` + `inc`：出现未登记的 `->ibo` / `.ibo` 站点即失败
  （`src/Tools/TexConv` 与 `src/ecs/tests` 除外，后者是允许造假局的地方）。
