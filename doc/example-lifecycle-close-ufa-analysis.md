# 示例统一关闭期 UAF 根因分析（2026-12-09）

本文对 `doc/example-managed-lifecycle-inventory.md` 第 8.6 节列出的 6 组“运行阻塞”，
逐条给出**实测调用栈 + 代码定位 + 判定 + 修复方向**。

结论先行：

| # | 示例 | 判定 | 性质 |
| --- | --- | --- | --- |
| 1 | `Physics01–04` | `ECSContext::Close` 先销毁系统、后拆实体，组件 `OnDetach` 回调已销毁的物理系统 | **确定性顺序缺陷**（引擎） |
| 2 | `MaterialErrorFallback` | `~RenderPass` 从 `alive` 快照删除已被另一权威销毁的 `Pipeline` | 双重所有权（引擎） |
| 3 | `LoadGeometry`、`LoadModel` | 退休时钟指针指向已销毁的 RT 队列，上传取消回调仍解引用 | **确定性失效**（引擎，仅在“关闭时有在途上传”触发） |
| 4 | `RenderToTextureColorDepth` | `GeometryManager` 表内残留已被别处销毁的 `Geometry*` | 多重销毁权威（引擎） |
| 5 | `TextDrawMonoBitmap` | **不是关闭期问题**：`FontSourceLease` 生命周期早于 ECS 观察方 | 示例所有权缺陷 |
| — | `LoadModel`（12 帧） | 与 #3 同源；3 帧时通过，属“有无在途上传”的时序差异 | 同 #3 |

这 5 个缺陷此前从未被观察到，是因为相关示例要么没有定帧退出、要么用 `std::exit(0)` 硬退出，
统一关闭从未真正跑过。**它们与本轮所有权迁移无关**（每个都用“基线源码 + 仅加有界退出”复现过），
但正是本轮给示例补上有界退出后才暴露出来。

## 1. 证据获取方式

```powershell
# 有界运行 + 完整栈（-c "g; kb 40; q" 内层引号必须保留，否则 cdb 把分号后的部分当文件名）
$cdb = 'C:\Program Files (x86)\Windows Kits\10\Debuggers\x64\cdb.exe'
$args = @('-c','"g; kb 40; q"','-y','E:\ULRE\build\out\Windows_64_Debug','<exe>')
Start-Process $cdb -ArgumentList $args -WorkingDirectory E:\ULRE -NoNewWindow `
    -RedirectStandardOutput <log> -RedirectStandardError <err>
