# rh5-wire-contract：同步句柄映射与 GPU 线契约

状态：**通过**。本文档是 `rh5-wire-contract` 的退出证据：三组契约（WC-A 双代数与
折算、WC-B 连续区间、WC-C Sync↔统一句柄映射）的定义、实现落点、真机验证、
关键决策与疑点登记。
提交链：`38eb762b2`(W1 映射层+CPU 钉) → `320cc3278`(W2 真机线契约) → 本文档(W3)。
可复跑测试条目见 `scripts/ci/evidence/rh5-wire-contract.json`。

## 0. 任务范围

修改对象（task-graph `rh5-wire-contract`，前置 rh5-bindless-slots / rh5-cull-history /
rh5-custom-data / rh5-material-runtime / rh5-template-links / rhp-gate）：
`SyncResourceHandle` ↔ `ResourceHandle` 语义对齐、ActiveRowPool 双代数线契约、
连续行区间的 GPU 侧契约、触碰时钟折算。本节点是 R5 域收尾节点，其产物直接
供 rh6-model-indirect / rh6-compute 消费。

## 1. 三组契约与落点

| # | 契约 | 落点 |
| :-- | :-- | :-- |
| WC-C | Sync↔统一句柄**显式映射**，不造第二套代际 | W1：`inc/hgl/vk/SyncResourceHandleMapping.h` 三个无损转换函数（`MakeSyncResourceHandle` / `ToSyncResourceHandle` / `MakeSyncResourceDomainDesc`）。`index→slot_index`（≥24 位上限即拒绝，不掩码截断）、`generation→slot_generation`（两体系同从 1 起、0 保留无效）；`device_generation` **不进入句柄线格式**，由域记录以完整 64 位承载（`ResourceDomainDesc::Device(ResourceKind::SyncResource, context_id, device_generation)`，新增 kind=17），反向映射时由调用方从 `ResourceDomainRegistry::Query` 取回并显式给出 `domain_matches`。 |
| WC-A1 | ActiveRowPool **layout / content 双代数**，行复用不产生 ABA 假胜 | W2 真机：双代数独立推进钉；同槽 destroy→重注册后新占用者内容回读**胜出**（`vkCmdCopyBuffer` → Readback 缓冲，非 host 别名捷径）；`CommitRow` 不推进 layout 代数；`Reset` 回未就绪。 |
| WC-A2 | `PollDeviceRowPools` 代数折算 + **R5-b 触碰时钟**语义 | W2：`src/ecs/support/storage/PrimitiveTopologyLedger.cpp:126` 的折算按基线/topology/fact 三级钉死；未归类池类型必须被跳过而非误折算。触碰时钟：更大 serial 接受、更小 serial 报「状态已满足」、`UnknownTouchSerial(0)` 与非法行号拒绝、区间整段拒绝、行归属变更清零、`GetStampCount` 计数。 |
| WC-B | 连续区间 `AcquireRun` 的 GPU 可见契约 | W2 真机：`AcquireRun` 全有或全无 + 区间 marker 二次回读；源码钉 `ShaderLibrary/module/stage/stage_common_head.glsl:62-65` 区间契约文本 + `model_expansion_arena.glsl` 字段；C++ 钉 `hgl::ecs::MaterialBatch::GpuSlice{inst_base, inst_rows}`（嵌套类型）字段与语义。 |

## 2. W1 / W2 改动摘要

| 步 | 提交 | 内容 |
| :-- | :-- | :-- |
| W1 | `38eb762b2` | `inc/hgl/core/ResourceHandle.h`（映射支撑）、`inc/hgl/vk/SyncResourceHandleMapping.h`（新头）、`src/ecs/tests/TestSyncResourceHandleMapping.cpp`（23 检查点全绿，唯一递增退出码 1..23）、`src/ecs/CMakeLists.txt` 注册；`ResourceKind::SyncResource = 17`。 |
| W2 | `320cc3278` | `src/ecs/tests/TestWireContractGPU.cpp`（5 phase / 204 断言点）+ CMake 两处注册（`add_ecs_test` 链 ULRE::Engine；ctest 条目 #233，LABELS `ecs;render;gpu;handle`，TIMEOUT 180，RUN_SERIAL）。 |
| W3 | （本文档） | 契约定义、决策与疑点登记。 |

## 3. 关键决策与语义实测结论

- **SyncRegistry 代际步长不进入契约**。实测 `src/Vulkan/SyncResourceRegistry.cpp`：
  `Register` 时 `desc.generation = ++slot.generation_counter`；`Destroy` 时
  `++generation_counter; ++desc.generation` 并压回 `free_indices` 栈——
  destroy+重注册净 **+2** 而非 +1。槽位**复用**（栈弹出）成立。故 WC 契约只钉
  「复用同一 index 且 generation 严格增大」，**不钉步长**；任何依赖 +1 的断言
  在测试中被改为 `>` 比较。步长属实现细节，未来改分配策略不应破坏线契约。