```

关键点：`Start-Process -ArgumentList` 不会为含空格/分号的参数补引号；直接写
`'-c','g; kb 40; q'` 会让 cdb 把 `kb 40; q -y ...` 当成可执行文件名（实测报
`Win32 error 0n2`）。必须显式带上内层双引号。

## 2. Physics01–04：系统先死、实体后拆

### 调用栈

```text
Physics01BoxStacking!std::unique_ptr<JPH::PhysicsSystem>::operator->+0xb      <- 读 0xFEEEFEEE
Physics01BoxStacking!hgl::ecs::JoltPhysicsSystem::DestroyBody+0x8e
Physics01BoxStacking!hgl::ecs::RigidBodyComponent::OnDetach+0x3e
Physics01BoxStacking!hgl::ecs::ComponentPool<RigidBodyComponent>::DestroyRowAt+0x2b
Physics01BoxStacking!hgl::ecs::ComponentPool<RigidBodyComponent>::DestroyRow+0x6b
Physics01BoxStacking!hgl::ecs::ECSCoreContext::DestroyComponent+0xc0
Physics01BoxStacking!hgl::ecs::Entity::DetachAllComponents+0xc7
Physics01BoxStacking!hgl::ecs::ECSCoreContext::DestroyEntity+0x85
Physics01BoxStacking!hgl::ecs::ECSCoreContext::ClearEntities+0xad
Physics01BoxStacking!hgl::ecs::ECSContext::Close+0x83a
Physics01BoxStacking!hgl::AppFramework::Close+0x53d
```

### 代码定位

`src/ecs/core/Context.cpp`（`ECSContext::Close` 活跃分支）：

```cpp
423  active = false;
425  // Destroy all systems FIRST(before clearing materialBatches)
426  system_registry.ShutdownSystems();
428  // Destroy all entities
429  ClearEntities();
431  ClearComponentPools();
```

而**非活跃分支**（同一函数，第 391 行起）顺序相反：

```cpp
391  if (!was_active)
393      // Even when inactive, clear entities/components now so component OnDetach
394      // does not run later during member destruction after maps are already destroyed.
395      ClearEntities();
397      system_registry.ClearRegistrations();
```

同一份关闭逻辑里两条路径的依赖方向相反，且第 393–394 行的注释明确写着
“先拆实体，避免 OnDetach 在映射表已销毁后运行”——活跃分支违反了它自己声明的约束。
第 425 行注释的 “FIRST (before clearing materialBatches)” 说明当时只是想把系统提前到
材质批之前，并没有论证“系统可以早于实体”。

`RigidBodyComponent::OnDetach` 经 `JoltPhysicsSystem::DestroyBody` 访问
`unique_ptr<JPH::PhysicsSystem>`，而该系统对象已随 `ShutdownSystems()` 析构。

### 判定与修复

- **确定性**：所有使用刚体组件的示例（Physics01–04 全部）必然触发，与帧数无关。
- 修复：把 `ClearEntities()` 提到 `system_registry.ShutdownSystems()` **之前**，
  与非活跃分支统一；随后保留 `ClearComponentPools()` / `ResetComponentDrivenGroups()`。
- 风险与验证：`ShutdownSystems` 之后不能再有实体依赖系统；交换后必须重跑
  `TestAppFrameworkClose`、`TestMultiWorldCloseGPU` 与四个 Physics 示例的有界关闭。

## 3. LoadGeometry / LoadModel：退休时钟指向已销毁的 RT 队列

### 调用栈（LoadGeometry，确定性复现）

```text
LoadGeometry!hgl::MutexLock::MutexLock+0x37                        <- 读 0xFEEEFEEE
LoadGeometry!hgl::graph::SubmissionTracker::GetSubmitCount+0x3d
LoadGeometry!hgl::graph::DeviceQueue::GetSubmitCount+0x50
LoadGeometry!hgl::graph::TextureManager::GetRetireSubmitSerial+0x2a
LoadGeometry!hgl::graph::TextureManager::Destory+0x49
LoadGeometry!hgl::ecs::`anonymous namespace'::OnTextureUploadFinished+0x1c6
LoadGeometry!hgl::graph::GpuUploadQueue::~GpuUploadQueue+0x234
LoadGeometry!hgl::graph::TextureManager::Release+0x181
LoadGeometry!hgl::graph::GraphModuleManager::~GraphModuleManager+0x72
LoadGeometry!hgl::graph::GraphicsContext::Close+0x13d1
LoadGeometry!hgl::AppFramework::Close+0x60f
```

### 代码链路

1. `WorldRenderRunner::PumpRetirementAfterSubmit`（`src/ecs/support/render/WorldRenderRunner.cpp:2146-2153`）
   每帧把 `target->GetQueue()` 写进纹理管理器：
   ```cpp
   graph::IRenderTarget *target = context->Environment().GetRenderTarget();
   graph::DeviceQueue    *queue  = target ? target->GetQueue() : nullptr;
   if (auto *texture_manager = graphics->GetTextureManager())
       texture_manager->SetRetireClockQueue(queue);   // 裸指针，无生命周期校验
   ```
2. `ECSContext::Close` 先关闭世界 ⇒ 交换链 `RenderTarget` 与它的 `DeviceQueue` 被销毁。
3. 之后 `GraphicsContext::Close` 释放模块，`TextureManager::Release()`
   （`src/SceneGraph/module/TextureManager.cpp:60`）第 80 行 `SAFE_CLEAR(upload_queue)`。
4. `~GpuUploadQueue`（`src/SceneGraph/module/GpuUploadQueue.cpp:238`）对在途任务补发
   `on_complete`（第 259/272 行），回调 `OnTextureUploadFinished` →
   `TextureManager::Destory` → `GetRetireSubmitSerial()` → 解引用**已销毁的队列**
   （`TextureManager.cpp:588`：`retire_clock_queue ? retire_clock_queue->GetSubmitCount() : 0`）。

指针非空但目标已释放 ⇒ 判空无效，直接 AV。

### 判定与修复

- “关闭时有在途纹理上传”即触发；否则不触发。这解释了 `LoadModel` 12 帧崩溃、
  3 帧通过（`LS_FRAMES=3` 实测 `status=Closed` + `No live objects`）。
- 最小修复（局部、可立即验证）：
  1. `TextureManager::Release()` 在 `SAFE_CLEAR(upload_queue)` **之前**
     `retire_clock_queue = nullptr`（同理 `GeometryAssetRegistry` 的时钟）；
  2. `ECSContext::Close` 在销毁 RT 之前主动解绑两处时钟
     （`SetRetireClockQueue(nullptr)`），让“绑定失效”成为显式步骤而不是靠悬垂指针暴露。
- 结构性修复：把退休时钟从裸指针换成带**身份+代际**的借用（与
  `DeviceQueueCompletionOracle` 同口径），失效时返回 0 而不是解引用。
- 不论哪种，`GpuUploadQueue` 的取消回调都应在“时钟已失效”下安全降级为 0 阈值。

## 4. RenderToTextureColorDepth：`rm_geometry` 里的悬垂 `Geometry*`

### 调用栈

```text
RenderToTextureColorDepth!hgl::ObjectManagerImpl<int,Geometry>::Clear+0xda   <- 读 0xFEEEFEEE
RenderToTextureColorDepth!hgl::graph::GeometryManager::Release+0xc6
RenderToTextureColorDepth!hgl::graph::GraphModuleManager::~GraphModuleManager+0x72
RenderToTextureColorDepth!hgl::graph::GraphicsContext::Close+0x13d1
```

`Clear()` 即 `delete obj.value`（`CMCore/inc/hgl/type/ObjectManager.h:74-85`），
读取已释放对象的 vtable ⇒ 表里存的是**已被别处销毁**的 `Geometry*`。

### 为什么会有悬垂条目

`Geometry` 目前有 8 条销毁权威：

| 权威 | 位置 |
| --- | --- |
| 资产壳析构 / 卸载载荷 | `src/SceneGraph/asset/GeometryAsset.cpp:34,131` |
| 提交三态里的调用方删除 | 同文件 `:304,329` |
| 流送系统失败/丢弃 | `src/ecs/systems/render/streaming/GeometryStreamingSystem.cpp:205` |
| 创建器失败回滚 | `src/SceneGraph/geo/GeometryCreater.cpp:354` |
| 加载器失败回滚 | `src/SceneGraph/geo/GeometryLoader.cpp:1452,1598` |
| 注册表 `Clear()` / 退休记录 | `src/SceneGraph/asset/GeometryAssetRegistry.cpp` |
| `GeometryManager::rm_geometry.Clear()` | `src/SceneGraph/module/GeometryManager.cpp` |
| 退休执行器 | 见 `GeometryAsset::DetachGeometryForRetire` 链 |

同时进入两条所有权线是**已知危险但未被拦住的写法**，三处注释都警告过：

- `inc/hgl/graph/asset/GeometryAsset.h:56`：不要再把资产里的 `Geometry*` 塞进 `GeometryManager::Add`
- `inc/hgl/framework/WorkObject.h:75`：`Add()` 是另一条所有权线，会双销毁
- `inc/hgl/graph/asset/GeometryAssetRegistry.h:34`：注册表持有的几何不要再交给 `Add()`

而 `GeometryManager::Release(Geometry*)` 只把引用计数减一，**既不删除也不出表**
（`ObjectManager.h:253-277` 在 `zero_clear=false` 时直接返回），
于是“语义上已释放”的对象仍留在表里，等 `Clear()` 再次删除。
`LoadStaticMesh.cpp:225,304` 与 `LevelLoader.cpp:437` 仍在调用 `Add()`，
是新增悬垂条目的高风险入口。

### 判定与修复

- 需要一步定位：给 `GeometryManager::Add/Release/Clear` 加身份日志（或临时断言
  `Geometry` 的存活令牌），确认 RTCD 里是哪一条 `Add` 写入了同时被注册表持有的几何。
- 结构性修复（与 D3 下一批同路）：为 `Geometry` 增加**存活令牌/槽身份**，
  让 `Clear()` 在删除前校验身份；只删除有效条目，其余记入诊断。
  这比“私有化 `~Geometry`”更必要——先有单一权威，才谈得上关掉其它入口。

## 5. MaterialErrorFallback：`~RenderPass` 删除已被别处销毁的 `Pipeline`

### 调用栈