- **device_generation 截断缺陷的消除**是 WC-C 的核心动机：旧 64 位 Sync 线格式
  把设备代际截成 16 位。统一句柄域以 64 位承载后，映射层不再复制该缺陷；
  设备重建靠新域（新 context_id → 新域 id）隔离，Sync 域固定 DeviceBound。
- **fail-closed 而非截断**：index ≥ `MaxSlotCount`（24 位）一律返回无效句柄。
  sync 槽位空间将来增长过此值时必须显式分片（新 kind/新域），禁止静默碰撞。
  sync 无效哨兵 `0xFFFFFFFF` 大于上限，天然被越界分支拒绝，不会被误映射。
- **真机回读通道**：独立 DeviceQueue + RenderCommandBuffer + `vkCmdCopyBuffer` →
  host-visible Readback 缓冲 + `FlushMapped`/`InvalidateMapped`，与既有
  `TestBufferUploadUsesGPU` 观测通道一致；不用 host 别名内存直接判胜负，
  保证「GPU 侧确实看到新占用者」。fixture Setup 失败返回 9（环境项），
  不存在无设备假绿路径。

## 4. 疑点与缺陷登记（本节点不修，移交处理）

| # | 事项 | 性质 | 归属 |
| :-- | :-- | :-- | :-- |
| 1 | `ActiveRowPool::CollectRecyclable(uint64_t, std::vector<RowID>*, ...)` 公开签名含 STL | **生产头违反项目禁 STL 规范**（`inc/hgl/vk/buffer/ActiveRowPool.h`）。测试以 `nullptr` 实参绕开，未改变行为 | 后续节点迁移为 `hgl::ValueArray` 出参 |
| 2 | `NoteRowTouch` 对更小 serial 返回 `true` 且 `stamp_count+1` | 语义模糊：无法区分「前进」与「无操作」；本节点按现状钉为「状态已满足」契约 | 若 rh6 消费方需要区分，另开 API，不改本语义 |
| 3 | `ActiveRowPool::Create` 不校验 `ssbo_id` 冲突 | 同 id 双池静默共存；测试自选 30/31/32 避开 `MakeRecipeSSBOId` 1..20 保留段 | rh6 前补校验或文档化保留段 |
| 4 | `VulkanDevice` 无设备名访问器 | GPU 测试无法打印设备名，证据以实机环境（AMD Radeon RX 6700 XT）锚定 | 观测性增强，按需 |
| 5 | `GlobalSSBOBufferRegistry` 构造 private（friend `GraphModuleManager`） | 测试经 `GraphicsContext::Initialize()` 生产路径初始化（约 75MB host-visible），无旁路后门 | 维持现状 |
| 6 | `TestWireContractGPU` 的 WORKING_DIRECTORY 必须是仓库根 | 源码钉依赖相对路径读 GLSL；CMake 已显式设置 | 维持现状 |

## 5. 测试覆盖矩阵

| 测试 | 配置 | 结果 | 锚定点 |
| :-- | :-- | :-- | :-- |
| `TestSyncResourceHandleMapping` | build + build-bridge | 23/23 通过（exit 0） | 映射双向、无效/越界 fail-closed、kind=17 域记录、槽位复用代际严格增大、设备代际 64 位不截断 |
| `TestWireContractGPU` #233 | build（真机） | Passed 0.99s；本节点收尾复验再 Passed | WC-A1 1xx、WC-B 2xx/5xx、WC-A2 3xx/4xx 号段；Setup 失败=9、关闭超时=91 |
| 回归：`TestRowRangeAllocationGPU` #232 | build | Passed | 区间分配既有契约不被 W2 破坏 |
| 回归：`TestBufferUploadUsesGPU` / `TestDeferredRetirementGPU` | build | Passed | 观测通道与退休时序 |
| 回归：`TestResourceHandleCore` / `TestResourceDomain` / `TestSyncPlan` | build + build-bridge | Passed | W1 对核心句柄域零回归 |

## 6. 残余事项

| 事项 | 归属 |
| :-- | :-- |
| §4 全部六项疑点 | 见登记表 |
| sync 槽位 ≥2^24 的分片方案 | 槽位空间实际增长到时（当前远未触及） |
| `TestTextureUploadRetireGPU` R1 宽限泵断言在 build-bridge Debug 稳定失败 | rh6-texture-retire（既有回归，与 r5-cull-history §6 同源记录） |
| BidirectionalMap*Stress 超时 | CMCore 子模块环境项 |

全量回归与构建验证结果以 `scripts/ci/evidence/rh5-wire-contract.json` 记录为准。