```text
MaterialErrorFallback!hgl::graph::RenderPass::~RenderPass+0x334          <- 读 0xFEEEFEEE
MaterialErrorFallback!hgl::graph::RenderPass::`scalar deleting destructor'+0x18
MaterialErrorFallback!hgl::graph::RenderPassManager::Release+0x182
MaterialErrorFallback!hgl::graph::GraphModuleManager::~GraphModuleManager+0x72
MaterialErrorFallback!hgl::graph::GraphicsContext::Close+0x13d1
```

### 代码定位

`src/Vulkan/VKRenderPass.cpp:35-97`：

```cpp
58  ValueArray<Pipeline *> alive;
61  const auto close_result = pipeline_slots.TryCloseAndTakeAlive(alive, nullptr, &close_blockers);
63  pipeline_memo.Clear();
64  pipeline_list.Clear();      // 非拥有索引：只断开关联
66  for (int i = 0; i < alive.GetCount(); ++i)
67      delete alive[i];
```

`alive` 是“关闭槽域后移交出来的存活载荷”快照。若同一 `Pipeline*` 已被另一权威销毁
（`ShaderProgramManager` 的程序缓存 / 引用计数路径，或错误回退路径里手工销毁的管线），
快照里就会出现悬垂指针，`delete alive[i]` 即 AV。

崩溃前日志正好显示相邻的管线被逐一销毁（`[Pipeline::~Pipeline] ... reached ref 0`），
说明这一批 `Program` 管线同时被程序缓存与通道快照持有。`ShaderProgramManager` 自身的关闭日志
`关闭时仍有 2 个材质程序被借用；余下载荷按 fail-closed 保留` 也印证了“同一批管线存在两个权威”。

### 判定与修复（2026-12-09 已确证并落地）

原判定「同一批管线存在两个销毁权威」**方向对但机制不对**。实测证据（临时插桩 +
`dx` 读 `alive` 数组）表明真正原因是**同一包装对象被登记了两个槽位**：

```text
[DIAG-REG] pass=...9570 p=...32A90 idx=1 name=program-8489149949169385748
[DIAG-REG] pass=...9570 p=...32A90 idx=3 name=program-8489149949169385748   <- 同一指针第二个槽位
#3825 ~RenderPass: alive = [A, B, C, B]（第 4 项是已被 delete 的 B，堆毒 0xfeeefeee）
```

成因链：

1. `RenderPass::CreatePipeline` 内部有「同 `VkPipeline` 复用包装对象」分支
   （EDS 下 `VkPipeline` 只由 shader stages + FBO 附件格式决定）；
2. 错误回退示例为失败材质新建**另一个** `ShaderProgram`（`AcquireRequest.New
   recipe=missing_texture_uv`），但它解析出的 `VkPipeline` 与既有材质相同 ⇒ 复用分支
   把**已登记过的包装对象**交回；
3. `CreatePipelineForProgram` 的 memo 键是 `(program_digest, strip_fragment_shader)`，
   新程序 digest 不同 ⇒ memo 未命中 ⇒ 对同一对象再走一次 `PrepareUnnamed + Commit`；
4. 通道析构把同一指针删两次：第二次 `delete` 读到堆毒 → AV。

修复（`53e422046`）：

- 登记前用 `HandleOfPipeline(p).IsValid()` 判据，保证「一个包装对象 ⇒ 至多一个槽位」；
- `~RenderPass` 增加重复载荷判据兜底，绝不把重复指针送进 `delete`；
- 门禁：L1 `TestLifecycleOrderInvariants` 增加两条源码不变量（已做变异验证：去掉判据即变红）。

验证：`MaterialErrorFallback`（8 帧 + `MEF_CLEAN_EXIT=1`）由 AV 变为
`exit 0` + `status=Closed` + `No live objects at device destruction`。

## 6. TextDrawMonoBitmap：不是关闭期问题（此前分类更正）

### 调用栈（有无 `CLEAN_EXIT` 完全一致）

```text
TextDrawMonoBitmap!hgl::graph::FontSource::IsSDFEnabled+0x4e
TextDrawMonoBitmap!hgl::ecs::`anonymous namespace'::CreateTileFont+0x80
TextDrawMonoBitmap!hgl::ecs::TextRenderPipeline::GetOrCreateResources+0x32e
TextDrawMonoBitmap!hgl::ecs::TextRenderPipeline::ProcessInputs+0x146
...
TextDrawMonoBitmap!hgl::ecs::ECSContext::Render+0xc4
TextDrawMonoBitmap!hgl::WorkManager::RunFrame+0x167
```

栈里没有任何关闭阶段，第二次运行（**不设** `TDMB_CLEAN_EXIT`）栈完全一致 ⇒
这是**渲染期**缺陷，GUI 正常运行时同样会崩。

### 代码定位

`example/Text/TextDrawMonoBitmap.cpp:130-151`：

```cpp
FontSourceLease fs_vga16 = CreateMonoBitmapFontSource(...);   // 局部租约
FontSourceLease fs_fmt08 = CreateMonoBitmapFontSource(...);
...
CreateTextLine(fs, ...) → text_comp->SetFontSource(fs);       // 只存裸指针
...
}   // InitTextRenderable 返回 ⇒ 两个租约析构 ⇒ FontSource 释放
```

而 `inc/hgl/ecs/components/TextComponent.h:51,55` 明确写着
`font_source` 是 **Not owned**，所有权在 `FontSourceLease` 上。
租约先死、ECS 后读 ⇒ 渲染期 AV。

这正是交接文档 §5 第 2 条警告的“CPU 数据被 ECS 观察、托管 GPU 池不代表借用关系已安全”。

### 修复

- 示例侧：把两个 `FontSourceLease` 提升为应用成员，活到关闭；`SetFontSource` 只传观察指针。
  两行改动，改完即可用 `TDMB_FRAMES=12` + `CLEAN_EXIT=1` 验证并转为“已通过”。
- 引擎侧（可选加固）：文本管线若改为消费租约/带身份校验的字体句柄，
  可把该类错误从运行时崩溃变成初始化期拒绝。

## 7. 修复优先级与影响面

| 顺序 | 修复 | 改动面 | 立即收益 | 风险 |
| --- | --- | --- | --- | --- |
| 1 | `ECSContext::Close` 交换 `ClearEntities` / `ShutdownSystems` | 1 处顺序 | Physics01–04 全部恢复 | 中：需重跑宿主关闭与多世界台架 |
| 2 | 关闭前解绑退休时钟 + `TextureManager::Release` 先清时钟 | 2–3 处 | `LoadGeometry`、`LoadModel` 恢复 | 低 |
| 3 | `GeometryManager` 表加身份校验（存活令牌） | 类型 + 管理器 | `RenderToTextureColorDepth` 恢复，并为 D3 铺路 | 中 |
| 4 | `~RenderPass` 的 `alive` 身份复核 | 1 处 | `MaterialErrorFallback` 恢复 | 中 |
| 5 | `TextDrawMonoBitmap` 保存字体租约 | 示例 2 行 | 该示例转为可自动验证 | 极低 |

建议顺序即上表：1、2、5 可一次做完并回归；3、4 属于“销毁权威收敛”，
与本轮 D3 下一批是同一条工作线，应合并设计。

## 8. 对 D3 下一批的结论补充

原计划把“`Geometry` 析构私有化”列为下一步；本次分析表明**顺序要反过来**：

1. **先**建立 `Geometry` 的单一销毁权威（存活令牌 + 唯一 `Destroy` 入口，
   令牌由 `GeometryAssetTag` / `GeometryManagerTag` / 退休执行器持有）；
2. **再**让 `rm_geometry` / 注册表 `Clear()` 走该入口并校验身份；
3. **最后**才可能把 `~Geometry` 私有化——否则只会把现有的双重销毁
   从“运行时崩溃”变成“编译不过的多处调用点”。

`GeometryAssetRegistry::Clear()` 私有化的前置条件也已量化：`src/ecs/tests` 中
有 52 处 `Clear()` 调用（含几何/纹理/图元等注册表），需要先提供测试专用门面
（例如 `TestRegistryAccess` friend 或注入式清理回调），否则会连带改造大批台架。

`GeometryManager::Release()` 无法用“派生类降低可见性”收紧：它是 `GraphModule` 的
虚函数，通过基类指针调用依然生效。若要收紧，只能改成
**能力令牌 + 运行期准入**（`GraphModuleManager` 在调用前授予一次性令牌），
这属于需要单独评审的接口变更，不应与本次示例迁移混在一起。

## 9. 修复结果（2026-12-09）

按第 7 节优先级落地了前三项，每项独立提交：

| 提交 | 修复 | 涉及 |
| --- | --- | --- |
| `47b898254` | `ECSContext::Close` 先 `ClearEntities()`，再 `ShutdownSystems()` | `src/ecs/core/Context.cpp` |
| `444859321` | `TextureManager::Release`/析构先解绑退休时钟；取消后再排空一次 `pending_texture_deletes_` | `src/SceneGraph/module/TextureManager.cpp` |
| `254263795` | `TextDrawMonoBitmap` 的字体租约提升为应用成员 | `example/Text/TextDrawMonoBitmap.cpp` |

### 9.1 回归矩阵（Debug/x64，各 12 帧 + `<PREFIX>_CLEAN_EXIT=1`）

28 个受检示例，26 个达到 `exit 0 + status=Closed + No live objects`，无 `leaked objects`：

```text
BLSD IBLENV MBM FPLM PBRADV PBRM SSMS ATS RBB ASA SES RKP DWS GID GIMM
BLM RTT TDMB CIC CSM PHYS01 PHYS02 PHYS03 PHYS04  ……全部 exit=0 closed=5~6 live=1 leak=0
```

仍有两组未通过：

| 示例 | 现状 | 对应本文 |
| --- | --- | --- |
| `MaterialErrorFallback` | **已修复**（`53e422046`）：`exit 0` + `status=Closed` + `No live objects` | 第 5 节（管线重复登记） |
| `RenderToTextureColorDepth` | **已修复**（`example/Offscreen/RenderToTextureColorDepth.cpp` 不再 `gm->Add` 注册表几何） | 第 4 节（Geometry 多重权威） |

`LoadGeometry` / `LoadModel` 不再崩溃且到达 `status=Closed`，但残留 4 个 staging 对象：
两次被取消的在途上传各留下 1 个 `TransferSrcBuffer`（`VkBuffer` + `VkDeviceMemory`）。
纹理本体已被回收。

已在 `dbd217d3b` 修掉同一路线上的两个缺陷（关机拒绝分支交还任务所有权、
几何装载对未入队任务不误减 `pending`），但该 4 对象残留**仍未消失**，
说明另有发射点（疑似同步纹理装载路径的 `TransferSrcBuffer`），列为未结项。

### 9.2 回归台架

| 台架 | 结果 |
| --- | --- |
| `TestAppFrameworkClose` | 通过（宿主关闭/幂等/重入/初始化边界/共享池寿命） |
| `TestMultiWorldCloseGPU` | 55 项全部通过，跳过 0 项（真实设备） |
| `TestBufferHandleLifecycle` | 744 项全部通过 |
| `TestLifecycleCompileFence` | 编译期断言通过 |
| `check-example-lifecycle.ps1 -RequireZero` | 通过（示例树 0 命中） |
| `test-example-lifecycle-gate.ps1` | 通过（负例全部被拒） |

### 9.3 门禁矩阵（按缺陷产生路线定制，秒级）

| 门禁 | 层级 | 覆盖的缺陷路线 | 结果 |
| --- | --- | --- | --- |
| `TestLifecycleOrderInvariants` | L1 源码不变量 | ECS「实体先于系统」、纹理退休时钟先解绑、几何注册表所有权契约、**管线槽位唯一性**（登记前身份判据 + 析构去重）、RTCD 注册表几何 `Add` | 25 项通过 |
| `TestLifecycleCompileFence` | L1 编译期 | 所有权契约的编译期围栏 | 通过 |
| `TestTelemetryPublisherLifetime` | L2 纯 CPU | 遥测发布者行在对象析构后不再被 `PruneSafetySources` 二次销毁 | 16 项通过 |
| `TestPipelinePassTeardownGPU` | L3 单点 GPU | 通道获取/释放/析构的完整闭环（空通道形态） | 8 项通过 |
| `TestAppFrameworkClose` | L3 | 宿主关闭幂等/重入/初始化边界 | 通过 |
| `TestMultiWorldCloseGPU` | L3 | 多世界关闭 | 55 项通过 |
| `check-example-lifecycle.ps1 -RequireZero` | CI | 示例树生命周期违规候选 | 0 命中 |
| `test-example-lifecycle-gate.ps1` | CI | 门禁自身的负例自测 | 通过 |

策略结论：这类缺陷的暴露不必依赖复杂示例。L1（源码不变量）能在毫秒级抓住
「顺序/唯一性/所有权」这一类错误，且已用变异验证（改坏一行即变红）；
L2/L3 只用于必须驱动真机的少数据路径。

### 9.4 未结项拆解（2026-12-09 收尾分析）

#### A. `LoadGeometry` / `LoadModel` 的 4 对象 staging 残留 —— 已定位到发射点

泄漏报告补 `CreateAt` 归因后（`4fb1d881b`），4 个对象（2×`VkBuffer` + 2×`VkDeviceMemory`）
全部指向同一处：

```text
[LEAK] Name: TransferSrcBuffer CreateAt: ...\streaming\TextureStreamingSystem.cpp(500)
```

配合 staging 生命周期日志（临时插桩，已移除）可确认：

```text
create vk=0x165  → loaded vk=0x165        （成对出现 = 正常闭环）
create vk=0x167  → loaded vk=0x167
create vk=0x16F  → （无 loaded / failed / cancelled / reclaimed 任何终态）
create vk=0x171  → （同上）
```

即最后两副 Direct-to-Staging 映射缓冲是**关闭窗口内提交、随后没有任何终态回调**的请求：

1. `[CLOSE] 定帧正常退出请求` 之后，`TextureStreamingSystem::Update → AcquireOneFrame`
   仍会提交新的读盘请求（日志中确实出现在 clean-exit 之后又提交 #22/#23）；
2. `TextureStreamingSystem::Shutdown()` 只做三件事：`Release()` handler、断
   `committer`/`load_manager`/`tex_manager` 引用，**不排空也不取消在途请求**；
3. 在途请求持有一份 handler 引用（`AddRef` 在提交时），所以 `Release()` 不会销毁
   handler，`direct_all` 的析构兜底（会打 `in-flight staging buffer(s) reclaimed`）
   根本没有机会执行；
4. 读盘管理器随后被销毁/丢弃，不派发 `OnFileCancelled` ⇒ `TakeDirectBuffer` 也不会发生。

对比：`GeometryStreamingSystem::Shutdown()` 会先 `Update()` 自旋排空（上限 3000 次）
再放弃，所以几何直写路径不会残留这一对。

修复方向（三条，按建议优先级）：

1. `TextureStreamingSystem::Shutdown` 先取消本系统提交的全部在途读盘请求
   （`load_manager->Cancel(id)` 一类入口），让 `OnFileCancelled` 走正常回收；
2. 若管理器不提供取消，就在 Shutdown 里自旋 `Update()` 排空（与几何系统同款），
   设上限并留下可归因日志；
3. 兜底：Shutdown 主动遍历 handler 的 `direct_all` 回收，而不是等析构。
   —— 该兜底必须在 `load_manager` 仍存活时执行，否则缓冲销毁会打到已死设备。

#### B. `Geometry` 单一销毁权威（第 4、8 节，结构性问题）

`Geometry` 目前有 8 条销毁权威，`GeometryManager::Release(Geometry*)` 只减引用计数、
不出表、不删除。RTCD 的崩溃已通过「不再把注册表几何交给 `GeometryManager`」消除，
但**机制上仍不唯一**：新增任何一条 `delete geometry` 都可能重开同类缺陷。
彻底的路径是「存活令牌 + 唯一 `Destroy` 入口」，这属于 R4/R5 的公共基础设施改造，
不宜在示例层继续打补丁。

#### C. 门禁覆盖缺口

`TestPipelinePassTeardownGPU` 当前只覆盖空通道形态；要覆盖「同一 `VkPipeline`
被两个 `ShaderProgram` 请求」这一真实触发条件，需要在门禁里现编两套等价 stage 的
程序（两份 SPIR-V 或同一 stage 的不同 program id），属于下一轮门禁升级项。
在此之前，`53e422046` 的不变量由 L1 源码门禁守住（已做变异验证）。

#### D. 已修但需要复核的契约

`4fb1d881b` 发现并修掉了一处由 `dbd217d3b` 引入的隐患：Direct-to-Staging 纹理路径
把调用方预分配的映射缓冲放进 `tci->buffer`，入队返回 0 时**调用方会自行 delete**；
若队列在拒绝分支顺手删除 `tci->buffer`，就是双重释放。现在该类任务带
`staging_reclaimed_by_caller_on_reject`，拒绝时先摘链再销毁任务。
回归：`LoadGeometry`、`MaterialErrorFallback` 均 `exit 0` + `status=Closed`。

