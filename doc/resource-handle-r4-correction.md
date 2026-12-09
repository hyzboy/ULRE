# R4 基线更正：撤回过度声明的完成证据（rh4-correct-baseline）

本文记录 2026-12 静态复核的结论：`rh4-decouple-identity`、`rh4-decouple-factories`、
`rh4-decouple-access` 三步**没有达到各自验收条款的要求**，其证据文件已标记
`status: "withdrawn"`，任务图状态改为 `partial`。同时补齐门禁此前无法表达的
「结论可撤回」语义。

相关：`doc/resource-handle-handoff.md`（接手背景）、
`doc/resource-handle-evidence-gate.md`（门禁规则）、
`doc/resource-handle-task-graph.json`（权威任务图）。

## 1. 为什么已完成的任务其实是部分实现

三步证据都通过了当时的门禁：提交存在且是 HEAD 祖先、source 与提交一致、构建时间不早于
源码改动、测试命令可照抄复现且 `exit_code=0`。但门禁校验的是**证据完整性与可复现性**，
不是**验收条款是否被语义满足**。缺的是三类交叉核验：

1. 声称的验收结论没有对照被测代码逐条复核（例如「版本身份参与判定」这句话是否有实现支撑）；
2. 「零回归」只看了测试退出码，没有看测试是否真的覆盖了该结论；
3. 原始日志（`logs/`）不在版本库内（`.gitignore` 第 2 行 = `*.log`），任何「日志显示
   0 failed」的表述在当前工作副本上都无法复核。

因此本轮不修改历史提交，而是让历史结论可追溯地失效：证据文件保留原文并追加更正，
任务图与门禁拒绝「把撤回过的证据当成已满足依赖」。

## 2. 逐条更正

完整字段见三份证据文件的 `corrections[]`（每条含 `scope` / `verdict` / `basis` / `required`）。
下面按结论摘要，代码位置为复核时的工作副本。

### 2.1 `rh4-decouple-identity`（句柄与身份解耦）→ partial

| 原结论 | 复核结论 | 依据 |
| :--- | :--- | :--- |
| 绑定身份复核不再解引用载荷裸指针 | 不成立 | `inc/hgl/vk/buffer/BufferView.h:132-138` 的 `IsBindingValid()` 只判 `bound_owner_id != 0` 与 `bound_liveness_.lock()` 是否非空 |
| 同址重建（ABA）被判失效 | 不成立 | 同上，判定未使用 `bound_version`；`src/Vulkan/buffer/BufferView.cpp:26` 把 `bound_owner_id` 取为 `GetUniqueID()`，活载荷下恒非零 |
| 未登记数据源没有可依赖的版本身份 | 不成立 | 未走登记路径时 `bound_version` 保持 0，无任何一致性检查 |
| 视图交出指针前复核存活 | 不成立 | `BufferView.h:141-147` 仍返回裸指针，无存活断言 |
| 句柄绑定已打通生产路径 | 不成立 | `BindHandle`（定义在 `BufferOwner.h:142`）全仓唯一调用点是 `src/ecs/tests/TestBufferHandleLifecycle.cpp:133`；`src/SceneGraph/module/BufferManager.cpp:72-113` 的注册事务（`ReserveSlotCapacityForRegistration` / `ReserveRegistration` / `CommitRegistration`）从不回填句柄 |
| `BufferLiveness` 提供生命周期租约 | 不成立 | `BufferOwner.h:22-24` 是空标记结构，`:112` 直接 `new`，`src/Vulkan/buffer/BufferOwner.cpp` 在析构函数体内 `delete`；它只是弱引用的目标，不是租约，也无法阻止释放 |
| 令牌铸造覆盖全部构造路径 | 部分成立 | 头文件内构造路径已收口，但因生产侧不绑定，铸造出的句柄没有被任何消费者持有 |

因此该任务只保留「头文件层身份字段与令牌接口成形」这一部分成果；真正的句柄传播由
`rh4-buffer-access-contract` 起的缓冲家族解耦链承担，并且它现在显式依赖
`rh4-weakptr-fix`（见 §2.4 与 §3）。
本节七项缺口的关闭过程与实测证据见 §7，该任务状态据此回到 done。

### 2.2 `rh4-decouple-factories`（工厂收敛）→ partial

| 原结论 | 复核结论 | 依据 |
| :--- | :--- | :--- |
| VAB usage 收敛为唯一口径 | 部分成立 | usage 归一口径已改，但工厂产出仍不回填句柄，消费端仍取裸指针（承接 §2.1 的 `BindHandle` 结论） |
| staged 分支漏写 usage 的真实缺陷已修 | 部分成立 | 该分支的 usage 写入已补齐，但缺少能区分「写入」与「生效」的断言，回归仍由同一段自证代码承担 |
| 不再重复追踪同一份分配 | 部分成立 | 去重逻辑存在，但生命周期仍由拥有者手工 `new/delete` 管理，与 `GenerationalSlotMap.h`、`ResourceControlStore.h` 声明的单线程／拥有者线程契约绑定，未做线程边界验证 |
| 调试名不再取载荷指针值 | 成立 | 调试名改用稳定标识来源 |
| 创建宏先判空再解引用 | 部分成立 | 判空已加，但失败路径与成功路径共用同一出参，无法区分「未创建」与「创建后被释放」 |

### 2.3 `rh4-decouple-access`（访问层解耦）→ partial

| 原结论 | 复核结论 | 依据 |
| :--- | :--- | :--- |
| 长期保存的 BDA 不再是无来源裸数值 | 部分成立 | `inc/hgl/vk/buffer/BufferAccess.h:44/47` 的 `BufferAddress` 已具名，但 `Resolve()` 返回裸值，`IsValid()` 只 lock 弱引用，不含版本判定 |
| 长期保存的映射指针同样自校验 | 部分成立 | 同上，`:88/91` 的 `MappedWindow` 与 `BufferAddress` 共用同一弱引用判定 |
| 同址重建不得让旧值静默命中 | 不成立 | 两条 `Resolve()` 路径均无版本比较；且 `BufferAddress` / `MappedWindow` 在生产代码里**零消费者**，结论没有承载对象 |
| 存活判定与版本判定分工明确 | 部分成立 | 分工在注释中成立，实现上 `IsValid()` 只有存活判定 |
| 类型化视图交出指针前复核存活 | 不成立 | `TypedArrayView.h:294` 的 `IsValid()` 含 `IsOwnerAlive()`，但 `:310-311` 的 `operator->()` 不复核；`:51/65/74/83` 只比较缓存指针边界 |

### 2.4 基础设施缺陷：HGL `WeakPtr` 弱计数

`CMCore/inc/hgl/type/Smart.h:365-372` 的 `inc_ref_weak(const SelfClass&)` 在重新绑定目标时
释放的是**强**引用计数，而不是调用 `unref_weak()`（正确接口见同文件 `:77`、`:139`）。
该问题在 `scripts/ci/evidence/rh2-dependencies.json` 的 notes 中早有记录（当时记为
`:366-374`），但未被提升为独立任务，导致所有把 `WeakPtr` 当作保活／判活原语的结论
都建立在一个计数可能错乱的底座上。

修正做法：新增 `rh4-weakptr-fix` 并插在 `rh4-decouple-identity` **之前**。它改的是
`CMCore` 基础层，影响面覆盖全部资源类型，按会话计划的停止条件需先取得授权再动手。

#### 2.4.1 已核实的可达调用点（把该缺陷从「测试可靠性问题」升级为「生产内存安全问题」）

错误语义是：**清理或改绑一个弱引用，实际做了一次强引用释放**
（`_Smart::inc_ref_weak` 调 `unref()` 而非 `unref_weak()`，`Smart.h:365-372`）。
生产代码里存在以下几类可重复触发它的入口：

| 调用点 | 触发方式 | 说明 |
| :--- | :--- | :--- |
| `inc/hgl/vk/buffer/ArrayView.h:123 Bind()` | 同一视图改绑另一个数据源 | 注释即「视图可反复指向不同 buffer/段」，旧目标的控制块被强减 |
| `inc/hgl/vk/buffer/ArrayView.h:150`、`StructView.h:135` | 移动赋值里先 `SetBuffer(nullptr)` | 落到 `BufferView.cpp:28` 的空分支赋值，已绑定时即错误强减 |
| `inc/hgl/vk/buffer/BufferView.h:64-83 MoveFrom()` | 移动后清空源视图的 `bound_liveness_` | `:83` 用空 `WeakPtr` 覆盖活弱引用，走同一错误路径 |
| `inc/hgl/core/GenerationalSlotMap.h:177-188 BindReleaseContext()` | 传 `nullptr` 解绑或改绑另一 store | 释放上下文存储被提前强减，属 rh2 关闭租约基建 |

以 `BufferLiveness` 为例的后果链（唯一强持有者是 owner 自己，`BufferOwner.h:112`）。
错误 `unref()` 把强计数从 1 减到 0 → `RefCount::unref`（`Smart.h:59-68`）调用
`SmartData::Delete()`，而 `Delete()` 用的 `SAFE_CLEAR`（`CMCoreType/inc/hgl/Macro.h:13-19`）
会 `delete` 对象并把它置空。以下四条已由独立实测程序证实（方法与输出见
`§2.4.2`）：

①**被引用对象提前析构**——owner 仍自认为持有时，对象已被 `delete`，
`owner.get()` 变为 `nullptr`；任何别处保存的该对象裸指针或由其派生的状态同时悬垂。
②**假失效**——`lock()`（`Smart.h:203-212`）以 `count<=0||!data` 判失败、`valid()`
因 `data==nullptr` 判失败，所有视图都认为「owner 已退休」，而 owner 与真实资源都还活着。
③**控制块永久泄漏**——`unref()` 只在 `weak==0` 时才 `delete this`，而此刻 `weak>=1`，
于是控制块留在 `count==0 / weak>=1` 的状态；视图随后释放弱引用时
`unref_weak()`（`Smart.h:88-102`）看到的已是**别的**控制块，旧块再也无人归还，永不释放。
④**计数被写成非法值**——owner 自己的 `~SharedPtr` 之后仍对那块控制块 `unref()`，
`fetch_sub` 把 `count` 从 0 减到 -1（实测未发生二次 `Delete()`，但强计数已不可能再正确）。

另有两种更隐蔽的形态：若改绑时还存在由 `lock()` 得到的活强引用（`count>1`），
错误强减不会立刻析构对象，只表现为「凭空少了一次强引用」；
若同一弱引用被反复改绑同一个目标，`if(sd==sc.sd)return` 的短路会掩盖缺陷，
只在换目标或清空时暴露。
`GetLiveness()`（`BufferOwner.h:161`）返回的即该弱引用。

影响面可被少数回归测试覆盖：`inc/` 与 `src/` 内 `WeakPtr<` / `WeakArray<` 共 9 处、
分属 5 个文件；`inc/hgl/core/ResourceDependencyGraph.h:127` 已因该缺陷放弃用 `WeakPtr`
做图信标，改用共同强引用的 Cookie。这说明修复本身是收敛的，但**在修复前不应新增任何
以 `WeakPtr` 为保活／判活依据的设计**，否则会把错误底座扩散到更多家族。

#### 2.4.2 实测复现方法与输出（不依赖引擎构建）

复现只需 `CMCore` 的头文件，不必链接引擎，任何审核者都能就地重跑：

```
cl /nologo /EHsc /std:c++20 /I <repo>\CMCore\inc /I <repo>\CMCoreType\inc repro.cpp
```

实测程序为会话侧临时文件（未入库），共三段，各自结论如下。

**（1）逐步定位**：`SharedPtr A/B` → `WeakPtr v(A)` → `v.lock()` → 释放升级结果 →
`v = WeakPtr(B)`。前四步全部正常，只有最后一步改绑产生异常：

```
3) WeakPtr view(owner_a)   // 首次绑定
   owner_a.get()=0000023110BFBFA0  alive=2
4) SharedPtr up = view.lock()   // 弱升级强
   up.get()=0000023110BFBFA0  owner_a.get()=0000023110BFBFA0  alive=2
5) 释放 up
   owner_a.get()=0000023110BFBFA0  alive=2
6) view = WeakPtr(owner_b)  // 改绑
    -dtor Probe (alive=1)
   owner_a.get()=0000000000000000  owner_b.get()=0000023110BFB0A0  alive=1
```

即：A 仍被 `SharedPtr` 强持有时，仅因一个弱引用换目标就被析构，`get()` 同时变空。

**（2）改绑与清空两条路径**都复现同一结果（清空即生产里的
`ArrayView/StructView` 移动赋值里的 `SetBuffer(nullptr)`）：

```
[改绑到另一对象] 重绑后 A 被销毁(owner_a 变空)=1  B 存活=1
[清空绑定]       重绑后 A 被销毁(owner_a 变空)=1  B 存活=1
```

**（3）控制块生命周期**：拦截全局 `operator new/delete`，按
`sizeof(SmartData<T>)==24` 识别控制块。改绑时被释放的是**被管对象**（`Probe A`，4 字节），
不是控制块；此后直到程序结束，A 的控制块 `#0` 再未被释放（泄漏），
而 B 的控制块 `#1` 在 `owner_b` 析构时按正常路径释放：

```
C) view = WeakPtr(owner_b)  改绑（错误强减发生处）
    [块] delete 其它内存 @00000202637EBFA0        // 这是 Probe A 本身
   改绑后 owner_a->get()=0000000000000000  (预期仍是 00000202637EBFA0)
E) 现在销毁 owner_a ...
   观测到已被 delete 的控制块数：0 / 2             // A 的控制块仍在“活”列表里
    [块] delete SmartData @00000202637E8710 (#1)   // 只有 B 的块正常释放
```

A 的控制块因此停在 `count==0 / weak>=1` 的非法状态（对应 §2.4.1 的 ①③）。
未复现崩溃，因为该形态表现为提前析构与泄漏；对象被提前 `delete` 后，
任何其它持有者继续访问即悬垂，是否当场崩溃取决于堆是否复用，**不能以「没崩」为无罪**。

> 顺带记一条与本缺陷无关但会影响后续测试设计的事实：`SharedPtr` 的拷贝构造与
> 拷贝赋值走 `inc_ref`（`Smart.h:305-309`、`:472-476`），语义正确；
> 而 `_Smart` 基类的拷贝构造用的是 `set(st.get())`（`:305-309`），
> 会另建控制块。当前所有派生类的拷贝构造都显式先 `SuperClass()` 再 `operator=`，
> 因此没有被基类那条路径误用的现场；修复弱计数时不要顺手改这条，以免牵连面扩大。

## 3. 更正后的执行链

```
rh4-correct-baseline（本文 + 任务图 + 门禁）
  -> rh4-weakptr-fix
    -> rh4-decouple-identity（partial -> done）
      -> rh4-buffer-access-contract
        -> rh4-buffer-family-ibo -> rh4-buffer-family-vab -> rh4-buffer-family-device
          -> rh4-buffer-family-device-access -> rh4-buffer-family-device-consumers
            -> rh4-buffer-family-indirect
              -> rh4-buffer-consumer-migration -> rh4-buffer-consumer-asset -> rh4-buffer-consumer-audit
                -> rh4-decouple-retirement
                  -> rh4-buffer-refs / rh4-reference-gate / rh7-buffer-retire
```

**2026-12-05 预检后的拆分（偏差 1）**：`rh4-buffer-family-device` 原先一步跨三类改动
（改工厂返回类型、改设备层访问面、改全部消费者），与「每步独立提交、单步可审阅」的纪律不符。
量化依据（HEAD `cbeeff22d`，排除 `Tools/`）：`DeviceBuffer *` 出现 148 处 / 29 个文件，
其中 `inc/hgl/vk/VKDevice.h` 单文件 39 处、`inc/hgl/ecs/support/cull/GPUCullSystem.h` 28 处、
`TextureStreamingSystem.cpp` 与 `GeometryStreamingSystem.cpp` 各 13 处。
现按三条独立提交拆开：

1. `rh4-buffer-family-device`：`BUFFER_MANAGER_CREATE_FUNC` 宏（`inc/hgl/graph/module/BufferManager.h:155-156`）
   与 `src/Vulkan/buffer/DeviceBufferFactory.cpp` 的工厂返回 `BufferHandle`，含注册与失败回滚；
2. `rh4-buffer-family-device-access`：设备层访问面（`VKDevice` 的 `GetDeviceBuffer` 族、
   `IGPUBuffer*` / 裸地址出口按 §2.3 的判据收敛）；
3. `rh4-buffer-family-device-consumers`：消费者迁移（cull / cluster-cut / texture & geometry streaming /
   `WorldGPUResources` 等对裸 `DeviceBuffer *` 的直接持有与跨帧缓存）。

步骤 2 与步骤 3 要改引擎基础层头文件（`inc/hgl/vk/**`、`inc/hgl/ecs/support/**`），
按会话纪律**开工前须再次取得明确授权**；本仓库对 `CMCore`/`CMCoreType`/`CMMath` 的既有授权不覆盖这些路径。

**2026-12-05 预检后的拆分（偏差 2）**：`rh4-buffer-consumer-migration` 原先一步覆盖全部消费者迁移，
实测面过宽——计划项 6 点名的地址类缓存就跨 40 个文件，另有 `GetWindowData` 12 处 / 4 文件、
`Bindless|bindless` 270 处 / 66 文件、`bda|AddressKHR` 164 处 / 71 文件（HEAD `cbeeff22d`，排除 `Tools/`）。
现按三条独立提交拆开，`rh4-buffer-consumer-migration` 保留为第一条（已撤回证据的 `superseded_by` 引用不受影响）：

1. `rh4-buffer-consumer-migration`：**地址类长期缓存**换型——`RootAddressPush`、
   `GlobalSSBOBufferRegistry`、`ActiveRowPool`、`storage/*` 内跨帧保存的裸 `uint64_t` 地址
   改为 `BufferAddress` / `MappedWindow`（§2.3 判据的落点）；
2. `rh4-buffer-consumer-asset`：**资产与几何消费者**——纹理 / 网格 / 实例装配等对 `BufferView`、
   `GetWindowData()`、裸 `DeviceBuffer *` 的持有与传递；
3. `rh4-buffer-consumer-audit`：**回归与残留扫描**——跑全量 `ctest -L resource_handle` 与双配置构建，
   并用可复现命令证明残留裸地址 / 裸窗口指针为空（按实际判据把
   `git grep -n "GetWindowData" -- src inc` 一类的扫描收窄到空集）。

下游 `rh4-decouple-factories`、`rh4-decouple-access`、`rh4-decouple-retirement` 的前置
已从 `rh4-buffer-consumer-migration` 改为 `rh4-buffer-consumer-audit`：三项解耦的验收必须以
「消费者全部迁移完且残留扫描为空」为依据，而不是只改完第一批缓存。
两次拆分后任务图为 **131 节点 / 520 边 / 推送依赖 130**，
`scripts/ci/test-resource-task-evidence.ps1` 的 G1 常量与必需边同步更新。

**身份判据（偏差 3 更正）**：`rh4-decouple-identity` 的验收判据以缓冲槽表的
**登记状态 + 槽位 index + generation**（辅以 `BufferOwner::GetUniqueID()`，
`inc/hgl/vk/buffer/BufferOwner.h:164`；`:29-31` 的注释说明用途集合按 `(owner_id, generation)`
认资源）为准，家族区分走 `BufferOwner::GetBufferKind()`（`:138`）。原因：`BufferSlotMap` / `BufferBorrow`
（`inc/hgl/vk/VertexBufferAllocator.h:16-27`）按设计就是 VAB / IBO / DeviceBuffer / Indirect
**共用的单一表**，该处注释给出了理由（跨家族借用与退休需要同一张代际表）。
因此 R4 任何步骤**不得**为缓冲新增「每家族一个域」「按域校验」这类概念——那是范围扩大，
且会造出第二套身份权威。引擎里已有的 `ResourceDomainPolicy` 与 `slots->GetDomain()`
服务于退休环 / 台账（`ResourceRetirementRing`、`Ledger::Destroy` 的 CPU-only 取证），
与缓冲表无关，不得借用为缓冲身份判据。

**STL 约束**：这些缓冲头文件现存 `std::source_location` 默认参数（13 个文件：
`inc/hgl/graph/module/BufferManager.h` 15 处、`inc/hgl/vk/VKDevice.h` 71 处、
`inc/hgl/vk/VertexBufferAllocator.h` 5 处等），属既有事实，不在 R4 范围内整改；
但按项目规范（除 `src/Tools/TexConv` 外禁用 STL），**R4 新增或改写的代码不得再引入
`std::source_location` 或任何 STL 类型 / 头文件**。若要把调用点改为引擎自有的调用位置类型，
须另立一步并取得基础层授权，不能夹带在家族迁移提交里。

原先存在的反向依赖 `rh4-decouple-retirement -> rh4-buffer-refs`（退休要等引用治理完成，
而引用治理又等退休）已删除，改为 `rh4-buffer-refs -> rh4-decouple-retirement`：
先把保活原语（`inc/hgl/core/ResourceBorrow.h`、
`inc/hgl/vk/ResourceRetirementRing.h` 的 `RetireDetailed`）接成唯一的退休路径，再清理裸引用。

## 4. 门禁为此新增的能力

见 `doc/resource-handle-evidence-gate.md`。要点：

- 证据文件支持 `status`（`done` / `withdrawn` / `partial`）与 `withdrawn_at` /
  `withdrawn_reason` / `superseded_by[]` / `corrections[]`（`scope` / `verdict` /
  `basis` / `required`）；`withdrawn`、`partial` 一律拒绝作为完成证据，
  `corrections` 非空却标 `done` 同样拒绝。
- 权威任务图节点支持 `status`（`planned` / `partial` / `withdrawn` / `done` / `blocked`）；
  证据自报完成时，若图内该节点（或其前置节点）状态非法或非 done，直接拒绝——
  **证据不得单方面声明完成**。
- 前置的约定路径证据文件若为非 done，即使证据把 `evidence` 字段写成提交引用也拒绝，
  堵住「把撤回过的证据改写成 commit 引用」这条路。
- 自测新增 P8、N50-N58 与 G1/G2 两组任务图核验（含环、悬空依赖、重复 id、
  图与证据矛盾等合成反例），证明上述检查不是空转。
- 占位符判定不再把紧跟标识符的尖括号当作待填占位符：C++ 模板类型名
  （如 `hgl::SharedPtr<BufferLiveness>`、`BufferHandle<BufferTag>`）是具体类型，
  而本仓库的更正说明与验收证据无法避免书写模板名；独立尖括号（`<cfg>`、
  `<每个目标>`）仍然拒绝。由 P9（模板名放行）/N58（空格后的尖括号仍拒绝）两侧覆盖。

## 5. 尚未解决

- 三份被撤回证据对应的实现需要按 §2 的 `required` 字段重做并重新采集证据；
  在重做完成前，`rh4-decouple-*` 在任务图中保持 `partial`。
- `rh4-weakptr-fix` 已按 §2.4.1 的可达调用点与 §2.4.2 的实测复现确认为
  **生产内存安全缺陷**（触发入口含
  `ArrayView::Bind` / `SetBuffer(nullptr)` / `MoveFrom` / `BindReleaseContext`）。
  修复点在 `CMCore/inc/hgl/type/Smart.h`，属基础层，原先**等待授权**；
  授权已给出（允许改 `CMCore` / `CMCoreType` / `CMMath`），
  按「先写必然失败的回归用例、再改库」的顺序执行完毕，记录见 §6；
  任务图中该节点已置 `done`，`rh4-decouple-identity` 可据此开工。
- 任务图尚未编码 plan 里「R4 内部执行次序」那条链：
  `rh4-texture-owner`、`rh4-geometry-owner`、`rh4-model-owner`、`rh4-recipe-owner`、
  `rh4-render-pass`、`rh4-sampler-refs`、`rh4-shader-program`、`rh4-font-owner`
  这 8 个节点在图里只挂 `rh2-dependencies` / `rh2-registry-commit` / `rhp-gate`
  三个公共前置，任何人（或任何自动化）按图取「就绪集合」时都能绕过
  `rh4-buffer-refs` 直接开工。本轮只在会话侧依赖表里补齐了该次序，**没有改图**，
  原因见下一条；改图需要单独一步与授权。
- 结构性问题：**图的精确计数被写进了已提交证据与自测断言**。自测 G1 用
  `-WantNodes 127 -WantEdges 500 -WantPushDeps 126` 硬性断言，
  `scripts/ci/evidence/rh4-correct-baseline.json` 的 `:49`、`:54`、`:78` 三处也记录了
  同一组数字（外加「40 份证据」）。两个脚本都不校验节点字段集合，因此加边本身不会
  被 schema 拒绝——但**任何后续的加边/加节点都会让一个已完成步骤的证据立刻与仓库现状不符**，
  要么改动该证据（违背「证据描述其声明提交时的状态」），要么留下过期数字。
  可选方向：把 G1 的精确计数改为「单调不减」断言；或让 G1 从图自身推导期望值、
  只校验无环与无悬空依赖；或在证据里把数字明确限定为「本步骤提交时的快照」，
  并要求每次改图在同一步骤内追加一条更正说明。未定案前不做改图操作。
- 历史 `done` 证据的「验收语义」并未逐条重测。本轮把语义复核列为对应任务重做时的
  必做项，而不是追溯性地推翻全部历史证据。
- 线程/锁/原子等**前置构建块**的可复用性按什么时间戳认定：本轮沿用
  `scripts/ci/evidence/rh2-dependencies.json` 记录的构建与测试（config=`build`、
  `exit_code=0`、`verified_at=2026-12-04T16:52:07`，含 `TestResourceHandleCore`）作为
  `hgl::Thread`、`hgl::MutexLock`、`hgl::atom` 在当前 HEAD 可用的依据；该记录的提交
  `0ab95f45c` 是 HEAD 祖先，`rhp-gate.json` 的 `notes` 也确认测试可执行文件位于
  `build\out\`。门禁的时效规则以**证据自身声明的提交**为基准
  （`git log -1 <commit> -- 源文件`），后续提交再改动同一批文件不会把该证据判为过期，
  因此这类跨步骤引用可以通过。**本步骤不把它当作新证据**：只要后续改动触及
  `CMCore/inc/hgl/**` 或上述原语，对应步骤必须重新构建并重跑测试后再引用。
- `logs/` 不在版本库内，历史证据中的「日志显示 …」一律视为**不可复核**；本轮只补充了
  声明，未新增「log 文件必须存在」这条规则——它会误杀全部使用 `logs/` 表述的历史证据。
  若要让证据真正可复核，需先决定把日志入库还是改用仓库内短摘要文件（延后到 R4 之后决策）。
- **门禁不支持子模组交付**（本步新发现）。`sources` 的五项核验里，
  `git cat-file -e <commit>:<source>` 对 gitlink 必然失败（gitlink 指向的 commit 对象只存在于
  `.git/modules/<name>`，不在父仓对象库），因此子模组内部路径与 gitlink 本身都无法作为
  `sources` 声明；父仓能声明的只有普通文件，子模组提交号只能落在 `notes` 里，
  等于「证据无法机械地钉住基础库改动」。可选方向：给证据 schema 增加
  `submodule_changes` 字段（`submodule` / `commit` / `files` / `pattern`），
  并在门禁内用 `git -C <submodule>` 与 `git rev-parse <commit>:<path>` 核对父仓指针，
  同时给自测补一组正/负例。本步先用独立脚本 `scripts/ci/verify-submodule-commit.ps1` 顶上，
  未改门禁（改门禁属基础功能变动，需单独授权）。
- 因 `CMCore/inc/hgl/**` 不在门禁「改公共头需双配置证据」的匹配范围内
  （正则只覆盖 `^inc/hgl/(core|vk|ecs|math)/`），子模组内的头改动不会被要求 `build-bridge` 证据；
  本步按精神自行补做了（见 §6.6），但规则应把 `CMCore/inc/**` 一并纳入。
- `rh0-tool-source`（外部工具源码缺失）仍是 `rh11-push-remotes` 的阻塞项。

---

## 6. `rh4-weakptr-fix` 执行记录

### 6.1 授权与顺序

用户授权修改 `CMCore` / `CMCoreType` / `CMMath` 基础层后，本步严格按
§5 原计划的两段式执行：**先提交必然失败的回归用例，再改库**。
两步各自独立成提交，因此任何人都能用同一份用例在修复前的提交上复现失败。

| 提交 | 内容 | 实测 |
|---|---|---|
| `7cdf2bd80` | 新增 `src/ecs/tests/TestSmartWeakRebind.cpp`（W1–W9，51 项断言）与其 CMake/ctest 注册 | 在**未修改**的 `Smart.h` 上构建运行：**29 项通过 / 22 项失败**，`exit=1`，`ctest` 判定 `Failed` |
| `0a7f37f92`（`CMCore` 子模组内） | 子模组 `master` 分支上的 `inc/hgl/type/Smart.h` 单行语义修正；ULRE 侧提交 gitlink 指针 | 同一用例：**51 项全部通过**，`exit=0` |

回归用例纯 CPU、不依赖设备与文件系统，失败信息按组编号可直接对照 §2.4.1 的四条后果。
其中 W1 / W4 / W5 / W7 四组是**修复前后都通过**的护栏（首次绑定、同目标重复绑定、
`lock()` 升级、析构释放），用于证明失败不是「弱引用一直不可用」，而只在**换目标与清空**时出现。

### 6.2 修复本体

`_Smart::inc_ref_weak`（`Smart.h:365`）在改绑前释放旧目标时调用的是**强**释放
`unref()`（`:352` → `sd->unref()`），改为弱释放 `unref_weak()`（`:378` → `sd->unref_weak()`）。
其余逻辑不变，函数签名与所有调用点均未改动。

影响面经逐一核对后确认收敛：`inc_ref_weak(const SelfClass&)` 只有 4 个调用点，
全部是弱持有者的赋值——`WeakPtr::operator=(const SharedPtr&)`（`:564`）、
`WeakPtr::operator=(const WeakPtr&)`（`:570`）、
`WeakArray::operator=` 两处（`:606`、`:612`）。
强持有者的弱升级路径不走该函数：`SharedPtr::operator=(const WeakPtr&)` 经
`try_lock_from_weak`（`:393`，内部 `unref()` 对强持有者本就是正确语义），
`SharedArray::operator=(const WeakPtr&)`（`:526`）同理；
`WeakPtr` / `WeakArray` 的析构函数（`:557`、`:599`）一直调用 `unref_weak()`，因此原本正确。
这解释了为什么缺陷只在改绑与清空两条路径上出现。

同族但**本步有意未改**的三处，避免把基础层改动扩散到不可控范围（记录在 §2.4.2 末注与下条）：

- `SharedArray::operator=(const WeakPtr<T>&)`（`:526`）用 `WeakPtr<T>` 的块类型去升级数组块，类型不匹配；
- `_Smart(const SelfClass&)`（`:305-309`）拷贝构造走 `set(st.get())` 会另建控制块；
- `SharedPtr::operator=(const WeakPtr<T>&)`（`:478`）的弱→强→弱往返在当前实现下依赖 `data` 指针相等而成立。

三处均无生产调用现场，改动收益低、牵连面广，留给后续按实际需要的步骤单独处理。

### 6.3 顺带实测到的两条与本修复无关的既有缺陷

排查「修复后 `ctest -L resource_handle` 仍有 1 项失败」时定位到根因，分类如下，
两者都**不是** `Smart.h` 改动引起的：

1. **`TestBufferHandleLifecycle` 的 ctest 注册缺少工作目录**。
   该测试的 BO-11/12/13/15/16 用 `hgl::io::OpenFileInputStream` 按仓库相对路径读源文件，
   断言文案本身就写着「从仓库根运行本测试」，但 `src/ecs/CMakeLists.txt` 的
   `add_test(NAME TestBufferHandleLifecycle ...)` 没有 `WORKING_DIRECTORY`，
   于是 ctest 以构建目录为工作目录运行它。实测对照：

   - 从 `E:\ULRE` 直接运行可执行文件：**286 项全部通过**，`exit=0`；
   - 从 `E:\ULRE\build` 直接运行同一可执行文件：**217 项通过 / 5 项失败**，`exit=1`，
     失败的正是那 5 条源码可读性断言（`打开文件: ... 结果: 失败`）。

   失败集合与 cwd 完全对应、与弱引用语义无关。已按文件内既有惯例补
   `WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}`（同文件 `:1016` 等处的写法），单独成提交。
2. **`TestTextureArraySpec` 是一条早已失效的断言**。
   它在 ctest 下失败，且**从仓库根直接运行也失败**：读不到
   `example/Material/PBRSpheres.cpp`，而该路径在 git 历史中从未存在过
   （`git log -- example/Material/PBRSpheres.cpp` 无记录，`example/Material/` 下实际是
   `PBRMeshTextureArrayGrid.cpp` 等文件）。因此它与工作目录无关，属测试自身的过期引用，
   未在本步处理，归属 texture 家族（`rh4-texture-owner`）时一并更正。

> 结论：本步之后 `ctest -L resource_handle` 应为 24/24 通过。若仍有失败，
> 先用「从仓库根直跑同一 exe」区分「注册缺工作目录 / 过期源码引用」与真实语义回归，
> 不要直接归因于基础层改动。

### 6.4 提交形态：`CMCore` 是子模组

本步改的 `Smart.h` 不在 ULRE 仓内，而在 `CMCore` 子模组
（`.gitmodules` → `https://git.hyzgame.com/hyzboy/CMCore.git`，本地另配 `github` 远端，分支 `master`）。
提交因此分成两层：

| 层 | 提交 | 内容 |
|---|---|---|
| 子模组 | `0a7f37f92` | `inc/hgl/type/Smart.h` 的 `inc_ref_weak` 语义修正 |
| ULRE | 本步实现提交 | `CMCore` gitlink 指针 + `scripts/ci/verify-submodule-commit.ps1` + 本文与任务图状态；ctest 注册修正、构建与测试契约修正各自独立成提交（见 §6.3、§6.5），证据文件再后一提交入库 |

这修正了两条此前隐含的假设：

1. **证据口径**：子模组内部路径**和 gitlink 本身都无法作为证据 `sources`**。
   门禁要求 `git cat-file -e <commit>:<source>` 成功，而 gitlink 指向的是子模组仓库里的
   commit 对象，父仓对象库中并不存在——实测 `git cat-file -e HEAD:CMCore` 返回 1
   （`git rev-parse HEAD:CMCore` 与 `git ls-tree HEAD CMCore` 却能正常解析）。
   原先设想的「把 gitlink 项 `CMCore` 写进 `sources`」因此不成立，本步改用两层口径：
   `sources` 只声明父仓可见的普通文件，子模组提交号与内部文件路径写进 `notes`，
   并新增 `scripts/ci/verify-submodule-commit.ps1` 把「指针是否真被推进、推进到的提交
   是否真含该改动」变成一条可复现的测试记录（四步核对：gitlink 存在 → 子模组提交存在
   且为当前 HEAD → 父仓 gitlink 值等于该提交 → 该提交的 diff 确实改了声明文件并含指定特征）。
   该脚本对**尚未推进指针**的状态会如实报 FAIL（实测：`gitlink(5e1ce7c) != 提交(0a7f37f)`），
   因此它不是为通过而写的样板。
2. **`rh11-push-remotes` 的顺序**：必须先推子模组（`github` 与 `hyzgame` 两个远端）再推 ULRE，
   否则父仓记录的指针在远端不可解析，他人克隆后子模组检出失败。
   `res`、`src/Tools/TexConv`、`src/Tools/GLTFConvert` 等子模组在本步之前就有工作区偏移，
   暂存与推送一律只针对明确声明过的路径，不得连带提交。

`CMMath` / `CMCoreType` 同样已授权，本步不需要改动它们。

### 6.5 全量构建暴露的既有断裂（均非本修复引起）

改 `Smart.h` 会强制几乎所有目标重编，因此用
`cmake --build build --config Debug` 全量验证波及面。首轮 6 个项目失败，逐个定性：

| 目标 | 报错 | 定性 | 处置 |
|---|---|---|---|
| `CMAudio/libsamplerate/tests/src-evaluate` | LNK1104 打不开 `E:\vcpkg\installed\x64-windows\debug\lib\sndfile.lib` | 环境缺依赖（该 vcpkg 树在本机不存在） | 不动，与引擎无关 |
| `CMScript/examples/DevilVM_Array`、`DevilVM_Struct` | LNK1235 `CMScript.lib` COFF 头损坏 | 增量缓存产物损坏 | 删 `build/out/Windows_64_Debug/*.ilk` 后通过 |
| `WasmCScript` / `WasmCScriptHost_codegen` | `reflect_codegen` 报 `[WinError 2]` | 外部工具不在 PATH | 不动，与 §5 `rh0-tool-source` 同类 |
| `src/ecs/TestGlobalSSBORowRange` | LNK1163 无效 COMDAT | 旧 `DeviceBufferFactory.obj` 与新头不一致 | 删该 obj 后通过 |
| `src/Tools/ShaderTooling/ShaderResourceSchemaRegressionGate` | 6 处 C2440 | **真实源码断裂** | 已修，见下 |

第二轮全量构建只剩 `src-evaluate` 与 `WasmCScriptHost_codegen` 两项环境阻塞，
537 个可执行文件正常链接；`ShaderResourceSchemaRegressionGate.exe` 运行 `exit=0`，
其中 `V2.primitive-variant-purpose` 为 PASS。

真实断裂只有一处：用户提交 `c81025a71`「P2-4：材质配方引用句柄化」在 `PrimitiveVariant`
第 2 位插入 `hgl::MaterialRecipeHandle recipe_handle`
（`inc/hgl/graph/asset/PrimitiveAsset.h:22-49`），而
`src/Tools/ShaderTooling/GatePipeline.cpp:323-340` 的三处聚合初始化没有跟进，导致参数计数不匹配。
它潜伏至今只因该工具从未因头文件变化被重编。修法取语义正确的一侧：新增字段填 `{}`，
即无效句柄表示内联/调用方自备配方（该字段自身的注释约定）。

另一处同类过期：`src/ecs/tests/TestCSMIncrementalPass.cpp:4542` 的 Test 24 断言
`GeometryData.h` 源码中出现字面量 `primitiveAsset`，而用户提交 `5ce976553`
「P2-2：图元资产引用句柄化」已把它改成 `hgl::PrimitiveHandle primitive_handle` +
`const PrimitiveAsset *inline_asset`（`inc/hgl/ecs/components/GeometryData.h:60-61`）。
`5ce976553` 是本步第一个提交的祖先，故该测试自那时起即为红。已按断言原意改为匹配
`primitive_handle`，实测退出码由 24 变为 27。

退出码 27 是**另一条既有冲突**，不属本步：Test 27（`f1cb851b2`，2026-10-16）禁止
`example/` 下任何文件出现 `CameraComponent`，而用户后来为 Cull 验收新增的夹具
`example/Cull/CullAcceptanceFixture.cpp:42`（`3944a5285`、`e0c8a7e67`）include 了
`inc/hgl/ecs/components/CameraComponent.h`，且该夹具确在构建
（`example/Cull/CMakeLists.txt:10`，头文件也仍在原位）。即「约定」与「后来的代码」必须二选一，
属 csm/cull 家族的决策，留给 `rh4-render-pass` 前后统一处理；本步既不擅自放宽该断言，
也不改动验收夹具行为。该测试标签为 `csm;pass`（ctest `#205`），不在本步的 `resource_handle` 标签内。

### 6.6 双配置验证与仍未覆盖的一处

- 门禁的「改公共头必须给 build-bridge 证据」只匹配 `^inc/hgl/(core|vk|ecs|math)/`，
  子模组内的 `CMCore/inc/hgl/type/Smart.h` 不在其列，因此规则**没有**要求本步做双配置验证。
  但改动事实上同时作用于两套配置，所以仍按门禁精神补做了：重新配置 `build-bridge` 后
  `cmake --build build-bridge --config Debug --target TestSmartWeakRebind --parallel 4` exit 0
  （日志可见 `CMCore.vcxproj -> build-bridge\out\Windows_64_Debug\CMCore.lib`，
  即第二套配置下的基础库确实随改动重编），
  `ctest --test-dir build-bridge -C Debug -R ^TestSmartWeakRebind$` → Passed（ctest `#314`）。
- **仍未覆盖**：门禁无法核验子模组交付（见 §6.4），本步用
  `scripts/ci/verify-submodule-commit.ps1` 顶上，门禁规则本身待补，见 §5。


---

## 7. `rh4-decouple-identity` 复核与重新完成记录

§2.1 列出的七项缺口，本节记录其关闭过程与实测证据。落点提交
`2274e2922597195ec36bbb1dea76d6da3d0f89c4`（主题以 `rh4-decouple-identity` 开头，
5 个源文件同处一次提交，便于「改动」与「证据入库」分离回溯）。

### 7.1 改动的四个层次

1. **登记事务收敛**：新增 `inc/hgl/vk/VertexBufferAllocator.h:49`
   的 `CommitBufferRegistration(BufferSlotMap&, BufferOwner*)`，把
   「容量预留 → `ReserveRegistration` → `CommitRegistration`（失败即 `CancelRegistration`）
   → `BindHandle`」收成一个函数。`src/SceneGraph/module/BufferManager.cpp:95` 的
   `CreateIBO` 改为调用它，`src/ecs/tests/TestBufferHandleLifecycle.cpp:125` 的
   测试登记助手 `Register()` 改成薄封装同一函数。这是「与生产同源」得以成立的前提：
   工厂与测试不可能再各写一份、各自脱节。
2. **令牌承载身份**：`BufferLiveness`（`inc/hgl/vk/buffer/BufferOwner.h:27-31`）
   由空标记结构改为 `{owner_id, generation}`，0 恒表示「从未登记」。
   `BufferOwner::BindHandle`（`:157`）从 `void` 的无条件赋值改为返回 `bool` 的
   写一次语义：无效句柄拒绝、换值重绑拒绝、同值重复调用幂等；首次成功时把
   `owner_id_` 与句柄代际盖进令牌（`:169-170`）。
3. **判据改为同源复核**：`BufferView::IsBindingValid()`
   （`inc/hgl/vk/buffer/BufferView.h:142-160`）不再只看 `bound_owner_id != 0`
   加令牌可锁，而是四项同时成立才判有效：快照的身份与代际均非 0；令牌锁得住；
   快照句柄有效且其代际等于令牌里的代际；令牌里的 `owner_id`/`generation`
   等于绑定时快照的值。§2.1 前三行（不解引用、ABA、未登记无版本身份）至此才真正成立。
4. **测试补一层同源断言**：新增 BO-17（`src/ecs/tests/TestBufferHandleLifecycle.cpp:1245`，
   静态 35 条 `Check`，成功路径执行 34 条）：17a 未登记载荷「活着但绑定无效」；
   17b 共享事务回填 `handle_`/`HasHandle`/`GetBufferVersion`/`GetResourceKey`
   与令牌身份；17c 二次登记被拒且不占槽位、原有身份不变；17d `BindHandle`
   写一次语义（幂等/换值/无效句柄三种输入）；17e `ReleaseSlot` 后
   `!IsAlive` 且 `PeekForDiagnostics` 为空、令牌仍活、载荷销毁一次后判失效；
   17f 源码契约：`BufferManager.cpp` 里 `CommitBufferRegistration(*buffer_slots, buf)`
   出现 1 次、`buffer_slots->CommitRegistration(` 与 `BindHandle(` 出现 0 次。

### 7.2 实测结果

| 项 | 结果 |
| :--- | :--- |
| `build` 全量构建（提交后重跑） | exit 0 |
| `build-bridge` 全量构建 | exit 0 |
| `TestBufferHandleLifecycle` 直接运行 | 两配置各「320 项全部通过」，exit 0 |
| `ctest -R ^TestBufferHandleLifecycle$` | 两配置各 100% tests passed out of 1 |
| `TestResourceHandleCore` / `TestSmartWeakRebind` | 两配置各 4 次运行全部 exit 0 |
| 断言总数 | 286 → 320（增量 34 全部来自 BO-17，其余用例逐字未变） |
| `IsBindingValid()` / `BindHandle` 的生产调用方 | 仍为 0 处（grep 复核），故本步无行为回归面 |

### 7.3 反向证明（断言确实咬合）

把三处改动临时退回 §2.1 描述的原状（`BindHandle` 改回无条件赋值且不分盖身份、
`IsBindingValid` 改回 `bound_owner_id != 0 && lock()`、`CreateIBO` 退回上一版），
重新构建后恰好 7 条断言转红，且全在 BO-17 之内：17a 的「未登记不得判有效」1 条、
17b 的身份回填 4 条、17f 的同源契约 2 条。逐字还原后恢复全绿。

### 7.4 本步没做与刻意不做的

- **延迟退役窗口**（载荷已死但句柄仍在环内、`Resolve` 仍成功）不在本步判：
  `inc/hgl/vk/ResourceRetirementRing.h` 对所有资源族通用，改它属于
  `rh4-buffer-access-contract`。`BufferView.h:127-141` 的注释已把这条边界写明，
  BO-17 的 17e 只断言「视图级判据在此窗口内仍成立」这一事实，不冒充退役判据。
- `src/ecs/tests/TestBufferRetireGPU.cpp:193-201` 自带一份不带 `BindHandle` 的
  `Register()`。它属 GPU/退役家族，本步不动，留待该家族迁移时改用
  `CommitBufferRegistration`。
- `GetGPUBuffer()` 与 `GetWindowData()` 仍交出裸句柄/裸指针，属
  `rh4-buffer-access-contract` 的访问面收口，本步只把「身份是否可信」做实。

### 7.5 过程中踩到的两处坑（记录以免重犯）

- **`Copy-Item` 保留源文件时间戳**：还原备份后 MSBuild 判定目标「已是最新」而跳过重编，
  表现为运行期读源码的 17f 转绿、依赖编译产物的 5 条断言仍红。还原备份必须同时更新
  `LastWriteTime`，并确认真的重新编译过。
- **`WeakPtr::lock()` 返回强引用**：若把 `auto stamped = raw->GetLiveness().lock()`
  留在载荷析构之前的作用域里，令牌会被自己续命，销毁/ABA 断言失去意义。凡用于取身份的
  `lock()` 结果都要用块作用域圈住。

## 8. `rh4-buffer-access-contract` 执行记录

§2.3 与 §7.4 交给本步的三件事（裸指针访问面收口、跨回收点的访问凭证、自校验地址值类型）
在本步落地。落点提交主题以 `rh4-buffer-access-contract` 开头，10 个源文件同处一次提交。

### 8.1 改动的层次

1. **令牌回链注册表**：`BufferLiveness`（`inc/hgl/vk/buffer/BufferOwner.h:43-50`）增加
   `control_store` 弱引用，`BindControlStore()`（`:208-215`，写一次）与 `GetControlStore()`
   （`:221-224`）配套。盖入点是生产登记事务
   `inc/hgl/vk/VertexBufferAllocator.h:49-80` 的 `CommitBufferRegistration`（紧跟
   `BindHandle` 之后）。视图由此能在**不持有任何裸注册表指针**的前提下借用身份 ——
   注册表比视图先死时，弱引用锁不住，访问自然作废。
2. **令牌先于载荷死**：`src/Vulkan/buffer/BufferOwner.cpp:12` 在 `~BufferOwner` 首行执行
   `liveness_ = nullptr;`。生死门只看令牌能否锁住，而「令牌已死」之所以等价于
   「载荷不可用」，全靠这一行。少了它，门会在析构进行中仍然放行。
3. **生死门**：`BufferView::AccessAllowed()`（`src/Vulkan/buffer/BufferView.cpp:11-25`）
   一次 `lock()` 定生死；`ReportDeadOnce()`（`:27-34`）让一个视图一生只记一次拒绝日志，
   避免逐元素询问把日志刷满、盖掉真正现场。`dead_reported_` 在 `MoveFrom` 里复位。
4. **跨回收点的访问凭证**：`BufferViewAccess`（`inc/hgl/vk/buffer/BufferView.h:28-95`，
   move-only，`Return()` 幂等）+ `BufferView::BeginAccess()`
   （`src/Vulkan/buffer/BufferView.cpp:157-193`）。流程是「门 → 经令牌取控制存储 →
   `ResourceBorrow` 租约」，借不到时整张凭证作废并把真实 `BorrowStatus` 留下供调用方区分，
   而不是假装可用。这是本步唯一能安全跨过退役/延迟销毁的句柄。
5. **门的可传递性**：`BufferViewProof`（`inc/hgl/vk/buffer/BufferView.h:367-383`）让视图把
   「已复核」这件事交给数据访问器，避免 `ArrayView`/`StructView`/`RawDataAccess` 在每个
   元素上重复 `lock()`。
6. **裸指针访问面收口**（§7.4 明列的遗留项）：`GetGPUBuffer()`、`GetWindowData()`、
   `HasWindow()`、`Write()`、`Flush()` 一律过门；`MapWindow()`（`:58`）与三参
   `AttachWindow()`（`:85`，两处拒绝见 `:95`/`:102`）要求交出宿主载荷，否则视图无从判定
   生死；`UnmapWindow()`（`:118`）判死安全（析构路径可重复调用）；`MarkWindowDirty()`（`:137`）、
   `GetWindowToken()`（`:148`）同门。`ArrayView`/`StructView`/`RawDataAccess` 的每个公共入口
   各过一次门（每次公开操作一次，不是每元素一次）。
7. **拒绝时的返回值契约**：返回引用的入口不能吐 nullptr（调用方会立即解引用），改为返回
   视图自有的零值 scratch 块（`inc/hgl/vk/buffer/ArrayView.h` 的 `scratch_`，
   `TypedArrayView.h:27-140` 同理）；返回指针的给 nullptr；`void` 操作退化为 no-op。
   即「拒绝」永远表现为一个可安全读写的哑对象，而不是崩溃点。
8. **自校验值类型**：`inc/hgl/vk/buffer/BufferAccess.h:20-41` 的 `detail::LivenessMatches`
   是全族唯一的身份交叉核对实现，`BufferAddress` 与 `MappedWindow` 各自持令牌并在
   `IsValid()`/`Resolve()` 时复核，三条规则见其注释。
9. **BO-18 行为用例**（`src/ecs/tests/TestBufferHandleLifecycle.cpp:1399`，静态含 94 条
   `Check`，成功路径执行 91 条）：
   18a 空源/错宿主拒绝、18b 判死后全线拒绝但保留「有窗口记录」的事实、18c 未登记源的凭证
   退化（可用但无租约，`StoreUnavailable`）、18d 登记源的租约与 `DeferredUses` 阻塞、
   18e proof 的过期判定、18f `RawDataAccess` 逐入口拒绝与 scratch、18g 同址重建与
   「先捕获后登记」两种身份陷阱、18h 跨线程压力（工作线程持续过门、主线程销毁载荷）、
   18i 源文本契约（生死判据只能有一处实现）。

### 8.2 实测结果

| 项 | 结果 |
| :--- | :--- |
| `build` / `build-bridge` 目标构建 `TestBufferHandleLifecycle` | exit 0 |
| `ULRE.Vulkan` / `ULRE.SceneGraph` 两配置构建 | 4 次全部 exit 0 |
| 两配置直接运行 exe | 各「411 项全部通过」，exit 0 |
| `ctest -C Debug -R ^TestBufferHandleLifecycle$` | 两配置各 100% tests passed out of 1 |
| 稳定性 | `build` 连跑 30 次 0 失败；`build-bridge` 连跑 20 次 0 失败 |
| 断言总数 | 320 → 411（增量 91 全部来自新增 BO-18，其余用例逐字未变；该用例块静态含 94 条 Check，其中 3 条位于读源码失败分支与线程异常分支，成功路径不执行） |
| 拒绝路径确实被执行 | 运行日志出现 `BufferView.cpp:95`、`:102`、`:32` 三类拒绝各≥1 次 |

### 8.3 反向证明（两个探针）

- **探针 A —— 拆掉生死门**：把 `AccessAllowed()` 退化为 `return buffer != nullptr;`
  （只判空、不判生死）。结果不是「多几条断言变红」，而是 2 条转红后进程以
  `0xC0000005`（访问违例）终止：门放行后 `GetWindowToken()` 交出了已判死源的窗口，
  `MappedWindow::Resolve()` 于是解引用悬垂载荷。这正是本契约存在的理由 —— 门关掉之后
  的表现是踩已释放内存，不是安全地返回空值。
- **探针 B —— 拆掉身份交叉核对**：把 `detail::LivenessMatches()` 退化为
  `return token.lock() != nullptr;`（只判存活、不核身份）。恰好 1 条断言转红，正是
  「先捕获后登记」那条（18g）。这暴露出两段判据各有不可替代的用例：同址重建（ABA）
  仅靠「旧令牌锁不住」就能挡住，而「捕获时未登记、事后被盖章」这一态必须靠
  `owner_id`/`generation` 交叉核对才判得出来。
- 两个探针逐字还原后恢复全绿（还原需刷新 `LastWriteTime`，见 8.5）。探针运行时的断言数为 409，
  随后把 ABA 前提改确定化又加了 2 条断言，最终态为 411；两者的判据与结论未受影响。

### 8.4 本步没做与刻意不做

- **`GetBuffer()` 仍是未过门的身份出口**（`inc/hgl/vk/buffer/BufferView.h:232`）：它只交出
  指针、不做生死复核，也不解引用载荷，消费方需自行保证寿命。这是刻意保留的逃生口 ——
  把它过门会让「判死后仍需比对身份」的既有代码无路可走。需要读载荷内容的场合必须走
  `BeginAccess()`；BO-18b 因此只用 `bound_*` 快照（`GetBindOwnerID()` 等）而非解引用。
- **设备层记录**（`VulkanDevice` / 提交路径对 BDA 地址的 keepalive 与使用登记）不在本步，
  属 `rh4-buffer-family-device-access`；本步只保证「视图侧拿到的地址是自校验的」。
- **`VertexAttribDataAccess` 的逐方法 proof**（进而 `TypedArrayView<VertexAttribBuffer*>`
  的全部生产路径）不在本步，属 `rh4-buffer-consumer-migration`；本步把机制建好，
  消费方迁移时才有东西可接。
- **owner-thread 强校验**：CMCore 未公开「取当前线程 id」的 API，本步只能以文档约定 +
  跨线程压力用例（18h）覆盖「别的线程过门」这件事，真正的归属线程准入留待有了该 API 再补。
- **退役环未改**：`inc/hgl/vk/ResourceRetirementRing.h` 对所有资源族通用，本步只让 BufferView
  侧的延迟释放能被纯 CPU 测试驱动（18d 用到 `DeferredUses` → `TakePendingReleased` →
  `TryClose` 的真实三态），没有为 Buffer 单开一条退役路径。

---

## §11 rh4-buffer-family-device — UBO/SSBO/INBO 家族收口

**代码提交** `4d8e7b823` · **证据提交** 待补 · **门禁** 待跑

### 11.1 调用图（迁移前）

| 创建路径 | 入口 | 所有权归属 | 释放路径 |
|----------|------|-----------|----------|
| BM 宏 ×3 | `BUFFER_MANAGER_CREATE_BUFFER(UBO/SSBO/INBO)` → `device->CreateXxx` → `AddBuffer` | `rm_buffers`（裸指针） | `bm->Release(buf)` → `rm_buffers.Release(buf,true)` 立即 delete |
| 外部清理 | `GlobalSSBOBufferRegistry:145`、`EnvironmentManager:74/86/113`、`SSBOBufferRegistry:141/342`、`VKGeometryData:270` | 同上 | 同上 |

### 11.2 生产变更

1. **宏迁移**：`BUFFER_MANAGER_CREATE_BUFFER` 增加 `!buffer_slots` 守卫 +
   `ReserveSlotCapacityForRegistration()` 容量预检（GPU 分配前），以
   `CommitBufferRegistration(*buffer_slots, buf)` 替代 `rm_buffers.Add`；
   登记失败 `delete buf; return nullptr`；保留 `device->TrackBuffer` 调试追踪。
2. **三入口**：`BorrowDeviceBuffer` / `ReleaseDeviceBuffer` / `RetireDeviceBuffer`，
   与 IBO/VAB 共用同一张 `BufferSlotMap` 和同一个 `BufferRetireRing`，
   类型守卫 `BufferKind::Device`。
3. **Release(BufferOwner\*) 通用化**：从内联移至 .cpp；有句柄且基础设施就绪 →
   `RetireQuiesced`（静默门控）；未静默 → 警告并保留（后续 pump 收敛）；
   无句柄 → 旧 `rm_buffers.Release(buf,true)`。
4. **ReleaseAllocatedBuffer 简化**：统一委托 `Release(buffer)`，不再区分 VAB/Device。
5. **注释/警告更新**：`rm_buffers` 标注为遗留路径；`Release()` 泄漏警告去除家族限定词。

### 11.3 行为变更安全性

`Release(buf)` 从「立即 delete」变为「静默门控退休」。6 处外部调用者均为
fire-and-forget 清理路径（析构 / 重置 / 解绑），不依赖「调用后指针立即失效」语义。
未静默时载荷保留在句柄表中，由 `PumpIBORetirement`（已泵所有家族）或
`Release()` 终态泵收敛——严格比提前 delete 更安全。

### 11.4 测试（BO-20 TestDeviceFamilyContract，18 条断言）

- 编译期 `static_assert` 钉住 `BorrowDeviceBuffer` / `ReleaseDeviceBuffer` 返回类型。
- 运行期：登记身份同源、跨家族类型拒绝（BorrowIndexOnly）、借用延迟释放
  （DeferredUses → TakePendingReleased）、恰好一次销毁、失效句柄拒绝、同址重建失效。
- 源码契约：宏段含 `CommitBufferRegistration`、不含 `rm_buffers.Add`、含 `->TrackBuffer(`。
- BO-15 针更新：宏判空含 `!buffer_slots`。
- BO-17 计数更新：`CommitBufferRegistration(*buffer_slots, buf)` 出现 2 次（CreateIBO + 宏）。

### 11.5 验证

| 测试 | build | build-bridge |
|------|-------|-------------|
| TestBufferHandleLifecycle | 446/446 | 446/446 |
| TestBufferRetireGPU（真实设备） | 180/180 | 180/180 |
| -L resource_handle | 24/24 | 25/25 |

全套件基线不变（7 项既有无关失败），零新增回归。

### 11.6 有界残余

- **VKDevice 访问面**（`Map` / `Write` / `GetVkBuffer` 等未过门出口）→ `rh4-buffer-family-device-access`。
- **cull / streaming 消费者**（~40 文件 / 270 bindless 命中）→ `rh4-buffer-family-device-consumers`。
- **INBO 间接绘制路径** → `rh4-buffer-family-indirect`。
- **设备直建 DeviceBuffer**（不经 BM 宏的路径，若存在）→ 后续审计步确认。

### 8.5 过程中踩到的坑（记录以免重犯）

- **ABA 用例不能靠分配器复用**：原先用 `new`/`delete` + `::operator new` 期望新载荷落在同一块
  内存上，实测约两成运行拿不到同址，用例表现为**偶发失败**。改为固定 slab 上两次
  placement-new 后才确定。测试自身的确定性是证据可信度的一部分。
- **`Copy-Item` 保留源文件时间戳**（§7.5 已记过一次，本步又踩）：还原备份后 MSBuild 判定
  「已是最新」而跳过重编，跑到的还是探针版二进制。还原后必须刷 `LastWriteTime`，
  并以「结论真的变了」为证明确认重编发生。
- **`ctest` 在 VS 多配置生成器下要带 `-C Debug`**：不带时 `$<TARGET_FILE:>` 展开成
  `NOT_AVAILABLE`，测试报 `Not Run`，看起来像失败但其实根本没执行。
- **测试辅助函数的名字**：本文件没有 `ContainsText`，源文本断言一律用 `CountOccurrences` /
  `SegmentContains`；`BufferViewAccess` 只提供 `operator->`（不提供 `operator*`，
  以免调用方在凭证之外再解引用一次）；`RawDataAccess<T>` 在 `hgl::graph` 且定义在
  `TypedArrayView.h`，用到它就得 include 该头。

## 9. `rh4-buffer-family-ibo` 执行记录

本步从现有 IBO 试点（`rhp-buffer-uses` / `rhp-buffer-retire`）核实登记、使用证据与退休
的完整性，审计真实生产调用图与所有权，收口两处残余后关闭家族。代码提交 `e23ae82e9`。

### 9.1 生产调用图（审计结果）

**创建路径（3 条）：**

| 路径 | 入口 | 身份登记 | 所有权 |
| :--- | :--- | :--- | :--- |
| BM 托管 | `BufferManager::CreateIBO` | `CommitBufferRegistration` → `BindHandle` + `BindControlStore` | 句柄 + 借用；退役经 `ReleaseIBO` → `RetireQuiesced` |
| 设备直建 | `VulkanDevice::CreateIBO` | 无槽位登记 | 调用方自持自毁（`delete ibo`） |
| VDM 分配器 | `VertexDataManager::Init` allocator 分支 | `CreateAllocatorIBO` + `BorrowAllocatorIBO` | 句柄 + 借用；析构 `ReleaseAllocatorIBO` |

**消费者（裸 `IndexBuffer*` 观测，不持有所有权）：**
`GeometryData::GetIBO()` → `Geometry::GetIBO()` → `Primitive::GetIBO()` /
`GeometryDataBuffer`；`GeometryCreater` Map/Write；`GeometryLoader` Write；
`LineBufferCommon`；`TypedArrayView`（已过门）；`VertexDataManager` GetType/GetCount。

**GPU 到达方式：** 全仓无 `vkCmdBindIndexBuffer`。IBO 经 BDA（`params.addr_index`）
与 `TypedArrayView`/`IndexArrayView` 到达 GPU；CPU 上传经 `Map`/`Write`（借用寿命内）。

**BDA 缓存：** `VKGeometry.cpp:922-924` 在网格绘制参数注册时计算
`dev->GetBufferDeviceAddressAligned16(ibo->GetVkBuffer())`，写入 `ActiveRowPool` 行。
代际守卫（`:870-878`）阻止过期行复用。Line/Text 管线设 `addr_index = null_addr`。

### 9.2 本步改动

1. **删除死重载**：`VKDevice.h` 的 `CreateIBO8` ×2、`CreateIBO16` ×2、`CreateIBO32` ×2
   共 6 个内联转发（全仓零调用者；U8/U16 被 `IsSupport` 拒绝）。保留 4 个真实
   `CreateIBO` 重载。`BufferManager` 侧同名死接口已在此前步骤删除，本步对齐设备层。
2. **测试登记同源**：`TestBufferRetireGPU::RetireFixture::Register` 原来自做三步
   （ReserveSlotCapacity → ReserveRegistration → CommitRegistration），绕过
   `BindHandle` 与 `BindControlStore`。改为调用 `CommitBufferRegistration`
   （`VertexBufferAllocator.h:49-80`），与生产同源。这是 §8.4 显式移交的待办。

### 9.3 六项必测场景覆盖

| 场景 | 覆盖来源 | 断言数 |
| :--- | :--- | :--- |
| 创建失败 | BO-13（TestBufferHandleLifecycle） | 411 中的一部分 |
| 错误类型 | BO-13（ResolveIBO 类型守卫） | 同上 |
| 逻辑释放 | BO-13 / BO-18 | 同上 |
| 借用延迟 | BO-18d（DeferredUses） | 同上 |
| 在途 GPU 使用 | TestBufferRetireGPU A 轮（真实设备） | 180 |
| 一次销毁 | TestBufferRetireGPU（完成门控后 exactly-once） | 180 |

### 9.4 实测结果

| 项 | 结果 |
| :--- | :--- |
| 两配置目标构建（ULRE.Vulkan + 2 测试） | exit 0（LNK1235 删 .ilk 后修复） |
| TestBufferHandleLifecycle 两配置 exe | 各 411 项全通过 |
| TestBufferRetireGPU 两配置 exe | 各 180 项全通过（真实设备） |
| TestBufferUploadUsesGPU | 通过 |
| resource_handle 标签套件 | build 24/24、build-bridge 25/25 |
| 全套 ctest（321 项） | 7 项既有无关失败，零新增回归 |

### 9.5 有界残余（显式归属，非悬空半迁移）

| 残余 | 现状 | 归属步骤 |
| :--- | :--- | :--- |
| 设备直建 IBO（GeometryDataPrivateBuffer / VDM device / GeometryLoader） | 自持自毁，无槽位登记；GeometryLoader 签名只有 `VulkanDevice*`，无法触达 BM | `rh4-buffer-family-device` + `rh4-buffer-consumer-asset` |
| MeshDrawParams.addr_index BDA 缓存 | 原始 uint64 写入 ActiveRowPool 行，代际守卫保护 | `rh4-buffer-consumer-migration` |
| IndexBuffer::Map/Write/GetVkBuffer 未过门出口 | 借用寿命内安全；消费方迁移时走 BeginAccess | `rh4-buffer-consumer-migration` |

试点证据（`rhp-buffer-uses` / `rhp-buffer-retire`）已显式声明上述路径不在其范围，
本步审计确认所有权契约完整（自持者析构即销毁，不存在无主泄漏），残余有明确接手者。

## 10. `rh4-buffer-family-vab` 执行记录

**代码提交**：`988f037b9`（3 文件，+188/−15）
**证据提交**：本文件 + 任务图 + 自检 must-PASS + `scripts/ci/evidence/rh4-buffer-family-vab.json`

### 10.1 审计：VAB 调用图

VAB = `VertexAttribBuffer`（`inc/hgl/vk/buffer/VertexAttribBuffer.h:75`），
`buffer_kind = BufferKind::VertexAttrib`，构造私有（`friend class VulkanDevice`）。

| 创建路径 | 位置 | 所有权（迁移前） | 迁移后 |
|----------|------|-----------------|--------|
| BM 托管（unnamed） | `BufferManager::CreateVAB(VkFormat…)` | `rm_buffers.Add`（无句柄） | `CommitBufferRegistration` → 句柄表 |
| BM 托管（named） | `BufferManager::CreateVAB(ObjectNameBuilder…)` | 同上 | 同上 |
| 分配器转发 | `CreateAllocatorVAB` / `CreateAllocatorNamedVAB` | 转发至 BM CreateVAB | 自动继承句柄登记 |
| 设备直建 | `VKGeometryData.cpp:231` | 自持（析构即销毁） | 不变 → `rh4-buffer-family-device` |
| 设备直建 | `VertexDataManager.cpp:123` | 自持（析构即销毁） | 不变 → `rh4-buffer-family-device` |

释放路径（迁移前）：`VertexDataManager` 三处调用 `ReleaseAllocatedBuffer(BufferOwner*)`
→ `rm_buffers.Release(buf, true)` 立即 delete，**绕过静默门控与退休环**。

### 10.2 生产改动

1. **CreateVAB 两条重载**：guard 加 `!buffer_slots`；先 `ReserveSlotCapacityForRegistration`
   再分配 GPU 载荷；`CommitBufferRegistration(*buffer_slots, vb)` 登记；
   登记失败 `delete vb; return nullptr`（无半登记）。返回 `VAB*`（非拥有观察指针）。
2. **BorrowVAB / ReleaseVAB / RetireVAB**：与 IBO 同构——类型守卫 `VertexAttrib`、
   三态释放（Released / DeferredUses / DeferredGPU）、`RetireQuiesced` 入环。
3. **ReleaseAllocatedBuffer 覆写**：`GetHandle().IsValid()` → `ReleaseVAB(h)`（静默门控）；
   否则 `Release(buffer)`（UBO/SSBO/INBO 旧路径不变）。
4. **Release() 泄漏警告**：文案从 "index buffers" 改为 "buffers (IBO/VAB)"。
5. **PumpIBORetirement 注释**：标明 IBO/VAB 共用（名字保留避免 API 变动）。

### 10.3 行为变化与安全性

`ReleaseAllocatedBuffer` 从立即 delete 变为静默门控（可能延迟）。三处 VDM 调用者
（dtor `:55`、`:134`、`:172`）均为 fire-and-forget void 清理路径，延迟严格安全于提前删除。

### 10.4 测试（BO-19）

`TestBufferHandleLifecycle` 新增 `TestVABFamilyContract`（+17 assertions → 428 总计）：
- 编译期：`BorrowVAB` 返回 `BufferBorrow`、`ReleaseVAB` 返回三态。
- 运行期：登记身份同源、类型守卫拒 IBO 借用、DeferredUses 推迟、
  归还后 `TakePendingReleased` 恰好一次销毁、失效句柄拒绝、同址重建旧句柄失效。
- 源码契约：`CreateVAB` 段含 `CommitBufferRegistration`、不含 `rm_buffers.Add`。

### 10.5 验证

| 测试 | build | build-bridge |
|------|-------|--------------|
| TestBufferHandleLifecycle | 428/428 | 428/428 |
| TestBufferRetireGPU（真实设备） | 180/180 | 180/180 |
| `-L resource_handle` | 24/24 | 25/25 |

全量基线不变（7 项预存无关失败），零新增回归。

### 10.6 有界残余

| 残余 | 说明 | 归属步骤 |
|------|------|----------|
| 设备直建 VAB（VKGeometryData / VDM-device） | 自持析构即销毁，无句柄 | `rh4-buffer-family-device` |
| VAB::Map/Unmap/Flush/Write/GetVkBuffer 未过门出口 | 借用寿命内安全；消费方迁移时走 BeginAccess | `rh4-buffer-consumer-migration` |


## §12 rh4-buffer-family-device-access — Device 家族门控访问面

### 生产调用图

`
消费者（cull/streaming/bindless/SSBO 行池）
  │
  ├─ BufferManager::GetDeviceBufferAddress(handle)
  │     └─ BorrowDeviceBuffer(handle) → 类型守卫 → dev->GetBufferDeviceAddress(VkBuffer)
  │           └─ BufferAddress(addr, owner)  ← 自校验值（句柄+UID+令牌）
  │
  ├─ BufferManager::MapDeviceBuffer(handle, start, size)
  │     └─ BorrowDeviceBuffer → static_cast<DeviceBuffer*> → Map(start,size)
  │           └─ MappedWindow(ptr, size, owner)
  │
  ├─ BufferManager::UnmapDeviceBuffer(handle)
  │     └─ BorrowDeviceBuffer → Unmap()
  │
  └─ BufferManager::WriteDeviceBuffer(handle, ptr, start, size)
        └─ BorrowDeviceBuffer → Write(ptr, start, size)
`

### 变更清单

| 文件 | 变更 |
|------|------|
| inc/hgl/graph/module/BufferManager.h | +#include BufferAccess.h；+4 个门控访问声明 |
| src/SceneGraph/module/BufferManager.cpp | +4 个门控访问实现（均经 BorrowDeviceBuffer） |
| src/ecs/tests/TestBufferHandleLifecycle.cpp | +BO-21 TestDeviceAccessContract（24 断言） |

### 安全性论证

- 所有入口前置 BorrowDeviceBuffer：非 Device 种类 ⇒ 空借用 ⇒ 空值/false，一字未改。
- BufferAddress/MappedWindow 携带 WeakPtr<BufferLiveness>：销毁后 lock() 失败 ⇒ Resolve() 给 0/nullptr。
- 同址重建（ABA）：新载荷铸新令牌，旧令牌 owner_id/generation 不匹配 ⇒ 继续失效。
- 映射寿命：Map 后借用结束不 Unmap（Vulkan 映射持续到显式 Unmap 或缓冲销毁）；
  令牌保证销毁后 Resolve() 立刻失效，消费者无法写入已释放内存。
- static_cast 安全：BorrowDeviceBuffer 已验证 GetBufferKind()==Device，载荷必为 DeviceBuffer。

### 验证

| 测试 | build | build-bridge |
|------|-------|--------------|
| TestBufferHandleLifecycle | 470/470 | 470/470 |
| TestBufferRetireGPU（真实设备） | 180/180 | 180/180 |
| -L resource_handle | 24/24 | 25/25 |

### 有界残余

| 残余 | 说明 | 归属步骤 |
|------|------|----------|
| 消费者仍直接持 DeviceBuffer* 调 Map/Write | 门控入口已就绪；逐消费者迁移属 device-consumers | 
h4-buffer-family-device-consumers |
| VKDevice::CreateBuffer 仍返回 DeviceBuffer* | 设备层工厂不改；BufferManager 宏已登记 | 长期保持 |
| DeviceBuffer::Map/Write [[deprecated]] 转发器 | 借用寿命内安全；消费者迁移后移除 | rh4-buffer-consumer-migration |

## §13 rh4-buffer-family-device-consumers — Device 家族消费者句柄化

### 范围

将 cull 子系统的 DeviceBuffer 消费者迁移到 BufferManager 句柄门控：

- **GPUCullSystem**：持久缓冲登记 + Shutdown Release + BDA/Map/VkBuffer 门控（3 提交：fe949a345 / 614748527 / 199f12349）
- **PartHistoryVisibilityBuffer**：2 ping-pong 缓冲登记 + BDA/FillBuffer/barrier 门控
- **ClusterWorkItemGen**：StreamSlot 3 持久缓冲 grow-release-register + PendingRun 3 临时缓冲登记/Release
- **ClusterCutProbe**：PendingDispatch 9 临时缓冲登记 + 17 错误路径 Release + 9 BDA + 3 组 Map/Unmap 门控

### 新增入口

`BufferManager::RegisterDeviceBuffer(BufferOwner*)` — 外部已创建缓冲的登记入口，
经 ReserveSlotCapacityForRegistration + CommitBufferRegistration 共享事务；
失败返回无效句柄，**不销毁载荷**（所有权仍归调用方）。

### 测试

BO-23 `TestRegisterExternalBufferContract`（+10 断言，总计 496）：
源码契约（容量预留 / 共享事务 / 不销毁）+ 运行期登记/借用/释放/失效。

### 有界残余

| 残余 | 说明 | 归属步骤 |
|------|------|----------|
| indirect_commands_buffer_ 7 处裸访问 | BorrowDeviceBuffer 类型守卫拒绝 Indirect | rh4-buffer-family-indirect |
| CPUCullReferenceSystem 4 处跨系统借用 | 公共 getter 签名不变（MaterialBatch 消费） | rh4-buffer-consumer-migration |
| DeclareShadowBuffer 指针逃逸 | 阴影系统接口待审计 | rh4-buffer-consumer-audit |
| SceneGraph 12 文件 DeviceBuffer* | 非 cull 消费者 | rh4-buffer-consumer-migration |


## 14. rh4-buffer-family-indirect — Indirect 家族门控访问

### 范围

BufferManager 新增 Indirect 门控三件套，GPUCullSystem 7 处裸访问全量迁移。

| 提交 | 内容 |
|------|------|
| f7db70c15 | BufferManager.h/.cpp Indirect 三件套 + GPUCullSystem 7 处迁移 |
| 35321af06 | BO-24 TestIndirectBufferAccessContract 15 断言 |

### 新增入口

- `BorrowIndirectBuffer(BufferHandle)` — 类型守卫 `BufferKind::Indirect`
- `GetIndirectVkBuffer(BufferHandle)` — 无效句柄 → VK_NULL_HANDLE
- `GetIndirectBufferAddressAligned16(BufferHandle)` — 无效句柄 → 空 BufferAddress

### 测试

BO-24 共 15 断言（源码守卫/委托 3 + 运行期登记/借用/释放 7 + GPUCullSystem 计数 4 + 可读性 1）。
总计 511 项（原 496 + 15），双配置 ctest exit 0。

### 有界残余

| 残余 | 原因 | 归属 |
|------|------|------|
| :981 GetGPUBuffer()->GetSize() | CPU 侧尺寸查询，非 GPU 值 | 不需门控 |
| :3214 batch->icb_mesh_tasks | 公共 API MaterialBatch 指针逃逸 | rh4-buffer-consumer-migration |
| DeclareShadowBuffer 指针逃逸 | 阴影系统接口待审计 | rh4-buffer-consumer-audit |


## §15 rh4-buffer-consumer-migration：余下跨家族消费者迁移与等价契约

### 15.1 已迁移的不安全逃逸

| 子步 | 提交 | 变更 |
|------|------|------|
| 1 | `2be66769d` | CPUCullReferenceSystem 跨系统 visible_indices 借用 → MapDeviceBuffer/UnmapDeviceBuffer |
| 2 | `951164bc6` | PipelineMaterialRenderer icb_mesh_tasks 绘制 → GetIndirectVkBuffer 门控；MaterialBatch 句柄字段 |

### 15.2 余下消费者等价契约审计

计划要求「遇到其他资源独立拥有而非 BufferManager 所有的情况，先建立明确的等价契约」。
以下消费者经审计确认不存在逐帧不安全逃逸，其生命周期由既有机制保证：

| 消费者 | 裸访问位置 | 等价契约 | 失效机制 |
|--------|-----------|----------|----------|
| GlobalSSBOBufferRegistry | :182/:214/:255/:476/:485 | init-time 内部访问；系统生命周期 | Release() 推进 instance_generation + InvalidateAll |
| SSBOBufferRegistry | :109 | init-time null_row BDA | 系统生命周期 |
| EnvironmentManager | :82/:108/:260 | 系统生命周期 UBO/segments | 系统 Shutdown 释放 |
| VKGeometry (IBO BDA) | :924 | 注册期缓存至 MeshDrawParams pool row | Geometry 注销 → pool row 失效 |
| Primitive/GeometryDataBuffer | :96/:143 | 注册期 vab_list 填充 | Geometry 生命周期绑定；注销即失效 |
| LineRenderPipeline | :739 | 注册期 BDA 缓存至 pool row | pool->Write 覆写 + geometry 注销 |
| SimpleLineRenderPipeline | :684 | 同上 | 同上 |
| RootAddressPush | fill lambda | 逐调用新鲜 BDA 解析 + null 守卫 | 源缓冲为系统生命周期；MaterialBatch::Clear 置 null |
| GpuUploadQueue | :662/:763/:885/:954/:1005/:1149/:1150 | 任务级瞬态 staging | fence 同步后释放；无跨帧复用 |
| TextureManager2D/Cube/2DArray | 多处 | 任务级上传 staging | 同上 |

### 15.3 不动基础功能的决策

- `GeometryDataBuffer.vab_list`（VkBuffer*）是核心绘制批处理结构，含 `mem_compare` 排序。
  改为句柄存储将波及整个 draw-batching 路径 ⇒ 动到基础功能，以等价契约收口。
- `RootAddressPush` 是全局 push-constant 入口，签名改为句柄将波及所有渲染路径。
  其 fill lambda 已逐调用解析（无长期缓存），null 守卫提供 fail-closed ⇒ 等价契约充分。
- `Geometry::GetVkBuffer()` 唯一调用者为 Primitive.cpp 注册期填充，无逐帧 GPU 命令调用。

### 15.4 有界残余

| 残余 | 原因 | 归属 |
|------|------|------|
| GeometryDataBuffer.vab_list 裸 VkBuffer | 注册期缓存，动到基础功能 | 等价契约（§15.2） |
| RootAddressPush IGPUBuffer* 参数 | 逐调用解析，动到基础功能 | 等价契约（§15.2） |
| DeclareShadowBuffer 指针逃逸 | 阴影系统接口待审计 | rh4-buffer-consumer-audit |

### 15.5 测试

BO-25 `TestConsumerMigrationContract`：9 断言（源码扫描），总计 520 项双配置通过。


---

## §16 资产与几何消费者等价契约（rh4-buffer-consumer-asset）

### 16.1 审计结论

资产/几何子系统**无需代码手术**——所有裸缓冲持有均已具备等价安全契约：

| 消费者 | 持有形态 | 等价契约 | 失效机制 |
|--------|----------|----------|----------|
| BufferView / TypedArrayView / StructView / ArrayView | GetWindowData() | 已经 AccessAllowed() 生死门控 | identity decoupling 已关闭 |
| GeometryDataPrivateBuffer | 自持 VAB[] + IBO* | 析构 delete 全部；Geometry 生命周期绑定 | Geometry 注销 → 析构 |
| GeometryDataPrivateBufferBM | ibo_handle (BufferHandle) | 已句柄化，buffer_manager->CreateIBO | BM 句柄表管理 |
| VertexDataManager (allocator) | ibo_handle + ibo_borrow | 析构 Reset borrow → ReleaseAllocatorIBO | allocator 生命周期 |
| VertexDataManager (device) | 自持 VAB[] + IBO* | 析构 SAFE_CLEAR | Geometry 生命周期绑定 |
| GeometryLoader staging | DeviceBuffer* 任务级 | FinalizeStagedGeometryJob Unmap+delete | fence 同步后 finalize |
| src/SceneGraph/asset/ | 零 DeviceBuffer* | 无裸指针持有 | N/A |

### 16.2 残留 TODO 归属

- `GeometryDataPrivateBuffer` 注释「由 R4 承接」→ 归属 `rh4-decouple-factories`（工厂路由统一）
- `CreateGeometryData(VulkanDevice*,…)` TODO「Route through BufferManager」→ 同上
- 本节点不做工厂路由变更，避免动到基础功能

### 16.3 测试

BO-26 `TestConsumerAssetContract`：7 断言（源码扫描），总计 527 项双配置通过。


---

## §17 回归与残留扫描（rh4-buffer-consumer-audit）

### 17.1 回归结果

| 配置 | ctest -L resource_handle | 构建 |
|------|--------------------------|------|
| build (Debug) | 24/24 passed | ULRE.ECS.Core + Render exit 0 |
| build-bridge (Debug) | 25/25 passed | ULRE.ECS.Core + Render exit 0 |

### 17.2 残留裸指针封闭集

可复现扫描命令：
```
git grep -rn "GetWindowData" -- src/ | findstr /V /I test
git grep -n "GetVkBuffer()\|GetVkDeviceBuffer()" -- src/ecs/ | findstr /V /I test
```

| 残留位置 | 分类 | 等价契约 |
|----------|------|----------|
| ContextGPU.cpp:30 GetVkDeviceBuffer | init-time l2w BDA | 系统生命周期，一次性解析 |
| LineRenderPipeline.cpp:739 GetVkBuffer | 注册期 VAB BDA | pool->Write 覆写 + 注销失效 |
| SimpleLineRenderPipeline.cpp:684 GetVkBuffer | 注册期 VAB BDA | 同上 |
| GPUCullSystem DeclareShadowBuffer(DeviceBuffer*) | Vulkan barrier 同步 API | 源缓冲系统自有；间接路径已经 GetIndirectVkBuffer 门控 |
| ClusterCutProbe/ClusterWorkItemGen 局部 DeviceBuffer* | debug-capture 瞬态 | 函数作用域，无跨帧持有 |
| inc/hgl/vk/buffer/*.h GetWindowData | view 层实现 | AccessAllowed() 生死门控（identity 已关闭） |

**结论**：生产代码 GetWindowData = 空集；GetVkBuffer 残留 = 3 处封闭等价契约集；无未分类逃逸。

### 17.3 测试

BO-27 `TestConsumerAuditResiduals`：6 断言（源码扫描），总计 533 项双配置通过。

---

## §18 rh4-decouple-retirement — 退休唯一路径

### 18.1 结论

退休基建**已完整接通**，无需代码手术。`ResourceRetirementRing<BufferTag, BufferOwner>`
是全部已注册缓冲的唯一退休路径：

| 入口 | 路径 | 家族 |
|------|------|------|
| `RetireIBO(handle, token)` | `RetireDetailed` | IBO |
| `RetireVAB(handle, token)` | `RetireDetailed` | VAB |
| `RetireDeviceBuffer(handle, token)` | `RetireDetailed` | DeviceBuffer |
| `ReleaseIBO/VAB/DeviceBuffer(handle)` | `RetireQuiesced`（quiesce 门控） | 各家族 |
| `Release(BufferOwner *buf)` | 有效句柄 → `RetireQuiesced`；无句柄 → `rm_buffers` 降级 | 通用 |

创建失败回滚（`delete vb/buf`）仅在 `!handle.IsValid()` 守卫内，此时缓冲从未注册，
不存在句柄，直接 delete 是正确语义。

### 18.2 关闭阻塞与恰好一次

- **借用阻塞**：`ResourceBorrow` 持有 `SharedPtr<Store>`；`RetireDetailed` 在仍有
  活跃借用时返回 `RetiredPendingUses`，物理销毁推迟至借用归还后 Pump。
- **恰好一次**：`PayloadLedger` 跟踪 payload 生命周期，`rollback_destroyed` /
  `rejected_duplicate_owner` 计数器保证不重复销毁。
- **静默门控**：`RetireQuiesced` 在 `!IsQuiesceProven()` 时返回 Failed，句柄保留，
  等静默点重试（fail-closed）。

### 18.3 遗留降级

`rm_buffers.Release(buf, true)` 仅在 `buf->GetHandle()` 无效时触发——即从未进入
句柄表的遗留缓冲。此路径由 `rh4-buffer-refs` 后续清理，不属于本节点范围。

### 18.4 测试

BO-28 `TestDecoupleRetirementContract`：5 断言（源码扫描），总计 538 项双配置通过。
运行时行为由 `TestBufferRetireGPU`（180 真机断言）、`TestRetirementTransaction`、
`TestRetirementReservation` 覆盖。

## §19 rh4-decouple-factories — 唯一所有权重新验收

### 19.1 撤回与重新验收背景

原证据 `81123c5c8` 于 2026-12-05 在 HEAD `ed0767e03` 复核后整体撤回（status=partial），
原因：工厂产出不回填句柄、rm_buffers 残留、生命周期仍手工 new/delete。

此后逐家族节点（ibo / vab / device / device-access / indirect）完成了真实登记与消费者迁移。
本次重新验收范围（plan :1741）：**验证唯一所有权与事务回滚，移除 rm_buffers 和 ClearAllBuffers**。

### 19.2 移除清单

| 移除项 | 原位置 | 理由 |
|--------|--------|------|
| `rm_buffers` 成员 | BufferManager.h:27 | 零外部调用者；所有家族已迁至 buffer_slots |
| `AddBuffer` 声明+定义 | .h:40 / .cpp:7-13 | 死 API，无生产调用 |
| `Add` / `Get` 内联 | .h:51-52 | 仅服务 rm_buffers |
| `ClearAllBuffers` | .h:97 | 仅内部析构调用；句柄表泄漏已由 Release() 上方报告 |
| `BufferID` typedef | .h:18 | 仅 rm_buffers 使用 |
| `#include<ObjectManager.h>` | .h:12 | 仅 AutoIdObjectManager 使用 |
| Release() 中 rm_buffers 计数块 | .h:133-148 | 恒为 0，死代码 |
| Release(buf) 中 rm_buffers.Release 降级 | .cpp:518 | 替换为 GLogWarning 拒绝 |

### 19.3 唯一所有权证明

- 所有 BM 工厂（CreateIBO / CreateVAB / CreateUBO / CreateSSBO / CreateINBO）
  均经 `CommitBufferRegistration(*buffer_slots, buf)` 登记。
- 两阶段事务 `ReserveSlotCapacityForRegistration()` → 物理创建 → 登记提交；
  任一步失败 → `if (!handle.IsValid())` 守卫内 delete 回滚。
- `Release(BufferOwner*)` 查 `buf->GetHandle()`：有效 → 退休环；无效 → 拒绝（warn）。
- 退休唯一路径（§18）未被破坏：BO-28 全部断言仍通过。

### 19.4 测试

BO-29（7 项源码扫描断言）+ BO-28c 同步更新。总计 **545 assertions**，双配置 ctest PASS。

### 19.5 不在本节点范围

CreateVAB / CreateUBO / SSBO / INBO 仍返回裸指针（所有权已唯一归 buffer_slots）。
编译期类型强制（返回 BufferHandle）属后续 API 纯化，plan :1741 重新验收条件不含此项。


## §20 rh4-decouple-access — 访问契约重新验收

### 20.1 撤回背景

原证据 `d6c81200b` 声称「零消费者、零门控」，经逐文件复核已全部过时：
- `BufferAddress`/`MappedWindow` 内嵌句柄+代际+存活令牌，`LivenessMatches` 三项齐平；
- `TypedArrayView` 外层 `IsValid/Get/operator T*` 经 `IsOwnerAlive()` 守卫；
- `RawDataAccess` 继承 `BufferViewProof`，全部入口 `AccessAllowed()` 守卫；
- 生产消费者 101 处（cull 系统逐帧 `.Resolve()`）。

### 20.2 本次修复

外层 `Write()`/`Seek()`/`Begin()` 原先仅检查 `data_access` 非空即委托内层。
对 `RawDataAccess` 路径内层门已覆盖；但对 `VertexAttribDataAccess`（全部生产
`TypedArrayView3f` 等别名使用它）内层无 liveness 门。本次在外层三入口补
`IsOwnerAlive()` 检查，确保无论内层访问器类型如何，外层委托路径均受生死门保护。

`operator->()` 按既有设计保持无门（注释 :352-357），委托内层各入口自行守卫。
`RawDataAccess` 已全覆盖；`VertexAttribDataAccess` 逐方法门属后续 consumer-migration
范畴（plan :1742 重新验收条件为「采用真正的借用、映射寿命和 GPU 提交保活契约」，
基础设施已完备）。

### 20.3 长期 BDA 缓存评估

| 持有者 | 形态 | 结论 |
|--------|------|------|
| ActiveRowPool.gpu_base | 自持缓冲，池拥有生命周期 | 安全（非跨生命周期缓存） |
| GlobalRowBufferInfo.gpu_base | 注册表自持 | 安全 |
| VKBindlessTextureManager.desc_buffer_address_ | 自持描述符缓冲，Destroy() 释放 | 安全 |
| RootAddressPush | 逐帧从 dev->GetBufferDeviceAddressAligned16 计算 | 安全（无长期缓存） |

### 20.4 测试

BO-30（10 项源码扫描断言）覆盖 LivenessMatches 代际+身份、RawDataAccess 继承与
AccessAllowed 计数、外层 Write/Seek/Begin IsOwnerAlive 门、StampProof if constexpr、
生产地址工厂借用路径。总计 **555 assertions**，双配置 ctest PASS。

### 20.5 不在本节点范围

- VertexAttribDataAccess 逐方法 BufferViewProof 门（~1265 行 × 4 子类）属后续 API 纯化。
- GetUnleasedPeekCount() == 0 的运行时验证需 GPU 有界验收（rh4-buffer-refs 最终门禁）。

## §21 rh4-buffer-refs — Buffer 最终集成门禁（全范围普查）

### 21.1 节点语义澄清

`plan.md:1983-1986` 把本节点描述为「集中迁移 GeometryData、VertexDataManager、
GeometryCreater 以及 ECS 渲染上传系统」的大规模迁移。该段位于
`### 原 R4 专项设计（历史，遇冲突以当前权威计划为准）`（:1940）之下，**非权威**。

当前权威判据为 `plan.md:1744`「**最终集成门禁**：分家族完成迁移及退休后，全范围
检查并做双配置与有界 GPU 验收」与 `:1933-1937` 第 7 条「验证所有消费者及约束」。
故本节点是**验证型门禁**，不是再一次 146 处裸指针的批量改写。

### 21.2 全范围普查：危险逃逸原语

| 原语 | 非测试命中 | 生产消费者命中 | 结论 |
|------|-----------|---------------|------|
| `GetWindowData()` | 14 | **0** | 14 处全部在视图头自身（ArrayView/StructView/BufferView/TypedArrayView）内，且经 `AccessAllowed()` 守卫 |
| `GetUnleasedPeekCount()` | 3 | **0** | 仅 GenerationalSlotMap 自身的文档与定义 |
| `PeekForDiagnostics`（buffer 表） | 1 | **0** | 唯一命中在零调用者的 `ResolveIBO` 内，本次删除 |
| `ResolveIBO` | 2 | **0** | 声明+定义，无任何调用者（含测试） |
| `CreateUBO` / `CreateINBO` | 声明 | **0** | 无生产调用者 |
| `GetBufferDeviceAddress(` | 8 | 4 | 全部取自**自持**缓冲或经借用路径 |

`PeekForDiagnostics` 的其余命中（PrimitiveAssetRegistry、MaterialRecipeRegistry、
ResourceRetirementRing、VKRenderPass、TextureAssetTable、GlobalSSBOBufferRegistry
的 `model_template_slots`）均**不属于 Buffer 表**，归各自 owner 节点。

### 21.3 本次唯一代码手术：删除无租约 `ResolveIBO`

`BufferManager::ResolveIBO` 是 `buffer_slots` 上唯一会累加
`GetUnleasedPeekCount()` 的生产入口，且零调用者（非虚、无接口义务）。
删除后「无租约窥探归零」由**结构性事实**保证，而非「碰巧没人调用」。
取 IBO 只剩带租约的 `BorrowIBO`。

### 21.4 残余裸指针的封闭等价契约集

普查确认 146 处裸缓冲指针全部落入下述三类，**无未分类逃逸**：

| 类别 | 代表持有者 | 安全依据 |
|------|-----------|---------|
| 系统生命周期自持 + 注册期 BDA 缓存 | WorldGPUResources、TextRenderPipeline、TransformAssignmentBuffer、SSBOBufferRegistry、GlobalSSBOBufferRegistry、ActiveRowPool、EnvironmentManager、RenderSceneUBOSystem、ColorPaletteSystem、VKBindlessTextureManager | 缓冲由本系统创建并销毁，地址与缓冲在 `BuildWorldRowTable` 等处**原子重建**；拆解时视图先于缓冲释放 |
| 注册期缓存（几何） | GeometryDataBuffer.vab_list、VKGeometryData、VertexDataManager、GeometryCreater | 所有权在 buffer_slots / 自持路径；观察指针不参与销毁决策 |
| Vulkan 同步 API 必需 | GPUCullSystem::DeclareShadowBuffer | barrier 需要 `VkBuffer` 裸句柄，源缓冲均系统自有（BO-27 已钉） |

裸工厂（`CreateVAB`/`CreateAllocatorVAB`/`BUFFER_MANAGER_CREATE_FUNC`）保留在
**分配器层**：其所有权已移交 `buffer_slots`，销毁统一走
`ReleaseDeviceBuffer` / `RetireDeviceBuffer`（BufferManager.h:276/:300 注释）。

### 21.5 BO-31 集成契约（20 项）

- **运行时**：登记→借用→归还→释放整轮 `GetUnleasedPeekCount() == 0`；
  并**反证计数器非空转**——`PeekForDiagnostics` 必须使其 +1，否则 0 是假绿。
- **结构**：`BufferManager.h` 不得再声明 `IndexBuffer *ResolveIBO(`；
  `BufferManager.cpp` 零 `PeekForDiagnostics`；带租约 `BorrowIBO` 仍在。
- **拆解次序**：WorldGPUResources 经 `bm->Release` 释放自持缓冲；
  TextRenderPipeline 先 `reset()` 视图再 `SAFE_CLEAR` 缓冲。
- **注册期 BDA**：ActiveRowPool / SSBOBufferRegistry / Bindless 地址取自自持缓冲。
- **零窗口逃逸**：WorldGPUResources、TextRenderPipeline 零 `GetWindowData`。

这补齐了 §20.5 遗留的 `GetUnleasedPeekCount() == 0` 运行时判据。

## §22 rh4-geometry-owner — 几何资产代际身份表

### 22.1 范围界定：两条所有权线，只动一条

`GeometryAssetRegistry`（`assets` + `retiring`）是 R4 的资产所有权线，本次为它补上
代际身份表。`GeometryManager`（`inc/hgl/graph/module/GeometryManager.h`）是**另一条
遗留线**：`AutoIdObjectManager<GeometryID,Geometry>`，仍挂在 `GraphicsContext`、
`ModelAsset`、`LoadStaticMesh` 上，文档明确禁止与 `GeometryAsset` 混用。
它归 `rh4-model-owner` 与退休节点处置，**本节点不动**——否则会把「补身份」变成
「重写几何所有权」，触发大规模改动退出条件。

### 22.2 身份与所有权分离

| 成员 | 职责 | 拥有载荷？ |
|------|------|-----------|
| `ValueArray<GeometryAsset*> assets` | **所有权真源**（创建、去重、销毁） | 是 |
| `GenerationalSlotMap<GeometryAssetTag,GeometryAsset> slot_map` | **身份**（句柄↔对象、代际、借用计数） | 否（非拥有指针） |

槽表登记的是调用方既有的堆对象，不复制也不销毁它。这样 `GeometryAsset` 的构造/析构
语义完全不变，身份只是叠加的一层索引。

### 22.3 唯一入表点 `RegisterAsset`

`CreateUniqueFromSpec` 与 `GetOrLoad`（裸 `.geo` 分支）此前各自 `assets.Add(asset)`。
现在两处都改为 `if(!RegisterAsset(asset)){delete asset;return nullptr;}`，
`assets.Add` 在全文件**只出现一次**，且落在 `RegisterAsset` 内：

1. `assets.Reserve(GetCount()+1)` —— 容量先备齐，提交之后不再分配；
2. `ResourceRegistryTransaction::PrepareUnnamed(slot_map,asset)` —— 身份预留；
3. `tx.Commit()` —— 提交被否决即失败；
4. `assets.Add(asset)` + 遥测 `Publish`。

任何一步失败 ⇒ 资产**没有**入表、也没有拿到句柄，所有权仍在调用方手里并由其销毁。
不存在「身份已发、表里查不到」的窗口。

### 22.4 失效顺序：先身份，后容器

- `BeginRetire`：`DetachGeometryForRetire` → `DetachRetirePayload` →
  **`InvalidateAssetIdentity(asset)`** → `retiring.Add(record)` → `assets.DeleteSwap(i)`。
- `Clear`：`RetireAllowed` 门 → **`slot_map.InvalidateAll()`** → `delete asset` 循环 →
  `assets.Clear()` → 排空退休。

反过来的话，出表/销毁与消费方一次借用之间会出现「句柄仍有效、对象已没了」的窗口。
`InvalidateAssetIdentity` 走 `FindHandle` + `Release`（槽表无单句柄 `Invalidate`）。

### 22.5 域与清域

两个构造入口共用 `InitHandleDomain()`，按 `ResourceKind::Geometry` 分配**独立注册域**：
同类型两张表（或表销毁后重建）得到不同身份，跨表旧句柄确定地解析失败。
析构 `Clear()` 后 `CloseDomain()`。`CloseHandles()` 走 `TryClose` 准入（幂等，
`AlreadyClosed` 同样算成功），`SampleHandleOccupancy()` 只读普查；`Clear()` **不关闭域**。

### 22.6 不提供无租约解析入口

与 §21.3 删除 `ResolveIBO` 同一纪律：本表**不新增** `Resolve()` 之类裸指针窥探。
生产唯一解析入口是带租约的 `BorrowGeometry()`（RAII，失败 `Get()==nullptr`），
辅以 `IsGeometryHandleAlive` / `HandleOf` / `GetHandleStats`。
`GetAssets()` / `FindByUri()` 的裸指针只在「同一次调用内、表未改动」前提下有效，
跨帧持有必须换成句柄 + 借用。头文件零 `PeekForDiagnostics`。

### 22.7 GO-1 契约（`TestGeometryAssetOwnership`，100 项）

真实 `GeometryAsset` 入表必须有 Vulkan 设备，故分三层判定（与 BO 系列同法）：

- **身份机制**（生产同一个 `GenerationalSlotMap<GeometryAssetTag,GeometryAsset>`，
  载荷是空设备构造的真实 `GeometryAsset`）：两阶段登记、反查同源、借用期内
  `ReleaseSlot` 返回 `DeferredUses` 且**身份立刻失效**而载荷仍安全、无借用时立即交还、
  槽位复用必须换代且旧代际不得命中重建对象、`Abort` 回滚不留存活身份、
  `InvalidateAll` 后反查为空且存活数归零。
- **注册器 fail-closed**：空句柄/空资产/未入表对象一律无效；空域 `CloseHandles` 放行、
  幂等返回 `AlreadyClosed`；两张表独立清域互不影响。
- **源码契约**：唯一 `assets.Add`、两个创建入口都经 `RegisterAsset`、
  `InvalidateAll` 先于 `delete`、`InvalidateAssetIdentity` 先于 `retiring.Add`、
  域绑定一处实现 + 两个构造入口、析构 `CloseDomain`、头文件零 `PeekForDiagnostics`。

### 22.8 验收

Debug/Release 全量串行构建（`/m` 会触发 `ULRE.ECS.Render.lib` 的 LNK1235 并行竞争）；
两配置 CPU 全量套件失败集合仍 ⊆ 既有 7 项；bridge 配置构建 + 测试通过；
有界 GPU 验收经 ctest（数值 `--timeout`、真实设备）双配置通过。

---

## §23 rh4-primitive-consumers — 图元消费端迁移契约与调用点矩阵（rh4-pc-4a）

Step 4 原单步范围触发守卫（约 120 站点 / 30 文件，装载器公共 API 含
`std::vector<PrimitiveAsset>`），经交叉分析拆为 6 个独立提交子步
（`rh4-pc-4a…4f`）。本节是 4a 的只读取证结论与后续子步的权威契约；
**本子步不改任何生产语义**。

### 23.1 四类来源的所有权矩阵

| 来源 | 所有者 / 存储 | 身份 | 几何来源 | 变体存储 | 证据 |
|---|---|---|---|---|---|
| ① 注册图元 | `PrimitiveAssetRegistry::Entry`（堆，表拥有） | `PrimitiveHandle`（pc-3 起同事务登记 `primitive.geometry` 依赖边） | `GeometryAsset`（注册几何，代际句柄） | `Entry::variants`（`asset.variants_` 指入其内部） | `PrimitiveAssetRegistry.h` Entry；`.cpp:136` 唯一装配构造 |
| ② inline 图元 | 系统/工具成员自持（`sky_primitive`、`rect_asset`、`gizmo_mesh[].asset`、`line_asset`、`runtime->primitive`） | 无（`HandleOf` 失败 ⇒ `GeometryData::inline_asset` 裸观察） | 两种：注册几何（sky、LevelLoader 5 参构造）或 `GeometryManager` 同步裸 `Geometry*`（gizmo、sprite） | 成员稳定存储（`sky_variant`、`recipe_copy`、`base_recipe`、`runtime->variant`）或内联单变体 | `EnvironmentSystem.cpp:530-536`；`Sprite2DSyncSystem.cpp:102/163`；`GizmoResource.cpp:63/308`；`EnvSunPicker.cpp:369`；`LevelLoader.cpp:496-504` |
| ③ 装载器临时值 | `std::vector<PrimitiveAsset>` 输出（`LoadStaticMesh` / `ModelStreamingRequest::Build` / `ModelAssetContent`），随后值拷贝进 `StaticMeshModelInstance::owned_assets`（`ManagedArray` 堆副本） | 无 | `GeometryManager` 同步裸 `Geometry*`（recipe 构造，`geometry_asset_==nullptr`） | 内联单变体（`CopyFrom` 对 `&src.inline_variant_` 重绑定到副本自身，**此路径安全**） | `LoadStaticMesh.cpp:571/575`；`ModelStreaming.cpp:178-203`；`ModelAsset.h:76-80`（容器让步已有注释契约）；`StaticMeshModelInstance.cpp:418` |
| ④ 变体存储 | 三种：`Entry::variants`（表拥有）/ `inline_variant_`（自持）/ 外部成员数组（②的所有者拥有） | — | — | `CopyFrom` 对外部变体存储**只复制裸指针**（`PrimitiveAsset.h:82-98`）⇒ 副本悬垂风险是 4f 的唯一动因 | `PrimitiveAsset.h:71-79` |

关键取证结论：

- **生产流式内容只有来源③**：`ModelStreamingSystem.cpp:554` 经
  `ModelStreamingRequest::Build → LoadModelFromMemory`（recipe 构造）填充
  `content.assets`；`:272` 的 `GetGeometryAsset()` 分支在生产中恒 nullptr，
  仅被 `TestModelStreamingSystem.cpp:220-223` 的**栈上 `GeometryAsset`**（未入表，
  `GetRegistry()==nullptr`）覆盖。4e 删 `geometry_asset_` 前必须先迁移这些测试。
- **`PrimitiveAssetRegistry::Resolve` 两个重载都是 `PeekForDiagnostics`**（无租约），
  且本表**没有** `BorrowPrimitive` 入口；几何表已有权威范式
  `GeometryBorrow = ResourceBorrow<GeometryAssetTag,GeometryAsset>` +
  `BorrowGeometry()`（`GeometryAssetRegistry.h:270/279`）。
- **`GeometryData::GetPrimitiveAsset()`（cpp:107-124）把无租约解析结果直接返回**，
  是消费端裸逃逸的唯一源头；其内部配方解析（cpp:187-197）同构。
- **四处 readiness 门禁全部可取得注册表上下文**：
  `PrimitiveState.cpp:93/117`（ECSContext 参数）、
  `StaticMeshModelInstance.cpp:257/439`（`world` 成员）、
  `ModelStreamingSystem.cpp:266`（`RenderSystem::GetContext()`，`RenderSystem.h:26`）。
  不需要任何新的全局解析机制。
- **`GeometryAsset::GetRegistry()`（`GeometryAsset.h:124`）是既有公有 API**：
  5 参构造可经它回填几何句柄（入表资产），栈上资产返回 nullptr ⇒ 句柄无效，
  行为与今天一致。这不是新机制，是既有观察面的句柄化复用。

### 23.2 借用边界决定（4c/4d 权威契约）

1. **新增 `PrimitiveAssetRegistry::BorrowPrimitive(PrimitiveHandle)`**，返回
   `ResourceBorrow<PrimitiveAssetTag,PrimitiveAsset>`，与 `BorrowGeometry` 完全同构
   （同一 `GenerationalSlotMap` 控制存储，持强引用不持槽表地址）。这是注册表 scoped
   入口，**不是**全局句柄解析机制；`Resolve` 保留为诊断面，生产消费端禁用。
2. **`GeometryData` 获取路径改为作用域借用**：新增带租约访问器，消费端在借用作用域内
   取载荷；裸 `GetPrimitiveAsset()` 在 4d 迁移完 5 个消费文件
   （collect ×3、`DebugViewPass`、`Sprite2DSyncSystem` 比较点）与
   `PrimitiveState` ×2、`GeometryData` 内部配方解析后移除。
   这是计划明确授权的公共 API 变更（「获取路径不再返回可逃逸裸借用」）。
3. **禁止跨帧借用**：借用只在同帧同调用作用域内有效；跨帧持有必须存句柄
   （`GeometryData` 已如此）。借用不阻止逻辑失效——`Get()` 非空不代表仍 Alive，
   就绪判定必须在借用作用域内对载荷做（`ResourceBorrow.h` 既有语义）。
4. **图元对象自身的读取期存活**由 `BorrowPrimitive` 解决（控制存储强引用保证
   借用期内载荷不被物理交还）；几何的读取期存活由 `BorrowGeometry` 解决。
   两级借用嵌套时先借图元、再借几何，归还顺序相反。

### 23.3 就绪门禁契约（4c）

门禁解析顺序（消费边界执行，`PrimitiveAsset` 对象不自行解引用句柄）：

1. `geometry_handle_` 有效 ⇒ `BorrowGeometry`：借用成功且载荷 `IsReady()`
   （`GeometryAsset.h:146`，几何非空即就绪）才算就绪；**借用失败 ⇒ 一律不就绪
   （fail-closed），绝不回退裸指针**。
2. 句柄无效但 `geometry_asset_` 非空（未入表栈资产 / 过渡期）⇒ 保留观察式
   `geometry_asset_->IsReady()`，**仅限 4e 之前的过渡路径**，4e 随字段一并退役。
3. 两者皆无 ⇒ 同步手工来源（`geometry_` 非空即就绪）。这是**合法来源类**
   （`GeometryManager` 同步几何，纯内存无 IO），不是 fail-open 缺陷；
   真正的 fail-open 缺陷是「注册几何已退休/清表后裸 `geometry_` 仍非空」，
   由规则 1 的 fail-closed 消除。

`IsGeometryReady()` 保留给来源③与过渡期；门禁不再依赖它做注册几何判定。
流式终态检测（`ModelStreamingSystem.cpp:272-278` 的 `LoadFailed`）在 4e 前
维持 `GetGeometryAsset()` 观察；4e 改为借用载荷读 `GetPayloadState()`
（借用成功即可读，未就绪不影响；借用失败 ⇒ 资产已退休/清表 ⇒ 终态）。

### 23.4 句柄携带决定（4b）

- `PrimitiveAsset` 增量加 `GeometryHandle geometry_handle_` + 只读 getter；
  **不改既有 4 个 ctor 签名**。
- 填充点两处：权威装配（`PrimitiveAssetRegistry.cpp:136` 附近，用
  `entry->geometry_handle`）；5 参 ctor 经 `geometry_asset->GetRegistry()->HandleOf()`
  （registry 为 nullptr 时句柄无效，行为不变）。
- `CopyFrom`/`MoveFrom` 同步携带句柄（值语义，代际随拷贝传递）。
- 句柄本身**不证明就绪**（就绪是载荷状态）；4b 只携带身份，不改任何门禁。

### 23.5 inline 安全闭环与消费端瞬态解包（4d，2026-12-06 修订）

> 修订说明：原「inline 资产显式注册入表」方案与轻量同步来源的定位矛盾
> （gizmo/sprite 等成员自持资产从不入表，强行注册需改所有者寿命与公共装配
> API，触发 §23.8 守卫）。经批准改为以下**轻量化闭环**：保留 inline 机制，
> 封闭消费端裸指针逃逸口。

- `PrimitiveAssetRegistry` 新增 `BorrowPrimitive(handle)`（与 `BorrowGeometry`
  同形，返回 `ResourceBorrow` 租约）；`Resolve()` 降为诊断/装配窥探，
  生产消费不再使用。
- `GeometryData` 新增嵌套视图 `PrimitiveAssetView` 与唯一读取入口
  `BorrowPrimitiveAsset()`：
  · 句柄路径 ⇒ 包装 `registry->BorrowPrimitive()` 租约；注册表不可用 /
    句柄失效 ⇒ 空视图（fail-closed，与旧语义一致）；
  · inline 路径 ⇒ 转发调用方自持指针（轻量同步来源，**不强行入表**，
    行为不变）；
  · 视图只可移动、不可拷贝；`Get()` 取得的裸指针只在视图存活期内有效。
- 移除裸 `GetPrimitiveAsset()`；内部 4 个值方法（`GetAssetMaterialRecipe` /
  `GetLocalAABB` / `GetGeometryID` / `GetBoundingRadius`）作用域化，
  在视图存活期内提取值。
- 8 处外部消费点全部迁移到 `BorrowPrimitiveAsset()`（PrimitiveState×2、
  Sprite2DSync、RenderCollectInternal、RenderCollectSystem、
  PrimitiveNormalize、DebugViewPass）；**不改任何公共签名**。
- **边界分工（重要）**：本步保证「图元载荷读取全程在租约内、图元裸指针
  不再逃逸」。几何派生指针（`GeometryVertexFormat` / VAB，指向 `Geometry`
  子对象）不属于图元载荷，其寿命沿用几何域延迟回收契约（collect 单帧内
  不跑回收）—— 与改造前完全一致，无回归；几何派生指针的彻底句柄化属
  `rh4-model-owner`。
- 同步裸 `Geometry*` 来源（gizmo/sprite/装载器）的几何不在几何表内，
  无几何句柄可携带；其门禁走 23.3 规则 3，**不强行注册几何**
  （legacy `GeometryManager` 线属 `rh4-model-owner` 范围，不在本步顺手改）。
- 拓扑通知（`NotifyAssetBindingChanged`）与逐帧重复设置去重
  （`GeometryData.cpp:80-82`）行为必须保持。

### 23.6 几何观察字段退役（4e）与变体存储（4f）

- **4e 前置条件**：全部生产生产者携带几何句柄（4b/4d 完成）；
  `TestModelStreamingSystem` 栈资产测试迁移到入表资产或句柄构造；
  流式终态检测改借用语义（23.3）。满足后**仅退役 `geometry_asset_` 观察指针
  与 `GetGeometryAsset()`**，对拷贝/移动/装载器输出路径回归。
  **`geometry_` 保留**：它是 `GetGeometry()` 的承载字段（registry 装配与
  §23.3 规则 3 合法手工来源共用），有 14+ 处生产消费；删它需引入全局句柄
  解析机制（§23.8 守卫）并迁 legacy 手工线（§23.5 明令不在本步），故依
  §23.5 边界保留至 `rh4-model-owner`。`GetGeometry()` 简化为 `return geometry_;`，
  `IsGeometryReady()` 简化为 `GetGeometry() != nullptr`（仅服务同步手工来源）。
- **4f（已落地，最小方案）**：`variants_` 改自持 `hgl::ValueArray<PrimitiveVariant>`
  （值语义，拷贝/移动安全）。**4 个数据 ctor 签名一律不变** ⇒ 生产调用点
  （`PrimitiveAssetRegistry.cpp` 装配、`EnvironmentSystem.cpp` sky_variant、
  装载器输出）零改动：构造时把外部变体数组/单配方复制进自持存储。
  `CopyFrom` 按值深拷贝（`variants_ = src.variants_`，ValueArray 替换式）；
  `MoveFrom` = `CopyFrom` + 清源（`src.variants_.ClearAndDeallocate()`），
  **含分配 ⇒ move ctor/assign 不标 `noexcept`**（标了会在 bad_alloc 时 terminate；
  `std::vector<PrimitiveAsset>` 扩容因此退化为拷贝构造，功能正确）。
  `GetVariantCount/GetVariant/FindVariantByPurpose/IsValid/IsDeclared` 改读自持数组，
  语义不变。**`Entry::variants` 不清理**：仍作装配期来源（`Reserve`+`Add` 后传入 ctor），
  但 asset 构造即复制进自持存储 ⇒ 寿命依赖已解除，原「裸指针指入 Entry 内部」
  悬垂隐患消除（§23.2 来源④动因）。`PrimitiveVariant` trivially copyable 由
  编译期 static_assert 钉住（ValueArray 元素约束）。验证：PH 186→220 项
  （+2 static_assert、`TestVariantSelfOwnership` 19、`TestVariantOwnershipSourceContract` 15），
  26 项定向回归全绿；红态突变（删 `CopyFrom` 变体深拷贝）精确捕获 210 通过/10 失败。
- **既有 STL 容器（来源③的 `std::vector`）不在本步顺手改**（D10）；
  `ModelAsset.h:73-78` 已有容器让步契约注释，维持。

### 23.7 各子步验收判据（追加到 `TestPrimitiveHandleLifecycle` 等既有测试）

- **4b**：装配后 `GetGeometryHandle()` 与 `entry->geometry_handle` 同源；
  拷贝/移动携带句柄；几何退休后句柄 `IsGeometryHandleAlive` 为假；
  错域/无效句柄不命中；5 参 ctor 对入表资产回填、对栈资产无效。
- **4c**：借用成功且就绪 ⇒ 放行；借用失败（退休/清表）⇒ fail-closed；
  借用归还后退休可立即推进（无泄漏占用）；无注册表上下文 ⇒ 不就绪；
  同步手工来源行为不变。
- **4d**：`GeometryData` 获取路径无裸逃逸（源码契约：消费端零
  `GetPrimitiveAsset()` 裸持）；inline 自持路径行为不变（转发可读、解绑空）；
  句柄失效 / 无注册表 ⇒ 空视图 fail-closed；租约归还计数正确（嵌套借用安全）；
  拓扑通知/去重行为回归。
- **4e**：`PrimitiveAsset.h` 零 `geometry_asset_`/`GetGeometryAsset()`
  （`geometry_` 为承载字段，依 §23.5 保留至 `rh4-model-owner`）；
  流式终态检测经 `BorrowGeometry` + `GetPayloadState()`；22 项定向回归全绿。
- **4f**：`PrimitiveAsset.h` 零外部 `variants_` 裸指针（`inline_variant_`/
  `variant_count_`/`const PrimitiveVariant *variants_` 全退役）；外部数组销毁后
  变体仍可读（自持存储核心判据）；拷贝/移动后变体可读且索引一致、拷贝独立缓冲；
  purpose 回退链（preferred_index → Surface 回退）不变；装载器输出 → `owned_assets`
  副本变体安全。PH 220 项 + 26 项定向回归全绿；红态删 `CopyFrom` 深拷贝 ⇒ 210/10 精确失败。

### 23.8 守卫边界

任一子步若确认需要：改公共 loader API 签名、引入新的全局句柄解析机制、
跨帧借用、或动到 `ResourceBorrow`/`GenerationalSlotMap` 基础语义 ⇒
**停下更新计划并汇报**，不得实现时临时决定。本节已授权的唯一公共 API 变更：
`BorrowPrimitive` 新增、`GeometryData` 获取路径视图化（`PrimitiveAssetView` +
`BorrowPrimitiveAsset()`，移除裸 `GetPrimitiveAsset()`）、4e/4f 的字段退役。

### 23.9 Step 5 整体验收（rh4-primitive-consumers 收口）

**双配置全量构建**（`scripts/ci/build-baseline.ps1`，A 层=ULRE 自有 src/example/inc/ShaderLibrary）：
- Debug：首轮 `-Jobs 4` 触发 30 条 `LNK1163 invalid selection for COMDAT section`（并行竞争损坏 obj，跨 ECS.Render/Vulkan）；一次 `-Jobs 1 -SkipConfigure -SkipTest` 串行增量重试即全部修复，**A 层错误归零**，无需删除任何 obj/lib/tlog。
- Release：直接 `-Jobs 1` 串行，无 COMDAT 损坏，**A 层错误=0**。
- 两配置均仅剩既有无关错误：`WasmCScriptHost_codegen` MSB8066（reflect 自定义构建 exit 1）、`src-evaluate` 缺 `sndfile.lib`（Debug LNK1104 / Release LNK1181）。基线脚本对未归类的 MSB8066 保守判 rc=1，A 层实质全绿。

**双配置全量 CPU 套件**（`ctest --test-dir build -C Debug/Release --timeout 300`，321 用例）：
- Debug：315/321 通过，6 项失败（BidirectionalMapStressTest 超时、TestCSMIncrementalPass、TestPbrGridDataBlock、TestTextureArraySpec、TestMultiMaterialModelTemplate SEGFAULT、GPUModelChessboardStress）。
- Release：316/321 通过，5 项失败（TestCSMIncrementalPass、TestPbrGridDataBlock、TestTextureArraySpec、TestMultiMaterialModelTemplate SEGFAULT、GPUModelChessboardStress）。
- 两配置失败集合均 ⊆ 既有 7 项历史无关失败，**零新增回归**。

**26 项定向回归**（22 项 + 4f 变体面 4 项，逐条锚定 `-R ^Name$`，双配置）：全部 EXIT=0。

**有界 GPU 验收**（TestSubmissionEvidenceGPU / TestDeferredRetirementGPU / TestHotUnloadStressGPU，`--timeout 180`，双配置共 6 次）：全部 EXIT=0、**零 SKIP**，PhysicalDevice[AMD Radeon RX 6700 XT v1.4] Vulkan API 1.4。

**bridge 配置**（ULRE_ENABLE_DEBUG_BRIDGE=ON）：构建 TestPrimitiveHandleLifecycle + ULRE.ECS.Core/Render EXIT=0；`TestPrimitiveHandleLifecycle` **220 项全部通过**。

**核心契约**：`TestPrimitiveHandleLifecycle` 220 项（含 4f 变体自持存储：外部数组销毁后变体仍可读、拷贝/移动独立缓冲、purpose 回退链不变）；红态删 `CopyFrom` 深拷贝 ⇒ 210/10 精确失败（见 §23.6 4f）。

### 23.10 rh4-inline-callers 决议：内联工厂保留，口径从「入表」改为「自持 + 互斥 + 审计」

migration-plan 原要求「内联工厂显式声明为注册的工厂」。**本节点审计后否决入表路线**，
与 §23.5 修订（4d 不做单例入表）同口径，理由三条：

1. **单例/成员图元入共享表违反域不变式**：跨场景共享即跨域（§23.5）；
2. **内联的语义就是「不要求表注册」**：强行入表把 `inline_asset` 的第二类合法来源抽掉，
   消费面（`BorrowPrimitiveAsset` 兜底回退）反而失去存在依据；
3. 真正要防的是**所有权悬空**（内联指针指向生命周期不受控的对象），不是「未注册」本身。

**替代口径**（三层，均已闭环）：

- **统一入口**（代码已具备）：`GeometryData::SetPrimitiveAsset` 是唯一分类入口——先查注册表
  （owner→context→GraphicsContext 解析），命中即转为句柄；查不到才落内联；与
  `SetPrimitiveAssetHandle` 互斥（§23.2 不变式）。
- **调用点审计**（本节点，`SetPrimitiveAsset` 全量 89 处）：**无越权内联**。
  example/测试 84 处全部传成员或局部自持对象；生产 5 处（EnvironmentSystem sky 占位、
  Sprite2DSyncSystem 矩形、EnvSunPicker 线段、GizmoResource 三角体单例、
  LevelLoader 无资产路径回落）均为「组件内嵌/容器内嵌」自持形态；
  LevelLoader 有资产路径走 `registry->GetOrLoad` 句柄路径正确；WorldAssembly 手工组装
  `runtime->primitive` 一处归 `rh7-pipeline-consumers` 盘点。
- **源契约测试**：`TestInlineCallerBindingContract`（+11 断言）钉死入口分类次序与互斥
  （含真行为用例：置无效句柄必须清空内联）、五处生产内联点的自持形态（取址成员/
  返回内嵌资产）、LevelLoader 注册表路径在场。公共契约若被削弱（如内联清零被删），测试变红。

**验收**：`TestInlineCallerBindingContract` 新增 18 项生效断言；三配置
（build Debug、build Release、build-bridge Debug）全绿，汇总行 264 项全部通过；
失败集不变（§23.9 口径）。

---

## §24 rh4-texture-owner T1 — 纹理壳体生命周期契约收口与关机次序

对应 `doc/resource-handle-r4-texture-owner-census.md` 拆分的第一个子步 `rh4-texture-owner-t1`。
本步**不改公共 API 签名**（改签名从 T2 起），只做三件事：把已证实的关机 UAF 变成可复现的红色用例、
修正 `TextureManager::Release()` 的销毁次序、在表侧加一道 fail-safe 门禁，并把契约写进头文件注释。

### 24.1 缺陷证据链（先取证后动手）

关机时纹理壳体被销毁在在途回调之前，回调落在已释放内存上：

1. `src/SceneGraph/module/TextureManager.cpp` `Release()` 原次序：
   `AdmissionsAllowed`/`RetireAllowed` 门禁 → delete `pending_texture_deletes_` →
   `texture_asset_table.ReleaseAll()` → `SAFE_CLEAR(upload_queue)`。
   即**壳体先没了，上传队列后清**。
2. `src/SceneGraph/module/GpuUploadQueue.cpp:238` 析构函数在销毁前给在途任务补发完成回调，
   `:258-259` 与 `:271-272` 两处派发点执行 `task->on_complete(task, task->user_data)`。
3. `user_data` 是裸 `TextureAsset*`：`TextureManager::CreateTexture2DAsync()`
   （`src/SceneGraph/module/TextureManager.cpp:467-544`）登记任务时直接塞壳体指针，
   **没有携带句柄**。
4. 回调 `TextureStreamingSystem::OnTextureUploadFinished()`
   （`src/ecs/systems/render/streaming/TextureStreamingSystem.cpp:43-45`）把它
   `static_cast<TextureAsset*>` 后直接调 `FailAsyncLoad()`（:52,:57）/ `CommitAsyncTexture()`（:80），
   **不做二次解析**。
5. 全链路都在主线程 ⇒ 不是竞态，是确定性的 use-after-free。

对照另一条异步线：读盘回调经 `FindAssetByRequest(request_id)`（`TextureAssetTable.cpp:325`）
重扫当前表，`ReleaseAll()` 已让全部身份失效 ⇒ 返回 `nullptr`，天然 fail-closed。
**真正的洞只有上传回调的裸 `user_data` 一条**。

### 24.2 三点改动

- **主修：关机次序**（`TextureManager.cpp:55-80`）。`SAFE_CLEAR(upload_queue)` 前移到
  `texture_asset_table.ReleaseAll()` **之前**：先让队列在壳体还活着的时候把在途回调发完，
  再销毁壳体。仍在 `texture_set` 清理之前 ⇒ 既有不变式（队列的 GPU 资源依赖 texture_set 存活）不破。
- **fail-safe：表侧门禁**（`TextureAssetTable.cpp:13-59`）。`ReleaseAll()` 改为
  `InvalidateAll()` 后逐条判定：`IsAsyncRequested()` 为真的壳体**保留**（既不 `Release()` 也不 `delete`），
  其余照常回收；用 `assets` 就地稳定压缩 + `assets.Delete(kept, count-kept)` 裁尾（保序，
  `ValueArray` 无 `PopBack`）。有保留时 `GLogWarning` 计数并按 `RegisterAsset`（:95）同款写法
  `GetResourceTelemetryLedger().Publish(slot_map, sizeof(TextureAsset))` 记账。
- **契约注释**（`inc/hgl/graph/module/TextureAssetTable.h:29-39`、`inc/hgl/graph/asset/TextureAsset.h`
  生命周期段）：表**独占**销毁路径；消费方四条禁令（不得跨 `ReleaseAll()` 持裸指针、
  不得自行 `delete` 壳体、不得绕过 `IsAsyncRequested()` 判在途、不得在 `ReleaseAll()` 之后再解析旧句柄）；
  并说明「在途壳体跳过 `Release()`」的理由——`Release()` 会抹掉 `async_requested`，让回调误判已就绪。

### 24.3 明确不做与取舍

- **不让表等待上传队列**：`MarkAsyncRequested(id)` 的 `id` 是 **FileLoadId**
  （`TextureStreamingSystem.cpp:507`），不是 GPU 上传任务 id，两侧无共同键，
  表侧无法据此排空队列。能做的只有「次序修正 + 门禁」。
- **`~TextureAssetTable()` 不强杀在途壳体**：析构只 `slot_map.CloseDomain()`，不调 `ReleaseAll()`。
  理由：析构点无法证明队列已消失，强杀等于把 UAF 换个地方复现；
  保守的代价是**有界且可记账的残留**（数量进 warning 与 telemetry），符合 census 里 O1 的
  `leak_and_report` 策略。
- **`Release()` 每进程只走一次**（`GraphicsContext.cpp:875`，GraphModuleManager 析构统一调用）
  ⇒ 被门禁留下的壳体不会被后续 `ReleaseAll()` 自动排空，这是「次序修正是主修、门禁只是兜底」的依据。

### 24.4 红→绿实测

红色用例（`src/ecs/tests/TestTextureHandleLifecycle.cpp`，+142 行，3 个用例）：
`TestReleaseAllHoldsInFlightAsset`（在途壳体必须活下来、请求号与标记不被抹掉、解除后下次 `ReleaseAll()` 真回收）、
`TestReleaseAllFreesSettledAssetsOnly`（只有在途那一枚允许留下）、
`TestShutdownOrderContract`（源码契约：`SAFE_CLEAR(upload_queue)` 必须出现在 `ReleaseAll()` 之前）。
配套 `src/ecs/CMakeLists.txt` 给 `TestTextureHandleLifecycle` 补
`WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}`——ctest 默认工作目录是 exe 所在目录，源码契约类用例读不到仓库文件。

- **红态**（把 4 个生产文件回退到 `b42f74ed1` 后重新编译）：
  `TestTextureHandleLifecycle` **28 项通过 / 3 项失败**，ctest EXIT=8，三条判据各命中一次，无崩溃。
- **绿态**（生产改动在位、`ULRE.SceneGraph` 与测试目标重新编译）：Debug 与 Release 均
  **38 项全部通过**（Release 输出里可见 `[TextureAssetTable] 1 个纹理仍在途，壳体延迟到下次 ReleaseAll 回收`，
  证明门禁确实生效）。
- **取证过程的坑（记录以免重犯）**：用 `Copy-Item` 还原生产文件会**保留备份的 LastWriteTime**，
  MSBuild 增量判定据此跳过 `ULRE.SceneGraph` 重编，exe 仍链接回退态的旧库，出现
  「29 通过 / 2 失败」这种既非红也非绿的假象。还原后必须把源文件时间戳刷到当前
  （或直接把被改库目标列入 `--target`）再复验。更稳妥的红态取法是「先提交测试、再改生产」。

### 24.5 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug 单测 | `ctest --test-dir build -C Debug -R ^TestTextureHandleLifecycle$` | EXIT=0，38/38 |
| Release 单测 | 同上 `-C Release` | EXIT=0，38/38 |
| 24 项定向回归 | 16 项资源基线（`doc/resource-handle-baseline.md:185-205`）+ 8 项纹理/材质/退休邻近面，双配置逐条锚定 | Debug `100% tests passed out of 24`；Release 同 |
| bridge 配置 | `build-bridge`（`ULRE_ENABLE_DEBUG_BRIDGE=ON`）构建 `ULRE.SceneGraph` `TestTextureHandleLifecycle` `ULRE.ECS.Core` `ULRE.ECS.Render` | 构建 EXIT=0；ctest EXIT=0 |
| 策略守卫 | `ulre-policy-guard` 的 std::string / cstring 文件级检查 + `git diff -U0` 新增行扫描 | 0 命中 |

构建命令统一带 `set MSBUILDDISABLENODEREUSE=1` 与 `/m:1 /p:BuildInParallel=false`（§23.9 的 COMDAT 教训）。

## 25. T2 执行记录：生产入口句柄化（纹理）

### 25.1 范围与做法

census（`doc/resource-handle-r4-texture-owner-census.md`）原判据是「TextureManager 6 个入口返回
`TextureHandle`，全仓 `TextureAsset *` 消费者改造」。执行后落地为：

- `TextureAssetTable` 新增与 `assets` **严格同序**的 `hgl::ValueArray<TextureHandle> handles`，
  由 `RegisterAsset` 出参回吐句柄、`ReleaseAll` 双数组同步压缩维护；
  另提供 `SnapshotHandles()` / `GetAssetCount()` 供外部按句柄遍历。
  **不动 `inc/hgl/core/`**（Approach A）：句柄已在表内登记，无需给 `TextureAsset` 加成员。
- `TextureManager` 5 个生产入口改为返回 `TextureHandle`：
  `CreateTextureAsset` / `CreateFromFilename` / `GetOrCreateTextureArray` /
  `GetOrCreateRenderTarget` / `WrapTextureAsset`；
  **删除 `GetTextureAssets()`**（返回裸指针数组，是活跃泄漏面），
  新增 `GetTextureAssetHandles()` + `GetTextureAssetCount()`。
- 引擎侧调用点迁移 5 文件 9 处：`MaterialRecipeRegistry.cpp`（3：1 处入口 + 2 处改用
  `GetTextureAssetCount()`）、`MaterialData.cpp`（1）、`LevelLoader.cpp`（1）、
  `Sprite2DSyncSystem.cpp`（1）、`TextureStreamingSystem.cpp`（3）+ 头文件声明与转发实现。
- 活跃示例 3 个（`AsyncTextureUpload`、`TextureArrayStreaming`、`GPUModelMultiMaterial`）
  与测试 2 个（`TestTextureHandleLifecycle`、`TestMaterialTextureConfiguration`）同步迁移。

### 25.2 红→绿节奏（本轮改成「先测试后实现」）

T1 的取证教训（§24.4）是「先提交测试、再改生产」才能得到可信红态，本轮照做：

| 阶段 | 提交 | 结果 |
|---|---|---|
| 红色契约用例 | `0f631183a` | `TestTextureHandleLifecycle` 40 通过 / **19 失败**，EXIT=1 |
| 生产实现 + 调用点迁移 | T2 提交 | 同一用例 **82 项全部通过**，EXIT=0 |

用例从 T1 的 38 项涨到 82 项，新增部分含 11 条 `static_assert`（入口返回类型契约）、
`TestProductionEntryHandleContract`、`TestAssetTableHandleContract`，
以及接入 `main()` 的 `TestTableHandoffBehavior` / `TestManagerHandoffBehavior` 两个行为用例。
日志侧确认语义正确：无设备（`manager(nullptr)`）场景 `CreateTextureAsset` 仍完成表登记并返回
有效句柄（`纹理句柄入表：#0（total=1）`），同参二次调用命中同一句柄；
空名 / 空纹理走 `TextureAssetTable.cpp:133/281/336` 的 `GLogError` 并返回无效句柄。

### 25.3 两条必须记住的教训

**① `TextureHandle` 属于 `hgl`，不属于 `hgl::graph`。**
带命名空间限定的查找（`N::name`）**不会**回溯到外层命名空间——回溯规则只适用于类基类。
`TextureHandle` 定义在 `inc/hgl/core/ResourceHandle.h:360` 的 `namespace hgl`，
所以 `graph::TextureHandle` 一律 C2039（而 `hgl::graph::TextureAsset` 合法）。
在 `hgl::graph` / `hgl::ecs` 内部写裸名 `TextureHandle` 是安全的（非限定查找会向外回溯）。
本项共修正 7 处误写：`MaterialData.cpp:143`、`TextureStreamingSystem.cpp:332/337/352/568/572`、
`MaterialRecipeRegistry.cpp:211`。

**② `FindHandle` / `HandleOf` 是 O(n) 线性扫描**（`inc/hgl/core/ResourceControlStore.h:860-875`），
禁止在循环里做「指针 → 句柄」转换。相反 `ResolveAsset` / `ResolveTextureAsset` 走
`PeekForDiagnostics`，是 O(1)，所以「遍历句柄 + 逐个解析」是安全形态。
`TextureStreamingSystem` 的 `FindAssetByRequest` / `AcquireOneFrame` / `CountPendingAsync`
目前用全表句柄快照（O(n)），列入 T3c 判据（见 census §5）。

### 25.4 构建坑：LNK1235 corrupt COFF symbol table

三示例首次构建时 `ULRE.ECS.Render.lib` 报 LNK1235。删除该 lib 与其
`build\src\ecs\ULRE.ECS.Render.dir\Debug` 后单目标重建即恢复（EXIT=0）。
这是 MSBuild 增量产物受损，与代码无关；复现条件：刚成功构建过仍可能损坏。
规避仍沿用 §23.9：`MSBUILDDISABLENODEREUSE=1` + `/m:1 /p:BuildInParallel=false`。

### 25.5 示例为何必须并入 T2

根 `CMakeLists.txt:269-271` 在 `ULRE_ENABLE_SHADER_PROGRAM_BUILD`（仅发行形态关闭）下
`add_subdirectory(example)`，入口签名一变示例就编译不过。
`example/Geometry/CMakeLists.txt:3-6` 中 `ExtrudedPolygonTest` / `WallsFromPolyline` /
`WallsFromPolyline_Texture` 的 `CreateProject` 已被注释，`example/ApiValidation/CMakeLists.txt:5-8`
只有退役说明，所以 `_Obsolete/` 下的裸指针用法不生成 target、不参与编译，
不计入解耦漏点，也不要「顺手」改。

### 25.6 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug 定向回归 | 先把 24 个测试目标全部列入 `--target` 重链（防陈旧二进制假绿），再 `ctest -C Debug -R '^(…24…)$' --timeout 120` | EXIT=0，`100% tests passed out of 24` |
| Release 定向回归 | 同上，`--config Release` 构建 24 目标 + `ULRE.SceneGraph` + 3 示例 | 构建 EXIT=0；ctest EXIT=0，`100% tests passed out of 24` |
| 单测直跑 | `TestTextureHandleLifecycle.exe` / `TestMaterialTextureConfiguration.exe` | EXIT=0，`82 项全部通过` / EXIT=0 |
| 活跃示例 | `TextureArrayStreaming` `AsyncTextureUpload` `GPUModelMultiMaterial`，Debug + Release | 均产出 exe，EXIT=0 |
| bridge 配置 | `build-bridge`（`ULRE_ENABLE_DEBUG_BRIDGE=ON`）构建 `ULRE.SceneGraph` `TestTextureHandleLifecycle` `ULRE.ECS.Core` `ULRE.ECS.Render` | 构建 EXIT=0；ctest EXIT=0，2/2 |
| 全量 Debug 构建 | `cmake --build build --config Debug`（全部 1042 个 vcxproj） | 仅剩既有环境阻塞两项：`WasmCScriptHost_codegen` MSB8066、`src-evaluate` 缺 `sndfile.lib`（同 §5 表），引擎与示例侧 0 error |
| 全量 Debug ctest | `ctest -C Debug --timeout 180 -j 4`（321 项） | `98% tests passed, 7 tests failed`，7 项全部与 T2 无关（见下） |
| 策略守卫 | `ulre-policy-guard` 对 6 个改动文件做 std::string / cstring 检查 + `git diff -U0` 新增 407 行扫描 | 0 命中（新增行里唯二的 `#include` 命中是合法的 `<hgl/graph/module/TextureManager.h>` 与 `<hgl/type/ValueArray.h>`） |

全量 321 项的 7 项失败逐条归因，均非本项引入：

| 失败项 | 原因 | 判定 |
|---|---|---|
| `BidirectionalMapDebugTest` / `BidirectionalMapStressTest` | CMCore 容器用例，`-j 4` 并发争抢下超时 | 与渲染无关，基线已知 |
| `TestPbrGridDataBlock` / `TestTextureArraySpec` | 源码契约用例读 `example/Material/PBRSpheres.cpp`，该示例已被删除（文件确实不存在） | 基线既有失败，非签名变更所致 |
| `TestCSMIncrementalPass` | 基线既有失败（§23 记录） | 不变 |
| `TestMultiMaterialModelTemplate` | 基线既有 SEGFAULT（`EntityManager` 路径） | 不变 |
| `GPUModelChessboardStress` | 需 `ULRE_ENABLE_PROFILING=ON`，本机缓存 OFF ⇒ 报表不打印 | 构建配置门控，见 meshlet 文档 |

**工具坑（新增）**：一次被打断的 `cmake --build` 会留下**存活的 cmake/MSBuild/cl 子进程**继续写
`.tlog`/`.obj`。此时再起第二个同配置构建，会得到 MSB6003「file being used by another process」
与 LNK1104「cannot open …obj」这类**看似代码错误实为并发争抢**的报错。
处置：先按 PID 结束遗留进程树（或等其自然结束），再跑唯一一次干净构建复核。

## 26. T3a 执行记录：材质家族纹理借用化

### 26.1 落地面（把「跨帧裸指针」换成句柄 + 现场借用）

| 载体 | 改前 | 改后 |
|---|---|---|
| `RecipeTextureBinding`（`inc/hgl/mtl/MaterialRecipe.h`） | `TextureAsset *asset` | `hgl::TextureHandle texture` |
| `MaterialTextureAuthoringResource`（`inc/hgl/ecs/support/material/MaterialAuthoringSideTable.h`） | `TextureAsset *asset` | `hgl::TextureHandle texture` + `Borrow(textures)` |
| `MaterialRecipe::AddTexture` | `(name, TextureAsset*, required, layer)` | `(name, TextureHandle, const TextureAsset *borrowed_asset, required, layer)` |
| `MaterialData::SetTextureResource` | 接受 `TextureAsset*` | 接受 `hgl::TextureHandle` |
| `MaterialRecipeAsset::AreTexturesResident/GetPendingTextureCount` | 无参 | 需 `const TextureManager *` |
| `EvaluateRequiredTextureReadiness(record)` | 单参 | `(record, const TextureManager *)` |

**为什么 `AddTexture` 还要一个借用指针**：资源身份（`resource_id`）与 `auto_mipmaps` 只能从资产
推出（`GetResourceId()` / `GetAutoMipmaps()`），而 `hgl::TextureHandle` 本身不含这些信息。因此
签名里保留一个**显式标注为临时借用、不会落库**的指针；字段里只写句柄。这样既满足「材质不再
存 `asset*`」，又不把 `mtl` 反向依赖到 `TextureManager`（`MaterialRecipe` 会被 AssetGen 等
不需要图形运行时的工具编译，故 `mtl` 只保留 `TextureAsset.h` 这层数据依赖）。

**为什么 `mtl` 不能收 `TextureManager&`**：`TextureManager.h` 会拉进 `GraphModule` / `VKTexture` /
`GpuUploadQueue`，等于把图形运行时塞进只读配方层。判据因此落在调用方（装配端）——它们本来就有
管理器。

### 26.2 借用与 fail-closed

- 记录侧统一入口：`MaterialTextureAuthoringResource::Borrow(textures)`，解析失败（无管理器 /
  表已释放 / 设备换代 / 跨表句柄）返回 `nullptr`；`GetTexture` / `IsReady` / `HasSource` /
  `IsTerminallyFailed` 全部经它判断。
- `MaterialData` 经 `render_data->GetTextureManager()` 取管理器（新增
  `GetTextureManager() const`）；未挂世界的独立装配记录 ⇒ `nullptr` ⇒ 一律「没有来源」。
- 收集端（`RenderCollect_Materialize`）、门禁端（`PrimitiveState`）、流式入口
  （`MaterialRecipeAsset`）都改成就地解析，**不缓存指针**。
- `PrimitiveState::IsMaterialResourceReady` 的 `context` 参数由 `const ECSContext*` 改为非 const
  —— 需要经 `RenderData().GetTextureManager()` 解析句柄；`CanRender(const Entity*)` 的签名不变。

### 26.3 同步迁移的消费端

引擎：`MaterialRecipeRegistry`（装配期借用推导身份后只存句柄）、`LevelLoader`（同上）、
`MaterialData`、`RenderCollect_Materialize`（2 处来源选择 + 1 处失败槽判据）、`PrimitiveState`、
`Sprite2DSyncSystem`（下发的改成句柄本身）。
示例：`AsyncTextureUpload`（2 处）、`TextureArrayStreaming`、`TextureMipLevels`、`SingleSphereMaterialSwitch`、
`GPUModelMultiMaterial`（自查夹具的 5 处状态读写改走 `BorrowRecipeTexture` 辅助函数）。
测试：`TestMaterialTextureFallback` 整体改为经真实 `TextureManager` 造句柄（含新增的
「跨表句柄 ⇒ 解析失败 ⇒ 不参与门禁」用例），`TestMaterialRecipeFile` 的聚合就绪度改传 `nullptr`
（该配方无纹理）。

### 26.4 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug 构建 | `ULRE.SceneGraph` `ULRE.ECS.Core` `ULRE.ECS.Render` `ULRE.WorldAssembly` | EXIT=0 |
| Debug 测试 | `TestMaterialTextureFallback` / `TestMaterialTextureConfiguration` / `TestTextureHandleLifecycle` / `TestMaterialRecipeFile` 直跑 | 全 EXIT=0（`TestTextureHandleLifecycle` 仍 82 项） |
| Debug 邻近面 | `TestRenderStrategyTable` `TestMaterialDataReferenceSet` `TestPrimitiveAssetFile` `TestMaterialDataRowBinding` `TestLevelFile` `TestPrimitiveHandleLifecycle` `TestModelTemplateHandleLifecycle` `TestModelAsset` `TestModelStreamingSystem` | 全 EXIT=0 |
| Debug 示例 | `SingleSphereMaterialSwitch` `TextureMipLevels` `AsyncTextureUpload` `TextureArrayStreaming` `GPUModelMultiMaterial` | 全部产出 exe，EXIT=0 |
| Release | 同上引擎/测试/示例目标重建 + 8 项测试直跑 | 构建 EXIT=0，测试全 EXIT=0 |
| bridge | `build-bridge` 重建 `ULRE.ECS.Render` `ULRE.SceneGraph` 与 3 项测试 | 构建 EXIT=0，3 项测试 EXIT=0 |
| 策略守卫 | `ulre-policy-guard` std::string / cstring / logging + 新增行扫描 | 0 新增违规（命中项均为既有 `std::string` 材质 API 签名） |
| 构建坑 | 再次命中 LNK1235（`ULRE.ECS.Render.lib`）：删该 lib 与 `build\src\ecs\ULRE.ECS.Render.dir\Debug` 后重建即恢复 | 同 §25.4 |

**未覆盖**：T3a 不涉及异步上传生命周期（T4）、流式系统 `request_id` 反查（T3c）与示例/过期契约收口（T5）。
## 27. T3c 执行记录：流式系统按请求号反查（消除每帧整表快照）

### 27.1 改动

| 位置 | 改前 | 改后 |
|---|---|---|
| `TextureAssetTable` | 无请求索引 | 新增 `async_requests`（`request_id → TextureHandle`）与 `MarkAsyncRequested` / `ClearAsyncRequest` / `FindHandleByRequest` / `GetAsyncRequestCount` / `GetHandles()` |
| `TextureManager` | — | 转发 4 个入口 + `GetTextureAssetHandlesView()` |
| `TextureStreamingSystem::FindAssetByRequest` | 快照整表后逐条解析（O(n) + 一次容器分配） | `FindHandleByRequest` 返回**句柄**（表侧 O(1) 哈希 + 回表核验） |
| `AcquireOneFrame` | 每帧 `GetTextureAssetHandles()` 拷一份快照 | 用 `GetTextureAssetHandlesView()` 只读视图，**零拷贝零分配** |
| `GetPendingRequestCount` | 快照整表逐条解析计数（O(n)） | `GetTextureAssetAsyncRequestCount()`（O(在途数)） |

### 27.2 一致性设计（为什么索引可以「陈旧」）

上传完成/失败由 `TextureAsset` 自己置位（GPU 上传任务的 `user_data` 就是壳体裸指针，
这一层改为句柄属 T4），表无法被通知。因此索引**不做**「写入即真理」的假设：

- 标记/撤销走表（`MarkAsyncRequested` / `ClearAsyncRequest`），索引精确；
- 反查与计数一律**回表核验** `IsAsyncRequested() && GetAsyncRequestID() == id`；
- 陈旧条目只占位（不误命中、不误计数），下次同句柄标记或 `ReleaseAll` 清掉；
- `ReleaseAll` 先 `InvalidateAll()` 再 `async_requests.Clear()` —— 身份失效后索引无意义。

这条设计与 T2 的结论一致：**句柄只在签发实例内有效**，跨表/换代一律解析失败。

### 27.3 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| 新增用例 | `TestTextureHandleLifecycle::TestAsyncRequestIndexBehavior`（20 项断言） | 82 → **102 项全部通过** |
| 用例覆盖 | 请求号 0 反查失败 / 无效句柄标记失败 / 标记→反查同一句柄 / 换号旧号立即失效 / 撤销退回 `MetaOnly` / 失败后陈旧索引不命中且不计入 / `ReleaseAll` 清空索引 | 全过 |
| Debug | `ULRE.SceneGraph` `ULRE.ECS.Render` `ULRE.WorldAssembly` + 9 项测试直跑 + 5 个示例 | EXIT=0 |
| Release | 引擎/测试/示例重建 + 4 项测试直跑 | EXIT=0 |
| bridge | `build-bridge` 重建 `ULRE.SceneGraph` `ULRE.ECS.Render` `TestTextureHandleLifecycle` | EXIT=0，测试 EXIT=0 |
| 构建坑 | 又命中一次 LNK1235（`ULRE.ECS.Render.lib`），按 §25.4 处置后恢复 | 已记录 |

**未覆盖**：上传任务的 `user_data` 仍是壳体裸指针（T4 改为句柄 + 借用判活）；
`AcquireOneFrame` 仍需单趟遍历（要发现 `MetaOnly` 待办），本次只去掉每帧快照拷贝。
## 28. T4 执行记录：异步上传生命周期与句柄联动

### 28.1 改动

| 位置 | 改前 | 改后 |
|---|---|---|
| `TextureAssetTable` | — | 新增 `upload_handles`（`task_id → TextureHandle`）与 `RegisterUploadTask` / `TakeUploadHandle`；`ReleaseAll` 清空 |
| `TextureManager` | — | 转发 `RegisterTextureUploadTask` / `TakeTextureUploadHandle` |
| `OnTextureUploadFinished` | `user_data` 是 `TextureAsset*`，回调内解引用壳体 | `user_data` 只放 `TextureManager*`；按 `task->task_id` 回表取**句柄**，再 `ResolveTextureAsset()` 取临时借用 |
| `StreamHandler::OnFileLoaded` | 提交上传时把 `asset` 当 `user_data` | 提交成功（`task_id != 0`）后 `RegisterTextureUploadTask(task_id, handle)`；索引写入失败 ⇒ 资产退回可重试态 |

### 28.2 关闭与竞态语义

- **壳体不可达**：`ReleaseAll` 先 `InvalidateAll()` + 清空两张索引，因此关机时补发的
  `on_complete` 解析失败。此时回调**销毁** `task->target_texture`（`Destory`）并记 warning，
  不触碰任何旧对象 —— 既不 UAF，也不留下无人拥有的真实 GPU 纹理。
- **迟到完成**：句柄失效即丢弃结果；句柄有效但资产已换请求（`IsAsyncRequested` 判假）时，
  仍按上传结果回填（语义与改前一致：上传就是这份内容）。
- **索引写不进**：`RegisterTextureUploadTask` 失败时立刻 `ClearAsyncRequest()`，让资产回到
  `MetaOnly` 下帧重排，而不是永久停在 `Loading`；该趟上传结果由回调按「句柄取不到」丢弃。
- **`~GpuUploadQueue` 先于 `ReleaseAll` 的次序保留**（`TextureManager::Release`）：现在不再
  因为 UAF 才需要它，而是避免把这批已完成的上传白扔掉。

### 28.3 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| 新增用例 | `TestTextureHandleLifecycle::TestUploadTaskIndexBehavior`（9 项断言） | 102 → **111 项全部通过** |
| 用例覆盖 | `task_id 0` 拒绝 / 无效句柄拒绝 / 登记→按 id 取回同一句柄 / 取走即注销 / 未登记返回无效 / `ReleaseAll` 清空 | 全过 |
| Debug | `ULRE.SceneGraph` `ULRE.ECS.Render` `ULRE.WorldAssembly` 重建 + 9 项测试直跑 + 示例重建 | EXIT=0 |
| Release | 引擎/测试/示例重建 + 4 项测试直跑 | EXIT=0 |
| bridge | `build-bridge` 重建 `ULRE.SceneGraph` `TestTextureHandleLifecycle` | EXIT=0，测试 EXIT=0 |
| GPU 真机 | `TestHotUnloadStressGPU`（`ctest --timeout 600`，Debug 与 Release 各一次） | 两次均 Passed，32 项全部通过，`status=Closed lost=0`、`No live objects at device destruction` |
| 构建坑 | 两次 LNK1163（`TextureManager.obj` COMDAT 选择非法，Debug 与 bridge 各一次）：删该 .obj 后重建即恢复 | 记入本节 |

**未覆盖**：T4 不含真实「上传中关机」的程序化竞态注入（按 census 需要「先失败后通过」的用例）；
现有 `TestHotUnloadStressGPU` 覆盖的是热卸载/退休与关闭对账路径。若后续要钉住「迟到的
on_complete 在表清空后才到」这一时刻序，应在 `GpuUploadQueue` 提供可控派发点后单独补用例。

### 28.4 T4 验收闭环：终态回调与事务性读盘索引

复核 §28.3 的「未覆盖」与验收清单时发现三处真实缺口 + 一处提交点疏漏，按「先红后绿」补齐。

**红→绿**：新增 4 个用例后 bridge Debug 首跑 **128 通过 / 8 失败**（红证据
`t4-close-red-bridge-debug.log`）；修复后 **136 项全部通过**（绿证据
`t4-close-green-bridge-debug.log`）。

| 缺口 | 改前 | 改后 |
|---|---|---|
| 读盘索引非事务性 | `MarkAsyncRequested` 先标记资产再写 `async_requests` 索引；索引写失败时资产永久停在 `Loading` | 先 `Add` 索引（失败即 `return false`，资产不动）→ `EraseRequestOf(handle, keep_request_id)` 只清旧号 → 再标记资产。`EraseRequestOf` 新增 `keep_request_id` 参数（默认 0 = 全清，行为不变） |
| 取消/丢弃无终态回调 | `Update` 的 Discarded 分支与 Cancelled-Queued 分支直接清理任务，`on_complete` 永不触发 ⇒ 流式侧资产卡死、目标纹理无人回收 | 两个分支在清理前各**恰好补发一次** `on_complete`（与 `FailTask`/析构补发同语义）；`CancelUpload` 与 `UploadTaskScheduler::Cancel` 的契约注释同步改写，删除「静默丢弃」表述 |
| 非完成态回调泄漏目标纹理 | `OnTextureUploadFinished` 非完成态只 `FailAsyncLoad`；`~GpuUploadTask` **不删** `target_texture` ⇒ 真实 GPU 纹理泄漏 | 非完成态分支先 `tm->Destory(task->target_texture)` 并置空，再 `FailAsyncLoad`。回收责任明确归回调方 |
| 提交点不查返回值 | `AcquireOneFrame` 忽略 `MarkTextureAssetAsyncRequested` 的布尔结果 | 失败记 warning 并 `continue`：资产留 `MetaOnly` 下帧重试；该趟 IO 回调因反查不到句柄走 staging 自弃分支，收敛无泄漏 |

**新增用例**（`TestTextureHandleLifecycle`，111 → 136 项）：

- `TestCancelledQueuedUploadNotifies`：纯 CPU（`GpuUploadQueue(nullptr)`，Normal 优先级
  Enqueue 不触 Vulkan），钉住 Queued 取消恰好补发一次终态回调、任务表清空。
- `TestDiscardedUploadNotifies` / `TestUploadCallbackReclaimsTarget`：Discarded/InFlight
  需真实设备派发，按既有源码契约方式（`OrderAfter`）钉住「补发先于清理」「非完成态先销毁
  target 再 FailAsyncLoad」的时刻序。
- `TestMarkAsyncRequestedTransactional`：索引写失败不得标记资产、换号旧号立即失效且新号保留。

**测试助手缺陷修复**：`OrderAfter` 的 `SubString(head, 3000)` 在 `head + 3000 > Length()`
时返回空串（`CMCore/inc/hgl/type/String.h` 的 `SubString` 越界不钳制），靠近 EOF 的标记恒判假。
已改为窗口钳制（`remain < 3000 ? remain : 3000`）。红态有效性另用两条证据确认：文件探针证明
标记本身满足契约；grep 证明旧代码在窗口内不存在补发字面量（旧实现必红）。

**语义决策**：

- 取消/丢弃/失败统一收敛 `LoadFailed`，**不自动重试**（与 `FailTask` 一致），避免坏任务每帧重提。
- Queued 任务未派发 ⇒ `is_ring_staging=false`、staging 未记账；`~GpuUploadTask` 会删
  `owns_staging` 的独立 staging，取消分支无需额外退账。
- 几何支路 `OnGeometryUploadDone(Geometry*, bool, void*)` 是 bool 适配层，运行期新增的
  Cancelled/Discarded 回调对其兼容（success=false 路径）。

**验收记录**：

| 项 | 命令要点 | 结果 |
|---|---|---|
| 红 | bridge Debug 首跑新用例 | 128 通过 / 8 失败 |
| 绿 | `ctest --test-dir build/build-bridge -C Debug/Release -R ^TestTextureHandleLifecycle$ --timeout 300` | Debug / Release / bridge Debug 三次均 136 项全部通过，EXIT=0 |
| CPU 回归 | `TestUploadTaskScheduler` `TestGeometryAssetOwnership` `TestGeometryRetirement` `TestModelStreamingSystem` `TestModelTemplateHandleLifecycle`（各 `-R ^名$ --timeout 300`） | 全部 Passed，BufferToBuffer/几何支路无回归 |
| GPU 真机 | `TestHotUnloadStressGPU` `TestBufferUploadUsesGPU`（各 `--timeout 600`） | 均 Passed |

## 29. T5 执行记录：示例/过期契约收口

### 29.1 活跃调用者清查

全仓检索 `TextureAsset *`：除句柄表/管理器内部（`assets[i]`、`ResolveAsset`）之外，
只剩**函数内临时借用**（`Borrow()` / `ResolveTextureAsset()` 的返回值），没有任何
成员字段或跨帧容器保存裸指针。`example/Geometry/_Obsolete/WallsFromPolyline.cpp:60`
仍有一个 `base_color_asset` 字段，但该文件不生成 target、不参与编译（census §5 已记录），
按既有结论不「顺手」改。

示例侧：T2 已迁移 3 个活跃示例（`AsyncTextureUpload` / `TextureArrayStreaming` /
`GPUModelMultiMaterial`），T3a 又迁移了 `TextureMipLevels` / `SingleSphereMaterialSwitch`
（它们直接读 `binding.asset`）。至此活跃示例零裸指针消费。

### 29.2 过期契约修正（T2 记录的 7 项基线失败中的 2 项）

`TestTextureArraySpec` 与 `TestPbrGridDataBlock` 都读 `example/Material/PBRSpheres.cpp`
断言「用这份数据的示例不得自己拼数组层 / 逐行硬编码」，而该文件已不存在
（持有同一份 `pbr_10x10_grid` 数据与 `PBRSpheres` 配方的示例现为
`example/Material/PBRMeshTextureArrayGrid.cpp`）。

修正方式：**只把示例路径改成当前所有者，判据文本与强度一律不改** ——
新源码逐条满足原判据（`no CreateTexture2DArray` / `no LoadTexture2DArray` /
`no PBR_FOLDER` / `texarray:@` 引用 / `.WithMaterialDataRow(` /
`row * GRID_SIZE + col` / 无 `CreateLitMaterialData`、`sphere_material_data`、
`sphere_slot_accessors`、`.WithMaterialRow(`）。两条用例因此由失败转通过，
不是把断言语义放宽。

### 29.3 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| 过期契约 | `TestTextureArraySpec` / `TestPbrGridDataBlock` 重建后直跑 | 两项均 EXIT=0（T2 时均为失败） |
| 其余基线失败 | `TestCSMIncrementalPass`（EXIT=27，示例作者流程契约）、`TestMultiMaterialModelTemplate`（SEGFAULT，`EntityManager` 路径） | 与 T2 记录一致，属其他节点的范围，未因本节点改变 |
| 单元/定向 | `TestTextureHandleLifecycle`（111 项）、`TestMaterialTextureFallback`、`TestMaterialTextureConfiguration`、`TestMaterialRecipeFile`、`TestMaterialDataReferenceSet`、`TestRenderStrategyTable`、`TestPrimitiveAssetFile`、`TestLevelFile`、`TestModelStreamingSystem` | 全 EXIT=0 |
| GPU 真机 | `TestHotUnloadStressGPU`（T4 已跑，Debug/Release 各一次） | Passed，32 项全过 |
| 双配置 | Debug/Release 引擎、测试、示例重建 | EXIT=0 |
| bridge | `build-bridge` 重建与测试 | EXIT=0 |

## 30. rh4-recipe-owner 执行记录：配方注册表所有权语义验收闭环

### 30.1 现状结论：基础设施已正确，缺口是验收未验证

`MaterialRecipeRegistry` 的所有权基础设施在 rh2-registry-commit 已就位：
两阶段事务登记（`PrepareUnnamed` + `Commit`，失败 `files.Remove` 回滚）、
摘除 Failed 记录先 `slot_map.Release(handle)` 再 `DeleteAt`、`Clear` 先
`InvalidateAll`、每表独立域 fail-closed。inventory §11.2 记载的缺口
（「异步在途结果回写未收束」「Clear 与在途解析次序未验证」）经源码核对
属于**验收未验证**而非代码缺陷：

- `MaterialAsyncCompiler` 不跨帧持有注册表指针；任务构造时拷贝字节，
  `Pump(recipes, blocks, tm)` 调用时才接收表。因此 `Clear` 之后在途结果
  落地走完整 `RegisterParsedRecipe`（重名检查在落地时做），是**新注册**，
  不存在回写旧对象的路径。
- `FinalizePending` 先标记后摘除（环判定需完整父链）；父缺失的配方在
  登记时已发句柄（事务先于解析推进），摘除时同步失效。

本步在 `TestMaterialRecipeHandleLifecycle` 增补 R1–R6 验收用例
（16 → 64 项断言），首跑全绿，**无生产代码改动**。

### 30.2 验收用例（R 系列）

| 用例 | 钉住的语义 |
|---|---|
| R1 `TestRegistrationRoundTrip` | 注册 → `HandleOf` → `Resolve == asset` → `HandleOfRecipe == handle`；`stale_resolve_count == 0` |
| R2 `TestFailureRollback` | 坏 TOML 拒绝且 count 0；重名拒绝并回填已存在名字，count 1，原句柄不受影响 |
| R3 `TestClearAndRebuild` | `Clear` 后旧句柄解析 nullptr 且 stale ≥ 1；同名重建新句柄 ≠ 旧句柄，旧句柄仍死 |
| R4 `TestCrossRegistryFailClosed` | 空表 B 拒表 A 句柄并计拦截；B 同名注册后仍拒；B 自己的句柄正常解析 |
| R5 `TestFinalizeInvalidatesHandle` | 父缺失登记即发句柄（等待态）→ `FinalizePending() == 1` → 句柄失效；再登记后 `Clear` 使等待态句柄失效且 `FinalizePending() == 0` |
| R6 `TestAsyncInflightVersusClear` | 同步注册拿旧句柄 → 异步投递同名 → 解析完成但不 Pump → `Clear` → Pump 至 idle：`committed == 1`、count 1、Ready、新 ≠ 旧、旧句柄仍 nullptr（在途落地是新注册，不复活旧世代） |

### 30.3 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| 双配置 | `TestMaterialRecipeHandleLifecycle` build Debug/Release 重建直跑 | 64 项全部通过 EXIT=0 |
| bridge | `build-bridge` Debug 同目标重建 + ctest | 64 项全部通过 EXIT=0 |
| 回归 | `TestMaterialRecipeFile` / `TestMaterialRecipeInheritance` / `TestMaterialAsyncCompiler` / `TestMaterialAsyncLoadLane` Debug + Release | 4/4 全过 EXIT=0 |

构建备注：两配置均遇既有 LNK1163（`TextureManager.obj` 陈旧 COMDAT），
删除对应 `.obj` 重建即解，与本节点改动无关。

## 31. rh4-model-owner：场景句柄表代际身份层

### 31.1 落地内容（与几何 / 配方完全对称）

`ModelAssetRegistry` 在 rh2-registry-commit 已有 `assets` 所有权数组与请求去重，
但缺代际身份层。本步补齐，结构与 `GeometryAssetRegistry` / `MaterialRecipeRegistry`
逐条对称：

- **独立注册域**：构造即 `slot_map.BindDomain(ResourceDomainDesc::CpuOnly(ResourceKind::ModelAsset))`；
  析构 `Clear()` 后 `slot_map.CloseDomain()`。重建后的新表与旧表域身份不同，
  跨表旧句柄必失败（fail-closed）。
- **唯一入表点** `RegisterAsset`：先 `assets.Reserve(count+1)`（try/catch，提交后不再分配）
  → `tx.PrepareUnnamed(slot_map,asset)` → `tx.Commit()` → `assets.Add(asset)` → 遥测 `Publish`。
  任一步失败即回滚：资产未入表、未拿到身份，所有权仍在调用方。
- **生产解析入口** `Request`：开头 `DrainDeferredReleases()`（自然泵点）→ 去重 →
  `new ModelAsset` → `RegisterAsset`，失败 `delete` 回滚。
- **对外只发句柄 + RAII 借用**：`BorrowModelAsset` / `IsModelAssetHandleAlive` /
  `HandleOf` / `GetHandleStats`；域关闭面 `CloseHandles` / `SampleHandleOccupancy`。
  **不提供**无租约裸指针解析入口（`GetAssets()`/`Find()` 的裸指针仅同调用内有效）。
- **Clear 三态分流**：逐条 `FindHandle` → `ReleaseSlot(handle,handed_back)`：
  `Released` 立即 `delete`；`DeferredUses`/`Failed` 转入 `deferred_assets` 保活名单，
  由 `DrainDeferredReleases()` 在最后一次借用归还后接回恰好销毁一次。
  顺序固定：逐条分流 → `assets.Clear()` → `InvalidateAll()`（兜底在途预留）→ drain。
- **O1 保活口径 = leak_and_report**：析构时保活名单仍有载荷（借用比表活得久 / 移交失败）
  一律不 `delete`（前者 UAF、后者无法与扣留区分），计入残留并 `FLogError` 告警。

### 31.2 边界声明（本步不做，归后续节点）

| 项 | 归属 | 说明 |
|---|---|---|
| `GraphicsContext` 模型表普查接线（Sample/CloseDomains/注销） | 普查接线延后（几何先例） | 本步只建表内身份层，不改 `GraphicsContext.cpp` 的域普查编排 |
| legacy `GeometryManager` 线 | §22.1 | 模型载荷是纯 CPU 表，GPU 资源仍在 `GeometryManager` 原处，不混 `AssetAdmissionGate`、不做退休泵 |
| `geometry_` 承载字段句柄化 | §23.5 / 23.6 / 23.8 | 承载字段迁移不在本步 |
| `ModelRefComponent.asset` 消费者迁移 | rh4-model-streaming | 消费方从裸指针换句柄 + 借用归后续流送节点 |
| `ModelAssetContent` 的 `std::vector` | 既有让步契约 | 解析产物容器是已登记的 STL 让步，本步**不动** |
| `PrimitiveAssetRegistry::Clear` 借用张力 | 几何节点已述 | 模型表用三态分流 + 保活名单化解，口径与几何一致 |

### 31.3 验收用例（MO 系列，`TestModelAssetOwnership`，100 项断言）

| 用例 | 钉住的语义 |
|---|---|
| MO-1 `TestModelIdentityBorrow` | 注册 → `HandleOf` → `BorrowModelAsset` 解引用 `GetURI()` 一致（UAF 守卫）；归还后 `SampleHandleOccupancy` 占用归零 |
| MO-1 `TestModelIdentityGeneration` | 清表后旧句柄 `IsAlive` true→false；同名重建新句柄 ≠ 旧句柄，旧句柄仍死 |
| MO-2 `TestModelRegistryFailClosed` | 空表 B 拒表 A 句柄；B 同名注册后仍拒；B 自己的句柄正常解析 |
| MO-2 `TestModelCrossDomainAndRebuild` | 跨域 / 重建后旧世代确定失败，新表独立域 |
| MO-2 `TestModelClearBorrowDeferral` | 借用持有期 `Clear`：载荷被扣留不物理销毁（`borrow->GetURI()` 仍可读）；归还后 drain 接回，二次泵幂等不二次销毁 |
| MO-2 `TestModelRegisterRollback` | 登记失败资产未入表、未拿身份，所有权仍在调用方 |
| MO-3 `TestModelOwnerSourceContract` | 源码契约：hdr 唯一 `slot_map` / 零 `PeekForDiagnostics` / `RegisterOwnedAsset` 存在；cpp 唯一入表点 / 两阶段事务 / 先备容量 / Clear 三态分流先于 `assets.Clear` / 失效先于 delete / 构造 `CpuOnly`+`BindDomain` / 析构 `CloseDomain`+`Clear` |

判据说明：`ModelAsset` 析构 `= default`、非虚、纯 CPU，无析构计数器，
故不照抄几何的 `CountedGeometry::live`，改用「身份失效 + 借用持有期解引用 UAF 守卫 +
接回正面证据（占用归零且二次泵幂等）+ Debug CRT 双重释放即 abort + MO-3 源码契约钉死单 delete 结构」组合。

### 31.4 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest -C Debug -R "^(TestModelAsset\|TestModelAssetOwnership\|TestModelStreamingSystem\|TestModelTemplateHandleLifecycle)$"` | 4/4 全过；`TestModelAssetOwnership` 100 项断言 |
| Release | 同 alternation `-C Release` | 4/4 全过 |
| bridge | `build-bridge` Debug 同目标重建 + 同 alternation ctest | 4/4 全过 |
| AutoInstantiate | `TestModelAutoInstantiate.exe` 直跑（仅 `add_ecs_test`，未注册 CTest） | Debug / Release / bridge 三配置 EXIT=0 |

构建备注：bridge Debug 遇 **LNK1235**（`ULRE.ECS.Render.lib` 陈旧 COFF 符号表损坏），
删除该 `.lib` 仍复现 ⇒ 进一步清空 `build-bridge\src\ecs\ULRE.ECS.Render.dir\Debug` 全部 `.obj`
重建即解，属增量产物损坏，与本节点改动无关。

### 31.5 测试落地两个坑（已修复，供后续节点参照）

1. **日志宏破坏无花括号 if/else**：`if(cond) GLogInfo(...); else GLogError(...);`
   展开后 `error C2181: illegal else without matching if`。**所有 `GLogXxx` 调用必须在花括号块内**。
2. **源码契约 needle 子串碰撞**：`"assets.Add(asset)"` 同时匹配 `deferred_assets.Add(asset)`
   （任何以 `assets` 结尾的容器名都会碰撞）⇒ 计数 2 误判。改用前导空格 `" assets.Add(asset)"`
   区分（`deferred_assets` 以 `_` 紧邻 `assets` 故不匹配）。几何模板无此问题因其保活容器名不同。

## 32. rh4-shader-program：program 级缓存身份与归还语义

### 32.1 现状核对：缓存键已非裸地址，缺口在归还路径

inventory 记载的「以裸地址作缓存键（同址重建误命中）」在源码复核时**已不成立**：
`ShaderProgramManager` 的 program 级缓存（`shader_program_cache`）以
`mtl::ShaderProgramKey`（两个 stage 摘要 + link 契约摘要）派生名称为键，
变体缓存（`variant_program_cache`）存 `uint64 变体键 → mtl::ShaderProgramKey`，
**存键不存指针**；`ShaderProgramID` 来自 `AutoIdObjectManager`，`id_count` 只增不复用。

实际缺口出现在**归还路径**：

- `Release(ShaderProgram *mtl)` 只做 `rm_material.Release(mtl)`（默认 `zero_clear=false`），
  既不摘 `shader_program_cache`，也不在引用计数归零时注销。
- 后果：同一 program key 后续 `AcquireShaderProgram` 仍会命中缓存，把**已交出所有权**
  的实例继续发给调用方；引用计数归零的条目还留在 `rm_material` 里，
  可被 `GetShaderProgram(id)` 重新解析——存在「已释放又被复活」的窗口，
  且与 `Destroy()` 的终态分叉（`Destroy` 摘缓存 + `zero_clear=true`）。

`Release` 在仓库内当前无调用者（`Destroy` 有：`LineRenderPipeline` /
`SimpleLineRenderPipeline`），属**健全性缺陷**而非活跃故障——但仍必须收口，
否则任何新增归还路径都会制造悬垂/复活。

### 32.2 改动（单点，语义收敛）

`inc/hgl/graph/module/ShaderProgramManager.h`：

- `Release(ShaderProgram*)` 改为：`if(!mtl) return;` → `shader_program_cache.Remove(mtl->GetProgramKey())`
  → `rm_material.Release(mtl, true)`。**先摘缓存后释放**，且引用计数归零即销毁并注销。
- `Destroy(ShaderProgram*)` 直接委托 `Release(mtl)`，两者同终态、单实现，
  避免将来只改一边再次分叉。
- 既有调用点语义不变：`Destroy` 前后行为逐字等价（同一摘除 + 同一 `zero_clear=true`）。

### 32.3 边界声明（本步不做，归后续节点）

| 项 | 归属 | 说明 |
|---|---|---|
| `ShaderProgram` 句柄化（对外只发句柄 + 借用） | rh7-program-retire 前置复核 | 本节点不引入新句柄类型：program 生命周期仍随 manager，身份由 link 键 + 单调 id 保证 |
| `variant_program_cache` 反向索引 | 无需 | 变体键命中后再查 link 缓存，`Remove` 即自然 miss（既有设计） |
| `GraphicsContext` 域普查接线 | 普查接线延后（几何/模型先例） | 本步不改 `GraphicsContext.cpp` 编排 |
| 管线（`VkPipeline`）创建/销毁 | rh4-graphics-pipeline / rh4-compute-pipeline | 本步只收口 program 对象身份 |

### 32.4 验收用例（SP 系列，`TestShaderProgramOwnership`，纯 CPU 无设备）

| 用例 | 钉住的语义 |
|---|---|
| SP-1 `TestCacheRoundTrip` | Add → `Find(key)` / `FindName(key.ToString())` 同一对象；同键重复 `Add` 返回 false 且不覆盖、计数不变 |
| SP-2 `TestRemoveLeavesNoStale` | `Remove` 后查不到、计数归零；同键重登记返回**新**对象而非旧对象（旧实例不被「同键」复活） |
| SP-3 `TestKeyIsolation` | 两键各自独立；摘 A 不影响 B；键名不同 |
| SP-4 `TestIdentityComesFromKeyNotAddress` | 同一指针挂两个不同键可共存（未按地址去重）；同键换地址后解析到新地址、另一键不变 |
| SP-5 `TestIdentityIsMonotonic` | `AutoIdObjectManager` 注销后新对象拿新 id（`id_count` 单调），旧 id 不再解析（同址重建 ABA 守卫） |
| SP-6 `TestOwnerSourceContract` | hdr：`Release` 体内先 `shader_program_cache.Remove(`、后 `rm_material.Release(mtl, true)` 且顺序钉死、摘缓存仅一处、`Destroy` 委托；`rm_material.Add(` 唯一入表点；无 `UnorderedMap<ShaderProgram *` / `<void *` 键；`variant_program_cache` 值为 `mtl::ShaderProgramKey`；cpp：两缓存各清空一次、`rm_material.Clear()` 一次、`shader_program_cache.Add(` 唯一写入点 |

测试落地两个要点（供后续节点参照）：

1. **引用计数口径**：`Get(id)` 会 `++ref_count`，用 `Get` 核对身份会让随后
   `Release(id, true)` 返回 1 而非 0（不注销）。身份核对用 `Find(id)`（不增计数）。
2. **无日志 sink 时的定位**：GLog 输出在未初始化 sink 的测试进程里不可见，
   故 `Check` 记录阶段号、失败时 `main` 以**阶段号**作退出码，ctest 只看非零。

### 32.5 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestShaderProgramOwnership$` | 1/1 通过（53 项断言全过；另有 1 项「读源码失败」早退断言未触发） |
| Release | `ctest --test-dir build -C Release -R ^TestShaderProgramOwnership$` | 1/1 通过 |
| bridge | `build-bridge` Debug 重建同目标 + ctest | 1/1 通过 |
| 回归 | `TestPipelineHandleLifecycle`（Debug）、`TestMaterialVariantTable`（Debug） | 1/1、1/1 通过 |


## 33. rh4-render-pass：通道缓存准入与释放语义

### 33.1 缺陷：创建失败被固化成永久不可用，登记冲突泄漏

`RenderPassManager::AcquireRenderPass` 的登记段原为：

```
rp = CreateRenderPass(...);
bool add_success = RenderPassList.Add(key, rp);   // rp 可能为 nullptr
if (rp) { TrackObject(...); } else { GLogError(...); }
return rp;
```

三个问题：

1. **失败入缓存（毒化条目）**：`rp == nullptr` 时仍然 `Add(key, nullptr)` 成功插入空值。
   同一 key 之后 `RenderPassList.Get(key, rp)` 恒命中，`if (Get(...)) return rp;`
   直接返回 `nullptr` —— 一次瞬时失败被固化为「该格式永久不可用」，也无法原地重试。
2. **登记冲突泄漏**：`Add` 返回 false（键已被占用）时，本次新建的 `RenderPass`
   既不返回也不释放，直接泄漏（并已在 device 上创建了 `VkRenderPass`）。
3. **失败诊断混入无关字段**：错误信息打印 `add_success`，把「创建失败」与
   「登记失败」两种原因糊在一起。

键本身没有问题：`GenerateRenderPassKey` 只读渲染缓冲的颜色/深度格式、布局、
颜色附件数与 subpass 数，**不把地址当身份**，因此 inventory 记的
「解析依赖存活 pass」在本步之外（通道整体释放的消费方归 rh4-target-owner /
rh7-pass-retire）。

### 33.2 改动（准入三段式）

`src/SceneGraph/module/RenderPassManager.cpp`：

- 创建失败：**不入缓存**，`GLogError` 说明是创建失败，`return nullptr`（可原地重试）。
- 登记冲突：重新读取既有实例 → `delete rp`（释放本次新建，含其 `VkRenderPass`）→
  返回既有实例；读不到既有值则同样 `delete rp` 后返回 `nullptr`。既不泄漏也不双实例。
- `TrackObject` 移到成功准入**之后**，只对真正入表的实例登记调试名。

### 33.3 边界声明（本步不做，归后续节点）

| 项 | 归属 | 说明 |
|---|---|---|
| 通道被整体释放后消费方裸指针失效 | rh4-target-owner / rh7-pass-retire | 本步只收口缓存准入，不改消费方持有方式 |
| `RenderPass` 句柄化（对外只发句柄+借用） | rh7-pass-retire 前置复核 | 通道生命周期仍随 manager，`Release()` 全量销毁 |
| 在飞帧/命令缓冲对通道的保活 | rh6-* / rh7-pass-retire | 需真实提交证据，本步不宣称 |
| 预检（`IsColorAttachmentOptimal`）拒绝路径 | 保持原样 | 预检在登记段之前，不产生缓存副作用 |

### 33.4 验收用例（RP 系列，`TestRenderPassOwnership`，纯 CPU）

| 用例 | 钉住的语义 |
|---|---|
| RP-1 `TestFailureNotAdmitted` | 创建 → 失败守卫 → 登记 的先后顺序固定；失败分支 `return nullptr` 且记录诊断；`RenderPassList.Add(key, rp)` 全文件唯一 |
| RP-2 `TestConflictDoesNotLeak` | 登记失败分支含 `delete rp;`、`return existing;` 与「重新读取既有实例」三步 |
| RP-3 `TestKeyIsFormatDerived` | 键名按 `RenderPass_%d_%d_%u_%u_%u` 生成，读深度格式/颜色布局/颜色数；键生成内无 `reinterpret_cast`、无 `(uintptr_t)` |
| RP-4 `TestReleaseAndTracking` | `Release()` 逐条 `delete kv.second;` 后 `Clear()`，单点销毁；`TrackObject` 在 `Add` 之后 |

**为何没有运行时用例**：`vkCreateRenderPass` 的失败无法在进程内可靠注入——
无效格式会在 `IsColorAttachmentOptimal` 预检处被拒，根本走不到登记段；
其余失败只可能来自驱动 OOM/设备丢失，不适合作为常规回归。因此该分支用
**准入顺序 + 唯一登记点 + 冲突分支结构**的结构契约钉死，判据可判定且不依赖设备。

### 33.5 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestRenderPassOwnership$` | 1/1 通过（21 项断言） |
| Release | `ctest --test-dir build -C Release -R ^TestRenderPassOwnership$` | 1/1 通过 |
| bridge | `build-bridge` Debug 重建同目标 + ctest | 1/1 通过 |
| 回归 | `TestPipelineHandleLifecycle`（Debug，同层缓存代际校验） | 1/1 通过 |


## 34. rh4-sampler-refs：采样器归还与预设语义

### 34.1 缺陷：归还只减计数不删除，已交还的采样器被复活

`SamplerManager`（`inc/hgl/graph/module/SamplerManager.h`）以
`AutoIdObjectManager<SamplerID,Sampler>` 持有采样器，ID 单调不复用。原实现：

```
void Release(Sampler *s) { rm_samplers.Release(s); }         // zero_clear 默认 false
Sampler *CreateSampler(VkSamplerCreateInfo *sci)
{
    auto dev = GetDevice();
    Sampler *sampler = dev->CreateSampler(sci);              // 无空设备守卫
    if (sampler) { TrackObject(...); Add(sampler); }         // Add 失败即泄漏
    return sampler;
}
```

三个问题：

1. **归还只减计数（`zero_clear=false`）**：引用计数归零后实例仍留在表里，
   `Get(id)` 会把它重新解析出来——已交还的采样器被复活；直到模块 `Release()`
   才真正销毁，等于把 `VkSampler` 永久占住。
2. **无空设备守卫**：`GetDevice()` 返回空时直接解引用。
3. **登记失败泄漏**：`CreateSampler` 成功但 `Add` 失败（返回 -1）时，
   既没返回也没释放采样器，且设备侧已 `TrackObject` 登记了调试名。

「重建期间在飞描述符未保活」属 bindless 槽位侧的持有语义（rh5-bindless-slots），
本节点先收口**采样器自身**的所有权。

### 34.2 改动

- `Release(Sampler*)`：空指针守卫 → `GetKeyByValue` 定位 ID（未登记直接返回，
  不误删他人）→ `rm_samplers.Release(id, true)`。保留**引用计数语义**
  （在飞持有者仍持引用时不会提前销毁），但归零时**必须**销毁并摘除。
  同时避开按指针释放的已废弃重载。
- `CreateSampler`：`!dev` 早退；创建失败早退（不入表，可原地重试）；
  `Add` 失败时 `delete sampler` 回滚并返回空。
- 预设行为不变：`sci` 原样透传给 `dev->CreateSampler(sci)`，本层不注入任何默认值；
  `sci == nullptr` 仍由设备侧使用其默认预设。

### 34.3 边界声明（本步不做，归后续节点）

| 项 | 归属 | 说明 |
|---|---|---|
| bindless 描述符在采样器重建期的保活 | rh5-bindless-slots | 槽位侧持引用（`Get(id)` +1），本步只保证归还到 0 才销毁 |
| `Sampler` 句柄化（对外只发句柄+借用） | rh7-sampler-retire 前置复核 | 生命周期仍随 manager，ID 已单调不复用 |
| 预设矩阵（各向异性/过滤/mip 组合）不变性 | 保持原样 | 本步不动任何 `VkSamplerCreateInfo` 构造 |

### 34.4 验收用例（SM 系列，`TestSamplerOwnership`，纯 CPU）

| 用例 | 钉住的语义 |
|---|---|
| SM-1 `TestReleaseDeregisters` | `Release` 体含 `GetKeyByValue(s, &id, nullptr, false)` 与 `rm_samplers.Release(id, true)`；不含 `rm_samplers.Release(s)`（旧只减计数路径）；全文件唯一归还点 |
| SM-2 `TestKeepsRefCountSemantics` | 空指针守卫；未登记指针直接返回；显式按键归还（计数由注册表维护） |
| SM-3 `TestCreateFailureAndRollback` | `!dev` 早退；创建失败早退；`dev->CreateSampler(sci)` 早于 `Add(sampler)` |
| SM-4 `TestCreateFailureAndRollback` | `if (Add(sampler) < 0)` 分支含 `delete sampler;` 与 `return nullptr;` |
| SM-5 `TestPresetPassthrough` | `dev->CreateSampler(sci)` 唯一创建点、原样透传；不构造默认 create info |
| SM-6 `TestModuleRelease` | `Release() override` 内 `GetCount()>0` 守卫 + `rm_samplers.Clear()`，单点全量清理 |

**为何没有运行时用例**：`Sampler` 的构造需要真实 `VkDevice`（`dev->CreateSampler`），
引用计数语义由 `AutoIdObjectManager` 提供（SP-5 已在 `rh4-shader-program`
用同一模板类钉住「注销后旧 id 不解析、id 单调不复用」）。本节点真正要钉的是
**本层是否把 `zero_clear` 传对、失败路径是否回滚**——两者都是本层调用形态，
用结构契约判定确定且不需要设备。

### 34.5 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestSamplerOwnership$` | 1/1 通过（18 项断言） |
| Release | `ctest --test-dir build -C Release -R ^TestSamplerOwnership$` | 1/1 通过 |
| bridge | `build-bridge` Debug 重建同目标 + ctest | 1/1 通过 |
| 回归 | `TestPipelineHandleLifecycle`（Debug，同层缓存代际校验） | 1/1 通过 |

**测试落地一个坑（新增）**：源码契约 needle 里不要跨行写 `\n` —— 仓库工作区是 CRLF，
实际字节是 `\r\n`，`"if (!dev)\n        return nullptr;"` 永远匹配不到。改为
「同一段内分别匹配 `if (!dev)` 与 `return nullptr;`」，或把 needle 限制在单行内。


## 35. rh8-source-ledger：资源来源账本

### 35.1 缺口：汇总账本没有「来源」维度

`ResourceTelemetryLedger`（`inc/hgl/core/ResourceTelemetryLedger.h`）按
`ResourceKind` 汇总 `live/peak/capacity/total_acquired/total_released/stale_resolve`，
能发现「某一类资源多了一百个」，但**说不出是哪个来源多出来的**。
R8 后续节点（`rh8-lifecycle-metrics`、`rh8-snapshots`、`rh8-dangling-audit`）
需要的正是这条「资源 ← 来源」的对应关系：没有它，只能看到计数上涨，
无法定位到具体解析器/装配器/编译器，也谈不上悬挂审计。

### 35.2 改动（新增基础设施，header-only）

`inc/hgl/core/ResourceSourceLedger.h`：

- **来源身份**：`RegisterSource(ResourceKind, name) → source_id`（1 起，单调）。
  以 `"kind:name"` 去重 ⇒ 同 kind 同名幂等返回同一 id；不同 kind 同名是不同来源。
- **计数**：`RecordAcquire(id, n)` / `RecordRelease(id, n)` 维护
  `acquired/released/live`。`live = acquired - released`，**下限 0**；
  归还多于取用时把差额累进 `over_release`（重复归还的直接症状，不静默 clamp）。
- **查询**：`Get(id)` 单行；`GetSnapshot()` 全量；`GetByKind(kind)` 按大类过滤；
  `HasLiveLeak()` 是否仍有未归还来源；`GetRejectedCount()` 账本自身拒绝计数；`Reset()`。
- **行是 POD**（来源名固定 64 字节）：快照按值拷贝，调用方得到的快照与账本
  后续变化完全解耦，可跨线程交给调试协议序列化。
- **拒绝口径**：非法 kind、空名、未登记 id、count 0 一律拒绝并计数，
  账本不会被脏输入污染。
- 进程级入口 `GetResourceSourceLedger()`，与 `GetResourceTelemetryLedger()` 同构。

HGL 规约：仅用 `AnsiString` / `UnorderedMap` / `ValueArray` / `hgl::strcpy`，
无 STL 直接使用（`ValueArray` 的行类型是 POD，满足其 `trivially_copyable` 约束）。

### 35.3 边界声明（本步不做，归后续节点）

| 项 | 归属 | 说明 |
|---|---|---|
| 各注册表接入本账本（P4-4「5 处注册点上报」） | rh8-lifecycle-metrics | 本步交付账本本体与语义验收；接线时需在注册/归还路径成对上报 |
| 指标聚合与协议字段 | rh8-lifecycle-metrics / rh9-metrics | 本步不定义协议字段 |
| 快照落盘/对比 | rh8-snapshots | 本步只提供 `Snapshot` 结构 |
| 悬挂审计判定 | rh8-dangling-audit | 本步只提供 `HasLiveLeak()` 候选信号，不做判定 |

### 35.4 验收用例（SL 系列，`TestResourceSourceLedger`，纯 CPU）

| 用例 | 钉住的语义 |
|---|---|
| SL-1 `TestRegisterIdempotent` | 同 kind 同名返回同一 id；不同名不同 id；不同 kind 同名不同 id；行的 kind 正确 |
| SL-2 `TestCounters` | acquired/released/live 随取用归还推进；默认单次；恰好归还时 over_release 为 0 |
| SL-3 `TestOverRelease` | 归还多于取用：live 不被压成负数、over_release 记差额、released 如实累计、快照聚合一致 |
| SL-4 `TestRejects` | 非法 kind / `Count` 哨兵 / 空名 / id 0 / 越界 id / count 0 全部被拒，拒绝计数准确，且不产生来源行 |
| SL-5 `TestSnapshotAndFilters` | total_sources / total_live 与逐行一致；`GetByKind` 只返回目标大类；无匹配返回空 |
| SL-6 同上 | 过滤结果逐行校验 kind |
| SL-7 同上 | 有未归还来源时 `HasLiveLeak` 为真；全部归还后为假 |
| SL-8 `TestReset` | Reset 后旧 id 不解析、无来源行、拒绝计数归零，且可重新登记 |
| SL-9 `TestSnapshotIsDetached` | 已取出的快照不随后续计数变化（POD 按值拷贝）；账本当前值正常推进 |

### 35.5 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestResourceSourceLedger$` | 1/1 通过（53 项断言） |
| Release | `ctest --test-dir build -C Release -R ^TestResourceSourceLedger$` | 1/1 通过 |
| bridge | `build-bridge` Debug 重建同目标 + ctest | 1/1 通过 |
| 回归 | `TestResourceTelemetryLedger`、`TestPipelineHandleLifecycle`（Debug） | 2/2 通过 |

说明：`TestResourceTelemetryJson` 不在本构建的 CTest 清单内（`ctest -N -R Telemetry`
仅列出 `TestResourceTelemetryLedger`），故未列入回归；`TestBindlessSlotAllocator`
同为 `add_ulre_unit_test` 未注册项。


## 36. rh5-range-allocations：连续行区间在真实设备上的分配语义

### 36.1 现状结论：行池与租约已正确，缺口是真实设备证据

源码复核（`src/Vulkan/buffer/ActiveRowPool.cpp`、`inc/hgl/graph/module/GlobalSSBOBufferRegistry.h`）：

- `AcquireRun(count)` 保证返回区间 `[first, first+count)` **连续**；优先复用已回收的
  连续 Idle 段，否则推进水位；**全有或全无**（容量不足或编号偏移整段回滚）。
- `ReleaseRun(first,count)` 对非法起点/越界/计数 0 一律拒绝；退休闸门关闭期间逐行转 pin。
- `GlobalSSBORowRangeLease` 构造即占用、析构整段归还、`Release()` 幂等、move-only、
  `RowIDAt(i) == first+i`（越界返回 `InvalidRowID`）——其 CPU 侧语义已由既有
  `TestGlobalSSBORowRange`（无效租约 fail-closed + Release 幂等）与源码契约覆盖。

缺口不在实现，而在**没有一条在真实设备上跑过的证据**：连续性、复用、全有或全无
只有真实行池（`CreateArenaBuffer` + BDA + 映射）才成立，纯 CPU 只能钉接口形状。

本步**无生产代码改动**，只补真机验收用例。

### 36.2 验收用例（RR 系列，`TestRowRangeAllocationGPU`，真实设备）

| 用例 | 钉住的语义 |
|---|---|
| RR-1 | 池创建成功、`IsReady`、容量与申请一致、预留行数一致、创建后活跃数 = 预留数（预留行按设计直接占位） |
| RR-2 | `AcquireRun(4)` 返回有效首行，区间内第 i 行恒为 `first+i` 且全部 `IsActive`；再申请 2 行后累计活跃数正确 |
| RR-3 | 两个已发放区间**无交集**；第二段各行 Active |
| RR-4 | `ReleaseRun` 归还后活跃数下降；再次申请得到**同样大小**的连续段，且优先复用刚归还的同一首行 |
| RR-5 | 容量不足时整段拒绝并返回 `InvalidRowID`，活跃行数一格不变（无半截回滚） |
| RR-6 | `count 0` / 超过容量 / 非法起点 / 越界起点一律拒绝，且不改变活跃行数 |
| RR-7 | 任何发放行号都 `>= 预留行数`（预留行不参与分配） |
| RR-8 | `Reset()` 后 `IsReady` 为假，`AcquireRun` 拒绝（回到未创建状态） |

运行口径：真实 GPU（本机 AMD RX 6700 XT）、标准 validation 全开、
`RUN_SERIAL` 有界超时；无设备环境直接失败（不伪装 SKIP）。

### 36.3 边界声明（本步不做，归后续节点）

| 项 | 归属 | 说明 |
|---|---|---|
| 行区间的 GPU 退休（pin → CollectRecyclable） | rh7-buffer-retire / rh7-texture-row-retire | 需在飞提交证据，本步只证明分配/复用/拒绝 |
| 注册表层 `AcquireRowRangeLease` 与注册表退休闸门联动 | rh5-bindless-slots / rh5-cull-history | 本步直接测行池本体，不经注册表 |
| 跨帧版本与 ABA 行号语义 | rh5-wire-contract | 需 wire 契约与真实绘制证据 |
| `custom_data` 行身份 | rh5-custom-data | 独立节点 |

### 36.4 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug（真机） | `ctest --test-dir build -C Debug -R ^TestRowRangeAllocationGPU$` | 1/1 通过（29 项断言，真实设备） |
| Release（真机） | `ctest --test-dir build -C Release -R ^TestRowRangeAllocationGPU$` | 1/1 通过 |
| bridge（真机） | `build-bridge` Debug 重建同目标 + ctest | 1/1 通过 |
| 回归 | `TestGlobalSSBORowRange`（CPU 契约）、`TestBufferRetireGPU`（真机退休） | 2/2 通过 |

**测试落地一个坑（新增）**：`ActiveRowPool` 的**预留行按设计是 Active 的**
（`Create` 里用 `CreateActive` 占位）。因此「创建后活跃数 == 0」是错误期望，
正确口径是「活跃数 == 预留行数」；后续所有活跃数断言都要加上预留基数。

## 37. preflight S1：program 缓存命中取引用，归零才摘销毁

### 37.1 缺陷：共享命中不计数，任一消费者销毁即删掉他人实例

`ShaderProgramManager` 的 program 级缓存在 `rh4-shader-program` 后已能命中，
但命中路径 `TryGetCachedShaderProgram` 只返回裸指针、**不增加引用计数**；
而 `Release/Destroy` 走 `rm_material.Release(..., zero_clear=true)`，计数归零即
`delete`。于是同一 program link 键被两个消费者同时持有时，先退出的一方
（`LineRenderPipeline.cpp:920`、`SimpleLineRenderPipeline.cpp:854`）会把另一方
仍在使用中的实例删掉——悬垂指针，绘制期解引用即 UAF。

当前两条线的顶点格式不同（`CreateLineGeometryVertexFormat` vs
`CreateSimpleLineGeometryVertexFormat`），折进 mesh stage 摘要后键不相等，
因此**尚未**在现有调用组合上复现；这是契约级缺陷，不是已观测到的崩溃。

### 37.2 改动

`inc/hgl/graph/module/ShaderProgramManager.h`：

- 新增 `AcquireCachedShaderProgram(key)`：命中时经
  `rm_material.GetKeyByValue(program, nullptr, nullptr, true)` 取一次引用；
  缓存里有而注册表无（脏条目）时就地 `Remove` 并按 miss 处理。
- `Release(ShaderProgram*)`：`GetKeyByValue(mtl, &id, nullptr, false)` 定位 id
  （未登记直接返回，不误删）→ **先取出 program key**（归零会 `delete` 对象）
  → `rm_material.Release(id, true)` → 仅当返回 0 才 `shader_program_cache.Remove(key)`。
- `Destroy` 继续委托 `Release`；删除已无调用者的 `TryGetCachedShaderProgram`。

`src/SceneGraph/module/ShaderProgramManager.cpp`：

- 三处查表（program 键、变体键解析、变体回填）统一改走
  `AcquireCachedShaderProgram`；`TryGetCachedByVariantKey` 由 `const` 改为非 const。

语义结果：从未销毁的调用方（`RenderCollect_*`）等价于长期持有一份引用，行为不变；
显式 `Destroy` 的一方只归还自己那一份，最后一个归还者才摘缓存并销毁。

### 37.3 边界声明（本步不做）

| 项 | 归属 | 说明 |
|---|---|---|
| `ShaderProgramHandle` 句柄化与借用 | rh7-program-retire 前置复核 | 本步只修共享引用契约，生命周期仍随 manager |
| 管线（`VkPipeline`）持有 program 的保活 | rh4-graphics-pipeline / rh6-* | 管线只持 `VkPipeline`，不持 program 指针 |
| 变体缓存的失效 | 无需 | 变体键 → link 键，再查 link 缓存，自然 miss |

### 37.4 验收用例（SP 系列补充）

| 用例 | 钉住的语义 |
|---|---|
| SP-6 源码契约（改写） | 命中经 `AcquireCachedShaderProgram` 且 `add_ref=true`；`Release` 先 `rm_material.Release(id, true)` 后按 `== 0` 摘缓存；按指针取 id 不增计数；`Destroy` 委托；三处查表全走取引用；cpp 不再直接 `shader_program_cache.Find(` |
| SP-7 `TestSharedReferenceLifetime` | 入表计数 1 → 命中取引用变 2 → 归还一次仍可解析 → 归零才销毁并注销、指针不再可定位 |

失败明细落盘 `TestShaderProgramOwnership.failures.txt`（无日志 sink 时定位用），通过时不留文件。

### 37.5 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestShaderProgramOwnership$` | 1/1 通过 |
| Release | `ctest --test-dir build -C Release -R ^TestShaderProgramOwnership$` | 1/1 通过 |
| bridge | `build-bridge` Debug 重建同目标 + ctest | 1/1 通过 |
| 回归 | `TestPipelineHandleLifecycle`、`TestMaterialVariantTable`（三配置） | 各 1/1 通过 |

## 38. preflight S2：行区间归还是原子的，预留行不可归还

### 38.1 缺陷

`ActiveRowPool::ReleaseRun` 逐行 `ids.Release`，循环里遇到非活跃行就跳过，
最后用 `released == count` 决定返回值。后果是**已经放回 Idle 的行不会回滚**：
调用方看到 `false`（"归还失败"），但区间前半段已经能被别人 `Acquire` 走，
再按失败重试就是二次释放。`ActiveRowPool.h` 原注释「非活跃行静默跳过」
把这一行为写成了契约。

其次，预留行（`reserve_rows`，典型是行 0 哨兵）在 `Create` 里用 `CreateActive`
占位，因此它们**是 Active 的**，单行 `Release` 与 `ReleaseRun` 都没有排除它们：
一旦释放，行 0 进入 Idle，下一次 `Acquire/AcquireRun` 就会把哨兵发给普通消费者。

第三，`TestRowRangeAllocationGPU` 的 RR-2 连续性断言写成
`const uint32_t row = first_a + i; if (row != first_a + i)`——同一表达式自比，
恒为假条件成立，从未真正验证过区间连续。

### 38.2 改动

- `ReleaseRun`：容量校验后增加两条前置——`first >= reserved_rows`；
  随后**整体预校验**区间内每行（不越 `INT_MAX`、`IsActive`、未挂起延迟回收），
  任一不满足即整段拒绝且不改动任何行；全部通过才进入原有的立即/pin/有界三条路径。
- `Release`：拒绝 `id < reserved_rows`。
- `ReleaseDeferred`：同样拒绝预留行（防止绕过 `Release` 直接登记）。
- 头文件 `ReleaseRun` 注释改为「原子 + 预留行不可归还」。
- 测试：RR-2 改为「申请前后活跃快照求差，新增活跃行必须恰好是 first..first+3」；
  新增 RR-9（区间含非活跃行整段拒绝、活跃数不变、其他行仍 Active）、
  RR-10（预留行归还被拒、预留区间批量归还被拒、后续发放绝不含预留行）。

### 38.3 边界声明

| 项 | 归属 | 说明 |
|---|---|---|
| 退休 pin 后真实物理回收 | rh7-buffer-retire | 本步不改 `CollectRecyclable` 的时钟语义 |
| 跨帧版本 / ABA 行号 | rh5-wire-contract | 行号复用仍按既有 layout/content 代数 |

### 38.4 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug（真机） | `ctest --test-dir build -C Debug -R ^TestRowRangeAllocationGPU$` | 1/1 通过（含 RR-9/RR-10） |
| Release（真机） | 同目标 Release 重建 + ctest | 1/1 通过 |
| bridge（真机） | `build-bridge` Debug 重建 + ctest | 1/1 通过 |
| 回归 | `TestGlobalSSBORowRange`、`TestBufferHandleLifecycle`、全量 68 个资源测试（Debug） | 100% 通过 |

## 39. preflight S3：来源 ID 永不复用、拒绝口径与 live 公式、遥测多发布者聚合

### 39.1 三处口径缺陷

1. **来源 ID 会复活**：`ResourceSourceLedger::Reset()` 只清表，`source_id` 仍从
   `entries.GetCount()+1` 起算 ⇒ Reset 后第一个新来源拿到 1，与 Reset 前那个
   已被观测/记录的 `1` 撞号；调试侧沿用旧 id 就会把旧计数读成新来源的。
2. **`count==0` 不计拒绝**：`RecordAcquire/Release(count==0)` 直接 `return false`
   而不动 `rejected_total`，与 §35 声明的「count 0 一律计数拒绝」不符；
   原 `SL-4` 断言把它固化成了 +5（应为 +7）。
3. **`live = acquired - released` 不成立**：超额归还后 `live` 停在 0 并累加
   `over_release`，此后再次取用时 `acquired-released` 是负数。正确关系是
   `live = acquired - released + over_release`。

### 39.2 遥测：同 kind 多发布者会互相覆盖

`ResourceTelemetryLedger::Publish` 把整行写进 `entries[kind]`。每个 `RenderPass`
都持有一张 `pipeline_slots` 并各自推送 ⇒ 账本上的 Pipeline 行只是「最后一个
发布的通道」，其余通道的在飞管线不可见。

### 39.3 改动

`inc/hgl/core/ResourceSourceLedger.h`：

- 新增 `id_offset`：`source_id = id_offset + 序号`；`Reset()` 时
  `id_offset += entries.GetCount()`，旧 id 一律 `FindEntry` 判否（永不复活）；
  id 空间将耗尽时拒绝登记并计拒绝，绝不回绕复用。
- `RecordAcquire/Release(count==0)` 计入 `rejected_total`。
- 顶部口径注释改为 `live = acquired - released + over_release`。

`inc/hgl/core/ResourceTelemetryLedger.h`：

- 新增 `Publisher` 表（`owner + kind + 最近一次原始行`，上限 64）与
  `PublishFor`；读取时按 kind 聚合（live/capacity/总量/安全计数/字节数求和，
  峰值取跨时间最大的聚合 live）。
- 新增 `Publish(owner, slots, bytes)` 重载与 `Unpublish(owner)`；原有单参数
  重载保持兼容（owner = nullptr）。发布者表满时计 `publish_rejected` 并保留
  既有行，不覆盖别人。
- `Reset()` 同时清发布者表。

调用方：

- `VKRenderPass` 的两次推送改为 `Publish(this, ...)`，析构末尾 `Unpublish(this)`
  —— 通道会反复创建/销毁，不注销会把 64 个发布者槽占满。
- `TextureAssetTable`、`GeometryAssetRegistry`、`PrimitiveAssetRegistry`、
  `MaterialRecipeRegistry`、`GlobalSSBOBufferRegistry` 改为带 `this` 推送。
- `ModelAsset.cpp` 的推送点在自由函数里，保持无 owner 的兼容重载。

### 39.4 验收用例

| 用例 | 钉住的语义 |
|---|---|
| SL-4（改写） | 7 次非法操作（含两次 count 0）全部计入拒绝 |
| SL-8（补充） | Reset 后重新登记拿到**新** id，旧 id 仍不解析 |
| SL-10（新增） | 超额归还后 live 回到 1，且满足 `acquired-released+over_release` |
| T7 `TestMultiPublisherAggregate` | 同 kind 两发布者聚合为 5（不是覆盖成 2）；单方更新只影响自己；注销一方后 live 下降、峰值保留；全部注销后 live 0、峰值仍可读 |

### 39.5 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | 两目标重建 + ctest | 各 1/1 通过 |
| Release | 两目标重建 + ctest（含 3 项回归） | 5/5 通过 |
| bridge | `build-bridge` Debug 两目标重建 + ctest | 5/5 通过 |
| 回归 | 全量 68 个资源测试（Debug，全量 Debug 构建后） | 100% 通过 |

已知无关构建失败（与本次改动无关，历史记录一致）：`WasmCScriptHost_codegen`
（MSB8066）、`CMAudio/src-evaluate`（缺 `sndfile.lib`）。

## 40. preflight S4：渲染通道代际身份、借用与关闭推迟

### 40.1 缺陷

`RenderPassManager` 以 `UnorderedMap<AnsiString,RenderPass*>` 缓存通道，
`Release()` 直接 `delete kv.second`。后果：

- 缓存值是裸指针，通道释放/重建后旧的持有者既无法自证有效，也无法区分
  「同址重建的新通道」——`TextRenderPipeline::pipeline_render_pass` 之类的
  跨帧缓存会静默命中错误对象。
- 没有任何准入：无论是否还有借用/在飞使用者，`Release()` 一律立刻销毁并
  `vkDestroyRenderPass`，与 R2 的借用/关闭协议脱节。
- `RenderPassTag`/`RenderPassHandle`/`ResourceKind::RenderPass` 早已定义，
  但管理器从未使用，等于两套身份模型并存。

### 40.2 改动

`inc/hgl/graph/module/RenderPassManager.h`：

- 名称索引改为 `UnorderedMap<AnsiString,RenderPassHandle>`（存身份，不存指针）；
  新增 `RenderPassSlotMap render_pass_slots`（`GenerationalSlotMap<RenderPassTag,RenderPass>`）
  拥有载荷。
- 新增身份面：`HandleOf` / `IsHandleAlive` / `ResolveForDiagnostics`（计入
  `unleased_peek` 统计）/ `BorrowRenderPass`（RAII 租约）/ `ReleaseRenderPass`
  （单条关闭，借用期推迟）/ `DrainDeferredDestroy` / `CloseAll` /
  `PeekCloseBlockers` / `GetLiveCount` / `GetBorrowedCount`。
- `RenderPassBorrow` 用 `ResourceBorrow<RenderPassTag,RenderPass>`。

`src/SceneGraph/module/RenderPassManager.cpp`：

- 构造时 `render_pass_slots.BindDomain(CpuOnly(RenderPass))` —— 每个管理器一张
  独立注册域，设备/上下文重建后旧句柄必然失效。
- `AcquireRenderPass`：命中索引后经身份解析（失效条目就地摘除再重建）；
  创建成功后 `render_pass_slots.Acquire(rp)` 发身份，再登记名称索引；身份分配
  失败或索引冲突时交回槽位并销毁本次新建，绝不留半登记；`TrackObject` 移到
  准入成功之后。
- `Release()`：走 `TryClose` 准入关闭；成功则 `TakeAllAlive` 后逐条销毁并清索引；
  被借用/在途任务阻塞时只清索引、保留载荷，等 `DrainDeferredDestroy` 收割。
- 析构：`Release()` 被阻塞且仍有借用时强制 `CloseDomain()` 并销毁残留
  （违约收尾，记 warning，不置位 `ClosedViaAdmission`）。

### 40.3 边界声明（本步不做）

| 项 | 归属 | 说明 |
|---|---|---|
| 消费者改用 `RenderPassBorrow` | rh4-target-owner / rh4-text-font / rh7-pass-retire | 本步提供入口，消费者迁移按各自节点 |
| GPU 在飞保活 | rh6-* / rh7-pass-retire | 借用只覆盖 CPU 侧持有，提交证据另测 |
| 通道跨帧缓存失效通知 | rh7-pass-retire | 句柄可判定，但通知策略未定 |

### 40.4 验收用例（RP 系列改写）

| 用例 | 钉住的语义 |
|---|---|
| RP-1 | 创建 → 失败守卫 → 身份准入 顺序固定；失败分支返回并记录诊断 |
| RP-2 | 身份分配失败销毁本次新建；索引冲突交回槽位并销毁交回的载荷；唯一身份发放点 |
| RP-3 | 键仍按格式模板生成，无 `reinterpret_cast` / `(uintptr_t)` |
| RP-4 | Release 走 `TryClose` → `TakeAllAlive` → 逐条销毁；TrackObject 在准入后 |
| RP-5（行为） | 借用期 `ReleaseSlot` 返回 `DeferredUses`、身份立即失效、载荷仍可读；归还后 `TakePendingReleased` 交出载荷；槽位复用换代，旧句柄不命中重建对象 |
| RP-6 | 头文件存身份不存裸指针、暴露借用/关闭/收割入口、构造绑定注册域 |

### 40.5 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestRenderPassOwnership$` | 1/1 通过 |
| Release | 同目标 Release 重建 + ctest（含 2 项回归） | 3/3 通过 |
| bridge | `build-bridge` Debug 重建 + ctest | 3/3 通过 |
| 回归 | 全量 68 个资源测试（Debug） | 100% 通过 |

## 41. preflight S5：采样器拥有权收敛到 SamplerManager

### 41.1 缺陷：真实采样器根本不走 SamplerManager

全仓检索确认 `SamplerManager::CreateSampler` **没有生产调用者**；真正创建采样器的是
`BindlessTextureManager::RegisterSamplers`：它直接 `vkCreateSampler`，重注册时
先 `vkDestroySampler` 掉上一批句柄。于是：

- `rh4-sampler-refs` 收口的「归还到零才销毁」作用在一条没人使用的路径上；
- 真实路径在重建期**立即销毁**可能仍被在飞帧/描述符引用的采样器——正是
  `inventory` 记的「重建期间在飞描述符未保活」。

### 41.2 改动

`inc/hgl/vk/VKBindlessTextureManager.h` / `src/Vulkan/VKBindlessTextureManager.cpp`：

- 抽出 `WriteSamplerDescriptor(index, samp)`：只写 binding=1 描述符（池/描述符缓冲两条分支）。
- 新增 `RegisterSamplerHandles(const VkSampler*, count)`：**非拥有**登记——只记录句柄
  并写描述符，重注册时**不销毁任何句柄**，`samplers_owned_ = false`。
- `RegisterSamplers`（自建自毁兼容入口）保留，但只有 `samplers_owned_` 为真时才销毁
  旧句柄；置 `samplers_owned_ = true`。
- `Destroy()` 只在拥有时销毁句柄；新增 `OwnsSamplers()` 查询。

`src/SceneGraph/render/GraphicsContext.cpp`：

- 预设采样器改为经 `sampler_manager->CreateSampler(&sci)` 逐个创建（`VkSamplerCreateInfo`
  仍原样来自 `contract/sampler.toml`，不注入默认值），再把 `VkSampler` 句柄交给
  `RegisterSamplerHandles`。创建或登记失败即整体失败，不留半套预设。

结果：采样器由 `SamplerManager` 引用计数持有，直到模块释放在设备静默后销毁；
bindless 重注册只换描述符内容，不再销毁在飞句柄。

### 41.3 边界声明

| 项 | 归属 | 说明 |
|---|---|---|
| 描述符集/缓冲重建的帧同步 | rh5-bindless-slots / rh6-* | 本步只保证句柄不被提前销毁 |
| 采样器句柄化（`SamplerHandle` + 借用） | rh7-sampler-retire | 生命周期仍随 manager，ID 单调不复用 |
| 预设矩阵不变性 | 保持 | `VkSamplerCreateInfo` 逐字段原样透传 |

### 41.4 验收用例（SM-7 新增）

| 用例 | 钉住的语义 |
|---|---|
| SM-7 | 预设路径经 `SamplerManager::CreateSampler` 创建、经 `RegisterSamplerHandles` 登记，不再走 `RegisterSamplers`；`RegisterSamplerHandles` 体内无 `vkDestroySampler` 且置 `samplers_owned_ = false`；`RegisterSamplers`/`Destroy` 只在 `${samplers_owned_}` 为真时销毁 |

### 41.5 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestSamplerOwnership$` | 1/1 通过 |
| Release | 同目标 Release 重建 + ctest（含回归） | 2/2 通过 |
| bridge | `build-bridge` Debug 重建 + ctest | 2/2 通过 |
| 回归（含真机） | 全量 68 个资源测试（Debug，7 项真实 GPU 用例走新预设路径） | 100% 通过 |

真机 GPU 用例（`TestBufferRetireGPU`、`TestRowRangeAllocationGPU`、`TestSubmissionEvidenceGPU`、
`TestHotUnloadStressGPU` 等）现在都会经过「SamplerManager 创建 → bindless 登记句柄」的
新路径并正常关闭，说明拥有权迁移没有破坏设备初始化/关闭。

## 42. preflight S6：上传撤销的终态由可执行用例证明（含真机）

### 42.1 缺口

`TestTextureHandleLifecycle` 的 `TestDiscardedUploadNotifies` 原本**只做源码字符串
匹配**：断言 `GpuUploadQueue.cpp` 里 Discarded 分支「先回调、后 PushCompleted」。
注释写的是「需要真实 GPU 派发才能进入」。实际上进入该分支只取决于两件事——
任务在在飞表里、队列完成判据成立——与是否真的提交过 GPU 命令无关，因此这个
分支完全可以用可执行用例覆盖。

### 42.2 改动

- `GpuUploadQueue` 新增测试入口 `MarkTaskInFlightForTesting(task_id)`：从就绪队列
  摘除 → 置 `InFlight` → 进在飞表，与真实派发路径同序，不触碰 Vulkan 提交。
- `TestTextureHandleLifecycle::TestDiscardedUploadNotifies` 升级为执行链路：
  入队 → 置在飞 → `CancelUpload` → 断言 `Discarded` → `Update()` → 回调恰好一次
  且携带 `Discarded` → 再 `Update()` 不重复 → `ExtractCompletedTasks` 找到该任务
  → 源码顺序护栏保留。
- `TestBufferRetireGPU` 新增真机轮次 `RunCancelledInflightRound`：128 MiB DMA
  提交后处于 `InFlight`（与既有退休轮同一可观测事实）→ `CancelUpload` →
  `Update` 补发恰好一次 `Discarded` 回调 → 再轮询不重复 → 提取完成表 → 设备
  `WaitIdle` 收敛 → 释放本用例持有的 staging/IBO。该轮次无泄漏报告。

### 42.3 边界声明

| 项 | 归属 | 说明 |
|---|---|---|
| 纹理资产在飞 + `ReleaseAll` 的壳体推迟 | 已由 `TestReleaseAllHoldsInFlightAsset`（CPU）覆盖 | 本步补的是"真机在飞撤销"这一环 |
| 真实纹理上传取消后的目标纹理回收 | `TestUploadCallbackReclaimsTarget` 源码契约 + rh6-upload | 端到端纹理上传需纹理夹具，归上传节点 |
| 设备关闭收敛 | 本步真机轮次已断言 `WaitIdle` 成功、无 LEAK | 更强证明归 rh11 真机验收 |

### 42.4 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug（CPU） | `ctest --test-dir build -C Debug -R ^TestTextureHandleLifecycle$` | 1/1 通过（含新执行链路） |
| Debug（真机） | `ctest --test-dir build -C Debug -R ^TestBufferRetireGPU$` | 1/1 通过（195 项检查，含撤销轮） |
| Release | 两目标 Release 重建 + ctest | 3/3 通过 |
| bridge | `build-bridge` Debug 重建 + ctest | 3/3 通过 |
| 回归 | 全量 68 个资源测试（Debug） | 100% 通过 |

真机设备：AMD Radeon RX 6700 XT（Vulkan 1.4）。本地校验层报 `amdvlk64.dll` 无
`vkGetDeviceProcAddr`，属驱动层提示，测试退出码 0、无 LEAK。

## 43. rh4-font-owner：字体数据源缓存的身份、借用与关闭

### 43.1 缺陷

`src/SceneGraph/font/FontDataSourceManage.cpp` 的进程级缓存是
`UnorderedMap<Font,FontDataSource*>`：

- 缓存值是裸指针，数据源被替换/重建后旧持有者无法自证有效，也无法区分
  「同址新建的另一个字体」——字形缓存会串用。
- `RefAcquire()` 被注释掉，`FontDataSource::ref_object` 从不增长；
  `FontSource::~FontSource` 的 `RefRelease` 因此只减不增。
- **整表没有销毁点**：进程退出前创建的数据源永不释放，等于进程级永久泄漏。
- `CreateFontSource` 失败时仍会把 `nullptr` 写进缓存 —— 一次瞬时失败被固化成
  「该字体永久不可用」，且 `FontSource(nullptr)` 会带着空缺省源继续构造。

### 43.2 改动

`inc/hgl/graph/font/FontSource.h`：

- 新增 `FontSourceSlotMap = GenerationalSlotMap<FontSourceTag,FontDataSource>`
  与 `FontSourceBorrow = ResourceBorrow<FontSourceTag,FontDataSource>`；
- 新增身份面：`AcquireFontSourceHandle` / `FindFontSourceHandle` /
  `IsFontSourceHandleAlive` / `ResolveFontSourceForDiagnostics` /
  `BorrowFontSource` / `ReleaseFontSource` / `DrainFontSourceDestroy` /
  `CloseFontSourceCache` / `GetFontSourceCount`。

`src/SceneGraph/font/FontDataSourceManage.cpp`：

- 缓存改为「`Font` → `FontHandle` 索引 + 代际身份表 + 独立 `CpuOnly(Font)` 注册域」。
- 新建失败**不入缓存**并记诊断；身份分配失败 `delete` 回滚；登记冲突交回槽位并
  销毁本次新建，回退到既有身份 —— 三种失败都不留半登记。
- `ReleaseFontSource` 无借用当场销毁、有借用只让身份失效并推迟；`DrainFontSourceDestroy`
  收割推迟载荷；`CloseFontSourceCache` 走 `TryClose` 准入关闭，成功则
  `TakeAllAlive` 逐条销毁。
- 兼容入口 `AcquireFontDataSource(const Font&)` 改为经身份层取用、用诊断解析返回
  裸指针（消费者迁移归 `rh4-text-font`）。

### 43.3 边界声明（本步不做）

| 项 | 归属 | 说明 |
|---|---|---|
| `TextComponent.font_source` 等消费者改用 `FontHandle` | rh4-text-font | 本步只提供身份与借用 |
| `FontSource`（多 Unicode 块聚合体）自身的所有权 | rh4-text-font | 它已自带 `RefAcquire/RefRelease`，但持有点在生产代码里 |
| 进程退出时的自动关闭接线 | rh4-text-font / 上下文生命周期 | 本步提供 `CloseFontSourceCache`，未强行挂到 `GraphicsContext`（字体缓存是进程级，误关会影响后续上下文） |

### 43.4 验收用例（F 系列，`TestFontSourceOwnership`，纯 CPU）

| 用例 | 钉住的语义 |
|---|---|
| F1 `TestIdentityBorrowDeferral` | 两条数据源身份互异；借用期 `ReleaseSlot` 返回 `DeferredUses`、身份立即失效、载荷仍可读；归还后 `TakePendingReleased` 交出载荷；槽位复用换代，旧句柄不命中重建对象 |
| F2 `TestCacheSourceContract` | 绑定 `CpuOnly(Font)` 域；缓存值存 `FontHandle`；创建失败/身份失败/登记冲突三种回滚；单条关闭识别推迟；整域关闭后取存活销毁；兼容入口经身份层；唯一身份发放点 |
| F3 `TestHeaderContract` | 别名指向 `FontSourceTag`，暴露身份/借用/关闭/收割入口 |

### 43.5 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestFontSourceOwnership$` | 1/1 通过 |
| Release | 同目标 Release 重建 + ctest | 2/2 通过 |
| bridge | `build-bridge` Debug 重建 + ctest | 2/2 通过 |
| 回归 | 全量资源测试（Debug，含新增共 69 项） | 100% 通过 |

## 44. rh4-graphics-pipeline：图形管线独立销毁入口

### 44.1 来源核对：创建路径已统一，缺的是销毁入口

复核确认图形侧已无第二套创建路径：全仓（不含 `src/Tools/GLTFConvert`）只有
`src/Vulkan/pipeline/VKPipelineResolver.cpp:368` 调用 `vkCreateGraphicsPipelines`，
DebugView / Line / SimpleLine / Text / RenderCollect / Depth 全部经
`RenderPass::CreatePipeline*` 汇入同一漏斗，`pipeline_slots` 代际身份与
`Publish` 遥测已就位。inventory 记的「四条创建路径未统一」在图形侧不成立。

真实缺口是**没有单条销毁入口**：管线只能随通道析构级联销毁
（`~RenderPass` 里 `pipeline_slots.InvalidateAll()` + `pipeline_list.Clear()`），
跨帧缓存（`MaterialRuntimePipelineTable`）要淘汰某条管线时只能留下悬垂句柄。

### 44.2 改动

`inc/hgl/vk/VKRenderPass.h`：

- 新增 `using PipelineBorrow = ResourceBorrow<PipelineTag,Pipeline>`、
  `BorrowPipeline(handle)`、`ReleasePipeline(handle)`、`DrainDeferredPipelines()`、
  `GetPipelineLiveCount()`。

`src/Vulkan/VKRenderPass.cpp`：

- `ReleasePipeline`：`ReleaseSlot` 三态处理——`Released` 时先
  `pipeline_list.DetachByValue`、再摘除 `pipeline_memo` 中所有指向它的条目、
  最后 `delete`，并刷新遥测；`DeferredUses` 返回已受理（载荷等借用归还）；
  其余返回失败且不改状态。
- `DrainDeferredPipelines`：`TakePendingReleased` 收割推迟载荷，按同一顺序断开
  旁表再销毁，刷新遥测。

顺序是安全前提：`pipeline_memo`/`pipeline_list` 若残留指向已删对象的条目，
下一次 `CreatePipelineForProgram` 的早退就会把野指针当缓存命中返回。

### 44.3 边界声明（本步不做）

| 项 | 归属 | 说明 |
|---|---|---|
| compute 管线独立性 | rh4-compute-pipeline | 另一节点，`ComputePipeline` 无身份 |
| 跨帧缓存淘汰策略（何时调用 `ReleasePipeline`） | rh4-batches-keys / rh7-graphics-retire | 本步提供入口，不替调用方决定淘汰时机 |
| GPU 在飞保活 | rh6-* / rh7-graphics-retire | 借用只覆盖 CPU 侧持有 |

### 44.4 验收用例（RP-7 新增）

| 用例 | 钉住的语义 |
|---|---|
| RP-7 行为 | 管线身份有效；借用期独立释放返回 `DeferredUses`、不交载荷、身份立即失效、载荷仍可读；归还后 `TakePendingReleased` 交出载荷 |
| RP-7 契约 | 头文件暴露 `ReleasePipeline`/`DrainDeferredPipelines`/`PipelineBorrow`；实现里先 `pipeline_list.DetachByValue(payload)` 与 `pipeline_memo.Delete(i)`、再 `delete payload`；`DeferredUses` 返回已受理；收割走 `TakePendingReleased` |

### 44.5 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestRenderPassOwnership$` | 1/1 通过 |
| Release | 同目标 Release 重建 + ctest | 2/2 通过 |
| bridge | `build-bridge` Debug 重建 + ctest | 2/2 通过 |
| 回归 | 全量资源测试（Debug，69 项） | 100% 通过 |

## 45. rh5-custom-data：逐实例自定义数据行的租约与发布校验

### 45.1 现状：数据流已通，缺行号生命周期

复核确认 CPU→shader→GPU 数据流已存在：`GlobalSSBOBufferRegistry` 以
`InstanceCustomDataPool`（16 B/行、`reserve_rows=1`）建池，`GPUCullSystem` 把表地址
写进 `ModelExpansionArena::custom_data_addr`，剔除 shader 从
`instance_custom_data_pool[entity.custom_data_index]` 取色再写到输出行，
绘制侧 `ResolveInstanceCustomColor` 按实例行读回。

缺口是**行号本身没有生命周期**：`GPUModelRefComponent::custom_data_index` 是裸
`uint32`，发布时被原样写进 `EntityGPU` 行。若该行已被归还、越界、或仍是 0 哨兵之外
的陈旧值，剔除 shader 会读到别人的行 —— 表现为错色而不是崩溃，最难定位。

### 45.2 改动

`inc/hgl/graph/module/GlobalSSBOBufferRegistry.h`：

- `AcquireCustomDataRow()`：以 `AcquireRowRangeLease(InstanceCustomDataPool, 1)` 发放
  一行，返回 RAII `GlobalSSBORowRangeLease`（构造即占用、析构整段归还、失败为空租约）。
  因池以 `reserve_rows=1` 建，发放行号恒 >= 1。
- `IsCustomDataRowUsable(row)`：行 0 哨兵/池未就绪/超容量/已非 Active 一律判不可用。

`src/ecs/systems/render/collect/RenderCollect_FactPublish.cpp`：

- 发布 `custom_data_index` 前先过 `IsCustomDataRowUsable`；不可用则记 warning 并按
  缺省 0 发布，**不再**把裸行号直接写进 GPU 行。

### 45.3 边界声明

| 项 | 归属 | 说明 |
|---|---|---|
| 组件侧持有租约（`GPUModelRefComponent` 存活期自带 lease） | 需要组件存储改造 | 本步只提供租约与发布校验；组件仍存行号，但陈旧行号已被挡在发布点 |
| 退休/在飞回收 | rh7-custom-retire | 依赖 rh6-coverage-gate 的提交证据 |
| 行内容与实例行的对应（`inst_row`） | rh5-wire-contract | 本步只保证行号可用 |

### 45.4 验收用例（`TestGlobalSSBORowRange` 新增）

| 用例 | 钉住的语义 |
|---|---|
| `TestCustomDataRowContract` | 行 0 必须是 `kInstanceCustomDataNone`；`AcquireCustomDataRow` 走 `AcquireRowRangeLease(InstanceCustomDataPool,1)`；`IsCustomDataRowUsable` 依次拒绝 0 / 池未就绪 / 超容量 / 非 Active；发布点必含可用性守卫与 0 回退，且不再直接写 `model_ref->custom_data_index` |

### 45.5 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestGlobalSSBORowRange$` | 1/1 通过 |
| Release | 同目标 Release 重建 + ctest（含 2 项 GPU 模型回归） | 3/3 通过 |
| bridge | `build-bridge` Debug 重建 + ctest | 3/3 通过 |
| 回归 | 全量资源测试（Debug，69 项） | 100% 通过 |

## 46. rh4-sprite-texture：精灵纹理覆盖的句柄语义与失效 fail-closed

### 46.1 复核结论：实现已达标，缺验收

`Sprite2DComponent` 已不暴露裸 `Texture*`（`TestTextureHandleLifecycle` 的
`static_assert` 早已钉住），`texture_handle` 是 `hgl::TextureHandle`；
`Sprite2DSyncSystem` 走 `ResolveTextureAsset(handle)`，解析失败只告警并跳过下发。
本步补的是**行为与顺序**验收，不改生产代码。

### 46.2 补的验收（T5 新增，`TestTextureHandleLifecycle`）

| 判据 | 钉住的语义 |
|---|---|
| 新建精灵 | 无覆盖意图、句柄无效 |
| `SetTextureURI` | 声明意图、句柄仍无效（等 Sync 申请）、代数递增 |
| 换 URI | 旧句柄**必须清零**、代数继续递增 |
| `SetTextureHandle` | 清掉 URI（单一意图来源）；重复设置同一无效句柄不空转递增 |
| 失效句柄 | `HasTextureOverride` 必须为假（不能把失效句柄当覆盖） |
| 源码顺序 | 先 `ResolveTextureAsset` → `if (asset)` 才 `SetTextureResource`；失效分支有诊断；URI 路径只申请句柄 |

### 46.3 边界声明

| 项 | 归属 | 说明 |
|---|---|---|
| 纹理资产在飞/取消 | rh6-upload / 纹理主节点 | 本步不重复验证上传时序 |
| 材质侧覆盖无法回退 | 既有已知限制（类注释已记） | 需 MaterialData 纹理移除入口，不在本节点 |

### 46.4 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestTextureHandleLifecycle$` | 1/1 通过（161 项断言） |
| Release | 同目标 Release 重建 + ctest（含回归） | 2/2 通过 |
| bridge | `build-bridge` Debug 重建 + ctest | 2/2 通过 |

## 47. rh4-target-owner：拥有型租约改名，解除与代际句柄的遮蔽

### 47.1 缺陷：同名两种语义

`inc/hgl/graph/module/RenderTargetManager.h` 里

```
using RenderTargetHandle = std::unique_ptr<IRenderTarget, RenderTargetDeleter>;
```

在 `hgl::graph` 作用域内**遮蔽**了 `hgl::RenderTargetHandle`
（`ResourceHandle<RenderTargetTag>`）。后果是写 `RenderTargetHandle` 得不到代际身份，
只能拿到独占所有权类型 —— target 侧的身份语义根本无法表达，任何「句柄是否仍指向
同一目标」的判断都退化成裸指针比较。

### 47.2 改动

- 更名为 `RenderTargetLease`（语义准确：这是所有权租约，不是句柄）。
- `RenderTargetManager::Create` / `CreateFromSpec` / `CreateFromSpecFile` 返回类型同步。
- `OffscreenWorld`、`MainLightShadowSystem` 的成员类型与注释同步改名。
- 新增编译期断言（`TestRenderPassOwnership` RP-0）：在 `using namespace hgl::graph`
  作用域里 `RenderTargetHandle` 必须解析为 `hgl::RenderTargetHandle`，且
  `RenderTargetLease` 与它不是同一类型。

### 47.3 边界声明

| 项 | 归属 | 说明 |
|---|---|---|
| target 的代际身份表（slot_map + 借用） | 后续 target-owner 工作 / rh7-target-retire | 本步只解除命名遮蔽；身份表需要 `IRenderTarget` 拥有关系改造 |
| `rh4-target-consumers` 改用句柄 | 该节点 | 依赖上面的身份表 |

### 47.4 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestRenderPassOwnership$` | 1/1 通过（含 RP-0 编译期断言） |
| Release | 同目标 Release 重建 + ctest | 1/1 通过 |
| bridge | `build-bridge` Debug 重建 + ctest | 1/1 通过 |
| 回归 | 全量资源测试（Debug，69 项）+ 全量 Debug 构建 | 100% 通过；仅既有无关失败（WasmCScript codegen、src-evaluate 缺 sndfile.lib） |

## 48. rh4-target-owner 收口：目标身份、借用与不绕过借用的回收

§47 只解除了 `RenderTargetLease` 与 `hgl::RenderTargetHandle` 的命名遮蔽，目标本身仍
没有代际身份，回收路径也仍会绕过借用。本节补上身份与借用语义，并修掉三处实际缺陷。

### 48.1 三处缺陷

1. **无身份**：目标只有裸指针 + 独占 `unique_ptr`。消费方无法判定「手里的指针还指向
   同一个目标吗」；`Resize` 只换附件、对象不变，而销毁后同址重建又会静默混淆。
2. **销毁失败被吞**：`RenderTargetLease` 的 deleter 调用 `Destroy` 后丢弃返回值。
   `Destroy` 在设备静默失败时 `return false` 并保留登记，deleter 却当作已销毁 ——
   调用方与实现各持一套「是否销毁」的结论。
3. **回收绕过 Destroy**：`Release()` 直接 `delete entry.rt`，既不归还 `slot_bands`
   占用的数据槽带，也不销毁附件纹理，且不等设备静默（在飞命令仍可能写这些附件）。

### 48.2 改动

- **身份**：`RenderTargetSlotMap`（`GenerationalSlotMap<RenderTargetTag,IRenderTarget>`）
  作为目标身份表，载荷即目标对象本身；构造时绑定独立 `ResourceKind::RenderTarget`
  注册域。`RenderTargetEntry` 携带 `RenderTargetHandle`。创建即「发放身份 + 登记」
  一步：身份分配失败则销毁对象返回空（槽带由 `band_guard` 归还），不留半登记。
- **借用**：`RenderTargetBorrow`（`ResourceBorrow<RenderTargetTag,IRenderTarget>`）。
  对外暴露 `HandleOf / IsHandleAlive / ResolveForDiagnostics / BorrowRenderTarget /
  DrainDeferredTargets / GetLiveIdentityCount`。
- **销毁**（`Destroy`）：
  - 仍有借用 ⇒ **整体拒绝**，身份与设备资源都不动。目标与管线不同：目标没有第二份
    所有权记录，若「先失效再推迟」，调用方再也无法按句柄表达「我还要这个目标」。
    拒绝销毁、等借用归还后重试，是唯一可判定且不留残废状态的语义。
  - 无借用 ⇒ 先 `ReleaseSlot` 让身份失效，再静默设备、归还槽带、解绑并销毁附件。
  - 设备静默失败 ⇒ 返回 `false` 且**在身份失效之前**返回，登记与身份保持不变，可重试。
- **重建**：`Resize` 与 `OnResize` 在借用中拒绝/跳过 —— 重建会替换附件纹理，
  借用方手里的 `GetColorTexture()` 结果会立刻失效。
- **统一回收**（`Release`）：对快照逐条走 `Destroy`；剩余登记用
  `TryCloseAndTakeAlive` 原子关闭并移交；借用中的按 fail-closed 保留并报数。
- **失败可见**：deleter 在 `Destroy` 返回 `false` 时 `GLogError`，说明对象仍归管理器登记。
- **核心小改动**：`ResourceControlStore::BorrowCountOf`（及槽表同名包装）提供
  「不改变状态」的身份级借用普查，供 `Destroy`/`Resize` 做前置判定 ——
  `ReleaseSlot` 只能事后给出 `DeferredUses`，那时身份已失效，太晚。

### 48.3 边界声明

| 项 | 归属 | 说明 |
|---|---|---|
| 消费方迁移（`IRenderTarget*` 全仓约 125 处） | `rh4-target-consumers` | 本步只提供身份与借用入口 |
| `DrainDeferredTargets` / `DrainDeferredPipelines` 的生产接线 | 会话 B0.2（`rh-deferred-drain-wiring`） | 目前无调用点；不影响本节点的「销毁不绕过借用」语义 |
| `Resize` 的重建事务性 | 未在本步改变 | 仍是「先删旧附件再建新附件」，重建失败会留下无附件目标 |
| 在飞帧保活（真实提交证据） | R6 | 本步只负责 CPU 侧身份与借用 |

### 48.4 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestRenderPassOwnership$` | 1/1 通过（RP-0..RP-9） |
| Release | 同目标 Release | 1/1 通过 |
| bridge | `ctest --test-dir build-bridge -C Debug -R ^TestRenderPassOwnership$` | 1/1 通过（公共头改动的第二配置） |
| 关闭移交原语 | `ctest --test-dir build -C Debug -R ^TestResourceBorrow$` | 1/1 通过（255 项，含 B21） |
| bridge 回归 | `ctest --test-dir build-bridge -C Debug -R ^TestResourceBorrow$` | 1/1 通过 |
| 模块构建 | `ULRE.SceneGraph`、`ULRE.ECS.Render` Debug | 通过 |

证据：`scripts/ci/evidence/rh4-target-owner.json`（G1 PASS，结构证据齐全，不代表验收语义已被证明）。

## 49. rh-deferred-drain-wiring：推迟销毁载荷的帧边界收割（会话前置 B0.2）

### 49.1 缺陷

`RenderPassManager::ReleaseRenderPass`、`RenderPass::ReleasePipeline`、
`RenderTargetManager::Destroy` 在借用未归还时都只让身份失效，把载荷扣在槽表里
（`release_pending`），等最后一次借用归还后移入 `pending_released`。
**但全仓没有任何入口去取走 `pending_released`**：

- `DrainDeferredPipelines` / `DrainDeferredTargets` / `DrainDeferredDestroy`
  只在测试里被引用；
- `ReleasePipeline` 甚至没有生产调用者。

结果是「借用退出后实际回收」永远不成立：对象一直挂在推迟表里，直到模块析构才以
违约关闭的形式计为泄漏。R7 的所有退休节点都以这条链路为前提，所以必须在 R7 之前接线。

### 49.2 改动

- `GraphicsContext::DrainDeferredResources()`：单一收割入口，转发到
  `rp_manager->DrainDeferredDestroy()` 与 `rt_manager->DrainDeferredTargets()`。
- 帧边界：`WorldRenderRunner::FinishManagedFrame` 在**最外层帧**收口时调用。
  选这里的理由：此时本帧全部 RAII 借用已随栈退出，扣留的载荷已进入推迟表；
  嵌套帧（CSM / 离屏）不调用，由外层收口统一处理，避免同一帧重复收割。
  成功与失败帧都调用——回收不依赖提交结果，失败帧的借用同样已归还。
- 关闭前：`GraphicsContext::Shutdown()` 在 `Close()` **之前**调用一次，
  把已归还的推迟载荷收干净，而不是留给析构的违约兜底（那里只报泄漏、不回收）。

### 49.3 语义边界

- 收割只处理**已进入推迟表**的载荷。仍在借用中的对象停留在槽位里，不在推迟表中，
  因此本函数在**任何位置**调用都不会提前销毁在借用中的资源；唯一的时机要求是
  「调用点本身不持有借用」，帧收口与关闭前都满足。
- 只覆盖渲染通道与离屏目标两类载荷。管线载荷的推迟表属于各自的 `RenderPass`，
  由通道析构时的原子关闭 + `DrainDeferredPipelines` 处理；通道级接线（通道关闭序列里
  调用 `DrainDeferredPipelines`）在本步未加，因为当前没有生产路径在通道存活期释放单条
  管线——`ReleasePipeline` 也还没有调用者。该缺口在 R7（`rh7-pass-retire`）随消费者
  一起接线。

### 49.4 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| 新增测试 Debug | `ctest --test-dir build -C Debug -R ^TestDeferredDrainWiring$` | 1/1 通过 |
| 新增测试 Release | 同目标 Release | 1/1 通过 |
| 新增测试 bridge | `ctest --test-dir build-bridge -C Debug -R ^TestDeferredDrainWiring$` | 1/1 通过（公共头 `GraphicsContext.h` 改动的第二配置） |
| 模块构建 | `ULRE.SceneGraph`、`ULRE.ECS.Render` Debug | 通过 |

`TestDeferredDrainWiring` 钉住两件事：

- **DW-1 行为**：借用未归还时收割为空（不得提前交出）；归还后恰好交出一次；
  再收割一次不重复交出（防 double free）。
- **DW-2 接线**：`GraphicsContext` 暴露收割入口并转发到两个管理器；
  `Shutdown` 中收割位置早于 `Close`；帧收口调用收割且限定最外层帧。

**G1 不适用于本节点**：`rh-deferred-drain-wiring` 是会话新增的前置（B0.2），
不在权威任务图 `doc/resource-handle-task-graph.json` 的 131 个节点内，
而门禁要求「任务在图中有 done 声明」，故本节点以本节记录 + 上述 ctest 结果为验收依据，
不写入 `scripts/ci/evidence/`，也不改动任务图结构。

## 50. B0.2 之后的剩余缺口（作为 R7 的显式前置）

| 缺口 | 现状 | 归属 |
|---|---|---|
| `ReleasePipeline` 无生产调用者 | 通道内单条管线释放只在测试中发生 | `rh7-pass-retire`（随 `MaterialRuntimePipelineTable` 淘汰接线） |
| 通道存活期的 `DrainDeferredPipelines` 调用点 | 未接线；通道析构时才原子关闭并回收 | `rh7-pass-retire` |
| `rh4-target-consumers` 尚未按句柄消费 | `IRenderTarget*` 全仓约 125 处 | `rh4-target-consumers` |

## 51. rh4-compute-pipeline：compute 管线身份与管理器所有权

### 51.1 缺陷：所有权约定自相矛盾

`ShaderProgramManager::BuildComputePipeline` 直接 `device->CreateComputePipeline()` 建裸对象，
头文件注释写「返回的 ComputePipeline 由调用方 delete」；而两个消费者写的是相反的约定：

| 位置 | 原文 | 实际行为 |
|---|---|---|
| `GPUCullSystem::Shutdown` | 「不缓存也不持有 ⇒ 必须由这里 delete」 | `SAFE_CLEAR(compute_pipeline_)` |
| `ClusterCutProbe::Shutdown` | 「pipeline 由 ShaderProgramManager 拥有…不在这里 delete」 | 只置空 |
| `ClusterWorkItemGen::Shutdown` | 「管线归 ShaderProgramManager 所有，这里只断引用」 | 只置空 |

管理器实际**不持有也不销毁**任何 compute 管线。于是 `ClusterCutProbe`（3 条）与
`ClusterWorkItemGen`（1 条）的管线永久泄漏到 `vkDestroyDevice`；而一旦有人在别处
按注释 delete，就会与 `GPUCullSystem` 的写法冲突成双重释放。

### 51.2 改动

- **身份**：`ComputePipelineSlotMap`（`GenerationalSlotMap<PipelineTag,ComputePipeline>`）
  绑定独立注册域。与图形管线共用 `PipelineTag`（同一资源大类），但域独立 ——
  图形管线身份在各 `RenderPass` 内，compute 管线归本管理器，跨域句柄不会互撞。
  创建即「建对象 + 发放身份」一步：身份分配失败则销毁本次新建（连带专用
  `VkPipelineLayout`），不留「有对象无身份」的半登记（那种对象永远不会被回收）。
- **销毁**：
  - `ReleaseComputePipeline(handle)`：身份立即失效；无借用当场销毁，有借用推迟。
  - `DestroyComputePipeline(cp)`：按指针，借用中**整体拒绝且不改状态**（与
    `RenderTargetManager::Destroy` 同口径），供消费者关闭路径使用。
  - `Release()`：先原子关闭 compute 身份域并销毁无借用载荷，**再**销毁
    `ShaderModule` 与共享 layout —— 管线依赖两者，顺序反了就是 UAF。
- **消费者**：
  - `GPUCullSystem::Shutdown` 不再 delete，只断引用；
  - `GPUCullSystem::CreateComputePipeline` 重入时先把旧管线交回管理器（否则表里
    累积无人引用的孤儿）；
  - `ClusterCutProbe` / `ClusterWorkItemGen` 保持「只断引用」，现在这条注释才成立。

### 51.3 边界

| 项 | 归属 | 说明 |
|---|---|---|
| 消费方改用句柄 + 借用记录期 | `rh6-compute` / `rh7-compute-retire` | 本步提供身份/借用入口，消费者仍按指针使用 |
| 借用归还后的收割生产接线 | 本步已提供 `DrainDeferredComputePipelines`；帧边界接入归 `rh8-snapshots` 之前的指标接线或 `rh7-compute-retire` | 与 B0.2 同构，但当前没有「通道存活期释放 compute 管线」的生产路径 |
| `ClusterCutProbe` / `ClusterWorkItemGen` 的重入清理 | 未加 | 二者 Init 只走一次；重复 Init 会覆盖指针（管理器仍持有旧对象，不会 UAF，但会短暂累积） |

### 51.4 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestComputePipelineOwnership$` | 1/1 通过 |
| Release | 同目标 Release | 1/1 通过 |
| bridge | `ctest --test-dir build-bridge -C Debug -R ^TestComputePipelineOwnership$` | 1/1 通过（公共头 `ShaderProgramManager.h` 的第二配置） |
| 模块构建 | `ULRE.SceneGraph`、`ULRE.ECS.Render` Debug | 通过 |

`TestComputePipelineOwnership`：CP-1 行为（身份解析、借用中销毁推迟且不交出、归还后
恰好交出一份、重复收割不重复交出）；CP-2 契约（身份表与借用类型、创建发放身份与
失败回滚、`Release` 用原子关闭+移交且先于 `ShaderModule` 回收、`Destroy` 借用中整体拒绝、
三个消费者都不 delete）。

## 52. rh4-material-textures：材质纹理只存句柄（验收固化）

### 52.1 现状核对

材质纹理的两条来源在此前的 T3a（`rh4-texture-owner`）里已经句柄化，本次逐项核对确认：

| 结构 | 字段 | 结论 |
|---|---|---|
| `RecipeTextureBinding`（`inc/hgl/mtl/MaterialRecipe.h`） | `hgl::TextureHandle texture` + 纯输入字段 | 无任何纹理裸指针 |
| `MaterialTextureAuthoringResource`（`MaterialAuthoringSideTable.h`） | `hgl::TextureHandle texture` + 选择器字段；指针只作 `const ... Borrow()` 的瞬时返回值 | 无成员指针 |
| `MaterialRecipe::AddTexture` | 借用资产只读 `GetResourceId()` / `GetAutoMipmaps()` | 借用结果不落库 |
| `RenderCollect_Materialize` | 两条来源分别 `resource->Borrow(texture_manager)` 与 `ResolveTextureAsset(binding.texture)` | 现场借用，不缓存 |

因此本节点**没有遗留的生产缺陷**，缺的是把这条约定固化成可执行验收 —— 否则下一次
重构把「现场借用」改成「缓存指针」不会有任何测试失败。

### 52.2 本次改动

新增 `TestMaterialTextureHandles`（纯 CPU，`TextureManager manager(nullptr)` 即可）：

- **MT-1 行为**：句柄进入配方后仍是同一身份、`resource_id` 由句柄资产推导；
  旁表 `Borrow` 解析到同一资产；`manager.Release()` 后同一句柄解析失败、
  旁表 `Borrow` 返回 `nullptr`（fail-closed 而不是旧指针）、已登记的配方身份不被改写。
- **MT-2 契约**：两个结构体都不含 `Texture2D *` 成员；配方绑定不含 `TextureAsset *`；
  旁表只能经 `const ... Borrow(` 瞬时借用；`AddTexture` 只从借用资产读派生字段；
  收集路径两条来源都现场借用。

### 52.3 边界

| 项 | 归属 | 说明 |
|---|---|---|
| 材质行的 GPU 复用与 bindless 槽位 | `rh5-material-runtime` / `rh5-bindless-slots` | 本节点只覆盖「身份怎么存」 |
| 纹理资产本身的物理回收 | `rh7-texture-retire` | 本节点不涉及退役 |
| `Texture2D` 句柄化 | 不做 | `Texture` 是设备对象，不是注册表条目 |

### 52.4 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestMaterialTextureHandles$` | 1/1 通过 |
| Release | 同目标 Release | 1/1 通过 |
| bridge | `ctest --test-dir build-bridge -C Debug -R ^TestMaterialTextureHandles$` | 1/1 通过 |

## 53. rh4-text-font：聚合体只持身份，所有权改为租约

### 53.1 缺陷

`FontSource`（聚合体）此前：
- 只持裸 `FontDataSource*`（default + 每个 UnicodeBlock），靠 `RefAcquire/RefRelease`
  登记引用 —— 这些引用**不进入槽表借用计数**，所以缓存关闭看到的是「没人借」；
- `CreateFontSource()` / `CreateCJKFontSource()` 返回 `new FontSource(...)` 的裸指针，
  而**全仓没有任何 `delete FontSource`** ⇒ 聚合体永久泄漏；
- 一旦有人开始 delete，`RefCount` 就从「防御」变成「唯一防线」，跨域重建仍会出错。

### 53.2 改动（按 B0.3 定稿）

| 项 | 实现 |
|---|---|
| 身份 | `FontSource` 只持 `FontHandle`（default + 每块），不缓存任何数据源裸指针 |
| 保活 | 构造即 `BorrowFontSource(default)` 并保持到析构 ⇒ 聚合体存活期间缓存关闭返回 `BlockedByUses`（客观事实，不靠自觉） |
| 热路径 | 缓存**一个** `active_borrow`，按当前使用源切换时重新借用；典型文本只用 1~2 个源，切换次数与字符数无关 |
| 所有权 | 新增 `FontSourceLease`（不可拷贝、可移动、析构即释放）；`Create*` 返回它，**删除**裸指针签名 |
| 非缓存源 | 新增 `FontSource(FontDataSource*, AdoptDirectSourceTag)`：示例/调试用的直接构造数据源由聚合体接管并在析构时销毁 |
| 组件契约 | `TextComponent::font_source` 保持不拥有，头部注释写明「所有者必须比组件活得久」 |

### 53.3 与 B0.3 的偏差（已核实，记录在案）

B0.3 D2 原写「持 `ValueArray<FontHandle>` + 单个缓存借用」，未说明非缓存源与热路径细节；
本次补充两点：

1. **`AdoptDirectSourceTag` 路径**：`TextDrawMonoBitmap` 与 `ProfOverlaySystem` 直接构造
   `MonoBitmapFontSource`/`MonoBitmapFont`，它们**不在**缓存里、没有句柄。强行为它们造
   身份等于把非资源对象塞进注册域；改为「聚合体独占并在析构时销毁」，用 tag 明确区分，
   避免与缓存来源混淆。
2. **`RefAcquire/RefRelease` 不再参与正确性**：聚合体的存活改由借用保证（构造即借
   default），因此关闭/单条释放只以借用计数为准；`268e1ec05` 的 `RefCount` 普查保留为
   防御层（对非缓存路径无意义，对缓存路径恒 0）。

### 53.4 迁移点

- `FontDataSourceManage`：`CreateFontSource` / `CreateCJKFontSource` 改走身份入口并返回租约；
- 示例 8 个文件共 10 处（`2D/Hierarchy2DShowcase`、`2D/Sprite2DShowcase`、
  `Text/DrawMultiLineText`、`Text/MultiFontSource`×3、`Text/SDFTextEffects`、`Text/TextDraw`、
  `Text/TextRectLayout`、`Text/TextVertical`）改为 `FontSourceLease`；
  `TextRectLayout` / `Hierarchy2DShowcase` 的成员由裸指针改为租约，传组件时用 `.Get()`；
- `TextDrawMonoBitmap` 改 `FontSourceLease` + `AdoptDirectSourceTag`；
- `ProfOverlaySystem` 的 `font_source` 成员改租约（顺带消除它此前的永久泄漏）；
- `TestTextRectLayout` 改用租约。

### 53.5 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestFontSourceOwnership$` | 1/1 通过（含新增 F4） |
| Debug | `ctest --test-dir build -C Debug -R ^TestTextRectLayout$` | 1/1 通过（真实字体排版） |
| Release | 同上两目标 | 1/1 + 1/1 通过 |
| bridge | 同上两目标（`build-bridge` Debug） | 1/1 + 1/1 通过 |
| 示例构建 | `TextDraw` / `TextVertical` / `MultiFontSource` / `SDFTextEffects` / `TextRectLayout` / `DrawMultiLineText` / `TextDrawMonoBitmap` / `Sprite2DShowcase` / `Hierarchy2DShowcase` | 全部构建通过 |
| 模块构建 | `ULRE.SceneGraph` / `ULRE.ECS.Render`（Debug、Release、bridge） | 通过 |

新增 **F4**（`TestFontSourceOwnership`，真实字体 `微软雅黑` 32）：聚合体存活时
`CloseFontSourceCache()` 必须返回 `BlockedByUses` 且 `borrow_slots >= 1`；聚合体销毁后
同一调用返回 `Closed` 且 `GetFontSourceCount() == 0`。若运行环境无该字体，测试显式记录
跳过原因而不是假装通过（本机实际执行，`TestTextRectLayout` 同样依赖该字体且通过）。

## 54. rh4-target-consumers：目标消费者按「跨帧持有 / 帧内临时解析」分类

### 54.1 分类结论（125 处 `IRenderTarget*` 的实际归属)

| 类别 | 代表位置 | 结论 |
|---|---|---|
| 拥有者 | `OffscreenWorld::rt_`（`RenderTargetLease`）、`MainLightShadowSystem::cascade_rts[]` | 已是租约，无需句柄 |
| 跨帧持有 | `WorldRenderEnvironment::render_target`（设置一次、跨帧读） | **本次补身份 + 借用入口** |
| 帧内临时解析 | `WorldRenderRunner` 的 6 处 `Environment().GetRenderTarget()`、`FramePassScheduler` 的附件取用、`VKCommandBuffer::BeginRenderPass(rt)` | 同一帧内取用即弃，不需要句柄 |
| 按 id 索引 | `DebugCaptureQueue`（`owner_world`/`generation`/`world_id`，注册时临时用指针） | 已是 id 形式 |
| 帧内守卫 | `DebugViewPass::recorded_main`（写入与比较都在同一帧，`recorded_frame` 把关） | 非跨帧持有 |

### 54.2 改动

`WorldRenderEnvironment`：
- 新增 `hgl::RenderTargetHandle render_target_handle`；
- `SetRenderTarget()` 由内联改为出线实现，设置指针时向
  `GraphicsContext::GetRenderTargetManager()->HandleOf(target)` 刷新身份。
  **swapchain 目标没有身份**（它归 `SwapchainModule` 所有、不在注册表内），
  句柄保持无效是正常结果，不是失败；
- 新增 `BorrowRenderTarget()`：按身份借用，借用期内 `Destroy` 会被整体拒绝；
  swapchain 目标返回空租约，调用方退回使用 `GetRenderTarget()` 的外部拥有指针；
- 新增 `ResolveRenderTargetForDiagnostics()`（无租约、计数）。

类型说明：`WorldRenderEnvironment.h` 用 `using RenderTargetBorrow = hgl::ResourceBorrow<RenderTargetTag, IRenderTarget>`
声明同义别名，避免为一个返回类型引入管理器的重量级头文件（与
`hgl::graph::RenderTargetBorrow` 是同一类型）。

### 54.3 边界

| 项 | 归属 | 说明 |
|---|---|---|
| swapchain 目标的身份 | 不做 | 它不在 `RenderTargetManager` 注册表内，强行造身份等于把非注册资源塞进域 |
| `WorldRenderRunner` 的 6 处读取 | 保留指针 | 帧内临时解析；改成借用只会增加每帧计数开销而无安全收益 |
| 帧内守卫 `recorded_main` | 保留指针 | 同帧写入同帧比较，跨帧由 `recorded_frame` 判定 |
| 目标物理回收时序 | `rh7-target-retire` | 本节点只解决「谁需要身份」 |

### 54.4 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestTargetConsumers$` | 1/1 通过 |
| Release | 同目标 Release | 1/1 通过 |
| bridge | `ctest --test-dir build-bridge -C Debug -R ^TestTargetConsumers$` | 1/1 通过（公共头 `WorldRenderEnvironment.h` 的第二配置） |
| 模块构建 | `ULRE.ECS.Render` Debug | 通过 |

`TestTargetConsumers`：TC-1 行为（借用中请求销毁必须推迟、载荷不交出、归还后恰好交出）；
TC-2 契约（环境保留身份与借用/诊断入口、`SetRenderTarget` 出线并刷新身份、借用走管理器、
两个拥有者用租约、捕获队列只前置声明并按 id 索引）。

## 55. rh4-recipe-consumers：配方消费者改用借用，清理不再绕过借用

### 55.1 缺陷

`MaterialRecipeRegistry` 只有 `Resolve(handle)`，内部走 `PeekForDiagnostics`（无租约、计数）。
消费方（`PrimitiveVariant` 持 `MaterialRecipeHandle`）拿到的是裸指针，而：

- `Clear()` 是 `slot_map.InvalidateAll()` + `files.Clear()` —— 前者**丢掉**无借用载荷指针，
  后者由 `ManagedArray` 无条件 `delete`，**无视借用**；
- 析构只 `slot_map.CloseDomain()`，载荷归属与借用关系没有任何交汇点。

结论：句柄失效后的 `Resolve` 确实 fail-closed，但「已解析出指针的借用方」在整个使用期内
得不到任何保护 —— 清理随时可以把对象删掉。

### 55.2 改动

- 新增 `MaterialRecipeBorrow` / `RecipeSlotMap` 别名与 `Borrow(handle)` 生产入口；
  `Resolve()` 明确标注为**诊断用途**（无租约）。
- 新增 `CloseAll(out_blockers)`：
  1. 先从拥有型 `files` **Detach**（不 delete）——否则移交出去会变成双份所有权；
  2. `slot_map.TryCloseAndTakeAlive` 一次完成「身份全失效 + 无借用载荷移交」；
  3. 移交出来的载荷在此销毁；借用中的留推迟表，归还后由 `DrainDeferredDestroy()` 收割。
  仍被借用时返回 `BlockedByUses`（身份已失效、物理销毁推迟）。
- `Clear()` 改走 `CloseAll()`；析构先 `CloseAll()` 再 `CloseDomain()` ——
  借用中的资产按 fail-closed 保留（宁可关停期泄漏，也不在借用方持有指针时销毁）。

### 55.3 边界

| 项 | 归属 | 说明 |
|---|---|---|
| 消费方把 `const MaterialRecipe*` 换成 `MaterialRecipeBorrow` | `rh4-primitive-consumers`（已 done，持句柄）/ 后续消费者 | 本节点提供入口；`PrimitiveVariant` 已持 `MaterialRecipeHandle` |
| 配方资产的物理回收时序 | `rh7-material-data-retire` 等 | 本节点只做 CPU 侧身份与借用 |
| 失败记录摘除路径（非 Clear） | 本节点未改 | 摘除单条时仍走既有逻辑，属下次审查 |

### 55.4 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestRecipeConsumers$` | 1/1 通过 |
| Release | 同目标 Release | 1/1 通过 |
| bridge | `ctest --test-dir build-bridge -C Debug -R ^TestRecipeConsumers$` | 1/1 通过（公共头改动的第二配置） |
| 模块构建 | `ULRE.SceneGraph` Debug | 通过 |

`TestRecipeConsumers`：RC-1 行为（借用中清理被阻塞、无借用载荷照常移交、借用载荷归还后
恰好交出一份、重复收割不重复交出）；RC-2 契约（暴露借用/关闭/收割入口、清理走原子
「关闭+移交」、移交前先 Detach、`Clear`/析构都走 `CloseAll`）。

## 56. rh8-lifecycle-metrics：按 B0.4 冻结口径接出生命周期字段

### 56.1 改动

- `ResourceControlStore::PendingReleaseCount()` + 槽表同名转发：只读的推迟表计数。
  **不得**用 `TakePendingReleased` 采集 —— 那会消费掉载荷、破坏回收链。
- `ResourceTelemetryLedger::Row` 新增 12 个生命周期字段（borrowed_slots / borrow_* /
  blocked_release / deferred_released / pending_releases / unleased_peek /
  reserved_slots / registration_rejected），`PublishFor` 从 `GetStats()` 与
  `PendingReleaseCount()` 直接填充，**发布者调用点签名不变**。
- `Rebuild` 对新增字段同样按发布者求和（瞬时字段也求和），`Snapshot` 增加
  `total_pending_releases` / `total_borrowed_slots`；新增 `GetPublishRejected()`。
- 新增进程级 `GetResourceBreachCloseTotal()`：`GenerationalSlotMap` 的
  `BreachCloseCount()` 是每个模板实例各一份，指标/协议需要跨类型的总数；
  两者在同一点自增。
- `resource.get_metrics` JSON：rows 追加上述字段；顶层追加
  `total_pending_releases` / `total_borrowed_slots` / `breach_close` / `publisher_rejected`；
  `healthy` 改为 `!stale_resolve && breach_close==0 && publisher_rejected==0`
  （`borrowed_slots` 与 `pending_releases` 是正常中间态，不参与判据）。

### 56.2 验收

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestResourceTelemetryLedger$` | 1/1 通过（46 项，含新增 LM） |
| Release | 同目标 Release | 1/1 通过 |
| bridge | `ctest --test-dir build-bridge -C Debug -R ^TestResourceTelemetryLedger$` | 1/1 通过（公共头改动的第二配置） |

新增 **LM** 断言：借用中 `borrowed_slots==1`/`borrow_acquired==1`；借用中释放
`blocked_release==1` 且**推迟表仍为空**（载荷还在槽位里）；借用归还后
`pending_releases==1`、收割后归零且 `deferred_released==1`；顶层聚合与
`publisher_rejected`/`breach_close` 可读。

### 56.3 边界

- 实体级（per-resource）审计仍需 world 访问，`audit_handles` 的 `limitation` 保持不变；
- `audit_handles` 的 suspects 追加字段与判据顺序属 `rh9-audit`，本节点只保证数据可读；
- 借用归还后立即发布（每帧逐次）未做，发布时机优化归 `rh8-snapshots`。

## 57. rh5-bindless-slots：绑定槽分配器状态机收紧

### 57.1 缺陷

`BindlessSlotAllocator` 的三个状态转移都不校验当前状态：

- `MarkLive(handle)` 无条件置 `Live` —— 对已在 `Retiring` 的槽也能"复活"；
- `Retire(handle)` 无条件入退休表 —— **同一槽重复退休会入表两次**，`Reclaim` 到期后
  把同一个 handle 两次放进空闲表，`Allocate` 随即把同一槽发给两个纹理。bindless 槽号
  就是 shader 的数组下标，后果是**静默采到别人的图**（ABA），比崩溃更难定位；
- `Reclaim` 只要到期就放回空闲表，不看状态。

### 57.2 改动

严格状态机 `Reserved → Live → Retiring → Empty`：

- `MarkLive`：只接受 `Reserved`；重复标记、对 `Retiring`/`Empty` 标记一律拒绝；
- `Retire`：只接受 `Live`；对 `Reserved`（上传未完成）/`Retiring`（重复退休）/`Empty`
  一律拒绝；
- `Reclaim`：只有到期**且仍处于 `Retiring`** 的槽才回空闲表（防御二次归还）；
- 新增 `GetState` / `IsLive` / `GetFreeCount` / `GetRetiringCount` 供诊断与测试。

生产调用顺序（`VKBindlessTextureManager`：`Allocate → MarkLive → Retire → Reclaim`）
与收紧后的契约一致，无需改动调用点。

### 57.3 验收

`TestBindlessSlotAllocator` 重写为 SB-1..SB-3 三组：

- **SB-1**：连续分配得到 1..8192、超出返回 0、高水位等于容量；
- **SB-2**：刚分配不报告存活；`Reserved` 直接退休被拒；`Reserved → Live` 允许；
  重复 `MarkLive` 被拒；`Live → Retiring` 允许；**重复退休被拒**；`Retiring` 不得再标活；
  退休表只有一条；句柄 0/越界被拒；
- **SB-3**：未到期不回收；到期回收一条；**重复回收不再交回任何槽**；
  回收的槽优先复用且同一时刻不会发两次；复用后空闲表为空。

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestBindlessSlotAllocator$` | 1/1 通过 |
| Release | 同目标 Release | 1/1 通过 |
| bridge | `ctest --test-dir build-bridge -C Debug -R ^TestBindlessSlotAllocator$` | 1/1 通过 |

顺带修正：该测试此前**只有可执行目标、没有 `add_test`**（`ctest -R` 匹配 0 项），
本次补注册。

## 58. rh4-batches-keys：批键的管线身份与批计划重放校验

### 58.1 缺陷

`MaterialBatchPlanCache` 按 pass 缓存「程序 → 管线 → 动态状态 → 材质行」的解析结果，
稳态帧按计划**重放**，一个字都不重新解析。计划里的批键 `ShaderProgramPipelineKey`
当时只有裸指针（`ShaderProgram*` / `Pipeline*`）：

- 管线可经 `RenderPass::ReleasePipeline` 单独释放（§44 新增），释放后同地址完全可能
  落一根**新**管线；
- 键只做指针字节比较 ⇒ 新旧管线得到**相同的键**，而计划里存的就是旧指针；
- 重放路径既不重新解析、也不向通道核对 ⇒ 用新管线的指针配旧计划的渲染状态，
  或者直接解引用已析构对象。

这与 §57 的绑定槽 ABA 是同一类缺陷（身份被指针地址冒充），只是发生在批键一侧。
inventory 同时记了 `MaterialBatchPlanCache::Slot::render_pass` 是 `const void *`
（类型被抹掉，编译器无从保护）——同一个槽要拿 pass 去核对身份，类型抹掉就没法核对。

### 58.2 改动

`inc/hgl/vk/VKRenderPass.h`：

- 新增单点判据 `IsPipelineCurrent(handle, expected)` = `ResolvePipeline(handle)==expected`；
  无句柄（未走本通道身份分配的旧路径）返回 true，沿用改造前语义。
  收成一个入口是为了避免「一处比指针、一处只看句柄」的半校验。

`inc/hgl/ecs/core/render/ShaderProgramPipelineKey.h`：

- 键新增 `pipeline_handle` / `depth_prepass_pipeline_handle`，并进入 `operator<`、
  `operator==`、`ShaderProgramPipelineKeyHash` ⇒ **同指针不同代是不同的键**；
- 新增带 pass 的构造器：管线指针与它们的身份**同源取自通道**，不给调用方漏填的机会；
- 新增 `IsCurrent(pass)`：主/深预两条管线都走同一判据，任一不成立即视为键陈旧。

`inc/hgl/ecs/support/pipeline/MaterialBatchPlanCache.h` / `.cpp`：

- `Slot::render_pass` 由 `const void *` 收成 `const graph::RenderPass *`；
- `TryReplay` 增加本帧通道参数，命中前**逐键** `IsCurrent`；任一陈旧 ⇒ `Reset()` +
  未命中。核对发生在建批之前，不会在批表上留半成品。

`src/ecs/support/pipeline/RenderBatchPipeline.cpp`：

- 计划槽用 `Acquire(current_render_pass)`（不再擦成 `void*`）；
- 键改用带 pass 的构造器；重放传入本帧通道；无当前通道时不重放（无从核对）。

`src/ecs/support/storage/MainFrameTopologySnapshot.cpp`：

- 批身份折叠加入 `pipeline_handle`——「释放后同址重建」不再被当成拓扑未变。

### 58.3 边界声明（本步不做）

| 项 | 归属 | 说明 |
|---|---|---|
| `ShaderProgram*` 的身份 | rh4-shader-program 后续 / rh7-program-retire | 程序仍以裸指针入键；程序只在管理器销毁路径整体释放，无单条释放入口，尚无 ABA 面 |
| 谁在何时淘汰跨帧管线 | rh7-pass-retire / rh7-graphics-retire | 本步只保证「淘汰后键与计划不会静默复用」 |
| GPU 在飞保活 | rh6-* | 键只覆盖 CPU 侧解析结果 |
| 批对象跨 pass 共享的切片（`GpuSlice`） | 既有实现 | 与键身份无关 |

### 58.4 验收用例

`TestBatchPlanKeys`（新增，纯 CPU）：

| 用例 | 钉住的语义 |
|---|---|
| BK-1 行为 | 同指针不同句柄：不判等、哈希不同、可分序；指针与句柄都同才是同键；无句柄保留纯指针语义 |
| BK-2 行为 | 真实槽表上「释放 → 同址重建」后旧身份解析为空、复用槽位必换代；陈旧键与当前键不同且陈旧身份解析不到当前对象 |
| BK-3 行为 | 三键两两比较：小于互斥、与判等一致、自比等价 |
| BK-4 契约 | 计划槽 pass 强类型且无 `void*`；重放逐键核对且核对在建批之前；陈旧时 `Reset`；生产路径用强类型通道与带 pass 的构造器；通道暴露单点判据；键哈希/判等与拓扑快照都折叠管线身份 |

### 58.5 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestBatchPlanKeys$` | 1/1 通过 |
| Release | 同目标 Release | 1/1 通过 |
| bridge | `ctest --test-dir build-bridge -C Debug -R ^TestBatchPlanKeys$` | 1/1 通过 |
| 回归 | `TestPipelineHandleLifecycle` / `TestRenderPassOwnership` / `TestCullOutputStreamContract` / `TestGPUModelComponents` / `TestMaterialRuntimeTable` | 全通过 |
| 基线 | `TestMultiMaterialModelTemplate` | SEGFAULT，改造前既有失败（321 项基线里已记录），与本步无关 |

## 59. rh4-environment-refs：环境侧只持身份，不跨帧持裸纹理指针

### 59.1 缺陷

`EnvironmentSystem` 装载天空贴图后把 `const Texture*` 存进成员
（`sky_irradiance_tex` / `sky_prefilter_tex`），注释写的是「阶段 3 复用」。核查结果：

- 这两个成员在装载之外的调用里**没有任何消费者**（唯一用途是在同一次
  `SetupSkyEnvironment` 内读格式判断 LDR）⇒ 只提供悬垂风险，没有提供复用收益；
- 它们违反 T1 契约（`rh4-texture-owner`）的明文要求：「跨帧持有请改持身份
  并按解析结果 fail-closed」——纹理被 `TextureManager` 释放/重载后，裸指针既不能
  自证有效，也无从核对；
- 环境真正写进 GPU 的是**bindless 槽号**（`ambient_env.env_tex`），而槽号会被
  退休后重新发给别的纹理（§57 的状态机与回收路径）⇒ **槽号不是身份**。原实现既
  不记录「这个槽号当时是哪张贴图」，也不记录它的格式/级数，热切后无法判断
  「上一帧写进去的数字是否还指向同一张图」。

### 59.2 改动

`inc/hgl/ecs/systems/render/light_shadow/EnvironmentSystem.h`：

- 删除两个跨帧裸指针成员；
- 新增 `SkyTextureBinding { unique_id, bindless, mips, format }`：身份取
  `Texture::GetUniqueID()`（进程级单调、**永不复用**），槽号与装载期读到的
  mip/格式一起记录；
- 新增单点判据 `IsBindingCurrent(binding, unique_id)`：身份相同且槽有效才算当前。
  「同槽不同图」不算当前，「同图不同槽」算同一张图（只需刷新槽）；
- `LoadSkyTexture` 改为回填绑定记录并返回成功与否，**不再交出裸指针**；
- 新增三枚绑定的只读访问器（诊断 / 热切核对用）。

`src/ecs/systems/render/light_shadow/EnvironmentSystem.cpp`：

- `LoadSkyTexture` 装载后取 `GetUniqueID()`、注册 bindless、写 mip 与格式；
  若同一张图的槽号被重新分配过（身份相同、`RegisterTexture` 返回不同槽）记一条
  Warning —— 那意味着上一帧写进 `env_tex` 的数字已失效；
- `env_tex` 直接由三枚绑定的 `bindless` 与预滤波 `mips` 组成；
- LDR 判据改读 `sky_irradiance_binding.format`（装载期记录，不再解引用指针）；
- provider 选择改判 `IsBound()`；`DestroySkyEnvironment` 清空三枚绑定。

### 59.3 边界声明（本步不做）

| 项 | 归属 | 说明 |
|---|---|---|
| 天空贴图 bindless 槽的**归还** | 不归还（刻意） | 纹理由 `TextureManager` 按 URI 持有并可能被材质共用；环境不拥有它，注销会替别人销毁登记 |
| 纹理卸载后自动重注册 | 后续（`rh6-*` 流式） | 本步让「槽号是否仍指向同一张图」可判定，不接管纹理生命周期 |
| 天空实体的 `PrimitiveAsset`/`PrimitiveVariant` | 本系统拥有 | 非引用，不在本节点范围 |
| `EnvironmentManager::Profile::ambient_env_ubo` | `EnvironmentManager` 拥有 | 管理器内 `SharedPtr` 承载，无外部裸引用 |

### 59.4 验收用例

`TestEnvironmentRefs`（新增，纯 CPU）：

| 用例 | 钉住的语义 |
|---|---|
| ER-1 行为 | 判据看身份：同槽不同身份不算当前；同身份不同槽仍属同一张图；槽无效/未绑定不算当前 |
| ER-2 行为 | 默认构造即未绑定：身份与槽为 0，不伪造 mip 级数与格式 |
| ER-3 行为 | 真实槽表上「释放 → 同槽重发」必须换代，旧身份解析为空 ⇒ 槽号不能当身份 |
| ER-4 契约 | 头文件不再有裸纹理成员；绑定含身份/槽/级数/格式；装载器回填绑定 |
| ER-5 契约 | 装载写四项、不再交出裸指针；`env_tex` 由绑定组成；销毁清绑定；LDR 判据读装载期格式；provider 选择按 `IsBound()` |

### 59.5 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestEnvironmentRefs$` | 1/1 通过 |
| Release | 同目标 Release | 1/1 通过 |
| bridge | `ctest --test-dir build-bridge -C Debug -R ^TestEnvironmentRefs$` | 1/1 通过 |
| 回归 | `TestCSMIncrementalPass`（唯一引用 `EnvironmentSystem` 的既有测试） | 构建通过；运行失败与其基线一致（321 项基线里已记录为既有失败） |

## 60. rh4-model-streaming：流送只持身份，按借用解析

### 60.1 缺陷

模型装配是**异步跨帧**的（读盘 → 计划单 → 骨架 → 几何 → 材质），而两处状态都保存了
`ModelAssetRegistry` 的**裸指针**：

- `ModelRefComponent::asset`（组件跨帧存，供装配段逐帧推进）；
- `ModelStreamingSystem::AssetStream::asset`（流结构随系统长期存在）。

身份层落地（`rh4-model-owner`）时已经把规则写在表上：`GetAssets()` / `Find()` 返回的
裸指针只在「同一次调用内、表未被改动」的前提下有效，跨帧持有必须换成
`ModelAssetHandle` + `BorrowModelAsset()`。

存裸指针的真实后果不是"偶尔崩"，而是**判活语义是错的**：旧实现只能用
`registry->GetAssets().Contains(ptr)` 兜悬垂，这等于「拿一个可能已失效的地址去查表」——
地址恰好被判等（同址重建）就通过，恰好不相等就当作已被回收。两种结论都不可靠。

### 60.2 改动

`inc/hgl/graph/asset/ModelAsset.h` + `src/SceneGraph/asset/ModelAsset.cpp`：

- 新增 `RequestModelAssetHandle(uri)`：请求后**当场折成身份**再返回，不给调用方
  存裸指针的机会；默认表未登记 / URI 为空 ⇒ 无效句柄（不伪造身份）。

`inc/hgl/ecs/components/ModelRefComponent.h`：

- `graph::ModelAsset *asset` → `ModelAssetHandle asset_handle`；头注释写明「跨帧只存身份」。

`src/ecs/support/assembly/ModelAssemblyStage.cpp`：

- 装配整段**持租约**：`ModelAssetBorrow asset_borrow = registry->BorrowModelAsset(handle)`，
  载荷在整段（骨架/几何/材质/就绪上报）期间被钉住 —— 装配途中 `Clear()` 只能推迟销毁；
- 租约解析失败 ⇒ 按「已被回收」收口，不用裸指针兜底；
- 请求段改用 `RequestModelAssetHandle` 并重新借用；
- 失败/`OnDetach` 清空身份而不是置空指针。

`inc/hgl/ecs/support/assembly/ModelAssemblyStage.h`：

- `MaterialRowsProvider::resolve` 改收 `ModelAssetHandle`：驱动已持租约，宿主按身份在
  自己的表里查同一条资产即可，不必再被递一个裸指针。

`inc/hgl/ecs/systems/render/streaming/ModelStreamingSystem.h` / `.cpp`：

- `AssetStream::asset` → `AssetStream::handle`；`FindStream` / `EnsureStream` 收身份；
- `PruneStreams` 改按 `IsModelAssetHandleAlive` 判活（不再 `GetAssets().Contains(ptr)`）；
- `AdvanceOne` 每帧按身份借用解析，解析不到即收口；`FanOutMaterialDeps` 同；
- `AcquireOneFrame` 建流时用 `registry->HandleOf(asset)` 当场折成身份；
- 材质行来源 lambda 改收身份。

### 60.3 边界声明（本步不做）

| 项 | 归属 | 说明 |
|---|---|---|
| 借用跨帧常驻 | 刻意不持 | 逐帧借用已足够（载荷由表拥有）；常驻借用会让 `Clear()` 长期推迟 |
| 资产内容（几何/配方/纹理）的引用 | 各自节点 | 本步只改「资产句柄怎么被持有」 |
| `ModelAsset` 内部观察指针（`registry` / `device` 等） | 已由 `rh4-model-owner` 界定 | 这些是「表→管理器」的反向引用，不是消费方引用 |
| 装配失败重试 | 不做（既有语义） | 失败是终态，不重试 |

### 60.4 验收用例

`TestModelStreamingRefs`（新增，纯 CPU）：

| 用例 | 钉住的语义 |
|---|---|
| MR-1 行为 | 身份可解析；借用期内 `Clear()` 只推迟销毁、载荷仍可读；`Clear()` 后身份立即失效 |
| MR-2 行为 | 清表后旧身份借用失败（fail-closed）、不得报告存活；重新请求换代且新身份可借用 |
| MR-3 行为 | 默认表未登记时身份入口返回无效句柄（不伪造身份） |
| MR-4 契约 | 组件/流结构只存身份；流管理按身份判活与建流；推进与装配按身份借用且租约活到整段；请求当场折身份 |
| MR-5 契约 | 材质行来源回调收身份而不是裸指针；宿主按身份找流 |

### 60.5 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestModelStreamingRefs$` | 1/1 通过 |
| Release | 同目标 Release | 1/1 通过 |
| bridge | `ctest --test-dir build-bridge -C Debug -R ^TestModelStreamingRefs$` | 1/1 通过 |
| 回归 | `TestModelAsset` / `TestModelAssetOwnership` / `TestModelStreamingSystem` / `TestModelAutoInstantiate` / `TestStaticMeshModelProgressive` / `TestPrimitiveHandleLifecycle` | 6/6 通过（`TestModelAutoInstantiate` 的断言已同步改成身份形式） |

## 61. rh8-snapshots：帧边界一致快照

### 61.1 缺口

`rh8-lifecycle-metrics`（§55）把 12 个生命周期字段接进了账本，但**发布时机**仍是
「创建/释放/关闭后各刷一次」（B0.4 冻结口径明确把借用归还后的发布时机留给本节点）。
后果：

- 借用归还、推迟收割都发生在槽表内部，那些路径拿不到账本 ⇒ 归还后账本仍然显示
  「借用中」或「推迟表里还有载荷」，读数与真实状态偏离；
- 若改在归还点逐次发布，代价随借用次数线性增长（借用是热路径，不可接受）；
- 各发布者上一次推送的时刻彼此不同，`GetSnapshot()` 拼出来的行**不是同一时刻**的状态，
  拿它判断「回收链是否推进」会误判。

### 61.2 改动

`inc/hgl/core/ResourceTelemetryLedger.h`：

- 行填充收成单点 `FillRow`（`PublishFor` 与重读共用一份，避免两处口径漂移）；
- `Publisher` 增加**重读凭据**：槽表地址、`bytes_per_slot`、按类型实例化的 `refresh`；
  存槽表地址而不是行内容 —— 行内容是某一刻的拷贝，拿它当快照永远落后；
- 新增 `RefreshAll()`：遍历已登记发布者重读一次统计并重建受影响大类；
  代价是每个发布者一次 `GetStats()`（O(1)，上限 `kMaxPublishers`）；
- 新增诊断计数 `GetRefreshAllCount()` / `GetRefreshablePublisherCount()`；
- `Unpublish` 一并清掉重读凭据（注销后不得被"复活"）。

`src/SceneGraph/render/GraphicsContext.cpp`：

- `DrainDeferredResources()` 在所有推迟收割之后调用 `RefreshAll()`。这是帧边界唯一
  收口点（主帧在 `WorldRenderRunner::FinishManagedFrame`，关闭前在 `Shutdown`），
  因此读到的就是「本帧收割做完」之后的同一时刻状态。

`src/Vulkan/ResourceTelemetryJson.cpp`：

- `resource.get_metrics` 顶层追加 `snapshot_refresh_count` 与
  `snapshot_refreshable_publishers`：调试侧据此判断快照是否真的在取，
  以及有没有发布者登记（0 = 账本没人推，读数是空的）。

### 61.3 边界声明（本步不做）

| 项 | 归属 | 说明 |
|---|---|---|
| 借用归还点发布 | 不做（刻意） | 热路径，代价随借用次数线性增长 |
| 「受影响 kind 增量重读」 | 可后续优化 | 当前全量重读 ≤64 个发布者、每次 O(1)；先正确再谈增量 |
| 实体级（per-resource）快照 | `rh8-dangling-audit` | 需要 world 访问，账本只有按 kind 聚合 |
| 协议 schema 版本化 | `rh9-schema` | 本步只加字段，不动 schema 版本 |

### 61.4 验收用例

`TestResourceTelemetryLedger` 追加两组（纯 CPU）：

| 用例 | 钉住的语义 |
|---|---|
| SS-1 行为 | 归还点不发布 ⇒ 账本仍是旧行（`pending_releases` 仍为 0）而槽表真实计数为 1；`RefreshAll()` 后账本读到真实计数、借用归还次数；收割后再取快照归零且收割计数进账本 |
| SS-2 行为 | 两个发布者：只改第二张表不发布 ⇒ 账本仍是旧聚合值；`RefreshAll()` 后两张表都被重读，聚合 live 降为 1 |
| SS-3 行为 | `Unpublish` 后不再参与重读（重读数量不增加），且该行保持清空；`RefreshAllCount` 递增 |

### 61.5 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestResourceTelemetryLedger$` | 1/1 通过（含 SS-1..SS-3） |
| bridge | `ctest --test-dir build-bridge -C Debug -R ^TestResourceTelemetryLedger$` | 1/1 通过 |
| 协议 | `ctest --test-dir build-bridge -C Debug -R ^TestResourceTelemetryJson$` | 1/1 通过（新字段不影响既有字段契约） |
| 回归 | `TestDeferredDrainWiring` | Debug 与 bridge 均 1/1 通过（帧边界收口顺序未变，快照在收割之后） |

> `TestResourceTelemetryJson` 只在 `ULRE_ENABLE_DEBUG_BRIDGE=ON` 时存在（协议实现由该
> 开关门控），因此只能在 `build-bridge` 里验证 —— 与既有口径一致。

## 62. rh9-schema：遥测协议的 schema 自描述

### 62.1 缺口

`resource.get_metrics` / `resource.audit_dangling` 是 `ulre-render` 与调试前端的
**取值契约**，但协议本身不声明版本：字段改名或删除时，前端要么静默读到旧字段（拿到
`undefined`），要么把「取值失败」当成「计数为 0」——两者都表现为**错误的健康结论**。
字段的权威清单只存在于源码里，`snapshot_refresh_*` 这类新字段就是在没有契约声明的情况下
加进来的。

### 62.2 改动

`inc/hgl/vk/ResourceTelemetryJson.h`：

- 新增 schema 名与版本常量（`kResourceMetricsSchemaName` /
  `kResourceDanglingSchemaName` / `kResourceProtocolSchemaVersion`），并把升版规则
  写进注释：**追加**可选字段升 minor；**改名/删除/改语义**升 major（换 schema 名，
  消费方整体切换而不是猜）；
- 新增 `GetResourceMetricsSchemaHash()` / `GetResourceDanglingSchemaHash()`：
  对**字段名清单**做 FNV1a-64（带 `|` 分隔，避免 `["ab","c"]` 与 `["a","bc"]` 撞车）。
  它不反映取值，只反映「这一版输出哪些名字」，前端据此判断读取代码是否还匹配；
- 新增 `FormatResourceHandleText(handle)`：协议里表达身份一律用 `rh1-codec-hash`
  的 32 字符小写 hex；无效句柄给出全 0 文本，调用方无需特判。

`src/Vulkan/ResourceTelemetryJson.cpp`：

- 两份文档的字段名清单提到文件顶部作为**契约本体**（顺序即输出顺序）；
- 指标文档输出 `schema` / `schema_version` / `schema_hash` / `fields` / `row_fields`；
- 审计文档输出 `schema` / `schema_version` / `schema_hash` / `fields`，并把
  `total_stale_resolve` / `total_generation_wrap` 提到顶层（此前只有 suspects 数组，
  顶层健康结论缺少可核对的数字）。

### 62.3 边界声明（本步不做）

| 项 | 归属 | 说明 |
|---|---|---|
| 字段语义变更的兼容层 | 不做 | 按升版规则整体切换，不维护双写 |
| 前端读取端适配 | `ulre-render` 侧 | 协议只负责声明，不负责让旧前端继续工作 |
| `audit_dangling` 的实体级扫描 | `rh8-dangling-audit` | 能力边界仍写在 `limitation` 里 |
| 二进制/压缩编码 | `rh10-tool-contract` | 本步只管 JSON 契约 |

### 62.4 验收用例

`TestResourceTelemetryJson` 追加 J6/J7：

| 用例 | 钉住的语义 |
|---|---|
| J6 | 两份文档的 `schema` 名、`schema_version`、`schema_hash` 与导出常量/函数一致；两份 hash 互不相同；同清单连算两次一致（稳定） |
| J7 | 实际输出的键集合 ⇔ 登记的字段清单（外加 schema 块自身）；清单里的每个名字都真实存在；行字段数与 `row_fields` 长度一致 |

### 62.5 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| 协议 | `ctest --test-dir build-bridge -C Debug -R ^TestResourceTelemetryJson$` | 1/1 通过（J1..J7） |
| 回归 | `ctest --test-dir build-bridge -C Debug -R ^TestResourceTelemetryLedger$` | 1/1 通过（字段口径未变） |

> 协议实现由 `ULRE_ENABLE_DEBUG_BRIDGE` 门控，测试目标只在 `build-bridge` 存在，
> 因此本节点只有 bridge 配置的测试证据（与既有口径一致）。

## 63. rh4-level-refs：关卡实例只持几何身份

### 63.1 缺陷

`LevelLoader::Instantiate()` 把 `geo:` 节点解析出的 `const GeometryAsset*` 存进
`LevelInstance::RuntimeNode::geometry_asset`。关卡实例**跨帧存活**（装载一次、卸载才
释放），而几何资产由 `GeometryAssetRegistry` 按 URI 持有、可能在关卡存续期间被清表或
重建 —— 那个裸指针既不能自证有效，也无从核对。

更关键的是它**内部并不需要跨帧**：唯一消费者是同一次 `Instantiate()` 里构造
`PrimitiveAsset`，而 `PrimitiveAsset` 自己会把资产折成 `geometry_handle`
（`PrimitiveAsset.h` 的构造体）。所以旧形态只提供悬垂风险，没有提供任何跨帧收益。

### 63.2 改动

`inc/hgl/world/assembly/LevelLoader.h`：

- `RuntimeNode::geometry_asset`（`const GeometryAsset *`）→ `geometry_handle`
  （`hgl::GeometryHandle`）；
- 同时把两类几何的**归属差异**写进注释：`geometry`（`presets:` 自建，归本实例、
  `Release()` 逐条归还）vs `geometry_handle`（`geo:` 引用，表拥有，只记身份）。

`src/WorldAssembly/asset/LevelLoader.cpp`：

- 该分支改用当次局部 `GeometryAsset *node_geometry_asset`；
- 装载成功即 `registry->HandleOf(node_geometry_asset)` 折身份；拿不到身份记 **warning**
  但不改变装配结果（这类资产没走身份登记，旧行为保留，只是退休核对不可用）；
- 构造 `PrimitiveAsset` 改用局部指针，不再经成员取。

### 63.3 边界声明（本步不做）

| 项 | 归属 | 说明 |
|---|---|---|
| 关卡资产自身的身份 | `LevelAssetRegistry` 无需句柄 | `LevelAsset*` 只在同一次调用内使用（`GetOrLoad` → `Instantiate`），无跨帧面 |
| `presets:` 自建几何 | 本实例拥有 | 非引用，随 `Release()` 归还 `GeometryManager` |
| `primitive` 里的几何身份 | `PrimitiveAsset` 自带 | 与本节点记录同源；本节点记录的是「本节点引用了哪份资产」 |
| 几何资产退休核对接线 | `rh7-geometry-retire` | 本步只保证身份可核对，不接管退休时机 |

### 63.4 验收用例

`TestLevelRefs`（新增，纯 CPU）：

| 用例 | 钉住的语义 |
|---|---|
| LR-1 契约 | 装配产物无 `const GeometryAsset *` 成员、有几何身份；自建几何仍归实例所有且归属差异有注释 |
| LR-2 契约 | 装载当场 `HandleOf` 折身份；无身份被显式识别并留 warning；实现里不再经成员取指针 |
| LR-3 契约 | 指针是当次局部量；`PrimitiveAsset` 用当次解析结果构造 |
| LR-4 行为 | 真实槽表上：释放→清表后旧身份不可解析、借用失败、同址重建换代且旧身份不命中新对象 |

### 63.5 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestLevelRefs$` | 1/1 通过 |
| Release | 同目标 Release | 1/1 通过 |
| bridge | `ctest --test-dir build-bridge -C Debug -R ^TestLevelRefs$` | 1/1 通过 |
| 回归 | `ctest --test-dir build -C Debug -R ^TestLevelFile$` | 1/1 通过 |

## 64. rh5-template-owner：模板绑定按身份核对

### 64.1 缺陷

`ModelTemplateMaterialTable` 以**裸行号** `uint32_t template_id` 为键。行号由
`GlobalSSBOBufferRegistry::Acquire(ModelTemplatePool)` 发出、`ReleaseID` 归还，
归还后会被下一个模板复用（ABA）。注册表早已提供代际身份
（`ModelTemplateHandle` / `GetModelTemplateHandle` / `ResolveModelTemplateID`，
rh2 轮次落地），但绑定表从未使用它：

- `FindBinding(old_id)` 直接按键命中 ⇒ 拿到**别人的**模板绑定：材质行、Shading Group
  划分、`owned_part_rows` 全是别人的，绘制不报错、只是画错；
- `RegisterBinding` 合并上一份绑定时同样按裸 id 取，可能把别人的 `owns_gpu_rows`
  一并继承；
- 唯一能发现问题的信号（解析失败）没有任何地方记录。

### 64.2 改动

`inc/hgl/ecs/support/material/ModelTemplateMaterialTable.h`：

- `TemplateRenderBinding` 增加 `hgl::ModelTemplateHandle template_handle`（行号的代际
  身份），并新增单点判据 `IsCurrent(binding, resolved_template_id)`：
  **无身份**（未走身份登记的旧路径）视为成立；**有身份**则要求「注册表按身份解析出的
  行号」等于本绑定记录的行号。刻意**不比身份相等** —— 注册表重建后所有身份都失效，
  那时正确结论是「整份绑定作废」，而不是「换了个模板」；
- 新增 `stale_binding_rejects` 计数与 `GetStaleBindingRejects()`；`FindBindingRaw()`
  供注册合并/注销使用（不经身份校验）。

`src/ecs/support/material/ModelTemplateMaterialTable.cpp`：

- `FindBinding`（const 与非 const）命中后先核对身份，陈旧则计数并返回 `nullptr`
  —— 调用方走既有的「没有绑定」降级路径，而不是把别人的材质行画上去；
- `RegisterBinding` 在身份源可用时补全身份（`GetModelTemplateHandle(template_id)`），
  合并上一份绑定改用 `FindBindingRaw`（陈旧行也要能被摘掉）；
- 身份源单点解析：世界 → `GraphicsContext` → `GlobalSSBOBufferRegistry`，不新增成员、
  不新增接线点（多个消费点各记一份指针就多一处可能过期）；
- `Clear()` 归零陈旧计数。

### 64.3 边界声明（本步不做）

| 项 | 归属 | 说明 |
|---|---|---|
| 把表键整体换成 `ModelTemplateHandle` | 可后续（需改 12 处消费点） | 本步让**命中**可判真伪，键仍是行号 |
| 单图元模板缓存（`single_primitive_cache`）的身份化 | 同上 | 它保存行号用于复用，命中路径已由 `FindBinding` 把关 |
| 模板行退休时机 | `rh7-template-retire` | 本步只判别真伪，不接管释放 |
| 陈旧绑定的自动清除 | 可后续 | 目前只计数 + 未命中；清除需要 GPU 静默判定，属退休路径 |

### 64.4 验收用例

`TestTemplateBindingIdentity`（新增，纯 CPU）：

| 用例 | 钉住的语义 |
|---|---|
| TB-1 行为 | 无身份视为成立（旧路径）；有身份时同号成立、异号判陈旧、解析失败判陈旧 |
| TB-2 行为 | 真实槽表上「归还 → 复用」换代，旧身份解析不到新对象/新行号 |
| TB-3 契约 | 表头有身份字段/判据/陈旧计数/原始命中；实现里命中先核对再返回、注册补身份、合并用原始命中、Clear 归零 |

### 64.5 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestTemplateBindingIdentity$` | 1/1 通过 |
| Release | 同目标 Release | 1/1 通过 |
| bridge | `ctest --test-dir build-bridge -C Debug -R ^TestTemplateBindingIdentity$` | 1/1 通过 |
| 回归 | `TestPrimitiveHandleLifecycle` / `TestDeferredRetirementQueue` | 2/2 通过 |
| 基线 | `TestMultiMaterialModelTemplate` | 构建通过；运行 SEGFAULT 为改造前既有失败（321 项基线已记录），本步未引入新失败 |

## 65. rh5-template-links：旧语义行号不得在注册表就绪后继续生效

### 65.1 缺陷

`GPUModelRefComponent` 的权威身份是 `ModelTemplateHandle`，但保留了一条旧语义回退
`legacy_template_id`：绑定发生在拿不到注册表的时候（离屏装配、无图形上下文的测试），
那时无法把行号升级成可失效的身份，只能沿用改造前「调用方保证行号有效」的约定。

缺陷在于 `GetTemplateID()` 的实现是**无条件**返回 `legacy_template_id`：

```text
if (!template_handle.IsValid())
    return legacy_template_id;
```

只要当初没升级，这个裸行号就**永远**被当成有效模板 —— 即使注册表随后就绪、该行号早已
被归还并复用给别的模板。后果与模板行号的其他 ABA 完全一样：静默画成别人的模型。

### 65.2 改动

`inc/hgl/ecs/components/GPUModelRefComponent.h`：

- 新增三态判据 `LegacyTemplateDecision { UseLegacyID, UseResolvedID, NoTemplate }` 与
  纯函数 `DecideLegacyTemplate(legacy_id, registry_available, upgraded_handle)`：
  · 无注册表 ⇒ 沿用旧行号（离屏/测试，与改造前逐字一致）；
  · 有注册表且行号能升级为身份 ⇒ 按身份解析；
  · 有注册表但升级失败（行号已归还/从未登记）⇒ **无模板**，该实体跳过；
- 新增 `UsesLegacyTemplateID()` 诊断（非 0 ⇒ 有绑定从未升级）。

`src/ecs/components/GPUModelRefComponent.cpp`：

- `GetTemplateID()` 改为先尝试 `GetModelTemplateHandle(legacy_template_id)`，再走三态判据；
  `NoTemplate` 时返回 `kInvalidModelTemplateID`。

### 65.3 边界声明（本步不做）

| 项 | 归属 | 说明 |
|---|---|---|
| 彻底删除旧语义字段 | 需先把「无注册表也能装配」的路径改掉 | 离屏装配与无图形上下文的测试仍依赖它；本步只堵住「注册表已就绪仍用裸行号」 |
| 模板行退休的 `+3` 帧启发式 | `rh7-template-retire` | 本步只判别取值来源，不改退休时机 |
| 模板绑定表的键身份化 | 见 §64 边界（12 处消费点） | 与本步互补：§64 判命中真伪，本步判「有没有模板」 |

### 65.4 验收用例

`TestTemplateLinkFallback`（新增，纯 CPU）：

| 用例 | 钉住的语义 |
|---|---|
| TL-1 行为 | 无注册表 ⇒ 旧行号（即使能拿到身份也不改来源）；有注册表且能升级 ⇒ 按身份解析；有注册表但升级失败 ⇒ 无模板（不回退裸行号） |
| TL-3 契约 | 三态判据与纯函数存在；实现先升级再走判据、无模板返回无效行号；`return legacy_template_id;` 只能出现在判据之后 |

### 65.5 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| Debug | `ctest --test-dir build -C Debug -R ^TestTemplateLinkFallback$` | 1/1 通过 |
| Release | 同目标 Release | 1/1 通过 |
| bridge | `ctest --test-dir build-bridge -C Debug -R ^TestTemplateLinkFallback$` | 1/1 通过 |
| 回归 | `TestPrimitiveHandleLifecycle` / `TestTemplateBindingIdentity`（另在本地跑通 `TestGPUModelComponents`、`TestCullOutputStreamContract`，因是 GPU 目标未登记进证据） | 全通过 |

## 66. rh8-profile：资源画像（`resource.get_profile`）

### 66.1 缺口

生命周期字段（§55）与帧边界一致快照（§61）让「资源卡在哪」**可读出**，但读的人仍需逐个
大类扫数字：`resource.get_metrics` 是按 kind 的字典序排列，没有一个「哪里最值得看」的视图。
调试时最常问的恰恰是这句，而每次靠人肉比对既慢又容易漏。

### 66.2 改动

`inc/hgl/vk/ResourceTelemetryJson.h` / `src/Vulkan/ResourceTelemetryJson.cpp`：

- 新增 `BuildResourceProfileJSON()`（协议方法 `resource.get_profile` / `get_resource_profile`）；
- 排序口径冻结为**瞬时**量之和：`pending_releases + borrowed_slots`，只列出分数非 0 的
  大类，按压力降序（插入排序：上限就是资源大类数）；
- 两条刻意的排除：
  · **不按 `live` 排序** —— 用量大只说明忙，说明不了有没有卡住，用它排序会让真正的
    回收阻塞被淹没；
  · **不把 `blocked_release` / `deferred_released` 计入分数** —— 那是累计计数，计入后
    分数永不归零，「已恢复正常」的大类会永远挂在画像顶部。它们仍随行输出作为上下文。
- 健康判据沿用指标口径（代际失配 / 违约关闭 / 账本丢数），**不新增第二个健康定义**；
- 数据取自帧边界一致快照，因此各行时刻相同、可直接横向比较；
- 按 §62 的口径输出 `schema` / `schema_version` / `schema_hash` / `fields` / `row_fields`。

`src/Vulkan/DebugBridgeServer.cpp`：登记协议方法。

### 66.3 边界声明（本步不做）

| 项 | 归属 | 说明 |
|---|---|---|
| 耗时画像（`FrameProfiler` 的槽位耗时） | 已有独立通道 | 本步只画像**生命周期**，不重复采集耗时 |
| 采样窗口与历史曲线 | 可后续 | 当前只给「本帧快照」的排序视图 |
| 实体级归因 | `rh8-dangling-audit` | 画像仍按资源大类 |

### 66.4 验收用例

`TestResourceTelemetryJson` 追加 J8：

| 用例 | 钉住的语义 |
|---|---|
| J8 | 画像可解析、带 schema/hash；只列有压力的大类（构造一个「只有存活、无压力」的纹理大类必须**不出现**）；借用中的几何必须出现且 pressure > 0；借用归还并收割后 pressure 归零、该大类不再被列出 |

### 66.5 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| 协议 | `ctest --test-dir build-bridge -C Debug -R ^TestResourceTelemetryJson$` | 1/1 通过（J1..J8） |
| 账本 | `ctest --test-dir build-bridge -C Debug -R ^TestResourceTelemetryLedger$` | 1/1 通过 |
| 账本 | `ctest --test-dir build -C Debug -R ^TestResourceTelemetryLedger$` | 1/1 通过 |

> 协议实现受 `ULRE_ENABLE_DEBUG_BRIDGE` 门控，协议测试只在 `build-bridge` 存在。

---

## 67. rh5-material-runtime：bindless 句柄归属唯一化，材质行池现状钉死

### 67.1 缺口

复现链（交接文档 `doc/resource-handle-handoff.md` 的 ABA 场景）：占位纹理 P 注册进
bindless 槽 S，真实纹理 T 经上传完成回调 `UpdateTextureHandle(S, T)` 顶替进同一槽。
此后 **P 的销毁仍可退休该槽并让在飞帧采到错误图**：`NotifyTextureDestroyed` 只按指针
反查槽，不校验「槽当前归属谁」。等价地，`UnregisterTexture(T_prev)` 的宽限路径可能把
已被顶替的句柄再次改写。占位→真实的交接没有唯一的归属登记，属句柄语义缺口而非槽位
分配缺口（槽位状态机已由 §57 收紧）。

行池侧（`MaterialRuntimeTable`）另有一处现状未钉死：行号回收后 `Get(旧行号)` 在复用
发生时**静默指向新行**（`Get`/`GetMutable` 只查 `alive`，不校验世代），与 §30 头文件
「ABA 免疫依赖调用方核对世代」的约定互为表里——需要测试把「免疫不是自动的」钉住，
防止未来有人未经调用方评估就把 `Get` 改成拒绝陈旧 ID。

### 67.2 改动

新增 `inc/hgl/vk/VKBindlessHandleOwnership.h`：`BindlessHandleOwnership` 类，
`handle → 主人纹理指针` 的归属表（容量钳制 ≥1、越界/0 句柄 fail-safe、`SetOwner`
返回 displaced 旧主、`ClearOwner` 仅在主人与之一致时清除、`IsOwner` 判归属、`Clear`
整表复位；内部 `hgl::ValueArray`，无 STL）。

`inc/hgl/vk/VKBindlessTextureManager.h` / `src/Vulkan/VKBindlessTextureManager.cpp`
四处接线：

| 位置 | 语义 |
|---|---|
| `UpdateTextureHandle` | `SetOwner` 记录归属并返回被顶替旧主；旧主若已从槽反查表摘除则同步处置，防双主 |
| `UpdateTextureHandle` 入口 | 槽状态守卫：非活跃/已退休槽拒绝改写（`:411-413`） |
| `NotifyTextureDestroyed` | 仅当 `IsOwner(handle, texture)` 才允许退休该槽（`:510-511`）——主缺陷封堵点 |
| `UnregisterTexture` | `IsOwner` 守卫（`:527`）+ 清主（`:530`）；`Destroy` 时整表 `Clear`（`:382`） |

`src/SceneGraph/module/TextureManager.cpp`：上传完成回调里 `UpdateTextureHandle`
返回值不再忽略——失败时 `GLogWarning` + `Destory(task->target_texture)` 并置空，
与 Discarded 宽限路径对齐，句柄失效时目标纹理不静默常驻。

`MaterialRuntimeTable.cpp` 本轮**零改动**（行池语义为既有契约，只做测试钉死）。

### 67.3 决议与边界声明（本节点不做）

| 项 | 归属 | 说明 |
|---|---|---|
| 「占位先毁 + 槽已复用给 T2」的残留 ABA | `rh7-material-runtime-retire` | `GpuUploadTask` 无占位纹理 id 字段，`bindless_handle` 是裸 `uint32` 由调用方透传；任务完成时无法区分「句柄仍指向占位」还是「已复用给新纹理」。封堵需要在上传链路透传代际/身份，属上传-退休对接面，与 rh7 的 GPU 复用证据链一起做 |
| 行池 `Get` 增加世代校验 | 不做 | 现状即契约：免疫靠调用方核对 `GetGeneration`（§30 注释）。钉死测试见 Test 8 |
| `Intern` 超预算拒绝后的调用方降级 | `rh7-material-runtime-retire` | §55 口径不变 |
| 退休序列与 `GetGraphicsSubmitSerial` 的真机验证 | `rh7-*` | headless 下 `RetireRowTextureConfiguration` 为 no-op，只能钉 no-op 路径（Test 9） |

### 67.4 验收用例

`TestBindlessHandleOwnership.cpp`（新建，CMCore-only，ctest LABELS
`ecs;resource_handle;bindless`）：

| 用例 | 钉住的语义 |
|---|---|
| BH-1 | 归属表基本语义：首绑 displaced=0、幂等重绑、清主返回旧主、`unique_id==0` 哨兵 |
| BH-2 | 复现场景封堵：占位→真实重注册后，占位指针不再是 Owner（占位销毁无法再退休该槽） |
| BH-3 | 边界：handle=0/越界 fail-safe、`handle==capacity` 合法、`Clear`、容量 0 自愈为 1 |
| BH-4 | 十条源契约：VK 管理器四处接线与 TextureManager 失败路径的精确锚点（防静默回退） |

`TestMaterialRuntimeTable.cpp` 追加：

| 用例 | 钉住的语义 |
|---|---|
| Test 8 | 行号复用后陈旧 ID 经 `Get` 静默指向新行（现状契约）；复用行无上一代残留（refcount/owned/key 全部重置换）；键索引随新行重建 |
| Test 9 | 无渲染上下文/无效配置下 `RetireRowTextureConfiguration` 是安全 no-op（两阶段退休的前提），不改世代/refcount/存活 |

### 67.5 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| 归属单测 | `.\build\out\Windows_64_Debug\TestBindlessHandleOwnership.exe` | EXIT=0（BH-1..BH-4 全过）；Release ctest passed；build-bridge 构建+运行 passed |
| 行池回归 | `.\build\out\Windows_64_Debug\TestMaterialRuntimeTable.exe` | EXIT=0（Test 1..9 全过）；Release ctest passed；build-bridge 构建+运行 passed |
| 政策门禁 | ulre-policy-guard 扫描新头/新测试 | 无 STL 字符串、无危险 C 字符串 API |
| Debug 全量构建+全量 ctest | `cmake --build build --config Debug` + `ctest -C Debug` | 构建仅 src-evaluate LNK1104 sndfile.lib（环境噪音，vcpkg 无 libsndfile，前节点同样失败）；全量 ctest 失败集 5 项全部属历史无关集合（BidirectionalMapStress 超时、CSM/ModelTemplate/MultiMaterial NotRun、GPUModelChessboard Failed），无本节点引入回归 |
| Release 全量构建+定向 ctest | `cmake --build build --config Release` + `ctest -C Release -R 双新测试` | 构建同上唯一 sndfile 噪音，ULRE.Vulkan.lib/ULRE.SceneGraph.lib/双新测试 exe 全部重建；定向 ctest 100% passed（Rh5 全部验证 2026-12-07） |

## 68. rh7-graphics-retire：图形管线 GPU 在飞保活退役环

### 68.1 目标与机制

`rh4-graphics-pipeline`（§44）只解决了「CPU 借用归还」的推迟收割
（`ReleasePipeline` / `DrainDeferredPipelines`）。GPU 仍在引用管线时若物理销毁
`VkPipeline` 即 UAF。本步把已在 buffer 侧验证的退役环
（`ResourceRetirementRing` + `DeferredRetirementQueue`）装配到 `RenderPass`：
句柄当场失效，物理 `Pipeline` 包装的销毁推迟到 `GpuSubmissionToken` 所指提交被
预言机证明 `Complete`（`Pending`/`Unknown`/无预言机一律保留，fail-closed）。

### 68.2 改动

`inc/hgl/vk/ResourceRetirementRing.h`（additive，不改既有签名/行为）：

- 新增 `PumpEnqueued(oracle)`：只泵**本环已入队**的退役记录
  （`retirement->Pump(oracle, source_identity)`），**绝不**调
  `AssociateDeferredReleases()` 收割槽表 `pending_released`。

`inc/hgl/vk/VKRenderPass.h` / `src/Vulkan/VKRenderPass.cpp`：

- 新增成员 `DeferredRetirementQueue pipeline_retirement_;` 与
  `ResourceRetirementRing<PipelineTag,Pipeline> pipeline_retire_ring_;`
  （声明序在 `pipeline_slots` 之后 ⇒ 析构时环先于槽表销毁；环析构只摘所有权登记，
  队列 fail-closed 保留未证明完成的记录）。ctor 以 `cpu_only=false` 装配环。
- 新增 `RetirePipeline(handle, token, reason)`：无身份或**有活动 CPU 借用**一律拒绝；
  受理后经环的预留→提交事务，身份立即失效，先断开 `pipeline_list`/`pipeline_memo`
  旁表引用，**绝不 `delete`**（物理销毁归退役队列）。
- 新增 `PumpPipelineRetirement(oracle)`（走 `PumpEnqueued`）、
  `PendingPipelineRetirementCount()`、`GetPipelineRetirementStats()`。
- `ReleasePipeline` / `DrainDeferredPipelines` / `CreatePipelineForProgram` / 析构体
  **一字未改**。

### 68.3 双向收割冲突与隔离（设计走向的根因）

`ResourceRetirementRing::AssociateDeferredReleases()` 会
`TakePendingReleaseRecords()` 吞下**整个**槽表 `pending_released` 存储；对无匹配
等待项的载荷只 `++orphan_kept` 后 `continue` ⇒ 载荷被取走却既不销毁也不归还，
**永久泄漏**。而 `RenderPass` 的 CPU 推迟载荷由 `DrainDeferredPipelines` 独占收割：

- 环先跑 ⇒ CPU 推迟载荷被环吞并泄漏；
- `DrainDeferredPipelines` 先跑 ⇒ 把 GPU 在飞载荷一并 `delete`（无完成证明）⇒ UAF。

故即使 `RetirePipeline` 借用即拒（环永不产生 `pending_released`），只要调
`ring.Pump` 就会吞掉 `ReleasePipeline` 的载荷。**必须绕开 `AssociateDeferredReleases`**
⇒ 新增 `PumpEnqueued`。buffer 侧无第二收割面，继续用 `Pump`。

### 68.4 借用即拒的非对称性

`RetirePipeline` 前置拒绝 CPU 借用（`BorrowCountOf>0`），与 buffer 侧
`RetireDetailed` 可受理借用中退役（`RetiredPendingUses`）不同。这是由
`RenderPass` 的**双收割面**强制的：借用的延迟收割归
`ReleasePipeline`/`DrainDeferredPipelines` 独占，本环只处理无借用的 GPU 在飞退役，
故环等待表恒空，`PumpEnqueued` 无需（也不得）关联借用归还。调用方应在归还借用后重试。
此非对称性由 RP-7 行为/契约与 PL8 真机用例共同钉死，不得为「对齐 buffer」而放开。

### 68.5 边界声明（本步不做）

| 项 | 归属 | 说明 |
|---|---|---|
| 生产调用者 | rh7-pass-retire | 全仓 `RetirePipeline`/`PumpPipelineRetirement` **零生产调用**，与 `RetireIBO`/`RetireVAB` 同口径（造机制不接线）；token 从提交路径传出、`MaterialRuntimePipelineTable` 淘汰调用点均归 rh7-pass-retire |
| 域 policy | 语义债 | 域仍声明 `CpuOnly`；改 `DeviceBound` 需 context_id/device_generation，属额外范围。环以 `cpu_only=false` 装配 ⇒ `RetireCpuOnly` 首行即拒，`CpuOnly` 域**不授予免票据捷径**，无 UAF |
| 通道关闭前排空 | rh7-pass-retire | 关闭通道前应泵至 `PendingPipelineRetirementCount()==0`，否则队列 fail-closed 泄漏（无显式析构释放回调） |
| GPU 用途登记键面 | 大基建（不做） | 给 `Pipeline` 加 `ResourceKey`/改用途集合键面属大基建红线，本步不触 |

### 68.6 验收用例（RP-10 新增）

| 用例 | 钉住的语义 |
|---|---|
| RP-10 契约 | 通道持有退役队列与环；暴露带凭据退役入口与泵入口；`RetirePipeline` 有 CPU 借用必拒、经环预留→提交；泵走 `PumpEnqueued`；`PumpEnqueued` 只泵已入队记录、**不得**含 `AssociateDeferredReleases`；保留 `ReleasePipeline`/`DrainDeferredPipelines` 语义不变 |
| RP-10 行为 10a | 无凭据拒绝（一字未改、不留记录）→ 有凭据受理入队（身份立即失效、不销毁）→ Unknown/Pending/无预言机保留 → Complete 恰好销毁一次 → 再泵不二次销毁 |
| RP-10 行为 10b | 收割隔离：`PumpEnqueued` 只释放已入队 GPU 载荷，CPU 推迟载荷仍在槽表（`PendingReleaseCount` 不变）、环等待表恒空、`orphan_kept==0`；独立收割仍能取到并销毁 CPU 载荷 |

### 68.7 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| 归属单测 | `ctest --test-dir build -C Debug -R ^TestRenderPassOwnership$` | 1/1 通过（RP-1..RP-10，含 10a/10b 行为）；红证 EXIT=10（8 条 phase 10 失败）→ 绿证 EXIT=0 |
| buffer 回归 | `ctest --test-dir build -C Debug -R ^TestBufferHandleLifecycle$` | 1/1 通过（CG 32 钉 + BO-13，共享环头未破） |
| 真机回归 | `ctest --test-dir build -C Debug -R ^TestResourceTelemetryProductionLifetime$` | 1/1 通过（PL8 真机管线段，ReleasePipeline/DrainDeferredPipelines 语义不变） |
| 政策门禁 | ulre-policy-guard 扫描改动生产文件 | 无禁用日志、无手写哈希 |
| 四配置矩阵 | `run-evidence-matrix.ps1 -Dirs build,build-bridge -Configs Debug,Release`（顺序执行） | 12/12 通过、FAIL=0 WARN=0；公共头改动经 build-bridge Debug+Release 双配置验证（含 6 条 bridge 测试证据），证据门禁 RESULT: PASS |

## 69. rh7-compute-retire：计算管线 GPU 在飞保活退役环

### 69.1 目标与机制

compute 管线归 `ShaderProgramManager`（**不是** `ComputePass`）。`rh4-compute-pipeline`
只解决了「CPU 借用归还」的推迟收割（`ReleaseComputePipeline` /
`DrainDeferredComputePipelines`）。GPU 仍在引用管线时若物理销毁 `VkPipeline` 即 UAF。
本步把已在图形侧（§68）验证的退役环（`ResourceRetirementRing` +
`DeferredRetirementQueue`）装配到 `ShaderProgramManager`：句柄当场失效，物理
`ComputePipeline` 包装的销毁推迟到 `GpuSubmissionToken` 所指提交被预言机证明
`Complete`（`Pending`/`Unknown`/无预言机一律保留，fail-closed）。

### 69.2 改动

`inc/hgl/graph/module/ShaderProgramManager.h` /
`src/SceneGraph/module/ShaderProgramManager.cpp`（additive，不改既有签名/行为）：

- 新增 `#include<hgl/vk/ResourceRetirementRing.h>`（链式带入
  `DeferredRetirementQueue` / `GpuSubmissionToken` / `SubmissionCompletionOracle`）。
- 新增成员 `DeferredRetirementQueue compute_pipeline_retirement_;` 与
  `ResourceRetirementRing<PipelineTag,ComputePipeline> compute_pipeline_retire_ring_;`
  （声明序在 `compute_pipeline_slots` 之后 ⇒ 析构时环先于槽表销毁）。ctor 在
  `GRAPH_MODULE_CONSTRUCT` 之后追加初始化项，以 `cpu_only=false` 装配环。
- 新增 `RetireComputePipeline(handle, token, reason)`：无身份或**有活动 CPU 借用**
  一律拒绝；受理后经环的预留→提交事务，身份立即失效，**绝不 `delete`**。compute
  管线**无独立 `list`/`memo`**（身份与载荷全归槽表），环退休即完成移交，无需旁表摘除
  （较图形侧更简）。
- 新增 `PumpComputePipelineRetirement(oracle)`（走 `PumpEnqueued`）、
  `PendingComputePipelineRetirementCount()`、`GetComputePipelineRetirementStats()`。
- `ReleaseComputePipeline` / `DestroyComputePipeline` / `DrainDeferredComputePipelines` /
  `Release()` / `BuildComputePipeline` **一字未改**。
- **不引入遥测 `Publish`**：`ShaderProgramManager` 既有 compute 路径零遥测调用，保持
  一致；环内部 `Ledger` 自行记账销毁计量，不受影响。
- `ResourceRetirementRing.h` **不改**（`PumpEnqueued` 已由 §68 提供）。

### 69.3 双向收割冲突与隔离

同 §68.3：compute 侧 `DrainDeferredComputePipelines` 用 `TakePendingReleased` 独占
收割 CPU 推迟载荷；环若走 `Pump`→`AssociateDeferredReleases` 会吞下整个槽表
`pending_released` 并对无匹配等待项的载荷只 `++orphan_kept` ⇒ 永久泄漏。故
`PumpComputePipelineRetirement` **必须走 `PumpEnqueued`**。CP-3b 钉死此隔离。

### 69.4 借用即拒的非对称性

同 §68.4：`RetireComputePipeline` 前置拒绝 CPU 借用（`BorrowCountOf>0`），与
`DestroyComputePipeline` 同口径。借用的延迟收割归
`ReleaseComputePipeline`/`DrainDeferredComputePipelines` 独占，本环只处理无借用的
GPU 在飞退役，故环等待表恒空，`PumpEnqueued` 无需（也不得）关联借用归还。调用方
应在归还借用后重试。

### 69.5 边界声明（本步不做）

| 项 | 归属 | 说明 |
|---|---|---|
| 生产调用者 | rh7-pass-retire | 全仓 `RetireComputePipeline`/`PumpComputePipelineRetirement` **零生产调用**，与 `RetirePipeline`/`RetireIBO` 同口径（造机制不接线）；token 从提交路径传出归 rh7-pass-retire |
| 域 policy | 语义债 | 域仍声明 `CpuOnly`；环以 `cpu_only=false` 装配 ⇒ `RetireCpuOnly` 首行即拒，`CpuOnly` 域**不授予免票据捷径**，无 UAF |
| 通道关闭前排空 | rh7-pass-retire | 关闭通道前应泵至 `PendingComputePipelineRetirementCount()==0`，否则队列 fail-closed 泄漏 |
| GPU 用途登记键面 | 大基建（不做） | 给 `Pipeline` 加 `ResourceKey`/改用途集合键面属大基建红线，本步不触 |

### 69.6 验收用例（CP-3 新增）

| 用例 | 钉住的语义 |
|---|---|
| CP-3 契约 | 管理器持有退役队列与环；暴露带凭据退役入口与泵入口；`RetireComputePipeline` 有 CPU 借用必拒、经环 `RetireDetailed` 受理；泵走 `PumpEnqueued`、**不得**走 `.Pump(`；保留 `ReleaseComputePipeline`/`DrainDeferredComputePipelines` 声明 |
| CP-3 行为 3a | 无凭据拒绝（一字未改、不留记录）→ 有凭据受理入队（身份立即失效、不销毁）→ Unknown/Pending/无预言机保留 → Complete 恰好销毁一次 → 再泵不二次销毁 |
| CP-3 行为 3b | 收割隔离：`PumpEnqueued` 只释放已入队 GPU 载荷，CPU 推迟载荷仍在槽表（`PendingReleaseCount` 不变）、环等待表恒空、`orphan_kept==0`；独立收割仍能取到并销毁 CPU 载荷 |

### 69.7 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| 归属单测 | `ctest --test-dir build -C Debug -R ^TestComputePipelineOwnership$` | 1/1 通过（CP-1/CP-2/CP-3，含 3a/3b 行为）；红证 EXIT=4（7 条 phase 3 失败）→ 绿证 EXIT=0 |
| 图形回归 | `ctest --test-dir build -C Debug -R ^TestRenderPassOwnership$` | 1/1 通过（RP-1..RP-10，共享环头未破） |
| buffer 回归 | `ctest --test-dir build -C Debug -R ^TestBufferHandleLifecycle$` | 1/1 通过（CG 32 钉 + BO-13） |
| 真机回归 | `ctest --test-dir build -C Debug -R ^TestResourceTelemetryProductionLifetime$` | 1/1 通过（PL8 真机管线段，语义不变） |
| 政策门禁 | ulre-policy-guard 扫描改动文件 | 无禁用 std::string、无禁用日志 |
| 四配置矩阵 | `run-evidence-matrix.ps1 -Dirs build,build-bridge -Configs Debug,Release`（顺序执行） | 16/16 通过、FAIL=0 WARN=0；`ShaderProgramManager.h` 改动经 build-bridge Debug+Release 双配置验证，证据门禁 RESULT: PASS（首轮 bridge-Debug 因 `ULRE.Vulkan.lib` 增量产物 LNK1235 损坏，删除重链后全绿） |

## 70. rh7-buffer-retire：buffer 行区间按触碰记账退休（白盒证据路径）

### 70.1 目标与范围界定

R5-b 已经把「行触碰记账」（`last_touch_serials` / `NoteRowTouch` /
`StampRangeTouch` / `GetRowTouchSerial`）与有界回收（`Release(id, ready_epoch)` /
`ReleaseRun(first, count, ready_epoch)` / `CollectRecyclable(completed_epoch)`）
两侧都建好了，但**两侧之间没有连接件**：没有任何入口会把「该行已被证明提交到序号
N」折算成 `ready_epoch`。于是纯 buffer 行区间（`GlobalSSBORowRangeLease`）的归还
恒传 `UINT64_MAX`，在退休闸门关闭时永久 pin，只有 `GraphicsContext::Close` 的静默
期才收得回来。

本步补上这个连接件，并给出**真机**的「pin → 有界排期 → 物理回收」全链证据。

范围按裁决界定为**白盒证据路径**：

- 给行/行区间退休接上有限 `ready_epoch` 的来源（触碰记账），并在真机上证明
  「水位未追平不回收、追平即回收」。
- **不动生产闸门**：测试内用 `AssetAdmissionGate::CloseAdmissions(false)` 自造 pin
  环境，**全程不开闸**；`OpenGeometryUnloadGate()` 的生产零调用者状态不变。
- **不翻 S1 负向钉**：`TestGlobalSSBORowRange` / `TestGeometryRetirement` 里
  「帧末泵不得按提交水印收行、不得自动解除卸载门禁」的三重取反钉一字未动。
- **不改 `CollectRecyclable` 的时钟语义**：`ready_epoch`/`completed_epoch` 仍是
  主图形队列**已证明完成**水位，禁用帧计数（R3-G）。

生产 stamp/retire 接线与开闸归 `rh7-unpin-gate`（见 §70.6）。

### 70.2 附带前置：行池 STL 清理

`ActiveRowPool` 的延迟队列与回收清单此前是 STL 容器，违反「禁止 STL，必须用 HGL
自有库」。本步作为附带前置小改一并清理（14 处，3 文件）：

| 位置 | 改前 | 改后 |
|---|---|---|
| `ActiveRowPool.h` | `#include <vector>` | 删除（`ValueArray.h` 已在包含链内） |
| `ActiveRowPool.h` | `std::vector<PendingRelease> pending_releases` | `ValueArray<PendingRelease> pending_releases` |
| `ActiveRowPool.h` | `CollectRecyclable(..., std::vector<RowID> *out_recycled, ...)` | `ValueArray<RowID> *out_recycled` |
| `ActiveRowPool.h` | `pending_releases.size()` | `pending_releases.GetCount()` |
| `ActiveRowPool.cpp` | `push_back` / `size` / `erase(begin()+i)` / `clear()`×3 | `Add` / `GetCount` / `Delete(i)` / `Clear()`×3 |
| `MaterialTextureReferencePool.cpp` | `#include <vector>` + `std::vector<RowID> recycled` | 删除 + `ValueArray<ActiveRowPool::RowID> recycled` |

两点必须留痕：

- **`Delete(i)` 而非 `DeleteSwap(i)`**：`CollectRecyclable` 是「删除后不 `++i`」的
  原地压缩循环，`DeleteSwap` 会把尾元素搬到当前位置从而漏检一行。`ValueArray::Delete`
  是保序 O(n)，与原 `erase` 语义一致。
- **`Clear()` 是大驼峰**：`ValueArray` 没有小写 STL 别名。首轮编译即因 3 处遗漏的
  `pending_releases.clear()` 报 `C2039`，已全部改为 `Clear()`。

`PendingRelease{RowID; uint64_t; const void*}` 满足 `ValueArray` 的
`is_trivially_copyable` 约束（带 NSDMI 仍平凡可拷贝），编译期 `static_assert` 通过。

### 70.3 功能缺口取证

改动前全仓 grep `StampRangeTouch|GetRowTouchSerial|HasRowTouch`（排除 tests）
**仅 5 命中，全部在 `ActiveRowPool.h/.cpp` 自身**：记账机制零生产调用者，
`HasRowTouch` 恒 false。另一侧 `GlobalSSBORowRangeLease::Release()` 恒用
`UINT64_MAX`。⇒ 缺的不是记账、也不是有界回收，而是**两者之间的折算入口**。

### 70.4 改动（4 文件，全部 additive）

`inc/hgl/vk/buffer/ActiveRowPool.h` / `src/Vulkan/buffer/ActiveRowPool.cpp`：

- `bool ReleaseByEvidence(RowID id)`：读 `GetRowTouchSerial(id)`，非
  `UnknownTouchSerial` ⇒ 以该**已成功提交序号**为阈值走 `Release(id, touch)` 的有界
  分支；读到 `UnknownTouchSerial` ⇒ 退回 `Release(id, UINT64_MAX)`（pin 模式转 pin /
  否则立即归还），**绝不猜测阈值**。
- `bool ReleaseRunByEvidence(RowID first, uint32_t count)`：`count==0` 直接拒；
  越界/编号溢出**委托** `ReleaseRun(first, count, UINT64_MAX)` 统一拒绝并出声；
  否则扫全区间的触碰序号取**最大值**作阈值，任一行 `UnknownTouchSerial` ⇒ 整段
  退回 `UINT64_MAX`。校验与原子性完全复用 `ReleaseRun`，不重写可用性检查。

`inc/hgl/graph/module/GlobalSSBOBufferRegistry.h`（全 inline，cpp 无需改）：

- `StampRowRangeTouch(type, first, count, serial)` → `pool->StampRangeTouch`，无池返 `0u`。
- `RetireRowRangeByEvidence(type, first, count)` → `pool->ReleaseRunByEvidence`，无池返 `false`。
- `GlobalSSBORowRangeLease::RetireByEvidence()`：调注册表入口、自清
  registry/first/count（幂等，清空语义同 `Release()`）、返回是否整段受理。
  **析构仍走 `Release()`**。

### 70.5 设计决策

- **有界阈值与闸门开启无关**：`Release`/`ReleaseRun` 的 `UINT64_MAX != ready_epoch`
  分支只要求 `retire_gate` **对象存在**（注册表创建即有），不要求
  `SetGPURetireOpen(true)`。这是「白盒证据路径」成立的技术基础，也是本步能在不动
  生产闸门的前提下拿到真机回收证据的原因。WC-A3 用 615 号断言把「全程未开闸」钉死。
- **区间取最大而非最小/平均**：阈值必须是「区间内最后一次被 GPU 读到的提交序号」。
  取最小或平均会让最晚被读的那行提前判定静默 ⇒ 内容被清零、行号被复用 ⇒ UAF。
  取最大是保守方向（更晚回收），且让整段复用 `ReleaseRun` 的一次性原子校验。
- **任一行无记账 ⇒ 整段 fail-closed**：区间是原子的，「半段有界半段 pin」会让
  `ReleaseRun` 的 `deferred == count` 语义与调用方的整段预期错位。
- **越界委托而非就地拒绝**：避免两处校验口径漂移，也避免 `first + i` 的 uint32
  回绕去读错行的记账。
- **租约析构不变**：按证据退休必须是调用方的显式选择。未记账时
  `RetireByEvidence()` 等价于 `Release()`，因此接线尚未覆盖的路径可以逐步改用新入口
  而行为不会变激进。

### 70.6 边界声明（本步不做）

| 项 | 归属 | 说明 |
|---|---|---|
| 生产 stamp 接线 | rh7-unpin-gate | `StampRowRangeTouch`/`RetireRowRangeByEvidence`/`RetireByEvidence` 全仓**零生产调用**，与 §69.5 已接受的 `RetireIBO`/`RetireVAB`/`RetireDeviceBuffer`/`RetirePipeline`/`RetireComputePipeline` 同口径（造机制不接线）；把提交序号从录制/提交路径传到 stamp 点需要新的 token 出口 |
| 生产开闸 | rh7-unpin-gate | `OpenGeometryUnloadGate()` 生产零调用者、`IsBoundedRetireEvidenceActive()` 生产恒 false 是可观测不变量，本步不触 |
| 帧末泵按水位收行 | rh7-unpin-gate | `WorldRenderRunner` 的 S1 注释与三重负向钉保持原样；运行期唯一真实回收点仍是 `GraphicsContext::Close` 的 `CollectRetiredRowPools(UINT64_MAX)` |
| `CollectRecyclable` 时钟语义 | 禁改 | 已证明完成水位口径（R3-G）与成本护栏（R5-d）一字未动 |
| 双向收割冲突 | 不涉及 | buffer 侧 `GraphicsContext::PumpBufferRetirement` 用 `.Pump(&oracle)` 已判合规（GraphicsContext 是唯一所有者），本步不改 |

### 70.7 验收用例

真机新增 `WC-A3`（`TestWireContractGPU`，退出码 601-658，`AssetAdmissionGate`
自造 pin 且全程不开闸）：

| 小节 | 钉住的语义 |
|---|---|
| 1 无记账 fail-closed | `ReleaseByEvidence` 受理但转 pin；行仍 Active；任何有限完成水位（1000000）零回收；只有 `UINT64_MAX` 收得回 |
| 2 有界排期 → 物理回收 | 记账 20 后归还：闸门仍关、进延迟队列、仍 Active、**两代数都不推进**、记账保留；水位 19 零回收且**内容不提前清零**；水位 20 恰回收该行、离开队列、记账归零、**两代数皆增**、**行内容全部清零**、行号可再次 Acquire |
| 3 区间取 max | 区间 stamp 30 后单行改 45 ⇒ 水位 44 零回收、水位 45 整段回收 |
| 4 混合记账 | 区间只 stamp 前 `kRunLen-1` 行 ⇒ 整段退回 pin，有限水位零回收，`UINT64_MAX` 整段收回 |
| 5 护栏与拒绝 | `max_rows=3` 只收 3 行、余量留给下次；`count==0`、越界区间、`InvalidRowID`、超界行号一律拒绝且不污染延迟队列 |

无设备源码契约钉新增 6 条（`TestGlobalSSBORowRange`）：单行无记账退回
`UINT64_MAX`、区间无记账整段退回、区间取 max、区间复用 `ReleaseRun` 校验
（且不得重写 `IsPendingRelease`）、注册表原样转发 stamp/retire、租约析构仍走
`Release()`。

### 70.8 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| 真机红绿 | `cmake --build build --config Debug --target TestWireContractGPU` + 直跑 exe | 红证 EXIT=623（临时把两个新入口的阈值强制回 `UINT64_MAX`，即改动前的「无证据」行为，恰在「水位追平必须物理回收」失败）→ 还原后绿证 EXIT=0；`RED-SABOTAGE` 残留 0 处 |
| 真机单测 | `ctest --test-dir build -C Debug -R ^TestWireContractGPU$` | 1/1 通过（WC-A1 / WC-B / WC-A2 / **WC-A3** 全段） |
| 源码契约 | `ctest --test-dir build -C Debug -R ^TestGlobalSSBORowRange$` | 1/1 通过（含新增 6 条按证据退休钉；S1 三重负向钉未破） |
| 时钟契约 | `ctest --test-dir build -C Debug -R ^TestRetirementCredentialClock$` | 1/1 通过（`ActiveRowPool.h` 的 `GetSubmitCount` / 「禁止使用帧计数」token 保留） |
| 几何回归 | `ctest --test-dir build -C Debug -R ^TestGeometryRetirement$` | 1/1 通过（S1 四条负向钉与 `UINT64_MAX` pin 顺序钉未破） |
| buffer 回归 | `ctest --test-dir build -C Debug -R "^(TestBufferRetireGPU|TestBufferHandleLifecycle)$"` | 2/2 通过（CG 32 钉 + 退休环语义不变） |
| 租约/行池回归 | `ctest --test-dir build -C Debug -R "^(TestMaterialDataBlockAsset|TestMaterialTextureConfiguration|TestResourceTelemetryProductionLifetime|TestModelTemplateHandleLifecycle)$"` | 4/4 通过（STL 清理后 `CollectRecyclable` 的 4 个生产调用点全绿） |
| 政策检查 | 改动 6 文件 grep 禁用 STL 头/类型与 `printf`/`fprintf`/`puts`/`std::cout`/`std::cerr` | 0 命中（本轮 policy-guard 仅提供 guide/scan/review 类工具，无逐文件 std::string/logging 检查器，故以等价定向 grep 取证） |
| 四配置矩阵 | `run-evidence-matrix.ps1 -Task rh7-buffer-retire -Commit 0b6c71aac -Dirs build,build-bridge -Configs Debug,Release`（10 目标 / 10 测试，顺序执行） | 40/40 通过，FAIL=0 WARN=0，实测 device `AMD Radeon RX 6700 XT`。首轮 build-bridge-Debug 因 `ULRE.Vulkan.lib` 增量产物 COFF 符号表损坏（`LNK1235`，非代码错误，同代码 bridge-Release 正常）失败；删除该 lib 强制重链后重跑该配置 exit=0、10 测试全绿 |
| 证据门禁 | `check-resource-task-evidence.ps1 -Evidence scripts/ci/evidence/rh7-buffer-retire.json` | RESULT: PASS（验收 11 项、前置 4 项、源文件 7 项、测试 40 条含 20 条 build-bridge） |

## 71. rh7-texture-retire：纹理资产表的逐资产凭据化退役

### 71.1 目标与机制

`doc/resource-handle-inventory.md` 的 Texture 行明文记载：`TextureAssetTable` **只增不减**，除 `ReleaseAll()` 的整体清空外没有任何逐资产摘除入口，「重载同 URI」也不替换旧句柄。本步补上这一缺口：给资产表加一条**逐资产的、要求 GPU 提交凭据的**退役通道，与 §68（graphics）/ §69（compute）/ §70（buffer）同范式。

机制沿用既有两件套：

- `DeferredRetirementQueue texture_retirement_` —— 凭据队列，只接受带合法 `GpuSubmissionToken` 的记录，只在预言机给出 `SubmissionCompletion::Complete` 时才真正释放。
- `ResourceRetirementRing<TextureAssetTag, TextureAsset> texture_retire_ring_` —— 把槽表的身份失效、借用计数、载荷登记与队列的事务提交串成一次原子操作。

`RetireTextureAsset(handle, token, reason)` 成功即意味着**句柄身份立刻失效**（后续 `ResolveAsset` 返回 `nullptr`），而 `TextureAsset` 本体的物理销毁推迟到 GPU 证明完成之后，由 Ledger 执行。

本步是 **additive**：新增入口的生产调用者为 0，`TextureManager::Destory` / `UpdateUploadQueue` 现有的帧计数回收路径**一字未改**。开闸与接线归 `rh7-unpin-gate`。

### 71.2 改动

| 文件 | 改动 |
|---|---|
| `inc/hgl/graph/module/TextureAssetTable.h` | 追加 `#include<hgl/vk/ResourceRetirementRing.h>`；ctor 初始化列表追加 `texture_retire_ring_(slot_map, texture_retirement_, false)`；public 追加 `RetireTextureAsset` / `PumpTextureRetirement` / `PendingTextureRetirementCount` / `GetTextureRetirementStats`；private 尾部追加队列与环两个成员 |
| `src/SceneGraph/module/TextureAssetTable.cpp` | 新增 `RetireTextureAsset` 与 `PumpTextureRetirement` 两个方法 |
| `inc/hgl/graph/module/TextureManager.h` | 追加四个转发方法声明 |
| `src/SceneGraph/module/TextureManager.cpp` | 追加四个一行薄转发 |
| `src/ecs/tests/TestTextureHandleLifecycle.cpp` | 追加 T5 源码契约钉（11 条）与 T5 行为钉（6 段）；补 `#include <hgl/vk/DeferredRetirementQueue.h>` 使台架不依赖传递包含 |

三个必须说明的实现决定：

1. **声明序即析构序**。两个新成员放在 `slot_map` **之后**：环持有槽表引用，必须先于槽表销毁。ctor 初始化列表顺序与声明序一致，无 `-Wreorder`。
2. **`cpu_only = false` 的保守装配**。纹理域虽注册为 `ResourceDomainDesc::CpuOnly(ResourceKind::Texture)`，但 `RetireCpuOnly` 首行即拒 —— CpuOnly 域并不授予免票据捷径。此处显式传 `false`，与 §69.5「域 policy 是语义债」同口径：**不因为域标签写着 CpuOnly 就允许无凭据退役**。
3. **入队前必须 `asset->Release()`**。`MetaObject` 的默认策略是 `KeepMetaUnloadPayload`，而 `TextureAsset::OnUnloadPayload` 只放弃观察权、不销毁 `Texture` 本体；Ledger 侧只做 `delete`、不调 `Release()`。因此表持有的那一份引用必须在入队时归还，否则引用永不归零。

`ReleaseAll()`、五个工厂方法、`RegisterAsset` 的既有实现**一字未改**。

`RetireTextureAsset` 的拒绝条件（任一命中即返回 `false` 且**不改变任何状态**）：

- 句柄无效；
- `ResolveAsset` 取不到载荷（陈旧句柄）；
- `asset->IsAsyncRequested()` —— 在途上传壳体，其回调仍会按 `request_id` / `task_id` 回表取句柄；
- `slot_map.BorrowCountOf(handle) > 0` —— 尚有活跃借用。

受理成功后按固定次序收尾：`EraseRequestOf(handle)` 摘 async 索引 → 遍历摘除 `upload_handles` 中指向该句柄的全部 task → `asset->Release()` → 在严格同序同长的 `assets` / `handles` 中保序 `Delete(i, 1)`。

### 71.3 双向收割冲突与隔离

本表已有一个独立的 CPU 收割者 `ReleaseAll()`。若泵用 `ResourceRetirementRing::Pump`，它会连带吞下整个 `pending_released`，其中没有匹配 waiting 记录的载荷只会 `++orphan_kept` 而**永久泄漏**；反向若 `ReleaseAll` 先跑，则会在无 GPU 证明的情况下 delete 在飞载荷。

因此 `PumpTextureRetirement` **只调 `PumpEnqueued(oracle)`**，只处理本环显式入队的记录。T5 源码钉同时钉正向 `PumpEnqueued(` 与负向 —— `texture_retire_ring_.Pump(` 必须不出现。

行为钉的最后一段直接证明这条隔离：Complete 后泵出 1 条、`total_released == 1`；随后 `ReleaseAll()` 清空剩余的 b 资产，`GetAssetCount() == 0` 而 `total_released` **仍为 1** —— `ReleaseAll` 完全不经过退役队列。

### 71.4 借用即拒的非对称性

`ResolveAsset` 是 `PeekForDiagnostics` 的封装，**不产生借用**，所以退役路径内部调用它不会把自己挡死。而外部持有 `Borrow` 期间 `BorrowCountOf > 0`，退役一律拒绝 —— 与 §69.4 同口径：**宁可拒绝，不可在借用者眼皮底下失效身份**。这与 buffer 侧「借用在途可受理但推迟物理释放」的口径不同，因为纹理句柄一旦失效，材质与 bindless 槽的引用即刻悬空，没有等价的降级路径。

### 71.5 边界声明（本步不做）

| 不做的事 | 理由 | 归属 |
|---|---|---|
| 生产调用者接线（谁在何时调 `RetireTextureAsset`） | 需要先有权威的「最后提交 token」取得口径，`VKQueue.h` 目前无此 getter | `rh7-unpin-gate` |
| 把域 policy 从 `CpuOnly` 改为真实语义 | 域标签与实际 GPU 生命周期不符是既有语义债，改动波及全域 | `rh7-unpin-gate` |
| 通道关闭前排空退役队列 | 与 §69.5 第 3 行同口径：关闭不排空是已声明边界 | `rh7-unpin-gate` |
| `Texture` / `Texture2D` 本体句柄化 | §52.3 明文：Texture 是设备对象，不是注册表条目 | 不做 |
| 替换 `TextureManager` 的帧计数退休时钟（`retire_frame = serial + HGL_FRAME_SLOT_TOTAL`）及其三个消费点，连带 `BindlessTextureManager::UnregisterTexture` / `ReclaimRetiredSlots` 的帧号入参 | 违反 R3-G，但属跨模块时钟替换，**大基建** | `rh7-unpin-gate` |
| 逻辑资产版本与 GPU image 版本分离（重载同 URI 时替换旧句柄） | 需要资产版本模型 | `rh11-gpu-texture` |

### 71.6 验收用例

| 用例 | 断言要点 |
|---|---|
| T5 源码契约（11 条） | 队列/环成员声明、两个 public 入口签名、ctor 保守装配串、`RetireDetailed(` 正向、`PumpEnqueued(` 正向与 `Pump(` 负向、在途门禁先于环受理、回调索引摘除先于归还引用、管理器两条转发声明 |
| T5-a 无凭据拒 | 无效句柄拒；全零 token 拒；两次拒绝后 `ResolveAsset` 仍非空、`GetAssetCount()==2`、`PendingTextureRetirementCount()==0` |
| T5-b 在途拒 | `MarkAsyncRequested` 后退役被拒且 Pending 恒 0；`ClearAsyncRequest` 后放行 |
| T5-c 受理即身份失效 | `RetireTextureAsset` 返回 true；`ResolveAsset(a)==nullptr`；`GetAssetCount()==1`；`TakeUploadHandle(0x77)` 返回无效句柄；Pending==1；`total_released==0` |
| T5-d 未证明不释放 | `Unknown` / `Pending` / `nullptr` 预言机各泵一次均返回 0，Pending 恒 1、`total_released` 恒 0 |
| T5-e 证明后恰好一次 | `Complete` 泵返回 1，Pending==0、`total_released==1`；再泵返回 0 且 `total_released` 仍为 1 |
| T5-f 与 ReleaseAll 隔离 | b 仍可解析；`ReleaseAll()` 后 `GetAssetCount()==0` 而 `total_released` 仍为 1 |

### 71.7 验收记录

| 项 | 命令要点 | 结果 |
|---|---|---|
| 红绿 | `cmake --build build --config Debug --target TestTextureHandleLifecycle` + `ctest -R ^TestTextureHandleLifecycle$` | 红证：4 个实现文件按字节回退到 `3ce31721e`、T5 行为钉临时 `#if 0` 屏蔽后，BUILD_EXIT=0 / **CTEST_EXIT=8**，11 条 T5 源码契约钉全部失败 → 恢复实现与屏蔽后绿证 BUILD_EXIT=0 / **CTEST_EXIT=0**，19 个用例全通过 |
| compute 回归 | `ctest --test-dir build -C Debug -R ^TestComputePipelineOwnership$` | 1/1 通过（CP-1/2/3 未破） |
| buffer 回归 | `ctest --test-dir build -C Debug -R ^TestBufferHandleLifecycle$` | 1/1 通过（CG 32 钉未破） |
| 行池/时钟回归 | `ctest --test-dir build -C Debug -R "^(TestGlobalSSBORowRange|TestRetirementCredentialClock)$"` | 2/2 通过（S1 负向钉与「禁止使用帧计数」token 保留） |
| 遥测/几何/模板回归 | `ctest --test-dir build -C Debug -R "^(TestResourceTelemetryProductionLifetime|TestGeometryRetirement|TestModelTemplateHandleLifecycle)$"` | 3/3 通过 |
| 政策检查 | 改动 5 文件 grep 禁用 STL 头/类型与 `printf`/`fprintf`/`puts`/`std::cout`/`std::cerr` | 0 命中（本轮 policy-guard 无逐文件检查器，以等价定向 grep 取证） |
| 四配置矩阵 | `run-evidence-matrix.ps1 -Task rh7-texture-retire -Dirs build,build-bridge -Configs Debug,Release` | tests=40 FAIL=0 WARN=0（见 §71.8） |
| 证据门禁 | `check-resource-task-evidence.ps1 -Evidence scripts/ci/evidence/rh7-texture-retire.json` | `RESULT: PASS`（见 §71.8） |

### 71.8 矩阵与门禁

实现提交 `64517034888de0fe54ec2612db866bd89ef52d2a`，矩阵在其之后顺序重放（`-Parallel` 对多词 `-Device` 值未加引号，故不用并行）。

| 配置 | 建全目标 | 主目标重放 | 10 测试 |
|---|---|---|---|
| build-Debug | exit=0 | exit=0（2s） | 10/10 passed，无 skip |
| build-Release | exit=0 | exit=0（2s） | 10/10 passed，无 skip |
| build-bridge-Debug | exit=0（86s） | exit=0（2s） | 10/10 passed，无 skip |
| build-bridge-Release | exit=0（89s） | exit=0（2s） | 10/10 passed，无 skip |

10 项：`TestTextureHandleLifecycle`（主）、`TestComputePipelineOwnership`、`TestBufferHandleLifecycle`、`TestGlobalSSBORowRange`、`TestRetirementCredentialClock`、`TestGeometryRetirement`、`TestResourceTelemetryProductionLifetime`、`TestMaterialTextureConfiguration`、`TestBufferRetireGPU`、`TestWireContractGPU`。合计 **tests=40 FAIL=0 WARN=0**，实测 device：`AMD Radeon RX 6700 XT`。本轮未出现 LNK1235。

门禁 6 条全 PASS（验收 13 项均 met 且有证据 / 前置 3 项与任务图一致且证据链成立 / 提交存在且是 HEAD 祖先 / 源文件 6 项已提交无漂移且确被该提交修改 / 构建时间晚于源文件提交时间 / 40 测试可复现 exit 0 passed 未 skip），`RESULT: PASS`。证据落 `scripts/ci/evidence/rh7-texture-retire.json`。

取证环境备注（非代码缺陷，已如实记入证据 `build.notes`）：红绿阶段 `Copy-Item` 还原保留源文件旧 `LastWriteTime`，MSBuild 判定源未变更跳过重编，链接报 `LNK2019`；触碰 5 个源文件时间戳后重建 exit=0。另 `git show | Set-Content` 会改写行尾与 BOM，回退必须用 `git cat-file blob` 按字节写回。

## 72 rh7-texture-row-retire：纹理配置行按凭据退休

### 72.1 缺口

`MaterialTextureReferencePool` 此前只有 `Retire(allocation, ready_epoch)`：调用方必须自带一个已证明完成水位。行池 `row_pool` **不挂退休闸门**，因此不能借道 `ActiveRowPool::ReleaseByEvidence(id)` —— 该入口在无触碰记账时退化为 `Release(id, UINT64_MAX)`，即**立即归还（fail-open）**；有记账时又因无 gate 直接 `GLogError` + false。生产侧 `MaterialRuntimeTable::RetireRowTextureConfiguration` 用的是「`GetGraphicsSubmitSerial() + MaterialTextureConfigurationRetireEpochDelay`」的估计水位，缺少「这一行最后被哪次提交引用过」的记账。

### 72.2 实现（additive，+120 行 0 删除）

| 文件 | 新增 |
|---|---|
| `inc/hgl/graph/module/MaterialTextureReferencePool.h` | `NoteRowReferenced` / `GetRowTouchSerial` / `RetireByEvidence` 三个声明与中文契约注释（+25） |
| `src/SceneGraph/module/MaterialTextureReferencePool.cpp` | 三个方法体（+38） |
| `inc/hgl/graph/module/SSBOBufferRegistry.h` | `NoteMaterialTextureConfigurationReferenced` / `GetMaterialTextureConfigurationTouchSerial` / `RetireMaterialTextureConfigurationByEvidence` 转发声明（+18） |
| `src/SceneGraph/module/SSBOBufferRegistry.cpp` | 三个转发实现，池不存在时 `GLogError` + false（+39） |

语义要点：

1. **fail-closed**：`RetireByEvidence` 先 `IsOwnedAllocation`，再取 `GetRowTouchSerial`；等于 `ActiveRowPool::UnknownTouchSerial` 一律拒绝，绝不退化为立即归还。
2. **回收域一致**：受理后走 `row_pool.ReleaseDeferred(row_index, touch_serial)`（owner 缺省 nullptr），与既有 `Retire` 同域，由 `CollectRetired(completed_epoch)` 统一收割。
3. **阈值是受理时快照**：`ReleaseDeferred` 把当时的触碰序号记成 `ready_epoch`；受理后再 `NoteRowReferenced` 抬高记账**不会**改写已排定阈值。
4. **重复受理拒绝**：`row_pool.IsPendingRelease(row_index)` 为真时拒绝，避免覆盖阈值。
5. **陈旧分配拒绝**：`IsOwnedAllocation` 校验 `allocation_generation == row_generations[row]`，行号复用后旧载荷一律失效。
6. 本池**不得**出现 `ActiveRowPool::ReleaseByEvidence(`（负向源码钉 TR-C5）。

### 72.3 两处实测语义纠正（原设计预期有误，已按真机行为修正测试）

- `IsValidAllocation` = `IsOwnedAllocation(...) && !row_pool.IsPendingRelease(row)`：**受理退休那一刻它就变 false**，与是否已收割无关。故「是否尚未收割」不能用它判定，必须用 `GetLiveConfigurationCount()` 与 `GetRowTouchSerial()` 是否被 `ClearRowTouch` 清零来观测（TR-10）。
- `CollectRetired(UINT64_MAX)` 只收割**已受理退休**的行；从未受理退休的行不受静默水位影响（TR-12）。

### 72.4 台架

`src/ecs/tests/TestTextureRowEvidenceRetire.cpp`（新建 378 行），`src/ecs/CMakeLists.txt` 两处注册（`add_ecs_test` 建目标 + `add_test`/`set_tests_properties` 进 ctest，`LABELS "ecs;render;gpu;texture;retire"`、`TIMEOUT 180`、`RUN_SERIAL TRUE`、`WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}`）。

行为段必须用**真 VulkanDevice**：`ActiveRowPool::CreateHostBacked` 的 `gpu_base == 0`，而 `MaterialTextureConfigurationAllocation::IsValid()` 要求 `gpu_row != 0`，host-backed 下 `Acquire` 必失败。源码契约钉在 Setup 之前无条件执行，无设备时行为段跳过但契约钉仍计入结论。

`SSBOBufferRegistry` 构造函数私有 + `friend class GraphModuleManager`，无法独立实例化，故其三个转发入口以源码钉 TR-C6/C7 取证。

### 72.5 验收

| 项 | 证据 |
|---|---|
| 真机行池可建立、整行写入、活跃计数 | TR-0 |
| 未记账行触碰序号为 Unknown | TR-1 |
| 无凭据 fail-closed，静默水位也不归还 | TR-2 |
| 未知提交序号记账被拒且不留痕 | TR-3 |
| 记账取 max 不回退 | TR-4 |
| 受理后不立即归还行号 | TR-5 |
| 未达水位不收割、行号不复用 | TR-6 |
| 达水位收割、行号复用、分配代推进、触碰清零 | TR-7 |
| 陈旧分配的记账/查询/退休一律拒绝 | TR-8 |
| 重复凭据退休拒绝 | TR-9 |
| 阈值按受理时快照精确生效 | TR-10 |
| 跨池载荷一律拒绝，本池正常 | TR-11 |
| 预留零行不可记账/退休；静默水位只收割已受理行 | TR-12 |
| 池三件套声明存在 | TR-C1 |
| 无记账 fail-closed 源码形状 | TR-C2 |
| 阈值取触碰序号并进 `ReleaseDeferred` | TR-C3 |
| 重复受理拒绝源码形状 | TR-C4 |
| 池不得转调 fail-open 的 `ReleaseByEvidence` | TR-C5（负向） |
| 注册表三件套转发存在 | TR-C6 |
| 转发保留池缺失拒绝语义 | TR-C7 |
| 既有纹理/缓冲/几何/凭据时钟政策钉保绿 | 7 项回归 100% passed |

### 72.6 红绿取证

先红后绿：按字节备份 4 个实现文件与测试文件 → `git cat-file blob HEAD:<path>` 回退实现 → 用 `#if 0 // RED-PROOF-TEMP` 屏蔽 `RunBehavior` 函数体与调用（回退后新方法不存在，行为段无法编译）→ 构建 exit=0、`ctest` **exit=8**，10 项检查 6 项失败（TR-C1/C2/C3/C4/C6/C7）→ 按字节还原并移除全部屏蔽、触碰 5 个源文件时间戳 → 构建 exit=0、`ctest` **exit=0**（55 项检查全通过）。

### 72.7 矩阵与门禁

实现提交 `0ef8367cad9bfb43fd41568de2c7ffc71e338db3`（6 文件 +510 行 0 删除），矩阵在其之后顺序重放。

| 配置 | 建全目标 | 主目标重放 | 11 测试 |
|---|---|---|---|
| build-Debug | exit=0 | exit=0（2s） | 11/11 passed，无 skip |
| build-Release | exit=0 | exit=0（2s） | 11/11 passed，无 skip |
| build-bridge-Debug | exit=0 | exit=0（2s） | 11/11 passed，无 skip |
| build-bridge-Release | exit=0 | exit=0（2s） | 11/11 passed，无 skip |

11 项：`TestTextureRowEvidenceRetire`（主）、`TestTextureHandleLifecycle`、`TestComputePipelineOwnership`、`TestBufferHandleLifecycle`、`TestGlobalSSBORowRange`、`TestRetirementCredentialClock`、`TestGeometryRetirement`、`TestResourceTelemetryProductionLifetime`、`TestMaterialTextureConfiguration`、`TestBufferRetireGPU`、`TestWireContractGPU`。合计 **tests=44 FAIL=0 WARN=0**，实测 device：`AMD Radeon RX 6700 XT`。

首轮矩阵 FAIL=1 的原因是 `build-bridge` 尚未 configure 出新目标（目标存在性预检早于该目录的构建），该目录建全目标后 11 项即全绿；重跑一轮得到 tests=44 FAIL=0，证据取重跑结果。

门禁 6 条全 PASS（验收 20 项均 met 且有证据 / 前置 4 项与任务图一致且证据链成立 / 提交存在且是 HEAD 祖先 / 源文件 6 项已提交无漂移且确被该提交修改 / 构建时间晚于源文件提交时间 / 44 测试可复现 exit 0 passed 未 skip），`RESULT: PASS`。证据落 `scripts/ci/evidence/rh7-texture-row-retire.json`，前置 4 项：`rh2-retirement-pump` / `rh4-material-textures` / `rh5-bindless-slots` / `rh6-coverage-gate`。

### 72.8 未闭环

新增的 3+3 个入口目前**全仓零生产调用者**：生产仍走 `MaterialRuntimeTable` 的估计水位路径。接线（stamp/retire 生产化、开闸、帧计数时钟替换）归 `rh7-unpin-gate`，本步只做 additive 能力与取证，不改任何既有调用点。

## 73 rh7-geometry-retire：模板→几何边进依赖图，身份失效即摘边

### 73.1 缺口

R5-c3（`inc\hgl\graph\asset\ModelTemplateManager.h:67-85`）原是一条**顺序默契**：调用方必须
「先注销模板、再放手几何」，因为模板行把 `geometry_id` 烘进 VRAM，而构建过程不持有几何强引用。
依赖图里此前**没有任何 `template → geometry` 边**：`ResourceDependencyGraph::SnapshotDependents`
只遍历直接出边、不做传递闭包，因此几何侧的退休普查（`BeginRetire` 的准入判定）根本看不见在用模板。
只要调用方顺序颠倒，几何就会被放行退休，模板行随之悬空。本节点把该默契升级为**图结构强制**。

另一条硬约束来自身份复用：`GenerationalSlotMap::Release` 之后行号可被下一代际重新发放，若边在
身份归还**之后**才摘，`Remove` 拿到的是新代际句柄，摘不掉旧边（残留幽灵 pin），或者更糟——误摘
新模板的边。因此摘边必须与身份失效同点、且**严格在前**。

### 73.2 实现（8 文件 +414/−3，additive）

| 文件 | 改动 |
|---|---|
| `inc\hgl\graph\module\GlobalSSBOBufferRegistry.h` | 前置声明 `ResourceDependencyGraph`；`enum class ModelTemplateGeometryBind : uint8_t { Bound, Unavailable, NoIdentity, Rejected }`（`:46`）；成员 `ResourceDependencyGraph *dependency_graph`（`:203-208` 附口径注释）；摘边入口 `RemoveModelTemplateGeometryEdges` / `RemoveAllModelTemplateGeometryEdges`（`:211,:214`）；身份失效单点 `InvalidateModelTemplateIdentity(uint32_t)`（`:229`，摘边 `:242` 先于槽位 `Release` `:244`）；公有 `SetDependencyGraph`（`:473`）/ `GetDependencyGraph` / `BindModelTemplateGeometry`（`:485`） |
| `src\SceneGraph\module\GlobalSSBOBufferRegistry.cpp` | 边理由常量 `kModelTemplateGeometryReason[] = "template.geometry"`（`:93`）；析构（`:115`）与 `Release()`（`:145`）都在 `CloseDomain()` / `InvalidateAll()` **之前**摘净全部出边；`BindModelTemplateGeometry`（`:205`）按 graph→geometry→template 判序，`RemoveModelTemplateGeometryEdges`（`:237`）走 `RemoveAllAsDependent`，`RemoveAllModelTemplateGeometryEdges`（`:254`）用 `TakeAllAlive` + `FindHandle` 在域关闭前枚举在世身份 |
| `src\SceneGraph\render\GraphicsContext.cpp` | 接线 `global_ssbo_registry->SetDependencyGraph(&resource_dependency_graph_)`（`:306`），与 `geometry_asset_registry_` / `primitive_asset_registry_`（`:299,:300`）同址同口径 |
| `src\ecs\support\material\ModelTemplateBuilder.cpp` | 两个构建入口登记边：多材质逐部件（`:417`，`Rejected` 即回滚整次构建，已登记边由身份失效单点自动摘净 `:410`）、单图元重载（`:618`）；`Unavailable` / `NoIdentity` 视为成功（保持接入前行为） |
| `inc\hgl\ecs\support\material\ModelTemplateBuilder.h` | `ModelTemplatePartInput` 增 `GeometryHandle geometry_handle`，使部件级来源身份可传递 |
| `src\ecs\support\assembly\StaticMeshModelInstance.cpp` | 装配路径填充 `part.geometry_handle`（`:342` 区），句柄可得即登记 |
| `src\ecs\tests\TestTemplateBindingIdentity.cpp` | 新增 TB-9 `TestTemplateGeometryEdge`；TB-5 追加三条顺序钉 |
| `src\ecs\tests\TestGeometryRetirement.cpp` | `TestTemplateOutlivesGeometryOrdering` 来源扩到 7 个 + 源码钉 ⑥-⑨ |

裸 `Geometry*` / `uint32_t geometry_id` 路径**拿不到** `GeometryHandle`（`VKGeometry.h:358-366` 无
asset 反向指针），因此不登记、行为逐字不变；不做兼容桥，也不给 `GeometryAsset` 加反向指针（S1 禁改区）。

### 73.3 三个强制点（测试钉死）

1. **单点摘边**：`InvalidateModelTemplateIdentity` 是模板身份失效的唯一出口（`:407` 逐行释放与
   `:428` 整体失效都收敛到它），摘边先于 `Release`，任何调用方都无法留下指向已归还身份的边。
2. **关闭序**：注册表析构与 `Release()` 都在身份域关闭之前摘净出边，避免设备关闭普查被自己的
   残留出边拒掉（`rh7-*` 各退休节点共用的失败模式）。清空扫描不依赖仍存活的域：`TakeAllAlive`
   取在世载荷后 `FindHandle` 复原句柄。
3. **注册序与 fail-closed 三态**：`BindModelTemplateGeometry` 判序 graph → geometry 身份 → template
   身份；未接图 `Unavailable`（生产早期/测试台架常态，跳过登记不算错误）、无几何身份 `NoIdentity`
   （同步手工来源，不经资产表退休）、模板行号非法或端点校验失败 `Rejected`（构建侧回滚整次构建）。
   同 `(template, geometry, reason)` 三元组重复登记幂等复用同一条边。

`PolicyCompatible` 允许 `CpuOnly(ModelTemplate)` ↔ `CpuOnly(Geometry)`（TB-9 实测可登记），因此本边
不要求模板侧迁移生命周期语义。

### 73.4 验证

TB-9 覆盖：未接图 `Unavailable` 且零边 → 无效几何 `NoIdentity` → 非法模板行 `Rejected` → 失败判定
全程零边 → `Bound` 且恰好一条出边 → 模板在世时几何普查 `BlockedByDependents` → 同模板重复绑定幂等
（仍 1 边）→ 两个模板各自 pin（2 边）→ 摘边在身份失效同点完成（1 边）且另一模板在世时仍阻塞 →
最后依赖者消失后转为 `Allowed`（R5-c3 由图强制）→ `Release()` 摘净在世边 → 显式解绑后摘边为空操作。

`TestGeometryRetirement` 的 `TestTemplateOutlivesGeometryOrdering` 从既有来源扩到 7 个真实调用点，
并以源码钉 ⑥-⑨ 钉住三个强制点的**相对次序**（摘边早于 `CloseDomain` / `InvalidateAll` / 槽位 `Release`）。

红绿证明：临时禁用 choke-point 的摘边调用后，`TestGeometryRetirement`（#257）报 1 条顺序钉失败、
`TestTemplateBindingIdentity`（#263）落 `TestTemplateBindingIdentity.failures.txt` 共 6 条 `[phase 9]`
断言失败、ctest 退出码 8；还原后两目标双配置全绿。测试承重成立。

矩阵取证（`run-evidence-matrix.ps1 -Task rh7-geometry-retire -Commit d094e5d5`）：
build / build-bridge × Debug / Release × {`TestTemplateBindingIdentity`, `TestGeometryRetirement`}
= **8/8 PASS，FAIL=0 WARN=0**；另补跑 `TestGlobalSSBORowRange`、`TestRetirementCredentialClock`、
`TestUnloadAdmission`、`TestTextureHandleLifecycle`、`TestModelTemplateHandleLifecycle` × Debug/Release
= **10/10 exit=0**。合计 18 条测试记录。

### 73.5 范围收敛与未闭环

- **不开 Geometry 门禁**：`GeometryAssetRegistry::OpenGeometryUnloadGate` 目前全仓零生产调用者，
  本节点不接线（开闸属 `rh7-unpin-gate`）；`BeginRetire`（`:399-528`）与 S1 禁改区
  （`GeometryAssetRegistry.h:451-473/:483-489/:499`、`WorldRenderRunner.cpp:2126-2160`）逐字未动。
- 单图元缓存命中路径回滚安全：`ModelTemplateMaterialTable.cpp:272+` 命中后仍校验句柄有效并
  `ResolveModelTemplateID`，失败即 fail-closed，不会把边挂到陈旧身份上。
- **`Clear()` 逐资源 Blocked 化未纳入本节点**（`resource-handle-inventory.md` Geometry 行的第二个缺口），
  本步只闭合「模板依赖未建模」；inventory 该行已就地标记第一缺口闭合。
- 政策 grep 仅剩 `StaticMeshModelInstance.cpp` 既有 `std::vector` 签名（`:123/:124/:213/:406/:407/:473-475`），
  属既有对外接口，非本节点引入，已记入证据 `notes`。

## 74 rh7-template-retire：模板退休改走「已证明完成」水位线的有界泵

### 74.1 缺口

`ModelTemplateMaterialTable::CollectRetiredTemplates()` 是 R7 唯一的每帧模板回收入口，但它此前
只在 **整机 GPU 全静默** 时才工作：`src\ecs\support\material\ModelTemplateMaterialTable.cpp:244-248`
早退于 `IsGPUQuiescent()`，静默分支又用 `UINT64_MAX` 一次性清扫两个行池，**从不查询**
`render_data->GetProvenCompletedSerial()`。这与 `src\ecs\support\render\WorldRenderData.h:140-142`
写明的契约（0 表示无完成凭据，非 0 才是可回收水位线）直接冲突，也与
`doc\resource-handle-migration-plan.md:288` 要求的「每帧有界推进」不符：在飞提交期间退休的模板行
只能等到画面完全停住才回收，实际运行中约等于不回收。

第二条通道同样成问题：`UnregisterModelTemplate` 把行做成**永久 pin**（无 epoch、无 owner 过滤），
全仓**零调用者**，却与 `RetireModelTemplate` 并存，构成第二套所有权；而 `RetireModelTemplate` 的
`owner` 参数可选，调用方留空时该行进入 pending 后永远不会被按 owner 过滤的池扫描受理。

调查中曾提出「所有者域泄漏」假设（`ModelTemplateBuilder` 传 `&context`、池扫传世界身份，二者不等价
 ⇒ 退休行落在错误域）。该假设**已被推翻**：`src\ecs\core\Context.cpp:60` 直接把 `this` 作为世界身份
传入渲染侧，`ECSContext*` 本身就是世界身份，TB-6/TB-7 里 `&context` 的写法在生产口径下是正确的。
真实缺陷只有上述「早退 ＋ 全量清扫」，不是跨域失配。

### 74.2 实现（8 文件 +148/−54，单轨，无双路径回退）

| 文件 | 改动 |
|---|---|
| `src\ecs\support\material\ModelTemplateMaterialTable.cpp` | 泵重写为有界回收：`:250-282`；`:254` 取 `quiescent`；`:263-264` `completed = quiescent ? UINT64_MAX : render_data->GetProvenCompletedSerial()`；`:265` `completed == 0` 时整轮跳过；`:267-270` 两个池（`ModelTemplatePool` / `ModelPartPool`）`CollectRecyclable(completed, nullptr, render_data->GetWorldIdentity())`；`:274-275` 非静默时在此返回，`:276-281` 才排空 `retired_bindings`；`:379-382` 退休用 `GetGraphicsSubmitSerial() + MaterialTextureConfigurationRetireEpochDelay` 作 `ready_epoch` |
| `src\ecs\support\material\ModelTemplateBuilder.cpp` | 退休 owner 改为世界身份同源：`:678` 注释说明为何不用裸 `context`，`:682-685` 传 `context->RenderData().GetWorldIdentity()` |
| `inc\hgl\graph\asset\ModelTemplateManager.h` | 删除 `UnregisterModelTemplate` 声明；`:21-24` 与 `:59-69` 改写退休契约（受理而非完成、`:65` 记录被删通道的历史、`:74` 阈值同源同宽限）；`:86` `RetireModelTemplate` 的 owner 变为必填 |
| `src\SceneGraph\asset\ModelTemplateManager.cpp` | 删除 `UnregisterModelTemplate` 实现；`:230-264` 保留唯一入口：`template_id != 0`、`IsActive && !IsPendingRelease`、`part_count/part_offset` 合法且不越预留行与容量、区间内每行 `IsActive`（全有或全无），随后 `:260` 逐行 `ReleaseDeferred(..., ready_epoch, owner)`、`:264` `RetireModelTemplateDeferred` 失效身份 |
| `src\ecs\tests\TestModelTemplateHandleLifecycle.cpp` | 新增 `TestBoundedPumpHonoursProvenWatermark()`（`:281-340`，注册于 `:352`） |
| `src\ecs\tests\TestRetirementCredentialClock.cpp` | pin ⑧ 由 1 项扩为 4 项水位线检查（`:214-236`），新增 pin ⑧b 钉每帧接线（`:237-243`） |
| `src\ecs\tests\TestGeometryRetirement.cpp` | 来源钉 ④ 重指向新口径（`:1164`、`:1166`） |
| `doc\resource-handle-inventory.md` | `:266` ModelTemplate 行改写：唯一退休入口 ＋ 每帧有界泵 ＋ 回收只认 `GetProvenCompletedSerial` |

不引入任何「水位线不可用就退回全量清扫」的双轨逻辑：无凭据即本轮不回收。

### 74.3 四个强制点

1. **水位线只有一个来源，禁止手搓**：`SubmissionTracker::GetProvenCompletedSerial`
   （`src\Vulkan\VKSubmissionTracker.cpp:1232`）→ `DeviceQueue::GetProvenCompletedSerial`
   （`src\Vulkan\VKQueue.cpp:326`）→ `WorldRenderEnvironment::GetProvenCompletedSerial`
   （`src\ecs\support\render\WorldRenderEnvironment.cpp:93-96`）→ `WorldRenderData::GetProvenCompletedSerial`
   （`src\ecs\support\render\WorldRenderData.cpp:173-175`）。有界推导成立的前提是「已证明完成数 ≤ 已发放数」，
   而 `ready_epoch = GetGraphicsSubmitSerial() + 3` 要求在其之后再**完成** 3 次提交，因此 `completed` 达到
   `ready_epoch` 时在飞引用必然已收敛。`ActiveRowPool::CollectRecyclable`
   （`src\Vulkan\buffer\ActiveRowPool.cpp:796+`）跳过 `pending.owner != owner || pending.ready_epoch > completed_epoch`。
2. **不使用帧计数做回收依据**：`render_submission_serial` 自 R3-G 起禁止用于回收
   （`doc\ecs-layer-architecture-and-frame-flow.md:566`），它只用于计算 `ready_epoch` 的上界。
3. **绑定表与模板池不同域，不得混扫**：`ReleaseBindingRows`（`:42-59`）释放的是**材质运行时**池的行，
   因此 `:274-275` 非静默时先返回，只有静默证明后才 `:276-281` 排空 `retired_bindings` 并 `binding_storage.Remove`；
   材质运行时行的正式退休归 `rh7-material-runtime-retire`。
4. **owner 同源且必填**：退休侧（`ModelTemplateBuilder.cpp:682-685`）与扫描侧
   （`ModelTemplateMaterialTable.cpp:267-270`）都取 `GetWorldIdentity()`，`ModelTemplateManager.cpp:230`
   拒绝空 owner，永久 pin 通道删除后不存在第二条能把行留在域外的路径。

### 74.4 验证

**新测试是前提级而非端到端**，原因如实记录：泵无法在无设备环境跑通——`registry` 取自
`render_data->GetGraphicsContext()`，没有 `render_data` 时它是空指针，而 `IsGPUQuiescent()` 在无渲染数据时
fail-open 为真。因此 `TestBoundedPumpHonoursProvenWatermark` 用 `owner = (const void*)0x3456`、
`ready_epoch = 100` 直接钉 `CollectRecyclable` 的两个前提（owner 过滤、`ready_epoch > completed` 不回收），
即「水位线推进才放行」的池侧语义；泵在真实设备上的行为由 `TestDeferredRetirementGPU` 与
`TestRowRangeAllocationGPU` 覆盖（记录附设备 `AMD Radeon RX 6700 XT`）。

**有意的测试改写**（不是回归被削弱）：几何来源钉 ④ 原钉「退休走 `UnregisterModelTemplate`」，该通道已删除，
钉的内容改为新口径；退休时钟 pin ⑧ 从 1 项扩为 4 项（静默判定、取值、跳过、按 owner 扫池）并新增 ⑧b
钉住 `src\ecs\systems\render\collect\RenderCollectSystem.cpp:355` 的每帧调用确实存在。

**矩阵取证**（`scripts\ci\run-evidence-matrix.ps1 -Task rh7-template-retire -Commit 2d1e6b8ae -Parallel
-Dirs build,build-bridge -Configs Debug,Release -Timeout 600`）：12 项测试 × 4 组合 = 48 条记录，另有
`TestDebugBridgeLifecycle` 在 build-bridge × Debug / Release 手工执行 2 条（build 目录
`ULRE_ENABLE_DEBUG_BRIDGE=OFF` 故未注册，`ctest -N` 计数 0），**合计 50 条，全部 exit 0 且 Passed，FAIL=0**。
矩阵前单跑：Debug 13/13、Release 13/13 均 exit 0。多配置 VS 构建目录下 ctest 必须带 `-C <config>`，否则 exit 8
`***Not Run`；源码契约类测试（`TestGeometryRetirement`、`TestRetirementCredentialClock`、
`TestTemplateBindingIdentity`、`TestRetireCallSites`）要求 cwd 为仓库根，由 CTest 的 `WORKING_DIRECTORY` 保证。

**采证过程中暴露的两个工具缺陷（未改脚本，记为口径风险）**：
`-Parallel` 分支（`scripts\ci\run-evidence-matrix.ps1:104-108`）用 `Start-Process` 起子任务后只
`WaitForExit()` 而不读 `ExitCode`，父进程退出码只反映自身 `$failures`，因此 `MATRIX_EXIT=0` **不等于**覆盖完整；
另有一处数组参数以带引号形式传给 `pwsh -File`，`Expand-List` 收到字面引号导致 git 路径查不到，
产生 16 条虚假的源码预检 FAIL。本节点按组合逐条核对记录数（12/12/12/12）后才采信。

**LNK1235 事件**：首轮 build-bridge × Debug 整配置无记录，根因是陈旧的
`build-bridge\out\Windows_64_Debug\ULRE.Vulkan.lib` 在链接 `TestRowRangeAllocationGPU` 时报
`LNK1235 corrupt or invalid COFF symbol table`（构建失败即 `Add-Fail` 后 `continue`，该组合一条测试都不会记录）。
用 `cmake --build build-bridge --config Debug --target ULRE.Vulkan` 重建该库（exit 0）后单独复跑矩阵补齐 12 条。
注意：`cmd /c call vcvars64.bat && cmake --build ...` 这一包装在本环境会返回 exit 1 且日志为空，
应直接使用 `cmake --build`（CMake 自行定位 MSBuild）。

**被排除的记录**：`TestGPUModelTemplate` 与 `TestMultiMaterialModelTemplate` 名称含 GPU 但在 Debug 下不创建设备；
4 个组合的日志里都**没有** `PhysicalDevice[` 行（脚本对设备采用「同目录同配置内首次命中后沿用」的规则，
曾给 `build` × Release 的那条挂上设备名，属误归属），且 `build-bridge` 的 CMake 存在同名测试重复注册
（`Duplicate test ... overwritten`）。该测试在无设备下也走完整断言（`src\ecs\tests\TestGPUModelTemplate.cpp:558`
记录了该契约），因此不作为 GPU 证据，相关记录不写入 `tests`。

### 74.5 范围收敛与未闭环

- **`DestroyMultiMaterialModelTemplate` 的失败残留**：`src\ecs\support\material\ModelTemplateBuilder.cpp:686`
  在 `RetireModelTemplate` 失败时直接返回，`:688` 的 `UnregisterBinding` 不会执行，绑定项留在表内。
  本节点只如实记录，不静默改语义（改动属绑定表生命周期口径）。
- **绑定行池属于材质运行时域**：本步只让模板与部件行按水位线有界回收，`retired_bindings` 的排空仍需静默，
  正式闭合在 `rh7-material-runtime-retire`。
- **裸行号回退仍在**：`doc\resource-handle-inventory.md:266` 该行标注的「裸行号回退仍在」未由本节点消除，
  `FindSinglePrimitiveTemplate` 的 ABA 防护（`ModelTemplateMaterialTable.cpp:284-298`）属既有实现。
- 本节点**不承诺热卸载**，只承诺有界回收与关闭期收敛；`Clear()` 路径（`:326`、`:394-406`）口径未改。
- 全量构建不作为放行依据：仓库存在与本节点无关的既有破损（`sndfile.lib`、`WasmCScriptHost_codegen` MSB8066、
  `TestCaptureGroup` 未解析符号），另有本会话先前步骤引入的两处待修问题
  （`src\ecs\tests\TestMonoBitmapFontSource.cpp:49/:87` 的 C2665、
  `example\Geometry\LoadModel\LoadModel.cpp` 的 C2882/C2530 陈旧 `ref.asset`），另行修复。
- `rh7-*` 其余退休节点（material-runtime、material-data、custom、sampler、target、program、pass、font）
  与 `rh7-unpin-gate` 未开工；`RenderPass::DrainDeferredPipelines()`（`src\Vulkan\VKRenderPass.cpp:388`）
  当时记为「8 个调用点」的口径有误：§80.2 复核为**生产 0 处、测试 1 处**，核实工作改由新节点 `rh7-pass-reality-audit` 承载。

## 75. G1/G2 自检失败复盘与 `rh11-push-remotes` 推送边补全

### 75.1 现象

- `scripts/ci/test-resource-task-evidence.ps1` 首跑报 9 项：G2 通过（106 个声明 status 的节点与
  105 个证据 task id 互不矛盾；目录下 `rh*.json` 共 111 份，按 task id 去重后为 105），
  G1 结构性断言 3 项失败，另有 3 份真实样本
  （`rh4-weakptr-fix`、`rh4-decouple-identity`、`rh4-buffer-access-contract`）失败。
- 本节点的证据门 `check-resource-task-evidence.ps1 -Evidence scripts/ci/evidence/rh7-template-retire.json`
  仍是 6/6 PASS，说明失败与 `rh7-template-retire` 的证据内容无关。

### 75.2 样本失败是时序性的，不是证据损坏

- 门禁把「证据引用的源文件」与 HEAD 逐一比对，任何未提交漂移即 FAIL；当时
  `doc/resource-handle-r4-correction.md`（§74）与 `doc/resource-handle-task-graph.json`（标记 done）
  正被修改，而 `rh4-weakptr-fix.json` 恰好引用了这两个文件。
- `rh4-decouple-identity`、`rh4-buffer-access-contract` 自身没有漂移，只是沿前置链递归复核时被连带拒绝。
- 结论：**先提交证据与文档，再跑 G1/G2**；提交后这 6 项自然消失（本轮已复现确认）。

### 75.3 结构性失败是既有缺陷，源自 `eec683e39`

- `Test-GraphIntegrity` 要求节点数、边数**精确相等**，且 `rh11-push-remotes` 依赖其余全部节点。
- `cluster-bare-cb-migration` 是在 `[rh6-compute] M4 文档、证据与任务图收口`（`eec683e39`）中加入的，
  只声明了 `rh6-compute` 前置，既没进 `rh11-push-remotes` 的前置清单，也没同步自检里的 131/520/130。
  （旁注：该 id 后续已更名为 `rh6-cluster-bare-cb-migration`，见 §83.5；本节保留当时快照。）
- 所以 HEAD 的图（132 节点 / 521 边）早就与自检期望不一致，本节点只是第一个把它跑出来的。

### 75.4 取舍：补边而不是放宽判据

- 该不变量的原意是「最终推送节点覆盖全部已声明工作」，逐任务提交后的推送另有约定，不受该节点约束。
- 采用方案：补 `cluster-bare-cb-migration → rh11-push-remotes`（判据更严，语义不变；该 id 后续已更名，见 §83.5）。
- 未采用：为「刻意阻塞的大基建节点」开豁免清单——那会削弱闭合门禁。
- 改动范围：任务图 +1 边（132 节点 / 522 边，推送依赖 131）；自检期望同步为 132/522/131（含脚本头部说明）；
  `doc/resource-handle-evidence-gate.md` 描述当前状态的计数改为 132/522、推送依赖 131、证据 111 份。
- 历史条目（「两次拆分后任务图为 131 节点 / 520 边 / 推送依赖 130」与「不在权威任务图的 131 个节点内」）
  是当时的快照，保留不回改。

### 75.5 复检

- 结构修复后重新执行节点门与全量自检：
  `pwsh -NoProfile -File scripts/ci/check-resource-task-evidence.ps1 -Evidence scripts/ci/evidence/rh7-template-retire.json`
  与 `pwsh -NoProfile -File scripts/ci/test-resource-task-evidence.ps1`（111 份证据逐个送门禁，耗时较长）。
- 实测结果（本次结构修复提交后复跑）：节点门 6/6 PASS（exit 0）；全量自检 93 项全部通过（exit 0），日志无任何 FAIL 行，输出 `G1 132 节点 / 522 边 / 无环 / 推送依赖 131` 与 `G2 106 个 status 节点与 105 份证据互不矛盾`。
  75.2 中 6 个「真实样本」时间性失败全部消失，验证了「先提交再送门禁」的顺序结论。
## 76 rh7-material-runtime-retire：纹理配置行退休改走每帧有界泵

### 76.1 缺口

`MaterialTextureReferencePool` 的到期行收割此前**只有两个调用点**，且都被「整机 GPU 全静默」门控：
`src\ecs\systems\render\collect\RenderCollect_Materialize.cpp` 在物化路径末尾
`if (texture_registry && world->Environment().IsGPUQuiescent()) → CollectRetiredMaterialTextureConfigurations(graphics_submit_serial)`
（删除前 `:500-502`，门控注释 `:495-496`），`src\ecs\support\text\TextRenderPipeline.cpp` 有一份等价内联清扫
（删除前 `:544-546`，门控注释 `:540-541`）。两层缺陷叠加：

1. **驱动不到**。连续渲染循环里 `IsGPUQuiescent()`（`src\ecs\support\render\WorldRenderEnvironment.cpp:78-97`，
   要求图形/异步/呈现队列全无未决提交）几乎恒为假，退休行实际**永不回收**——与 §74 修掉的模板池同一缺陷类。
2. **口径错**。静默点真的出现时，传进去的水位线是 `graphics_submit_serial`（**已发放**的提交数）而不是
   `GetProvenCompletedSerial()`（**已证明完成**数）。发放数大于完成数，等价于在飞提交引用的行会被提前回收，
   与 `src\ecs\support\render\WorldRenderData.h:140-142` 写明的契约（0 = 无凭据，非 0 才是可回收水位线）冲突。

同时 `MaterialRuntimeTable` 没有任何每帧回收入口：`src\ecs\systems\render\collect\RenderCollectSystem.cpp:354-355`
只驱动模板泵 `CollectRetiredTemplates()`，材质运行时侧没有对等物。

### 76.2 实现（7 文件 +152/−24，单轨，无双路径回退）

提交 `211e90cfc`。收割从「调用方就地顺带清扫」收敛为「表内一个每帧驱动的有界泵」。

| 文件 | 改动 |
|---|---|
| `src\ecs\support\material\MaterialRuntimeTable.cpp` | 新增泵 `:66-90`：`:68-71` 经 `render_data->GetGraphicsContext()->GetSSBOBufferRegistry()` 取表，`:74-75` 表为空即返回（故 `:82` 解引用 `render_data` 安全），`:82-84` `completed = render_data->IsGPUQuiescent() ? UINT64_MAX : render_data->GetProvenCompletedSerial()`，`:86-87` `completed == 0ull` 整轮跳过，`:89` `registry->CollectRetiredMaterialTextureConfigurations(completed)`；`Clear()` `:337-352` 在 `:351` 兜底驱动泵；`:57-60` 退休基准**不变**（`GetGraphicsSubmitSerial() + MaterialTextureConfigurationRetireEpochDelay`） |
| `inc\hgl\ecs\support\material\MaterialRuntimeTable.h` | `:389-394` 声明 `CollectRetiredTextureConfigurations()` 并写明水位线契约（0 = 无凭据 ⇒ 一行都不收；静默态用 `UINT64_MAX` 清场；退休基准仍是提交数，本函数只负责收割） |
| `src\ecs\systems\render\collect\RenderCollectSystem.cpp` | `:356-359` 每帧 collect 阶段驱动该泵，紧邻模板泵 `:354-355`，保证有界回收一定被推进 |
| `src\ecs\systems\render\collect\RenderCollect_Materialize.cpp` | 删除 `:500-502` 的静默门控内联清扫（原门控注释 `:495-496` 改写为移交说明 `:498-500`）；保留 `:501-502` 的 `graphics_submit_serial`、`:504-506` 的 `retire_epoch`，`:693`、`:703`、`:761` 三处 `RetireMaterialTextureConfiguration` 照旧 |
| `src\ecs\support\text\TextRenderPipeline.cpp` | 删除 `:544-546` 的等价内联清扫（原门控注释 `:540-541` 改写为移交说明 `:539-542`）；保留 `:133`、`:404` 的退休与 `:100-102`、`:543-544`、`:547-549` 的基准与 epoch 计算 |
| `src\ecs\tests\TestRetirementCredentialClock.cpp` | `:180-241` 重写 check 6 并扩为 6/6b/6c/6d：`:183-188` 断言两个源文件已不含 `CollectRetiredMaterialTextureConfigurations`；`:191-213` 用 `SegmentContains`（起锚泵函数名、止锚收割调用）分别钉住静默判定、`UINT64_MAX` 同段、`GetProvenCompletedSerial`、`completed == 0ull` 四个前提；`:217-224` 钉每帧接线与 `Clear()` 接线 |
| `src\ecs\tests\TestMaterialRuntimeTable.cpp` | `:621-657` Test 10：无设备连续三次调泵后行仍可取、行数与世代不变（`:633-644`）；`Clear()` 后再调一次并要求 `GetCount() == 0`（`:646-654`） |

不引入「水位线取不到就退回全量清扫」的双轨逻辑：无凭据即本轮不回收。
原「静默 + 发放数」组合的两个错误各自被独立钉住（`:191-201` 与 `:203-213`）。

### 76.3 四个强制点

1. **收割水位线只有一个来源，禁止手搓**：`SubmissionTracker::GetProvenCompletedSerial`
   （`src\Vulkan\VKSubmissionTracker.cpp:1232`）→ `DeviceQueue::GetProvenCompletedSerial`
   （`src\Vulkan\VKQueue.cpp:326`）→ `WorldRenderEnvironment::GetProvenCompletedSerial`
   （`src\ecs\support\render\WorldRenderEnvironment.cpp:93-96`）→ `WorldRenderData::GetProvenCompletedSerial`
   （`src\ecs\support\render\WorldRenderData.cpp:173-175`，0 = 无凭据）。有界推导成立的前提仍是
   「已证明完成数 ≤ 已发放数」：`ready_epoch = GetGraphicsSubmitSerial() + 3`（宽限量 `3u` 定义于
   `inc\hgl\graph\module\MaterialTextureReferencePool.h:17`；写入点 `MaterialRuntimeTable.cpp:57-60`、
   `RenderCollect_Materialize.cpp:504-506`、`TextRenderPipeline.cpp:100-102`）要求基准之后再**完成** 3 次提交，
   故 `completed` 达到 `ready_epoch` 时在飞引用必然已收敛。
2. **两个时钟不得互换**：退休**基准**用提交序号（写入点），收割**水位线**用已证明完成数（读取点），二者共享
   `DeviceQueue` 的同一时钟单位（`src\ecs\support\render\WorldRenderEnvironment.cpp:78-97`）才可直接比较。
   `render_submission_serial` 是帧计数且在录制尾先于 RenderSubmit 推进，自 R3-G 起禁止用于回收
   （`doc\ecs-layer-architecture-and-frame-flow.md:566`）——这正是被删除的内联清扫犯的错。
3. **两张 SSBO 注册表分域，不得混扫**：本泵取 `GraphicsContext::GetSSBOBufferRegistry()`（材质纹理配置池所在），
   与 `ModelTemplateMaterialTable.cpp` 用的 `GetGlobalSSBOBufferRegistry()` 不是同一张表。
   另因 `MaterialTextureReferencePool::Retire/RetireByEvidence` 以 `ReleaseDeferred(row_index, epoch)` 且 owner 为
   `nullptr`、`CollectRetired` 无 owner 过滤，本域**不需要** `GetWorldIdentity()` 参数（与 §74 的模板池口径不同）。
4. **证据通道刻意不接线**（见 76.5）：宁可保留「保守宽限延迟」也不引入半接的证据通道。

### 76.4 验证

**新回归是前提级而非端到端**，原因如实记录：泵需要真实注册表，`registry` 取自
`render_data->GetGraphicsContext()`，headless 时是空指针并在 `:74-75` 早退，因此 Test 10
（`src\ecs\tests\TestMaterialRuntimeTable.cpp:621-657`）钉的是「每帧被调用的泵在无世界/无注册表场景下必须
安全、幂等、不改动行状态」这一**接线前提**，它不能证明设备上的水位线推进。设备侧回收由
`TestDeferredRetirementGPU` 与 `TestRowRangeAllocationGPU` 覆盖（8 条记录附实际设备
`AMD Radeon RX 6700 XT`，两个目录两种配置各有该两条）；水位线与凭据口径本身由
`TestRetirementCredentialClock` 的源码契约钉住（6/6b/6c/6d 共 11 项断言）。

**有意的 pin 改写**（不是回归被削弱）：check 6 原钉「物化路径在静默点就地收割」，该口径即被修复的缺陷本身，
现改为钉「就地收割已消失 + 泵按水位线收割 + 每帧接线」；新增 6d（`:226-241`）把「证据通道未接线」这一决定
固化成回归门槛，防止后来者半接。

**矩阵取证**：三段执行，**合计 54 条记录**（14 个测试名），全部 exit 0 且 Passed，FAIL=0、SKIP=0：

| 段 | 目录 × 配置 | 记录 |
|---|---|---|
| 1 | build-bridge × Debug / Release（13 项目标） | 26 |
| 2 | build × Debug / Release（12 项目标） | 24 |
| 3 | 两目录 × 两配置的 `TestMaterialRuntimeTable` | 4 |

矩阵前单跑：`build` × Debug 的 5 个直接受影响测试（`TestRetirementCredentialClock`、`TestMaterialRuntimeTable`、
`TestTextureRetirement`、`TestTextureRowEvidenceRetire`、`TestMaterialDataReferenceSet`）均 exit 0。

**分三段的原因（`build` 目录首轮整段无记录）**：`TestDebugBridgeLifecycle` 的工程存在，但
`build\ULRE.slnx` 不引用它（`Select-String` 命中 0，`build-bridge\ULRE.slnx` 命中 2；VS 18 2026 生成器只写
`slnx`），`cmake --build build --target TestDebugBridgeLifecycle` 报 `MSB1009`。而脚本用**一次** `cmake --build`
传全部目标（`scripts\ci\run-evidence-matrix.ps1:222`），一个目标不可解析即整段构建失败并 `continue`，
该目录一条测试都不记录；`-Parallel` 合并片段时又不校验子进程退出码（§74.4 已记录同类风险），首轮只落出
build-bridge 的 26 条。修复办法是按目录拆段重跑并**逐目录核对条数**（26/24/4），而不是只看合并总数。
该目标只在 build-bridge 注册，因此第 2 段 `-Targets` 中排除它，属合法拆分而非漏测。

**被排除的记录**：`TestDebugBridgeLifecycle` 在 `build` 目录（`ULRE_ENABLE_DEBUG_BRIDGE=OFF`，`ctest -N` 计数 0），
按 `scripts\ci\check-resource-task-evidence.ps1:516-524` 的「声明的测试名必须在该目录 CTest 清单内」规则不作为
该目录证据；脚本片段里的 `config` / `log` 字段非本仓证据契约字段，写入前已剔除。
多配置 VS 构建目录下 ctest 必须带 `-C <config>`，否则 exit 8 `***Not Run`；源码契约类测试要求 cwd 为仓库根，
由 CTest 的 `WORKING_DIRECTORY` 保证。

**前置链的一处口径偏差**：门禁对「声明了 `commit` 字段的前置」只校验该提交主题是否以任务 id 开头
（`scripts\ci\check-resource-task-evidence.ps1:459-482`），走该分支时**不再**递归校验该任务的证据 JSON。
前置 `rh5-material-runtime` 的提交 `453febd00…` 用的是当时的 tag 式主题约定
（`fix(bindless): … [rh5-material-runtime]`），不以任务 id 开头，因此本节点证据里该条目**不声明 `commit`**，
改走门禁注释所声明的首选通道——递归校验 `scripts\ci\evidence\rh5-material-runtime.json`（单独运行该门禁为 PASS）。
其余三条前置（`rh2-retirement-pump`、`rh5-bindless-slots`、`rh6-coverage-gate`）主题均以任务 id 开头，照旧带 `commit`。
偏差已写入证据 `note` 字段，不改门禁规则、不用空提交伪造主题前缀。

### 76.5 范围收敛与未闭环

- **证据通道刻意未接线**：`RetireMaterialTextureConfigurationByEvidence` 取 `epoch = touch_serial` 且**无宽限**，
  `UnknownTouchSerial` 时返回 false；而 `NoteMaterialTextureConfigurationReferenced` 在生产路径**零调用者**。
  写时登记也不成立——配置行会被**未来**的提交读取，按写入点记账会让行永久不可回收（泄漏）。
  正确顺序是先补「按提交记账」再接证据通道，本节点保留 `GetGraphicsSubmitSerial() + 宽限` 的保守估计，
  并以 `TestRetirementCredentialClock.cpp:226-241` 的 pin 钉住边界；三件套 API 的存在性回归仍在
  `src\ecs\tests\TestTextureRowEvidenceRetire.cpp:301-345`。
- **行身份仍是裸 `uint32` + 世代**：`inc\hgl\ecs\support\material\MaterialRuntimeTable.h:82`、`:229`
  （0 = 死行、正奇数 = 活、复用时 `+= 2`），`Get(id)` 不校验世代 ⇒ 陈旧 ID 静默换主（现状契约，
  `src\ecs\tests\TestMaterialRuntimeTable.cpp:520-575` Test 8 钉死），亦无域/设备隔离。
  该残留由本节点**如实记录但不改语义**，闭合在 `rh7-material-data-retire` 与 `rh7-unpin-gate`。
- **refcount 归零 ≠ GPU 可复用**：`Release`（`:170`，`RecycleRow` 于 `:185`）与 `RecycleRow`（`:92`，
  内部 `RetireRowTextureConfiguration` 于 `:96`）只做 CPU 侧记账，本节点未改；改的只是到期行的**收割驱动**。
- **不承诺热卸载**，只承诺有界回收与关闭期收敛（`Clear()` `:337-351`）。
- **全量构建不作为放行依据**：仓库存在与本节点无关的既有破损（`sndfile.lib`、`WasmCScriptHost_codegen` MSB8066、
  `TestCaptureGroup` 未解析符号），因此以「改动文件所在的可构建子集 + 矩阵逐条记录」为准。
- `rh7-*` 其余退休节点（material-data、custom、sampler、target、program、pass、font、shader-resource-view）
  与依赖全部 15 个 retire 节点的 `rh7-unpin-gate` 未开工；
  调用点真实性已由 §80.2 复核：`RenderPass::DrainDeferredPipelines()` 生产 0 处、测试 1 处
  （`src\ecs\tests\TestResourceTelemetryProductionLifetime.cpp:945`），帧边界语义核实归 `rh7-pass-reality-audit`。

## 77 rh7-material-data-retire：全局 SSBO 内容行池改走每帧有界退休泵

### 77.1 缺口

「材质数据」在今天的引擎里**已不是专用行池**：材质数据块（`PBRSurface` / `EmissiveSurface` /
`PBRAdvancedSurface`）通过 `GlobalSSBORowRangeLease` 向全局 SSBO 注册表**租**连续内容行；原
`MaterialData` 组件行池因 GPU 从不读取而早已退役（`inc\hgl\graph\ssbo\SSBOTypes.h:22-27`）。
因此本节点的整改对象是**内容行池的到期收割驱动**，不是一个独立池。三层缺陷：

1. **归还即永久 pin**。租约 `Release()` 走 `ReleaseRowRange(type, first, count)`，**不带 epoch**，
   注册表把整段按 `UINT64_MAX` 挂起（`inc\hgl\graph\module\GlobalSSBOBufferRegistry.h:985-998` 写明的
   既有契约），只有关闭闸门开启后 `CollectRetiredRowPools(UINT64_MAX)` 才一次性回收。
2. **运行期没有泵**。`src\ecs\systems\render\collect\RenderCollectSystem.cpp` 每帧只驱动模板泵
   （`:354-355`）与 §76 的纹理配置泵（`:358-359`），内容行池没有对等入口——连续渲染循环里挂起项
   只增不减，与 §74（模板池）、§76（配置池）同一缺陷类。
3. **失败路径同样无凭据**。资产层只有 1 参 `MarkFailed(const char*)`（`inc\hgl\graph\asset\MaterialDataBlockAsset.h:162`），
   解析失败时归还已占区间只能走上述永久 pin 通道。

### 77.2 实现（7 文件 +362/−1，单轨，无双路径回退）

提交 `3774db0ec`。原语加在注册表与资产层，收割收敛为「每帧一个有界泵」，**不打开退休闸门**。

| 文件 | 改动 |
|---|---|
| `inc\hgl\graph\module\GlobalSSBOBufferRegistry.h` | `:46` 宽限常量 `MaterialDataRowRetireEpochDelay = 3ull`；`:54-57` `MaterialDataRowRetireEpoch()` 三元式 `(submit_serial > 0ull) ? serial + delay : UINT64_MAX`；`:574-580` `RetireRowRangeBounded()`（`0` 与 `UINT64_MAX` 一律钳为 `UINT64_MAX`）；`:332` `CollectRetiredRowPools` 声明；`:645-672` `IsRowLive()`（就绪 / 容量 / 活跃三关，并注明**无世代位**）；`:985-998` 租约契约与差异说明；`:1000-1012` `RetireBounded()`（`:1002-1003` 对 `!registry`/`InvalidRowID`/`count==0` 返回 false，`:1005-1006` 注册表拒绝时直接返回**不清字段**，`:1008-1010` 仅在受理后清空） |
| `inc\hgl\graph\asset\MaterialDataBlockAsset.h` | `:171` 带提交序号的 2 参 `MarkFailed` 重载、`:195` `RetireRows(submit_serial)`；`:162` 原 1 参签名保留不动（六个解析期调用点无需改写） |
| `src\SceneGraph\asset\MaterialDataBlockAsset.cpp` | `:64-67` 1 参重载以 `serial = 0` 委托 ⇒ 与旧 `Release()` **逐字节等价**；`:69-86` 2 参实现：`:81-82` 无有效租约直接返回，`:84` 有界退休，`:85` 被拒才退回 `Release()`；`:88-101` `RetireRows`：`:91-92` 未上传（无 GPU 层）视为成功，`:94-95` 受理即成功，`:98-99` 被拒记错误并保留租约 |
| `inc\hgl\ecs\support\render\WorldRenderData.h` | `:145-163` 泵文档块（水位线契约、0 = 无凭据、永久 pin 不在本泵范围内），`:164` 声明 `CollectRetiredSSBORowPools(uint32_t max_rows)`，`:166-168` owner 域限制说明 |
| `src\ecs\support\render\WorldRenderData.cpp` | `:179-197` 泵体：`:181-183` 无 `GraphicsContext` ⇒ 0，`:185-188` 取 **`GetGlobalSSBOBufferRegistry()`**（注释明确不是纹理配置池那张表）且为空 ⇒ 0，`:190-191` 说明 `UINT64_MAX` 永久 pin 天然落选、仍由关闭期收敛，`:192-194` `GetProvenCompletedSerial() == 0ull` ⇒ 一列不收，`:196` `registry->CollectRetiredRowPools(watermark, max_rows)` |
| `src\ecs\systems\render\collect\RenderCollectSystem.cpp` | `:363` 每帧 collect 阶段驱动本泵，与 `:354-355` 模板泵、`:358-359` 配置泵并列；**不**在 `WorldRenderRunner` 驱动 |
| `src\ecs\tests\TestGlobalSSBORowRange.cpp` | `:441-489` 新增免设备回归 `TestBoundedRetireFailClosed()`（`kChecks[]` 注册 `:959`，条目 `:921-931`、`kCount` `:934`）；`:772-861` §77 源码契约块共 11 项新检查 |

`src\SceneGraph\module\GlobalSSBOBufferRegistry.cpp` 与 `src\Vulkan\buffer\ActiveRowPool.cpp` **只读未改**：
泵能力早已存在（`GlobalSSBOBufferRegistry.cpp:727-753` 遍历 `GlobalSSBOTypeCount`，`:287`/`:319` 以
`&retire_gate` 为 owner 登记挂起项；`ActiveRowPool.cpp:800-848` 的 `CollectRecyclable` 以
`pending.owner != owner || pending.ready_epoch > completed_epoch` 过滤），缺的只是运行期驱动与带凭据的归还口。

### 77.3 四个强制点

1. **收割只认一个凭据**：`WorldRenderData::GetProvenCompletedSerial()`（`src\ecs\support\render\WorldRenderData.cpp:174-177`
   转环境层）。链路 `DeviceQueue::GetProvenCompletedSerial`（`src\Vulkan\VKQueue.cpp:326`）←
   `VKSubmissionTracker`（`src\Vulkan\VKSubmissionTracker.cpp:1232`）。`0` = 无凭据 ⇒ 整轮跳过，
   不退回「全量清扫」。
2. **三个时钟不可互换**：退休**基准**用 `GetGraphicsSubmitSerial()`，收割**水位线**用
   `GetProvenCompletedSerial()`，二者共享 `DeviceQueue` 的同一 `tracker` + `instance_id`
   （`src\Vulkan\VKQueue.cpp:318-333`）故可直接比较；帧计数 `GetRenderSubmissionSerial`
   （`inc\hgl\ecs\support\render\WorldRenderData.h:135`，访问器体 `src\ecs\support\render\WorldRenderData.cpp:159-161`）
   自 R3-G 起**禁止**作回收凭据，禁令同时写在 `WorldRenderData.h:138` 与
   `inc\hgl\vk\buffer\ActiveRowPool.h:286-287`（该节只允许提交序号或 `IsGPUQuiescent()` 证明的 `UINT64_MAX`）。
3. **两张 SSBO 注册表分域，不得混扫**：`GraphicsContext::GetSSBOBufferRegistry()`（`inc\hgl\graph\core\GraphicsContext.h:333`，
   纹理配置池，§76）与 `GetGlobalSSBOBufferRegistry()`（`:334`，内容行池，本节点）是两张表，
   `GetManager<>` 模板特化并列于 `:510-520`；本泵只取后者。
4. **有界调度不碰闸门**：`ActiveRowPool::ReleaseRun`（`src\Vulkan\buffer\ActiveRowPool.cpp:436-547`）的
   全部前置校验（容量 `:438-445`、预留行 `:449-454`、逐行 `IsActive`/`IsPendingRelease` 原子循环 `:459-471`）
   **在任何 epoch 分支之前**；有限分支 `:474-501` 逐行 `ReleaseDeferred(id, ready_epoch, retire_gate)`
   且**不记** `NoteRetireRefusal`（设计意图写在 `:500` 的注释）；`:505-528` 的 `UINT64_MAX` 分支才记
   `NoteRetireRefusal("ActiveRowPool::ReleaseRun")`（`:525`）。有界排期与闸门开闭无关，本节点因此
   **不需要**打开 `RetireAllowed`。

### 77.4 验证

**新回归是前提级而非端到端**，原因如实记录：`GlobalSSBOBufferRegistry` 只有
`GlobalSSBOBufferRegistry(GraphicsContext*)` 一个构造函数，无设备环境无法构造，因此
`RetireRowRangeBounded()` / `IsRowLive()` 的**行为**由 11 项源码契约钉住，能真跑的只有免设备的
`TestBoundedRetireFailClosed()`（`src\ecs\tests\TestGlobalSSBORowRange.cpp:441-489`）：`:444-452` 断言
`serial=0 ⇒ UINT64_MAX` 与有限序号单调、`:454-461` 断言空租约与已归还租约返回 false 且幂等、
`:463-486` 用未构建的行池断言 `ReleaseRun` 整段被拒且**不伪造**在途记录
（`GetPendingReleaseCount() == 0` 且 `GetRefusedRetirementCount() == 0`），随后 `CollectRecyclable`
返回 0 且行状态不变。设备侧回收由 `TestDeferredRetirementGPU` 与 `TestRowRangeAllocationGPU` 覆盖
（4 个目录×配置组合均记录实际设备 `AMD Radeon RX 6700 XT`）。

§77 源码契约块（`:772-861`）11 项检查与锚点：

| 检查 | 钉住内容 | 锚点 |
|---|---|---|
| `epoch_fails_closed` | 无凭据换算成 `UINT64_MAX` | `GlobalSSBOBufferRegistry.h:46`、`:54-57` |
| `bounded_entry_clamps_epoch` | 有界入口把 `0` / `UINT64_MAX` 钳位 | `:574-580` |
| `bounded_lease_clears_only_on_accept` | 租约只在受理后清空 | `:1000-1012` |
| `row_live_validates_pool` | 三关校验 + 无世代位声明 | `:645-672` |
| `failed_without_credential_still_pins` | 1 参 `MarkFailed` 仍以 `serial = 0` 委托 | `src\SceneGraph\asset\MaterialDataBlockAsset.cpp:64-67` |
| `failed_with_credential_retires_bounded` | 2 参 `MarkFailed` 优先有界退休、被拒退回 `Release()` | 同文件 `:69-86` |
| `retire_rows_without_lease_is_success` | 未上传不算失败 | 同文件 `:88-101` |
| `pump_uses_proven_watermark` | 泵体含 `GetProvenCompletedSerial()`、**不含** `GetGraphicsSubmitSerial()`、按 `(watermark, max_rows)` 收割 | `src\ecs\support\render\WorldRenderData.cpp:179-197` |
| `pump_zero_watermark_collects_nothing` | 无凭据早退且早退在收割之前 | `:192-194` 与 `:196` |
| `pump_driven_by_collect_system` | 每帧接线 | `src\ecs\systems\render\collect\RenderCollectSystem.cpp:352-366` |
| `runner_never_pumps_row_pools` | 接线点唯一，runner 不重复驱动 | `src\ecs\support\render\WorldRenderRunner.cpp` |

**矩阵取证**：两段执行，**合计 54 条记录**（14 个测试名），全部 exit 0 且 Passed，FAIL=0、SKIP=0：

| 段 | 目录 × 配置 | 记录 |
|---|---|---|
| 1 | `build` × Debug / Release（13 项目标） | 26 |
| 2 | `build-bridge` × Debug / Release（14 项目标） | 28 |

矩阵前单跑：Debug 回归集 6/6 通过（含 `TestGlobalSSBORowRange`、`TestRetirementCredentialClock`、
`TestDeferredRetirementGPU`）。

**拆两段的原因与首轮失败**：先试单段 `-Parallel` 失败——`scripts\ci\run-evidence-matrix.ps1:95-110`
用 `Start-Process -ArgumentList` 转发参数时**不加引号**，`-Device "AMD Radeon RX 6700 XT"` 被子进程
拆成多余位置参数，子进程无输出；而合并步骤（`:114-124`）只在**片段文件缺失**时 `Add-Fail`，
不校验子进程退出码（§74.4、§76.4 已记录同类风险），故首轮只报「片段缺失」。改为按目录各起一段
后台执行，并**逐目录核对条数**（26/28）而非只看合并总数。

**两条如实记录但不改判的口径**：（a）`build` 段自带一条 WARN「改动公共头
（`inc\hgl\ecs\support\render\WorldRenderData.h`）必须有 build-bridge 测试证据，但本次 `-Dirs` 未含
build-bridge」——这是按目录拆段的必然产物，`build-bridge` 段 WARN=0 且证据齐全（28 条），
门禁脚本无针对 `warnings` 字段的判据；（b）`TestDebugBridgeLifecycle` 只在 `build-bridge` 注册
（`build\ULRE.slnx` 不引用该工程），故两目录条目数不同，属合法拆分而非漏测。
脚本片段里的 `config` / `log` 字段非本仓证据契约字段，写入前已剔除。

**前置链通道选择**：门禁对声明了 `commit` 字段的前置只校验提交存在、为 HEAD 祖先、主题以任务 id
开头（`scripts\ci\check-resource-task-evidence.ps1:459-482`），走该分支时不再递归校验证据 JSON
（`:483-510`）。四条前置中 `rh2-retirement-pump`、`rh6-coverage-gate` 的提交主题以任务 id 开头，带
`commit`；`rh5-material-runtime`（`453febd00`）与 `rh5-range-allocations` 用早期 tag 式主题约定，
**不声明** `commit`，改走 `note` 通道说明口径，不改门禁规则、不用空提交伪造前缀。

### 77.5 范围收敛与未闭环

- **零生产调用者是本步的刻意结论**：材质数据块是**注册表寿命**资产，
  `MaterialDataBlockRegistry` 运行期不驱逐条目（`inc\hgl\graph\asset\MaterialDataBlockRegistry.h:145-155`
  的 `Clear()` 走 `RetireAllowed("MaterialDataBlockRegistry::Clear")`，闸门未开时 `DetachAll()` 并计入
  `GetRetainedCount()`，`:158`），因此新增的资产级 2 参 `MarkFailed` / `RetireRows` 本节点没有生产调用点。
  实质修复是**每帧泵本身**：既有租约的 `Release()` 永久 pin 仍由关闭路径收敛，新入口留给按资产驱逐的后续节点。
  不伪造一个会改变关闭语义的调用点，也不为凑接线打开退休闸门。
- **钳位的代价如实记录**：`RetireRowRangeBounded()` 把无效阈值（`0` / `UINT64_MAX`）钳成永久 pin 并
  在受理时返回 `true`，调用方**无法**从返回值区分「按有界退休受理」与「按永久 pin 受理」。
  理由：阈值 0 会被任何水位线立刻越过，等于未证明静默就回收；宁可退化得更保守。
- **泵的 owner 域有边界**：`CollectRetiredRowPools` 只排空以 `&retire_gate` 为 owner 的挂起项
  （`src\SceneGraph\module\GlobalSSBOBufferRegistry.cpp:287`/`:319` 登记，
  `src\Vulkan\buffer\ActiveRowPool.cpp:812` 过滤），因此覆盖注册表域内**全部**内容行池
  （含 `src\ecs\support\material\GeometryRetirement.cpp:118`、`:228-229` 的几何有界 pin），
  但**不能**排空以 `GetWorldIdentity()` 为 owner 的模板域 pin（§74 泵）与另一张注册表的 §76 纹理配置行。
  三条泵并列且互不覆盖，没有一条万能泵。
- **与 §76 的一处刻意差异**：本泵**不加** `IsGPUQuiescent() ? UINT64_MAX` 分支。因为
  `GlobalSSBOBufferRegistry::CollectRetiredRowPools` 在 `completed_epoch == UINT64_MAX` 时会调用
  `retire_gate.RetireAllowed(...)`（`src\SceneGraph\module\GlobalSSBOBufferRegistry.cpp:734`），
  每帧走该分支会**虚增拒绝台账**（把「运行期不收」伪装成「退休被拒」），污染关闭报告；
  全量排空仍归关闭路径。
- **一处测试口径修正**：`TestBoundedRetireFailClosed` 中「无闸门」那一例被拒，根因是池未构建/未就绪
  （`ReleaseRun` 的原子前置校验先失败），**不是**「缺闸门」；池已挂退休闸门但非就绪时同样整段拒绝。
  早期描述已按此更正。
- **`+3` 提交宽限的可信性前提**：有界推导成立要求「已证明完成数 ≤ 已发放数」，而 `ready_epoch`
  取基准之后再完成 3 次提交；两口径同源已由 `src\Vulkan\VKQueue.cpp:318-333` 与
  `src\Vulkan\VKSubmissionTracker.cpp:1232` 核对，故有限 epoch 可与水位线直接比较。
- **行身份仍是裸 `uint32`，无世代位**：`IsRowLive()` 只能给「此刻该槽位是否在用」的瞬时答案，
  同址复用不可区分（声明见 `inc\hgl\graph\module\GlobalSSBOBufferRegistry.h:645-672`），
  透传 ABA 免疫需 `rh7-unpin-gate`；另
  `src\ecs\support\material\ModelTemplateBuilder.cpp:682-685` 以 `GetGraphicsSubmitSerial() + delay` 退休
  但**未加** `submit_serial > 0` 守卫（序号为 0 时阈值仍是有限的 3，属 fail-open 残留；该站点的退休基准
  由 `src\ecs\tests\TestRetirementCredentialClock.cpp:258` 钉住），同样移交 `rh7-unpin-gate`。
- **按提交记账的证据通道仍缺**：本节点提供的是「带凭据的有界退休」入口，不是「按提交读取记账」，
  §76 遗留的 `Note…Referenced` 零调用者问题不在本步范围内。
- **不承诺热卸载**，只承诺有界回收与关闭期收敛。
- **全量构建不作为放行依据**：仓库存在与本节点无关的既有破损（`sndfile.lib`、
  `WasmCScriptHost_codegen` MSB8066、`TestCaptureGroup` 未解析符号），以「改动文件所在的可构建子集 +
  矩阵逐条记录」为准。
- `rh7-*` 其余退休节点（custom、program、pass、font、sampler、target）与依赖全部 15 个 retire 节点的
  `rh7-unpin-gate` 未开工；`RenderPass::DrainDeferredPipelines()`（`src\Vulkan\VKRenderPass.cpp:388`）
  的调用点是否都是真帧边界，仍待 `rh7-pass-retire` 核实。


## 78 rh7-custom-retire：逐实例自定义数据行补所有权台账与带提交凭据的有界退休

### 78.1 缺口

`InstanceCustomDataPool`（每实例 `custom_color`，`inc\hgl\graph\ssbo\InstanceCustomData.h:40-46`）是全局 SSBO 里
**发出去就不管**的那一类行。rh5 只补了 RAII 租约与发布前可用性校验，把「谁持有、何时退休、怎么回收」整块留给本节点。
三层缺陷：

1. **行号没有所有者**。组件里的 `custom_data_index` 是裸可写字段，属于 `PrimitiveTopologyLedger.h` 登记的
   「不可拦截写者」：发放后没有任何表记录这一行属于哪个实体。实体死亡只有两种结局——没人归还 ⇒ 16384 行长跑必满；
   随手 `Release()` ⇒ 无凭据回收 ⇒ 在飞帧读到别人的行。
2. **退休没有带凭据的入口**。注册表两条发放口 `AcquireCustomDataRow()`（`:638` 声明、`:1097` 内联体）与
`Acquire(type)`（`:389`）的归还都落回**不带 epoch** 的 `ReleaseRowRange()`（`:574`）⇒ 整段按 `UINT64_MAX` 永久 pin。
   §77 的每帧泵只收割「已排到有限世代」的挂起项，永久 pin 天然落选，所以该池在运行期**一行都不回收**。
3. **世界侧没有登记点，测试夹具也缺第 3 类池**。材质/几何/模板各有表持有租约，`WorldRenderData` 里没有自定义行的归属容器；
   免设备夹具 `InitializeHostBackedForTest` 只建 2 类池（`src\SceneGraph\module\GlobalSSBOBufferRegistry.cpp:277-279`）
   且第 2 段循环未挂退休闸门，测试侧无法验证 pin 语义（`src\ecs\tests\TestWireContractGPU.cpp:910` 的注释此前正写着「只建 2 类池」）。

### 78.2 实现（7 文件 +503/−3，单轨，无双路径回退）

提交 `eadd040fc`。退休原语加在注册表、所有权加在世界私有的新台账，**不新增第二条泵**、**不开退休闸门**、
**不接生产启用点**。

| 文件 | 改动 |
|---|---|
| `inc\hgl\graph\module\GlobalSSBOBufferRegistry.h` | `:66` `CustomDataRowRetireEpochDelay = MaterialDataRowRetireEpochDelay`（与 §77 材质行共用同一调参点，不新造第二个常量）；`:74-76` `CustomDataRowRetireEpoch()` 三元式 `(serial > 0ull) ? serial + delay : UINT64_MAX`；`:682-689` `RetireCustomDataRow(row, submit_serial)`——先过 `IsCustomDataRowUsable(row)`（`:648`）再走带凭据的有界归还，供**只有裸行号**的发布路径使用；`:638`/`:1097` 发放口与 `:648` 只读查询未改 |
| `inc\hgl\ecs\support\storage\InstanceCustomDataRowTable.h` | **新增** 158 行、纯头文件、`hgl::ecs` 内的 `class InstanceCustomDataRowTable:40`；表项 `hgl::UnorderedMap<EntityID, graph::GlobalSSBORowRangeLease> rows`（租约 move-only，`CMCore\inc\hgl\type\ValueArray.h:29` 的 `is_trivially_copyable` 约束装不下，故必须是映射）；`Acquire():50-77` 幂等取得（命中即回既有行；实体非法/无注册表/租约无效 ⇒ `ssbo::kInstanceCustomDataNone`；`rows.Add` 失败 ⇒ `ReleaseRowRange(InstanceCustomDataPool, row, 1u)` + `GLogError`，**绝不留无主行**）；`RowOf():82-85`、`IsOwned():88`、`GetOwnedCount():90`；`Retire():103-123`；`ClearAll():134-153`；`:34-38` 如实记录现状：两条 `custom_data_addr` 链路已通，缺的是**生产取得调用者**，故启用期前 `custom_data_index` 仍恒 0 |
| `inc\hgl\ecs\support\render\WorldRenderData.h` | `:28` 前向声明、`:41` 组成说明、`:73-74` `AutoDelete<InstanceCustomDataRowTable> instance_custom_data_row_table`；`:151-171` 公共入口 `AcquireEntityCustomDataRow():163`、`EntityCustomDataRow():168`、`GetCustomDataRowOwnedCount():171`；`:194-198` owner 域限制补一句「自定义行走注册表域排期 ⇒ 由 §77 那条泵回收」；`:220` 私有助手 `EditGlobalSSBORegistry()` |
| `src\ecs\support\render\WorldRenderData.cpp` | `:5` include、`:24` 构造即建表；`:62-63` 世界清理 `ClearAll(EditGlobalSSBORegistry(), GetGraphicsSubmitSerial())`；`:85-86` `DestroyEntityData()` 内的**唯一归还点**；`:89-93` 注册表解析（无上下文/无注册表 ⇒ nullptr）；`:95-98`/`:104-107`/`:111-113` 三个入口，无表时一律回哨兵或 0 |
| `src\SceneGraph\module\GlobalSSBOBufferRegistry.cpp` | `:277-279` 夹具 `types[]` 由 2 类池扩到 3 类（补 `InstanceCustomDataPool`）；`:291`/`:323` 两段循环统一 `pool->SetRetireGate(&retire_gate)`，使免设备夹具也处于真实 pin 模式。真机 `init_pools` 早已含该池（`:46` 16384 行、`reserve_rows = 1` 即行 0 只作哨兵），`:407` 地址链未动 |
| `src\ecs\tests\TestGlobalSSBORowRange.cpp` | `:550-667` 免设备行为回归 `TestCustomDataRowRetire()`（42 项断言）；`:676-751` `TestCustomDataRowRetireContracts()`（21 项源码契约）；`:1176-1177` 直接注册进 `main()`，不涉任何检查项计数常量 |
| `src\ecs\tests\TestWireContractGPU.cpp` | `:910` 注释「只建 2 类池」改为「3 类池」，与夹具实现一致（防止后人照错注释把第 3 类池删回去） |

`inc\hgl\vk\buffer\ActiveRowPool.h` 与 §77 的泵 `WorldRenderData::CollectRetiredSSBORowPools`
（`src\ecs\support\render\WorldRenderData.cpp:220`）**只读未改**：收割能力早已按 `GlobalSSBOTypeCount` 全池遍历，
缺的只是「带凭据排阈值」与「谁拥有这一行」。

### 78.3 四个强制点

1. **「无凭据」分两种结局，测试必须先把夹具钉在 pin 模式**。`ActiveRowPool::Release(RowID, ready_epoch = UINT64_MAX)`
   （`inc\hgl\vk\buffer\ActiveRowPool.h:189-200` 声明与注释，实现 `src\Vulkan\buffer\ActiveRowPool.cpp:286`）在 `UINT64_MAX` 下**并非总是挂起**：处于 pin 模式
   （`IsRetirePinning():250` ⇔ `retire_gate && !retire_gate->IsGPURetireOpen()`）才转 pending，**否则立即归还**。
   所以「serial = 0 ⇒ 永久 pin」只在闸门关闭时成立。夹具据此显式 `SetGPURetireOpen(false)`（`:592`）并断言
   `IsRetirePinning()`（`:593`），测毕 `:664` 复原。有限 epoch 的排期与闸门开闭无关（§77.3 第 4 点），带凭据路径在生产语义上稳定。
2. **退休基准只取提交序号，凭据链路唯一**：`GetGraphicsSubmitSerial()`
   （`src\ecs\support\render\WorldRenderData.cpp:210-213` → `WorldRenderEnvironment.cpp:87-91` → `VKQueue.cpp:321-324` →
   `VKSubmissionTracker.cpp:1223`）；**收割水位线**仍只取 `GetProvenCompletedSerial()`（`VKQueue.cpp:326` → `VKSubmissionTracker.cpp:1232`，§77）。两个号码只差几行，混用即静默失真。
   帧计数 `GetRenderSubmissionSerial` 由源码钉排除：台账全文（`:723`）、`DestroyEntityData` 段（`:737`）、
   `Clear()` 段（`:740`）。这里刻意用「分段排除」而不是全文排除——`WorldRenderData.cpp` 本来就有
   `GetRenderSubmissionSerial()` 的实现（`:200-202`），全文断言是错的。
3. **被拒也要摘账，且不留无主行**：`Retire()`（`:103-123`）先 `RetireBounded(CustomDataRowRetireEpoch(serial))`，
   未被受理则 `lease->Release()`（宁可 pin 不可 UAF），随后**无条件** `rows.DeleteByKey(id)`（悬账 = 同一行被两个实体同时宣称拥有）；
   返回值是 `accepted && submit_serial > 0ull`——即 serial = 0 时即便排期成功也报 false（那是 pin，不是退休）。
   注册表在 `RetireBounded` 拒绝时**不清空**租约（§77.2 记过的契约），这正是必须显式 `Release()` 的原因。
4. **两条发放口分工，不得混用**：租约路径（`AcquireCustomDataRow()` → 台账）用于「实体持有行」；
   `RetireCustomDataRow(row, serial)`（`:682-689`）用于「只有裸行号的发布路径」。同一行既经租约 `RetireBounded`
   又经裸行号退休就是二次归还，`ReleaseRun` 的逐行 `IsActive`/`IsPendingRelease` 前置校验会整段拒绝并记
   `NoteRetireRefusal`（§77.3 第 4 点）。台账**刻意不调用** `RetireCustomDataRow`；该入口在测试里由
   `registry->Acquire(InstanceCustomDataPool)` 取裸行单独验证（`:636`-`:649`），避免与租约所有权重叠。

### 78.4 验证

**新增测试是前提级验证，不是端到端**。台账存**租约**而非行号，且 `InstanceCustomDataRowTable.h` 是纯头文件——
既没有可跨 DLL 桥接导出的符号，也无法在 `build-bridge` 里被另一侧链接断言，因此台账语义由 21 项源码契约钉住；
能真跑的行为回归走免设备 host-backed 夹具，不依赖 `VkDevice`。

行为回归 `TestCustomDataRowRetire()`（`:550-667`，42 项断言）覆盖：

| 锚点 | 场景 |
|---|---|
| `:555-559` | 换算 fail-closed（serial 0 ⇒ `UINT64_MAX`）、单调递增、与材质行共用同一常量 |
| `:566-570` | 无注册表时五个入口全部返回哨兵/false/0（不发放假成功） |
| `:592-603` | 夹具处于 pin 模式；发号可用（行 0 只作哨兵）；`Acquire` 对同一实体幂等 |
| `:609-612` | **无凭据退休**：报 false、条目摘除、挂起数 +1、有限水位收不到（永久 pin 不被误收） |
| `:621-627` | **带凭据退休**：受理、立即摘账、进入挂起、`epoch − 1` 不收、`epoch` 收 1 行、挂起数回落 |
| `:631` | 回收后的行号能被另一实体复用（证明真归还，不是记账游戏） |
| `:636-649` | 裸行号直连退休全链：拒绝哨兵与越界行、受理有效行、水位前后对照、回收后不再是活跃行 |
| `:655-659` | `ClearAll` 返回**清理前**条数、空表返回 0，其排期同样由泵按水位放行 |
| `:663` | 哨兵行永不可用 |

源码契约 `TestCustomDataRowRetireContracts()`（`:676-751`，21 项）钉住的口径：

| 检查 | 钉住内容 | 测试行 |
|---|---|---|
| 注册表入口 | `RetireCustomDataRow(row, submit_serial)` 与 `CustomDataRowRetireEpoch(serial)` 必须公开存在 | `:695`、`:697` |
| 走有界原语 | 退休入口体内必须用换算后的阈值（不得回落到无 epoch 的 `ReleaseRowRange`） | `:699-700` |
| 钳位口径 | `RetireRowRangeBounded` 段必须把 `UINT64_MAX` 当永久 pin（复用 §77 的 fail-closed，不重复实现） | `:702` |
| 台账阈值 | `Retire()` 段只由提交序号换算阈值 | `:708-709` |
| 被拒即归还 | `Retire()` 段必须含 `lease->Release()` | `:711` |
| 必然摘账 | `Retire()` 段必须含 `rows.DeleteByKey(id)` | `:714` |
| 清空语义 | `ClearAll` 段必须 `rows.Clear()` | `:717` |
| 不缓存注册表 | 全文不得出现 `GlobalSSBOBufferRegistry *registry;` 成员（生命周期归图模块） | `:720` |
| 禁帧计数 | 台账全文不得出现 `GetRenderSubmissionSerial` | `:723` |
| 单行只用租约口 | 台账全文不得出现 `AcquireRowRange(` | `:725` |
| 世界侧接线 | 三处调用都以 `EditGlobalSSBORegistry()` 为参（获取/死亡退休/清理排空） | `:729`、`:731`、`:733` |
| 凭据来源 | 世界侧含 `GetGraphicsSubmitSerial()` | `:735` |
| 两处不用帧计数 | `DestroyEntityData` 段与 `Clear()` 段分段排除 `GetRenderSubmissionSerial` | `:737`、`:740` |
| 泵入口唯一 | 世界侧不得出现 `CollectCustom`（复用 §77 那条泵） | `:743` |
| 不开闸门 | 世界侧不得出现 `SetRetireGate`（闸门归注册表/真机路径） | `:745` |
| 单一定点台账 | `WorldRenderData.h` 必须持有 `InstanceCustomDataRowTable` | `:747` |

**矩阵取证**：`scripts\ci\run-evidence-matrix.ps1` 按目录分两段执行，实现提交 `eadd040fc` 为 `-Commit`，
7 个声明源全部通过预检（HEAD 祖先、逐源有改动、无未提交漂移）。先按 5 项核心测试跑通一轮（两目录各 10 条，全绿），
再以完整集合重放取证并采用重放结果：

| 目录 | 配置 | 目标构建 | 主目标重放 | 测试记录 | FAIL | SKIP |
|---|---|---|---|---|---|---|
| `build` | Debug / Release | exit 0 / exit 0 | exit 0 | 8 + 8 = 16 | 0 | 0 |
| `build-bridge` | Debug / Release | exit 0 / exit 0 | exit 0 | 9 + 9 = 18 | 0 | 0 |

合计 34 条测试记录，全部 `exit_code = 0`、`passed = true`、无 skip；GPU 相关项记录实际设备
`AMD Radeon RX 6700 XT`。测试集：`TestGlobalSSBORowRange`（本节点新回归所在）、`TestWireContractGPU`（夹具口径注释）、
`TestTemplateBindingIdentity`、`TestModelTemplateHandleLifecycle`、`TestRetirementCredentialClock`（凭据时钟）、
`TestDeferredRetirementGPU`、`TestRowRangeAllocationGPU`、`TestGeometryRetirement`（§77 退休面回归），
`build-bridge` 另加 `TestDebugBridgeLifecycle`（该工程只在 `build-bridge` 注册，故两目录条目数不同）。
改动公共头 `inc\hgl\ecs\support\storage\InstanceCustomDataRowTable.h` 与 `inc\hgl\ecs\support\render\WorldRenderData.h`，
故 `build-bridge` 证据必需，已齐全。`build` 段自带一条 WARN「改动公共头必须有 build-bridge 证据，但本次 -Dirs 未含 build-bridge」——
这是按目录拆段的必然产物（同 §77.4 的口径），`build-bridge` 段 WARN = 0；门禁脚本无针对 warnings 的判据，故如实记录但不改判。

### 78.5 范围收敛与未闭环

**本节点不是特性启用**。§45.3 的边界（`doc\resource-handle-r4-correction.md:2954`）说的是「补齐退休语义」，
不是「让自定义颜色真正可编辑」：仓库里没有 `AcquireCustomDataRow()`/`Acquire(InstanceCustomDataPool)` 的生产调用者，
因此 `custom_data_index` 在启用前仍恒 0。刻意**不伪造**一个启用点——那会把「无主裸行」换成「有主但无人退休」之外的第三种错误。
启用属于后续渲染特性节点，其前置条件正是本节点：有了定点台账，启用点的归还语义才有唯一落点。

- 台账提供的是**唯一归还点**（`Acquire` 幂等 + `DestroyEntityData` 退休 + `Clear()` 排空），
  不是自动生命周期：`custom_data_index` 仍是可被任意写的裸字段（`PrimitiveTopologyLedger.h` 的不可拦截写者清单不变）。
  写者要真正受治，需要「发布时以 `EntityCustomDataRow()` 为准」的接线，同样留启用节点。
- `EntityCustomDataRow()` / `GetCustomDataRowOwnedCount()` 刻意非 const：`hgl::AutoDelete` 只提供非 const 的
  `operator->`，核心智能指针没有 const 访问器。不改 `Smart.h`，也不为此 `const_cast`。
- 行身份仍是裸 `uint32` 无世代位，**ABA 不免疫**：回收后的行号可被另一实体复用（`:631` 正是把这一点当成功断言）。
  ABA 与「运行期是否该开退休闸门」一并归 `rh7-unpin-gate`。
- **全量构建不作为放行依据**。本节点只承诺目标工程与目标测试；仓库既有破损与本次改动无关，逐条如下：
  `WasmCScriptHost_codegen` 站点、`sndfile.lib` LNK1181、`TestCaptureGroup`、`TestMonoBitmapFontSource` C2665、
  `LoadModel.cpp` C2882，以及 vcpkg `z-applocal` 步骤对 `TestRetirementTransaction` / `hrir_test` / `loudness_limiter_test`
  的 exit 32。其中 `TestMonoBitmapFontSource` 在 HEAD 已**不能编译**，由祖先提交 `5b2510896`（rh4-text-font）引入，
  因其 `build` 目录 exe 陈旧且不在 ctest 集合内而长期未被发现，应单列后续节点处置。
- 剩余 rh7 节点：`rh7-program-retire`、`rh7-pass-retire`、`rh7-font-retire`、`rh7-sampler-retire`、`rh7-target-retire`、
  `rh7-unpin-gate`。本节点只承诺「自定义数据行有主、退休带凭据、运行期可回收」。
## 79 rh7-program-retire：材质程序身份迁出 AutoIdObjectManager，补带提交凭据的有界退役

### 79.1 缺口

`ShaderProgram`（材质程序）是 rh4 就登记在册、却始终由 CMCore 通用引用计数表托管的一类资源。旧实现把
**身份**与**所有权**一起交给 `AutoIdObjectManager`：

- `inc\hgl\graph\module\ShaderProgramManager.h`（`b6e88d9f2^`）`:36` `using ShaderProgramID = int;`
- `:62` `AutoIdObjectManager<ShaderProgramID, ShaderProgram> rm_material;  ///<材质合集`
- `:113` `ShaderProgramID Add(ShaderProgram *mtl) { return rm_material.Add(mtl); }`
- `:122` `ShaderProgram *GetShaderProgram(const ShaderProgramID &id) { return rm_material.Get(id); }`

四条缺陷，全部属于「平时跑得通、出事无法诊断」：

1. **id 只增不复用，且没有世代位**。`CMCore\inc\hgl\type\ObjectManager.h:343` `K id_count = 0;` 配 `:377`
   `return id_count++;`：程序反复创建/销毁时 id 单调上涨，`ShaderProgramID` 又是 `int`，溢出无诊断。句柄不可证伪——
   拿旧 id 查询，槽早被别的程序占了也照样返回一个「看起来有效」的指针。
2. **身份反查靠裸指针相等，而且反查会把对象「复活」**。`:184-212` `GetKeyByValue` 逐项比较 `obj.value == value`，
   不校验该项是否已释放；`add_ref = true` 时还给命中项加引用计数。于是「新 program 恰好复用了已释放对象的地址」
   会被判成「旧对象仍在册」，顺带把它的计数抬起来。旧 `Release(ShaderProgram *)`（`.h:134-149`）每次归还都要反查：
   `:139` `ShaderProgramID id = -1;`、`:141` `rm_material.GetKeyByValue(mtl, &id, nullptr, false)`、
   `:147` `rm_material.Release(id, true)`。
3. **同键两份 program 是设计出来的**。`AutoIdObjectManager::Add`（`:356-378`）先 `:366`
   `GetKeyByValue(value, &key, &count, true)` 去重——同一指针第二次 `Add` 不报错，直接复用旧 id 并加引用。
   旧头 `:130-131` 的注释记下过相邻的另一条陷阱：「先摘缓存再减计数会让仍持有引用的消费者在下一次取用时重建出
   第二个实例，同键出现两份 program」；`:144-145` 又必须「键在销毁前取出」，否则 delete 之后指针已不可反查。
4. **停机路径无条件 delete：没有准入关闭、没有借用保护、没有凭据**。旧 cpp `:249-253`
   `void ShaderProgramManager::Release()` 开头就是 `if (rm_material.GetCount() > 0) rm_material.Clear();`，
   而 `ObjectManager.h:72-85` 的 `Clear()` 对每一项无条件 `delete obj.value`。正被在飞帧使用的程序也会在停机瞬间被 delete。

§45 把 program 所有权列为「已登记、未闭环」；§76/§77/§78 分别补齐 compute 管线、材质行、自定义行。本节点补 program 自己。

### 79.2 路线裁定：route A（迁出身份），不是 route B（在旧表上叠加退役环）

route B 的表面吸引力是「不动 `Add`/`GetShaderProgram` 的调用方」。逐条读过 CMCore 后判定不可行——
`AutoIdObjectManager` **没有「只摘身份、不删载荷」的原语**，而退役环的前提恰恰是载荷所有权归环：

| 需要的能力 | CMCore 现状 | 后果 |
|---|---|---|
| 停机时把在册载荷**移交**给调用者 | `:72-85` `Clear()` 无条件 `delete obj.value` | 与环已接管的所有权二次 delete ⇒ double free |
| 反查身份时**不改动**对象状态 | `:184-212` `GetKeyByValue(..., add_ref)` 命中即加引用 | 反查把已退役项「复活」，计数永不归零 |
| 反查结果可证伪 | 同上：只比裸指针，无世代/存活校验 | 复用地址命中墓碑，退役后仍可被查到 |
| 「表不拥有载荷」的语义 | `:405` `class SharedObjectManager` + `:420` `Clear() { items.clear(); }` | 唯一非拥有表，语义与「管理器是唯一所有者」直接冲突 |

CMCore 是稳定基座，本节点不改它。另一条事实让 route A 的成本趋近于零：
`git grep -n "ShaderProgramID" b6e88d9f2^` 全仓 5 处命中**全部落在该头文件内**，没有任何外部用户 ⇒
不需要兼容层、不需要保留旧别名，直接换身份表。

### 79.3 实现（3 文件 +428/−39，单轨，无双路径回退）

提交 `b6e88d9f2d6ca8dd6d5f173dc73ff23ff568fc27`。照 §76 的 compute 管线前例：
`GenerationalSlotMap` 发身份、`ResourceRetirementRing` 管有界退役、`DeferredRetirementQueue` 收 GPU 凭据。

| 文件 | 改动 |
|---|---|
| `inc\hgl\graph\module\ShaderProgramManager.h` | 删 `#include<hgl/type/ObjectManager.h>` 与 `using ShaderProgramID = int;`；`rm_material` → `:66-68` `ShaderProgramSlotMap shader_program_slots` + `:72` `DeferredRetirementQueue shader_program_retirement_` + `:73` `ResourceRetirementRing<ShaderProgramTag, ShaderProgram> shader_program_retire_ring_`；`:94-115` `AcquireCachedShaderProgram` 命中路径必须 `:103` `FindHandle` + `:106-108` 三项同时成立（`handle.IsValid()`、`TryBorrow(...) == BorrowStatus::Ok`、`borrowed == program`，源码写成取反后的 `if` 早退），否则按脏条目 `:110` `shader_program_cache.Remove(key)`；旧 `:113` `Add()` → 新 `:137` `ShaderProgramHandle RegisterShaderProgram(ShaderProgram *)`；`:147` `HandleOfShaderProgram`、`:153` `IsShaderProgramAlive`、`:164-175` `GetShaderProgram(const ShaderProgramHandle)`（`:171` 每次重新取借用）；`:179-211` 归还型 `Release(ShaderProgram *)`；`:222/:227/:230/:233` 退役/泵/挂起计数/排空四个声明；`:236` `Destroy` 委托 `Release`；`:240` `void Release() override` |
| `src\SceneGraph\module\ShaderProgramManager.cpp` | `:241-242` 两个环都以 `cpu_only = false` 构造；`:246-247` compute、`:251-252` program 各绑一个 `ResourceDomainDesc::CpuOnly(...)` 独立注册域；`:255-341` 停机顺序重写；`:650-672` `RegisterShaderProgram`、`:674-727` `RetireShaderProgram`、`:729-732` `PumpShaderProgramRetirement`、`:734-737` `PendingShaderProgramRetirementCount`、`:739-746` `DrainDeferredShaderPrograms`；`:976` 创建点 `if (!RegisterShaderProgram(mtl).IsValid())` 失败即回滚，`:982` 成功后才写缓存 |
| `src\ecs\tests\TestShaderProgramOwnership.cpp` | `:40` `using namespace hgl::graph;`（退役类型都在该命名空间）；`:264-378` `TestOwnerSourceContract` 34 项源码契约（SP-6）；`:419-437` 夹具 `FakeProgramRing`/`ProgramRetireStubOracle`/`MakeProgramRetireToken`；`:439-524` `TestProgramRetirementBehavior` 25 项行为回归（SP-8：8a 15 项 + 8b 10 项）；`:536` `g_phase = 8;` 接入 `main()` |

对外 API 与调用方**一处未动**。`git grep -n "AcquireShaderProgram"` 的调用点逐一复核后仍是
`src\ecs\support\debug\DebugViewPass.cpp:314`、`src\ecs\support\line\LineRenderPipeline.cpp:423`、
`src\ecs\support\line\SimpleLineRenderPipeline.cpp:388`、`src\ecs\support\text\TextRenderPipeline.cpp:468`、
`src\ecs\systems\render\collect\RenderCollectInternal.cpp:284`、
`src\ecs\systems\render\collect\RenderCollect_Program.cpp:668/840/1016`，
以及测试侧 `src\ecs\tests\TestResourceTelemetryProductionLifetime.cpp:886` 与本节点测试。
（早前记录的 `WorldRenderData.cpp` 与 `RenderCollect_Internal.cpp` 两个名字有误：前者不调用该 API，
后者真名是 `RenderCollectInternal.cpp`；`SimpleLineRenderPipeline.cpp:388` 当时被漏记。）

### 79.4 五个强制点

1. **环以 `cpu_only = false` 构造 ⇒ 退役必须有提交凭据**，即便身份域声明成 `CpuOnly`。
   cpp `:241` 与 compute 侧 `:242` 同样传 `false`；`ResourceRetirementRing.h:402-409` 的 `RetireCpuOnly` 只有在
   `cpu_only && DomainProvesNoGpuUses()` 时才受理，否则回 `retire_rejected`/`rejected_token`
   （⇒ `RetireResult::RejectedNoToken`）；`:132-135` `DomainProvesNoGpuUses()` 查绑定域策略、fail-closed。
   program 会被写进 command buffer 的管线状态，「它是 CPU 侧对象」不构成免凭据理由。
2. **唯一销毁者是环的 `PayloadLedger`**；`DestroyPayload`（`ResourceRetirementRing.h:117-120`）从不 `delete`。
   `RetireShaderProgram` 里 `:708-713` 对 `Retired`/`RetiredPendingUses` 直接 `return true`（注释写明「这里绝不 delete」），
   只有 `:717-724` 环拒绝**且**剩余借用为零那一支才 `ReleaseSlot` + `delete`，并返回 false 让调用方知道走了回退。
3. **归还路径的顺序钉死：先 `ReturnBorrow`，剩余借用为 0 才摘缓存 + `ReleaseSlot`**（`.h:195` → `:201` → `:204` → `:208-210`）。
   旧代码也是「减到 0 才摘缓存」（旧 `.h:147-148`），但它减的是 `ObjectManager.h:253-277` 的内部计数，归零即
   `delete obj.value`，既不看载荷是否仍被外部借用、也不经退役环。新顺序多了一层前置：`ReturnBorrow` 之后必须先查
   `BorrowCountOf` 才允许动缓存。SP-6 用两段 `strstr` 的先后（`:285-288`）把这个顺序变成会失败的断言，而不只是注释。
4. **两种「延迟」必须分开收割**。环内入队的载荷由 `PumpShaderProgramRetirement` → `PumpEnqueued(oracle)`（`:731`）处理；
   `ReleaseSlot` 返回 `DeferredUses` 而落进 slot map `pending_released` 的载荷，只由 `DrainDeferredShaderPrograms`
   → `TakePendingReleased` + delete（`:739-746`）收割。SP-8 8b 用「A 走环入队 + B 走 DeferredUses」两载荷证明
   泵不会吞掉对方（`:512-515`），两条路径各自收尾（`:517-522`）。
5. **停机 fail-closed：关闭不了就宁可泄漏也不 delete**。`:264` `DiscardAll()` → `:274` `TryCloseAndTakeAlive` →
   `:276-277` 逐个 delete 已移交的载荷 → `:279-284` `CloseResult::BlockedByUses` 时 `GLogWarning` 并**保留**（不 UAF）→
   `:286` `DrainDeferredShaderPrograms()` → `:289-290` 清两张缓存；之后才是 compute `:292-316`、
   `ShaderModule` `:318-324`、`shared_pipeline_layout_` `:329-341`——销毁方向与旧实现一致，没有引入新的拆除顺序风险。

### 79.5 验证

`ctest -R ^TestShaderProgramOwnership$` 在 `build`/`build-bridge` × Debug/Release 四种组合下各跑一次，全部 `Passed`
（Release 下 `LogVerbose`/`LogDebug` 为空操作，不影响任何断言）。

**SP-6 源码契约（34 项，`:264-378`）**——把口径钉在源码文本上，防止后人改回旧写法：

| 契约 | 断言 | 行号 |
|---|---|---|
| 归还一次借用 | `Release(ShaderProgram *)` 体内含 `shader_program_slots.ReturnBorrow(handle)` | `:277-279` |
| 归零后摘缓存 | 同体内含 `shader_program_cache.Remove(program_key)` | `:281-283` |
| 顺序钉死 | 两段 `strstr` 先后：`release_at < remove_at` | `:285-288` |
| 仍有借用不摘不删 | 体内含 `0 != shader_program_slots.BorrowCountOf(handle)` | `:290-292` |
| 按指针取身份 | 体内含 `shader_program_slots.FindHandle(mtl)`（不在表内即返回） | `:295-297` |
| 摘缓存只有两处 | 头文件 `shader_program_cache.Remove(` == 2（脏条目清理 + 归零销毁） | `:299-300` |
| 单一终态实现 | `Destroy(ShaderProgram *)` 体内是 `Release(mtl)` | `:302-303` |
| 命中必须真取到借用 | `AcquireCachedShaderProgram` 体内 `TryBorrow(handle, borrowed) != BorrowStatus::Ok` | `:306-308` |
| 三条查表路径都经取引用 | cpp `AcquireCachedShaderProgram(` == 3；cpp `shader_program_cache.Find(` == 0 | `:309-312` |
| 唯一入表点 | 头 `shader_program_slots.Acquire(` == 0；cpp == 1 | `:315-318` |
| 唯一缓存写入点 | cpp `shader_program_cache.Add(` == 1 | `:319-320` |
| 键类型不得是裸指针 | 无 `UnorderedMap<ShaderProgram *`、无 `UnorderedMap<void *`；变体缓存存 `UnorderedMap<uint64, mtl::ShaderProgramKey>` | `:323-328` |
| 停机清空两张缓存 | cpp `shader_program_cache.Clear()` == 1、`variant_program_cache.Clear()` == 1 | `:331-334` |
| 旧表彻底退场 | cpp `rm_material` == 0 | `:335-336` |
| 停机先丢弃环内载荷 | cpp `shader_program_retire_ring_.DiscardAll()` == 1 | `:337-338` |
| 停机关闭身份并取回实例 | `Release()` → `shader_program_cache.Clear()` 段含 `TryCloseAndTakeAlive` | `:339-341` |
| 停机不遗漏推迟载荷 | 同段含 `DrainDeferredShaderPrograms()` | `:342-344` |
| 身份表与环成员声明 | 头含 `using ShaderProgramSlotMap = GenerationalSlotMap<ShaderProgramTag, ShaderProgram>`、`ResourceRetirementRing<...> shader_program_retire_ring_;` | `:347-350` |
| 退役三入口公开 | 头含 `bool RetireShaderProgram(ShaderProgram *mtl,`、`int PumpShaderProgramRetirement(const SubmissionCompletionOracle *oracle);`、`void DrainDeferredShaderPrograms();` | `:353-358` |
| 注册即取借用 | `RegisterShaderProgram` 体内 `TryBorrow` | `:360-362` |
| 退役先看剩余借用 | `RetireShaderProgram` 体内 `BorrowCountOf` | `:363-365` |
| 退役走带明细入口 | 体内 `RetireDetailed` | `:366-368` |
| 承认「已退役但仍有使用」 | 体内 `RetiredPendingUses` | `:369-371` |
| 泵只用带凭据入口 | 体内 `PumpEnqueued` | `:372-374` |
| 不得退化为无凭据泵 | 负面断言：全文不含 `.Pump(` | `:375-377` |

**SP-8 行为回归（25 项，`:439-524`）**——8a 用 `FakeProgramRing`（`:419`）验环契约，8b 用真 slot map + 真环验两条延迟路径：

| 断言 | 行号 |
|---|---|
| 环必须以 `cpu_only = false` 构造 | `:447` |
| 载荷登记后无凭据退役被拒：`h.IsValid()`、无效 token ⇒ `RejectedNoToken` | `:452-456` |
| 被拒后状态一字未改、无任何退役记录 | `:457-458` |
| 带凭据受理，槽位随即不存活、借用不可再取 | `:460-465` |
| 受理即入队，绝不在受理点销毁载荷 | `:466` |
| oracle 回 Unknown / Pending / 空 oracle 都保留载荷 | `:468-474` |
| oracle 回 Complete 时销毁恰好发生一次 | `:476-479` |
| A 走环入队（`RetireDetailed`）、B 走 `ReleaseResult::DeferredUses` | `:493-506` |
| `PendingReleaseCount() == 1`，泵只释放 A、B 未被吞、`WaitingBorrowCount() == 0`、`stats.orphan_kept == 0` | `:508-515` |
| B 由 `TakePendingReleased` 独立收割 | `:517-522` |

**矩阵取证**：`scripts\ci\run-evidence-matrix.ps1` 按目录分两段执行，`-Commit` 为实现提交 `b6e88d9f2`，
3 个声明源全部通过预检（HEAD 祖先、逐源有改动、无未提交漂移）：

| 目录 | 配置 | 目标构建 | 主目标重放 | 测试记录 | FAIL | WARN | SKIP |
|---|---|---|---|---|---|---|---|
| `build` | Debug / Release | exit 0（16s）/ exit 0（17s） | exit 0 | 10 + 10 = 20 | 0 | 0 | 0 |
| `build-bridge` | Debug / Release | exit 0（18s）/ exit 0（18s） | exit 0 | 11 + 11 = 22 | 0 | 0 | 0 |

合计 42 条测试记录，全部 `exit_code = 0`、`passed = true`、无 skip；GPU 项记录实际设备 `AMD Radeon RX 6700 XT`。
测试集：`TestShaderProgramOwnership`（本节点新契约与新回归所在）、`TestComputePipelineOwnership`（同一管理器内的
compute 退役面——本节点改了两个环的构造与停机顺序，必须一起绿）、`TestModelTemplateHandleLifecycle`、
`TestTemplateBindingIdentity`（program 的两条主要消费方）、`TestRetirementCredentialClock`（凭据时钟）、
`TestDeferredRetirementGPU`、`TestRowRangeAllocationGPU`、`TestGlobalSSBORowRange`、`TestGeometryRetirement`、
`TestWireContractGPU`；`build-bridge` 另加 `TestDebugBridgeLifecycle`（该工程只在 `build-bridge` 注册，故两目录条目数不同）。
改动落在 `inc\hgl\graph\`，不触发「改动 `inc\hgl\(core|vk|ecs|math)\` 公共头必须有 build-bridge 证据」那条自动 WARN，
但管理器被 bridge 侧工程链接，故仍主动跑齐 `build-bridge`。矩阵按目录拆两段而非 `-Parallel` 一次跑完：
`run-evidence-matrix.ps1:95-110` 用 `Start-Process -ArgumentList` 拼命令行，从不给多词参数加引号，
`-Device 'AMD Radeon RX 6700 XT'` 会被拆成多个位置参数，子进程直接以
`A positional parameter cannot be found that accepts argument 'Radeon'` 退出。

**全量构建不作为放行依据**（口径同 §78.5）。仓库既有破损与本节点无关：约 168 MB 的 `ULRE.ECS.Render.lib` 触发
`LNK1235`（COFF 符号表损坏）连带 `build\example\**` 链接失败、`TestMonoBitmapFontSource.cpp:49,87` C2665
（祖先提交 `5b2510896` 引入）、`LoadModel.cpp` C2882/C2530、`WasmCScriptHost_codegen` MSB8066、
vcpkg `sndfile.lib` LNK1181 与 `z-applocal` exit 32。`src\ecs` 全部测试工程链接正常。

### 79.6 范围收敛与未闭环

**本节点不是特性启用，也不是生产接线**。`git grep` 证明 `RegisterShaderProgram` / `RetireShaderProgram` /
`PumpShaderProgramRetirement` / `PendingShaderProgramRetirementCount` / `DrainDeferredShaderPrograms` 在
`ShaderProgramManager.{h,cpp}` 之外**没有生产调用者**（compute 侧同一批 API 亦然）：本节点交付的是
「身份可证伪 + 退役带凭据 + 停机 fail-closed」的基础设施与其回归。**每帧泵刻意未接线**——§77 已在 `WorldRenderData`
里有一条泵，再加第二条只会让两个收割点互相掩盖。生产退役点属于后续渲染生命周期节点。

- 对外仍是裸指针：`RenderItem::GetShaderProgram()`（`inc\hgl\ecs\core\render\RenderItem.h:52`，重写自
  `PrimitiveRenderItem.h:71`、`ModelTemplateRenderItem.h:57-61`）。改成句柄属于 §45 的前置复核范围，不在本节点。
- `inc\hgl\vk\VKShaderProgram.h:8` `#include<unordered_set>`、`:76` `MaterialSet = std::unordered_set<ShaderProgram *>`
  是既有 STL 违规（规范要求 `hgl::OrderedSet`），本节点未触碰，单列待办。
- 本节点没有「摘 pin」动作：实测旧头与旧源文件里 `UINT64_MAX` 出现 0 处，也没有任何 `AddPermanentPin` 之类接口（`git show b6e88d9f2^` 两份文件均为 0），旧路径的问题是无凭据直接删。挂起量改由 `PendingShaderProgramRetirementCount()`（`.h:230`）暴露，生产接线与开闸仍归 `rh7-unpin-gate`。
- 并发模型未改：`ShaderProgramManager` 头与 cpp 全文**无锁**（改动前后都没有 `MutexLock`/`hgl::Mutex`），
  仍依赖图模块的单线程调用约定。跨线程退役需要先定 owner，属后续节点。
- 剩余 rh7 节点（§80.3 重建后的权威顺序）：`rh7-pass-reality-audit` → `rh7-pass-retire` → `rh7-font-retire` →
  `rh7-sampler-retire` → `rh7-target-retire` → `rh7-production-token-contract` →
  `rh7-texture-bindless-clock-migration` → `rh7-production-retire-wiring` → `rh7-open-geometry-gate` → `rh7-unpin-gate`。

## 80 任务图前置重建：SQL 自报状态的证据复核与 6 个新前置节点

本节只做「任务图 / 会话待办 / 文档口径」三者对账，不改引擎代码。判定规则取自任务图 `note`：
**`status` 缺省表示「本轮审计未声明」，即未验收**，绝不等于已实现；只有 `status=="done"` 且有
`scripts/ci/evidence/<id>.json` 才算完成。

### 80.1 16 条 SQL=done 的逐项复核

会话待办里有 16 行标着 `done`，但图内既无显式 `status`（UNDECLARED），目录里也没有任何证据文件
（按文件名与按 `task` 字段两种索引都为 0 命中）。逐条核对后**全部判为「未验收」**，SQL 状态回落 `pending`：

| id | 已存在的部分能力 | 仍缺的验收 |
| --- | --- | --- |
| `rh8-reference-snapshot` | `rh8-snapshots` 已交付快照基础设施 | 引用快照采集/回归 + 证据 |
| `rh8-dangling-audit` | `rh6-coverage-gate` 覆盖率门禁可复用 | 悬垂引用全仓审计结案 |
| `rh9-audit` | 冻结字段契约见 `doc/resource-handle-lifecycle-metrics-fields.md` | 审计实现 + 证据 |
| `rh9-dispatch-lifecycle` | `rh3-close-protocol` 提供关停协议 | 派发期生命周期实现与取证 |
| `rh9-build-matrix` | `scripts/ci/run-evidence-matrix.ps1` 载体存在 | 该节点自身的全矩阵证据 |
| `rh10-tool-metrics` | `rh0-tool-source` 已定位工具源码 | 工具读侧指标与回归 |
| `rh10-tool-audit` / `rh10-tool-contract` | — | 审计闭环 / 契约测试 + 证据 |
| `rh10-tool-e2e` | — | 端到端验证（另依赖 `rh7-unpin-gate`）+ 证据 |
| `rh11-gpu-geometry` / `-texture` / `-pipeline` | — | 真机 GPU 校验 + 证据（前置见 §80.3 第 6 项） |
| `rh11-multiworld-close` | `rh3-close-protocol` | 多 World 关闭实测 + 证据 |
| `rh11-performance` | `rh8-profile` | 性能回归数据 + 证据 |
| `rh11-final-handoff` | — | 交接文档与全链路结论 |
| `rh11-push-remotes` | 两台远端已推送至 `78c8d1d77` | 该节点要求「全部节点 done」后才成立 |

证据索引实测：目录 115 份 `rh*.json`、按 `task` 去重 109 个键，与图内 109 个显式 `done` 节点一一对应，
**无孤儿证据**；反向也成立——23 个非 done 节点（1 个 `planned` + 22 个 UNDECLARED）**一份证据都没有**。

### 80.2 被实测推翻的既有说法

- **`RenderPass::DrainDeferredPipelines()` 的「8 处调用点」不成立**：全仓只有声明
  `inc\hgl\vk\VKRenderPass.h:141`、实现 `src\Vulkan\VKRenderPass.cpp:388`，其余为注释与源码契约自检
  （`TestRenderPassOwnership.cpp:340/364/528`）。§74/§76/§78 的相应表述已就地改正。
  - **就地改正（`rh7-production-retire-wiring` 复核，见 §95.1）**：本条曾进一步断言「唯一调用者是测试
    `TestResourceTelemetryProductionLifetime.cpp:945`」，**该断言错误**。真实生产链是
    `RenderPassManager.cpp:326 rp->DrainDeferredPipelines()` ← `RenderPassManager::DrainDeferredPipelines()`（`:317`）
    ← `:249 Release()` / `:314 DrainDeferredDestroy()` ← `GraphicsContext.cpp:1012`。
    即 **`RenderPass` 管线收割早已接线**，缺口不在这里；下面第二条「管理器收割已接线、`RenderPass` 管线收割未接线」
    的后半句同样作废。
- **管理器级与通道级要分开看**：`RenderPassManager::DrainDeferredDestroy()`
  （`src\SceneGraph\module\RenderPassManager.cpp:287`）**确有生产调用者** `src\SceneGraph\render\GraphicsContext.cpp:1012`，
  另有内部两处（`:218`/`:284`）与测试三处。即「管理器收割已接线、`RenderPass` 管线收割未接线」——
  `rh7-pass-retire` 的真实缺口在此，而非「8 处接线待核实」。
- **零生产调用者的退役入口**（`git grep` 实测）：`RetireIBO` / `RetireVAB` / `RetireDeviceBuffer` /
  `RetireComputePipeline` 一次调用点都没有；`RetireTextureAsset` / `PumpTextureRetirement` 只有管理器转发 + 测试；
  `ReleaseByEvidence` / `ReleaseRunByEvidence` 只有 `inc\hgl\graph\module\GlobalSSBOBufferRegistry.h:627` 转发 + 测试；
  `PumpShaderProgramRetirement`（`:729`）除契约自省外无驱动者（口径同 §79.6「每帧泵刻意未接线」）。
  - **补记两个漏列的孤儿泵（`rh7-production-retire-wiring` 实测）**：
    `ShaderProgramManager::PumpComputePipelineRetirement`（`inc\hgl\graph\module\ShaderProgramManager.h:349` /
    `src\SceneGraph\module\ShaderProgramManager.cpp:660`）与
    `RenderPassManager::PumpPipelineRetirements`（`inc\hgl\graph\module\RenderPassManager.h:92` /
    `src\SceneGraph\module\RenderPassManager.cpp:330`）同样零生产驱动者，本清单原先未列。
  - **补记管线受理侧的两个漏列入口（`rh11-gpu-pipeline` 实测，见 §108.2）**：
    `RenderPass::RetirePipeline`（`inc\hgl\vk\VKRenderPass.h:150` / `src\Vulkan\VKRenderPass.cpp:417`）与
    `RenderPass::ReleasePipeline`（`inc\hgl\vk\VKRenderPass.h:138` / `src\Vulkan\VKRenderPass.cpp:336`）
    同样零生产调用点，本清单原先未列。同时上一条「`PumpPipelineRetirements` 零生产驱动者」已被
    `rh7-production-retire-wiring` 补上：现由 `GraphicsContext.cpp:123` 的 `PumpAssetRetirement` 驱动，
    帧边界 `WorldRenderRunner.cpp:2162`、关闭期 `GraphicsContext.cpp:1160`。
    即图形管线缺的是**受理侧**，泵侧不缺，形态与 B 族一致。
  - **补记 B 族行回收泵已有生产驱动者**：`RenderCollectSystem.cpp:363 world->RenderData().CollectRetiredSSBORowPools()`
    → `WorldRenderData.cpp:237 registry->CollectRetiredRowPools(watermark, max_rows)`。
    B 族缺的是**受理侧**（`ReleaseByEvidence` 无生产调用者），不是泵；把「泵未接线」当成 B 族缺口是误判。
- **矩阵并行子进程不引用参数值**：`scripts/ci/run-evidence-matrix.ps1:99-110` 用
  `$argList += @("-Device", $Device)` 交给 `Start-Process -ArgumentList` 拼接，设备名含空格时子进程报
  `A positional parameter cannot be found that accepts argument 'Radeon'`（本会话复现）。真机取证前必须修。

### 80.3 新增的 6 个前置节点

均按图内既有形状书写（`id` / `kind` / `status` / `prerequisites`，无标题字段），`status` 一律 `planned`：

1. `rh7-pass-reality-audit`（investigation，← `rh4-render-pass`）——先把 §80.2 的所有权/drain/凭据/调用现状写成可核对结论，
   并作为 `rh7-pass-retire` 的新前置；文档已三次记错此事，不允许「边猜边改」。
2. `rh7-production-token-contract`（implementation，← 全部 15 个 `rh7-*-retire`）——统一
   「录制期声明用途 → 提交 token 绑定 → 未提交撤销 / 未知隔离」的生产契约。它排在逐资源退休**之后**，
   因为契约要引用各 retirement record 的提交凭据；这是原会话内 `rh7-ug1` 的权威化。
3. `rh7-texture-bindless-clock-migration`（implementation，← 2）——TextureManager 与 Bindless 槽位时钟是同一所有权切片，
   必须一起迁到 token 证明（原 `rh7-ug2`）。
4. `rh7-production-retire-wiring`（implementation，← 3）——接通 §80.2 列出的零生产调用者入口与每帧泵（原 `rh7-ug3`）。
5. `rh7-open-geometry-gate`（implementation，← 4）——四条消费路径收敛证明齐备后，才允许开 Geometry 卸载门禁（原 `rh7-ug4`）；
   它同时成为 `rh7-unpin-gate` 的新前置，使「开闸」不再早于「接线」。
6. `rh11-gpu-evidence-harness`（implementation，← `rh6-coverage-gate`、`rh8-profile`）——修 §80.2 的矩阵引号缺陷并建立
   真机 GPU 取证载体，作为 `rh11-gpu-{geometry,texture,pipeline}` 三者的共同前置。

配套边的调整：`rh7-pass-retire` +1、`rh7-unpin-gate` +1、`rh11-gpu-*` 各 +1、`rh11-push-remotes` +6。
`pass → font → sampler → target` 只是**执行建议**，未写成图内边，以免与逐资源退休的真实依赖混淆。

### 80.4 门禁与自检计数

`scripts/ci/test-resource-task-evidence.ps1` 的 G1 期望从 `132 节点 / 522 边 / 推送依赖 131` 改为
**`138 节点 / 554 边 / 推送依赖 137`**（新增 6 节点、32 条边：新节点自身前置 21 条 + 下游追加 11 条）。
`Test-GraphIntegrity` 要求 `rh11-push-remotes` 依赖其余每一个节点，故 6 个新 id 必须同时进入其前置列表；
Python 侧独立复核：无重复 id、无悬空前置、Kahn 全排序（无环）、推送覆盖 137/137、文件保持纯 LF。
G2 规则只看显式 `status=="done"` 的节点，新节点标 `planned` 且无证据文件，不触发交叉矛盾。

### 80.5 会话待办的归档口径

已验收的 6 个 `rh7-*-retire` 节点与会话级工程项 `rh7t-graph-push-repair`（工作已落在 `3a3931392`）
从待办视图删除（连同引用它们的依赖边），图与证据作为历史保留；`rh7-ug1..ug4` 四行被 §80.3 第 2~5 项
权威化后同样删除。删除后 `todo_deps` 按新 DAG 全量重建：仅保留图内两端都仍在待办视图中的
68 条前置关系（另保留 `plan-graph-*` 自身的依赖边），清掉 52 条指向已归档节点的过期边，
复核 0 悬空。`rh6-cluster-bare-cb-migration` 仍处 `blocked`：`doc/resource-handle-r6-compute.md:130-150`
记录的 5 处裸句柄尚未定夺，不属于本节点范围。

## 81 解决方案拆分：Cluster 迁移解阻、诊断句柄分离、交换链与验证缺口入图

§80 之后用户就「现状 / BLOCK / 待决策」逐项拍板：**Cluster 迁移纳入本轮闭环**、**新任务同步写入权威图**
、**交换链 `TxConvergeUseSet` 与历史验证缺口一并排入修复/核实任务**。本节记录据此新增的 4 个节点与
14 条边，图中计数由 `138 节点 / 554 边 / 推送依赖 137` 变为 `142 节点 / 568 边 / 推送依赖 141`。

### 81.1 解除 `rh6-cluster-bare-cb-migration` 的阻塞

原状态 `blocked` 的依据是「5 处裸句柄尚未定夺」。复核后拆成两件事，不再是同一个验收结论：

- 四个 meshlet 句柄（`meshlet_work_item_handle_`、`meshlet_work_item_count_handle_`、
  `late_meshlet_work_item_handle_`、`late_meshlet_work_item_count_handle_`）随
  `src\ecs\support\cull\GPUCullSystem.cpp:1463/:1494/:1522/:1547` 的登记路径归 Cluster 迁移。
- `cull_diagnostic_handle_`（`:1566` 登记、`:2624-2649` 生产写、capture 侧读回）是**另一条所有权链**，
  不能仅凭「capture 队列自己同步」推定整体安全，单列为 `rh6-cull-diagnostic-lifecycle`。

`rh6-cluster-bare-cb-migration` 因此由 `blocked` 改为 `planned`，并新增前置 `rh6-cluster-cb-audit`。

### 81.2 新增的 4 个节点

均 `status: planned`，无证据文件，不触发 G2 交叉矛盾。

1. `rh6-cluster-cb-audit`（investigation，← `rh6-compute`）——先盘点 `ClusterWorkItemGen` / `ClusterCutProbe`
   的实际提交、帧槽、fence、取消与关闭路径。既有的 `StreamSubmit` / `StreamTryRetire` 状态机必须原样保留其
   单次提交与屏障语义，不能把「已有同步」误判为「没有同步」而重写。
2. `rh6-cull-diagnostic-lifecycle`（implementation，← `rh6-cluster-cb-audit`、`rh6-compute`）——为诊断句柄
   建立独立的用途登记、提交/capture 同步证明与生命周期回归。
3. `rh6-swapchain-use-set`（implementation，← `rh6-coverage-gate`）——修复 `VKSwapchainRenderTarget.cpp`
   中 `TxConvergeForReuse` / `TxRetireAll` 未接 `TxConvergeUseSet` 的第 7 类 choke 缺口
   （见 `doc/resource-handle-r6-coverage-gate.md` 诚实边界第 1 条），补齐真机提交与失败/取消收敛证据，
   结束「只有源码钉、没有运行时证据」的状态。
4. `rh11-validation-gaps-audit`（investigation，← `rh6-coverage-gate`）——复现并界定历史验证缺口：
   `TestCaptureGroup` 的 `DebugCaptureQueue` 未解析符号、`sndfile.lib` 与 `WasmCScriptHost_codegen`
   对全量构建的影响、CTest `-L resource_handle` 过滤失效、以及真机绘制/像素校验所需 `.spv` 产物的
   获取或生成路径；同时复核 CG 源码钉清单的人工维护边界。

### 81.3 边的调整（共 14 条）

| 下游 | 新增前置 |
| --- | --- |
| `rh6-cluster-cb-audit` | `rh6-compute` |
| `rh6-cluster-bare-cb-migration` | `rh6-cluster-cb-audit` |
| `rh6-cull-diagnostic-lifecycle` | `rh6-cluster-cb-audit`、`rh6-compute` |
| `rh6-swapchain-use-set` | `rh6-coverage-gate` |
| `rh7-production-token-contract` | `rh6-swapchain-use-set` |
| `rh11-validation-gaps-audit` | `rh6-coverage-gate` |
| `rh11-gpu-evidence-harness` | `rh11-validation-gaps-audit` |
| `rh9-build-matrix` | `rh11-validation-gaps-audit` |
| `rh11-final-handoff` | `rh6-cull-diagnostic-lifecycle` |
| `rh11-push-remotes` | 上述 4 个新节点 |

即新节点自身前置 6 条、下游追加 8 条。取舍说明：`rh6-swapchain-use-set` 挂在
`rh7-production-token-contract` 之前，因为统一契约要引用交换链侧的真实收敛凭据，否则契约会建在
未验证的第七类 choke 上；`rh6-cull-diagnostic-lifecycle` 只汇入 `rh11-final-handoff`，不进入
`rh7-unpin-gate`，因为它约束的是诊断读回而非 Geometry 卸载。

### 81.4 门禁与自检计数

`scripts/ci/test-resource-task-evidence.ps1` 的 G1 期望改为
**`142 节点 / 568 边 / 推送依赖 141`**（脚本头部说明同步）；`doc/resource-handle-evidence-gate.md`
的现状计数一并更新。`Test-GraphIntegrity` 要求 `rh11-push-remotes` 依赖其余每一个节点，故 4 个新 id
必须同时进入其前置列表。Python 侧独立复核：142 节点、568 边、推送覆盖 141/141、无重复 id、
无悬空前置、Kahn 全排序（无环）、文件保持纯 LF。证据目录未新增文件，仍为 115 份 / 109 个 task 键。

### 81.5 会话待办口径

新增的 4 个节点与已解阻的 `rh6-cluster-bare-cb-migration` 均进入会话活动清单；`plan-sync-new-tasks`
是本节的执行元任务，图与门禁同步提交后即归档删除。全量活动节点 34 项（含该元任务）、依赖 81 条、
无环。
## 82 rh7-pass-reality-audit：RenderPass 所有权、收割与调用现状的实测口径

本节是 `rh7-pass-retire` 的前置调查。文档此前三次记错 Pass 侧的 drain 数量（§74「8 处调用点」、
§76 与 §78 的连带表述），故本节只写**可在源码中逐点核对**的事实，并明确区分「管理器级已接线」
与「通道级未接线」两条不同的所有权链。审计以 `78c8d1d77` 之后的 `0f00275b1` 为基线。

### 82.1 所有权：谁是载荷的唯一所有者

| 层 | 容器 | 语义 | 唯一所有者 |
| --- | --- | --- | --- |
| 管理器 | `RenderPassIndex`（`UnorderedMap<AnsiString,RenderPassHandle>`） | 名称 → **身份**，不是裸指针 | 否（索引） |
| 管理器 | `render_pass_slots`（`GenerationalSlotMap<RenderPassTag,RenderPass>`） | 代际身份表，域 `CpuOnly(ResourceKind::RenderPass)` | **是** |
| 通道 | `pipeline_list`（`ValueArray<Pipeline *>`） | 非拥有索引（只断开关联） | 否 |
| 通道 | `pipeline_slots`（`GenerationalSlotMap<PipelineTag,Pipeline>`） | 代际身份表，域 `CpuOnly(ResourceKind::Pipeline)` | **是** |
| 通道 | `pipeline_memo` | 早退旁表（`program_digest` + `strip_fragment_shader` 键），条目带 `pipeline_handle` | 否 |
| 通道 | `pipeline_retirement_` + `pipeline_retire_ring_` | GPU 在飞退役队列/环，环装配 `cpu_only=false` | 否（队列持有到证明） |

结论：`RenderPass` 与 `Pipeline` 的物理销毁点都**只在槽表交出载荷之后**。`pipeline_list` /
`pipeline_memo` 是旁表，任何「直接 delete」若绕过槽表才是缺陷——现状没有这种调用，析构与释放
路径都先走 `TryCloseAndTakeAlive` / `ReleaseSlot`。

### 82.2 调用点普查（全仓实测）

`AcquireRenderPass` / `AcquireDepthOnlyRenderPass`（生产）：

| 调用点 | 场景 |
| --- | --- |
| `src\SceneGraph\module\SwapchainModule.cpp:308` | 交换链通道 |
| `src\SceneGraph\module\RenderTargetManager.cpp:380` | 离屏目标通道 |
| `src\ecs\systems\render\collect\RenderCollectInternal.cpp:206` | 材质深度预通道（逐材质路径，热） |

通道释放/收割（生产）：

| 入口 | 生产调用者 |
| --- | --- |
| `RenderPassManager::DrainDeferredDestroy()`（`RenderPassManager.cpp:287`） | `GraphicsContext::DrainDeferredResources()`（`GraphicsContext.cpp:1012`） |
| `GraphicsContext::DrainDeferredResources()`（`:1007`） | `WorldRenderRunner::FinishManagedFrame()` 最外层帧收口；`GraphicsContext::Shutdown()` 在 `Close()` 之前 |
| `RenderPassManager::ReleaseRenderPass()`（`:301`） | **0 处**（仅测试） |
| `RenderPassManager::BorrowRenderPass()` | **0 处**（仅测试） |

通道级管线回收（生产）：

| 入口 | 生产调用者 | 测试调用者 |
| --- | --- | --- |
| `RenderPass::ReleasePipeline()`（`VKRenderPass.cpp:336`） | **0 处** | `TestResourceTelemetryProductionLifetime.cpp:942` |
| `RenderPass::DrainDeferredPipelines()`（`:388`） | **0 处** | 同文件 `:945` |
| `RenderPass::RetirePipeline()`（`:417`） | **0 处** | 无直接调用（仅源码钉 `TestRenderPassOwnership.cpp:503/509/512`） |
| `RenderPass::PumpPipelineRetirement()`（`:450`） | **0 处** | 无直接调用（仅源码钉 `:506/:515`） |

即：**管理器级收割已接线，通道级管线收割未接线**。这与此前「8 处 `DrainDeferredPipelines` 调用点」
的说法相反，§80.2 已给出同一结论，本节补上完整调用点表与生产/测试的分类。

### 82.3 已接线部分为什么成立

- 帧边界：`WorldRenderRunner::FinishManagedFrame` 限定 `outermost`，此时本帧全部 RAII 借用已随栈展开
  归还，`DrainDeferredDestroy` 只取 `TakePendingReleased`（借用未归还者仍在槽表，不会被提前销毁）。
  成功帧与失败帧都收割，回收不依赖提交结果。
- 关闭：`GraphicsContext::Shutdown()` 先 `DrainDeferredResources()` 再 `Close()`（顺序契约由
  `TestDeferredDrainWiring.cpp:151-160` 钉住）。
- 管理器析构：`~RenderPassManager()` 先 `Release()`（`TryCloseAndTakeAlive` + 精确 delete + 再次收割），
  再对仍有借用的情况 `CloseDomain()`，最后 `DrainDeferredDestroy()`。
- 通道析构：`~RenderPass()` 用 `TryCloseAndTakeAlive` 一次原子完成「准入关闭 + 载荷移交」；借出未归还的
  管线留在控制存储里 fail-closed 保留（`LogWarning` 明示「不 UAF」）。

### 82.4 真正的缺口（`rh7-pass-retire` 的可验收范围）

1. **推迟管线无人收割**。`ReleasePipeline` 的 `DeferredUses` 分支只摘 `pipeline_memo`，载荷留在
   `pending_released`；而 `DrainDeferredPipelines` 在生产中 0 调用者。管理器不遍历通道，故帧边界收割
   触及不到通道内的管线推迟表。缺失后果：管线推迟载荷一直活到通道整体析构；若此时仍有借用，则按
   上面的 fail-closed 规则**泄漏**而非 UAF。
2. **GPU 在飞退役未接线**。`RetirePipeline` / `PumpPipelineRetirement` 生产 0 调用者，且通道域为
   `CpuOnly`。因此「管线何时能被物理销毁」目前**只由 CPU 借用是否归零决定**，没有「提交已被证明完成」
   这一维；`RetirePipeline` 已内置 `BorrowCountOf>0` 拒绝，但无人驱动。
3. **通道关闭前的泵空缺位**。`PendingPipelineRetirementCount()` 已暴露挂起量，但没有任何关闭序列在
   销毁通道前把它泵到 0；现依赖 fail-closed 泄漏兜底。

以上三条与「直接 delete 载荷」不是同一问题：现有 delete 均在槽表交出载荷之后执行，本身不构成
提前销毁。`rh7-pass-retire` 的验收应针对 1–3，而不是「删掉所有 delete」。

### 82.5 交接给 `rh7-pass-retire` 的验收边界

| 项 | 要求 |
| --- | --- |
| 帧边界通道级收割 | 最外层帧收口在管理器收割之外，另有一次「逐活通道泵管线推迟表」的动作；借用未归还者不得被销毁 |
| GPU 证明驱动 | `RetirePipeline` 有生产调用路径与每帧 `PumpPipelineRetirement`；`Pending`/`Unknown`/无预言机一律保留 |
| 关闭前泵空 | 通道销毁前把 `PendingPipelineRetirementCount()` 泵到 0，泵不动则如实告警而非静默 |
| 回归 | 借用中释放→归还后收割、GPU 在飞不回收、重复释放幂等、关闭收敛；不把 fail-closed 泄漏当作通过 |
| 禁止 | 为省事把 `DrainDeferredPipelines` 改成「无条件 delete」或降低借用判据 |

`rh7-pass-retire` 不得以「管理器级收割已接线」为由声称本节点已完成——两者是不同的所有权链。
## 83 rh6-cluster-cb-audit：Cluster 提交路径与诊断句柄的实际边界

本节是 `rh6-cluster-bare-cb-migration` 与 `rh6-cull-diagnostic-lifecycle` 的共同前置调查。目标是停止用
「5 处裸句柄未定夺」这种一揽子说法阻塞，改为按**实际所有权链**分成两条，各自给出可验收范围。
基线 `1b17dd25e`。

### 83.1 提交路径实测

| 位置 | 命令缓冲 | 队列 | 提交入口 | 完成证明 |
| --- | --- | --- | --- | --- |
| `src\ecs\support\cull\ClusterWorkItemGen.cpp:305/:315/:346` | `device->CreateCommandBuffer(...)`（**裸 `VkCommandBuffer`**） | `CreateQueue("ClusterWorkItemGen.Queue",1)` | `queue->Submit(cbs,1,...)`（**不带 token**） | `queue->WaitLastSubmitFence()` 无界等待 |
| 同文件 `:894/:900/:754/:915` | `device->CreateCommandBuffer(...)`（裸） | `CreateQueue("ClusterWorkItemGen.Stream.Queue",1)` | `StreamSubmit` → `queue.Submit(&cmd,1,...,&s.token)`（**带 `GpuSubmissionToken`**） | `WaitLastSubmitFence()` + `StreamTryRetire`（fence 证明后才 reset） |
| `src\ecs\support\cull\ClusterCutProbe.cpp:598/:607/:698` | `device->CreateCommandBuffer(...)`（裸） | `CreateQueue("ClusterCutProbe.Queue",1)` | `queue->Submit(cbs,1,...)`（**不带 token**） | `WaitLastSubmitFence()` 无界等待 |
| 同文件（chain 模式） | 由 `ClusterWorkItemGen` 的帧槽录制 | 同上 | `gen->StreamSubmit(...)`（带 token） | `StreamTryRetire` |
| 对照：`GPUCullSystem.cpp:2383` | `device_->CreateComputeCommandBuffer(...)`（**引擎封装**） | 帧队列 | 引擎提交 | token + use set |

结论一：**「Cluster 走裸 `vkQueueSubmit`」不成立**。两条 Cluster 路径都已经用引擎 `graph::DeviceQueue`
（不是 `vkQueueSubmit`），且 Stream 路径已经产出 `GpuSubmissionToken` 并用 `IsSubmissionComplete` 判定完成。
所以本节点不是「从零建凭据」，而是「把已有的部分凭据铺平到全部路径，并接上 use set」。

结论二：**真正缺的是 use set**。`VulkanCmdBuffer` 基类持有 `ResourceUseSet use_set` 并提供
`GetUseSet()`（`inc\hgl\vk\VKCommandBuffer.h:39/:59`）；`GPUCullSystem` 的 cull dispatch 走
`CreateComputeCommandBuffer` 因而有 use set；而 Cluster 两条路径用的是
`VulkanDevice::CreateCommandBuffer(name)`（`VKDevice.h:565`，返回裸 `VkCommandBuffer`），
**两次 `git grep GetUseSet` 在 `ClusterWorkItemGen.cpp` / `ClusterCutProbe.cpp` 均 0 命中**。
因此这两个文件里 `buffer_manager_->RegisterDeviceBuffer(...)`（`ClusterCutProbe.cpp:457-584` 共 9 处）
登记的缓冲区**没有任何用途登记**，退役侧无法知道它们是否在飞。

结论三：**同步方式是「私有队列 + 调用内阻塞等待」**。每次 `StreamRun` / 探针运行都新建一个队列，
提交后当场 `WaitLastSubmitFence()`。这在取证/示例语境可接受，但不适合帧内生产路径：既不能与帧提交
共享顺序，也会在渲染线程上阻塞。这属于迁移时要一并解决的结构问题，而非「补一个 token」即可。

### 83.2 四个 meshlet 句柄归 Cluster 迁移

`GPUCullSystem.cpp:1463/:1494/:1522/:1547` 用 `RegisterDeviceBuffer` 发放
`meshlet_work_item_handle_` / `meshlet_work_item_count_handle_` / `late_meshlet_work_item_handle_` /
`late_meshlet_work_item_count_handle_`；消费点位 `:2585/:2999/:3012`（Cluster meshlet 展开的计数与工作项）。
它们是**有身份的已登记缓冲区**，缺的只是「被哪次提交用过」这一维。故这 4 个随
`rh6-cluster-bare-cb-migration` 一起迁移到 `CreateComputeCommandBuffer` + `SubmitDetailed` + use set。

### 83.3 `cull_diagnostic_handle_` 的现状比预期好，但有一个未钉死的前提

实测链路：

1. 登记：`GPUCullSystem.cpp:1566` `RegisterDeviceBuffer(cull_diagnostic_buffer_)`。
2. **写侧已声明**：`:1050` `scheduler.DeclareShadowBuffer(cull_diagnostic_buffer_,0,0,cull_stage,cull_access,true)`
   —— 已进入 `FramePassScheduler` 的 shadow buffer 规划（`inc\hgl\ecs\support\render\FramePassScheduler.h:440`），
   `discard=true` 表示每轮捕获可整段作废，符合诊断语义。
3. 录制：`:2624-2649` 用 `cmd->FillBuffer(...)` 写头部 + `BufferMemoryBarrier2` 后写记录段。
4. 读回：`ProcessCullDiagnosticCapture`（`:1782+`）经 `ReadbackBuffer(device, buffer, ...)`
   （`src\Vulkan\VKBufferReadback.cpp:18`）：`GetReadbackQueue()->WaitQueue()` → staging 拷贝
   （`TextureCmdBuffer`）→ `SubmitDetailed` → `WaitSubmissionComplete(token, 30s)` → `InvalidateMapped` 取数；
   超时/设备丢失移交 `RetireReadbackResources`。

即读回**不是裸映射**，而是 token 证明 + 有界等待 + 残局退休。

**唯一未钉死的前提**：生产者与读回的顺序成立，依赖「读回队列与帧提交同一物理队列」。
`VKTextureReadback.cpp:489` 的注释明确写了这一点（`CreateQueue` 绑定 `graphics_queue`，
「提交顺序即执行顺序，因此不需要排空」），`VulkanDevice::GetReadbackQueue()`（`VKDevice.cpp:1132`）
以 `CreateQueue(name, 16, false, loc)` 创建。但该前提**没有任何断言或回归钉住**：
一旦 `GetReadbackQueue` 被改成独立 transfer 队列，`WaitQueue()` 就不再与 cull 提交排序，
诊断读回会静默读到未完成内容，而现有测试不会失败。

因此 `rh6-cull-diagnostic-lifecycle` 的范围应窄化为：
(a) 把「读回队列与帧队列同物理队列」变成可判定事实（查询/断言/源码钉三者取其一并留证），
而不是仅靠注释；(b) 让诊断缓冲区在退役侧同样有「谁用过」的凭据关系，使后续
`rh7-production-retire-wiring` 接线时不会把它当成无主缓冲区；(c) 覆盖「捕获请求在飞时设备重置/关闭」。

### 83.4 交接边界

| 节点 | 范围 | 不属于该节点 |
| --- | --- | --- |
| `rh6-cluster-bare-cb-migration` | 4 个 meshlet 句柄：`CreateCommandBuffer` → `CreateComputeCommandBuffer`；use set 登记；`StreamSubmit`/非 chain `Submit` 两条路径都取 token；去掉帧内无界 `WaitLastSubmitFence`（改为 token + 泵） | 诊断缓冲区；交换链；退休入口接线 |
| `rh6-cull-diagnostic-lifecycle` | 上述 (a)(b)(c)；保留 `discard=true` 语义与既有有界读回 | 4 个 meshlet 句柄；Cluster 提交形态 |

两者都不以「管线/缓冲退休入口已接线」为前提——那归 `rh7-production-retire-wiring`；本节点只保证
「提交有凭据、用途有登记」。
### 83.5 顺带发现的节点 id 不合规问题（阻塞 `cluster-bare-cb-migration` 置 done）

门禁的身份校验要求 `task` 匹配 `^rh[0-9a-z]+-[a-z0-9-]+$`（`check-resource-task-evidence.ps1`
第 1 节）。据此：

- 本节所记录的调查节点原名 `cluster-cb-audit` **不符合**该正则，已在落库前改名为
  `rh6-cluster-cb-audit`（图内 id、前置引用与本文件同步）。
- 既有节点 `cluster-bare-cb-migration` 同样**不符合**该正则。它至今未暴露，是因为该节点一直是
  `planned` 且没有任何证据文件——门禁只在任务声明完成时才校验 id。

因此 `cluster-bare-cb-migration` 在实现并置 done 之前，必须先把 id 改为合规形式
（建议 `rh6-cluster-bare-cb-migration`），并按下面顺序处理，避免连带破坏已完成的证据：

1. 改图内节点 id 与 `rh11-push-remotes` 的前置条目；计数不变（节点/边/推送依赖数量均不变）。
2. 同步本文档与 `resource-handle-r6-compute.md` / `-coverage-gate.md` / `-model-indirect.md` 的引用。
   其中 `§75` 属**历史条目**，按既有约定保留当时快照不改写，改为在条目旁注明「该 id 后续已更名」。
3. 已完成的 `rh6-compute` / `rh6-coverage-gate` 证据不需重做：门禁的「旧构建」判据以证据自身
   `commit` 为界（`git log -1 --format=%ct <commit> -- <source>`），后续提交改动源文件不会使其失效；
   只需保证改完后工作区无未提交漂移。
4. 改完后重跑全量自检确认 G1/G2 与逐节点门禁无回归。

本条不改变 `cluster-bare-cb-migration` 的功能范围，只声明一个必须先做的机械前置。

**执行记录**：上述机械前置已由会话任务 `rh6-cluster-id-normalization` 完成——图内 id 与
`rh11-push-remotes` 前置条目已更名为 `rh6-cluster-bare-cb-migration`（142 节点 / 568 边 /
推送依赖 141，计数不变）；本文档与三份 r6 文档的活引用已同步（§75 保留快照并加旁注），
历史证据 JSON 不回改；全量自检重跑无回归。本节保留发现时的旧 id 快照，后续引用一律用新 id。

### 83.6 执行记录：rh6-cluster-bare-cb-migration（实现提交 `7ed2a673f`）

按 §83.4 边界完成 Cluster 裸命令缓冲迁移，采用**路线 A**（改公共 Stream 签名 + example 同步）。
调查确认只有 wrapper `SubmitDetailed(VulkanCmdBuffer*)`（`VKQueue.cpp:678`）经 `UseSetSubmitGroup`
绑定 per-CB 用途集，裸 `SubmitDetailed(const VkCommandBuffer*)` 完全绕过，故否决保留裸签名的路线 B。

| 文件 | 改动 |
| --- | --- |
| `ClusterWorkItemGen.h/.cpp` | `Run`/`StreamRun` 改 `CreateComputeCommandBuffer` + `AutoDelete` 所有权；`StreamRecord`/`StreamSubmit` 签名改 `graph::VulkanCmdBuffer*`，`StreamSubmit` 返回四态 `SubmitResult`（Submitted 存 token、DeterministicNotSubmitted 复位、Failed/Unknown 冻结槽位）；`PendingRun.cmd` 拥有 CB、`StreamSlot.recorded_cmd` 非拥有 + `owned_cmd` 拥有；settle/discard/retire 收敛用途后才 gated `vkResetCommandBuffer`，残局保留队列与缓冲 |
| `ClusterCutProbe.h/.cpp` | `Dispatch` 重写为 wrapper CB + `MemoryBarrier2`（移除 `dev_attr` 查询）+ 9 条 `RecordComputeUse`；chain/non-chain 提交取 `SubmitResult`，单一 `retain` 条件式覆盖四态；非链式成功路径 `SettleComputeSubmission` + `ConfirmUseReset` 后由 `AutoDelete` 销毁 CB；`WaitPending` 退休/销毁 |
| `GPUCullSystem.cpp` | `RecordCullDispatchUses` 补 4 个 meshlet 输出句柄 Write（无效句柄静默跳过），全文件登记 13→17、Write 8→12 |
| `TestBufferHandleLifecycle.cpp` | BO-33d 源码钉计数固定 17/12 |
| `example/.../ClusterCutProbe.cpp` | `RunStreamLifecycleCase` 改 `AutoDelete<VulkanCmdBuffer>` + wrapper `Begin`/`End` + `.IsSubmitted()`；Evidence/Timeout/CutTimeout 三处故意裸阻塞 CB 按设计保留 |

meshlet 4 条 Write 无条件登记：`GPUCullSystem` 无 meshlet 使能开关成员，句柄未启用时为
`BufferHandle()`，`RecordComputeUse` 对无效句柄返回 Ok 静默跳过，等价于按条件生效。
`SettleComputeSubmission` 第三参为非 const 左值引用，故 `Run()` 的 `sr` 去 const，其余调用点传非 const 成员 token。

取证：`build` 与 `build-bridge` × Debug/Release，5 目标构建 exit 0；
`TestBufferHandleLifecycle`/`TestClusterSelectionAbi`/`TestComputePipelineOwnership`/`TestSubmissionTracker`
16 条重放全 passed（证据 `scripts/ci/evidence/rh6-cluster-bare-cb-migration.json`）。
诚实边界：仓库无 `.spv`/`.comp`，台架不执行真实 `vkCmdDispatch`，Failed/Unknown 分支无真机覆盖，
由源码钉与 example 提交守卫代偿；诊断缓冲区读回同物理队列前提、交换链与退休入口接线归后续节点。

## 84 rh7-pass-retire：通道级管线收割与关闭前可见性

§82 把缺口定在三条：推迟管线无人收割、GPU 在飞退役未接线、关闭前无泵空。本节关闭第一条与第三条的
一半，并给出第二条的驱动入口；不改变任何既有判据。

### 84.1 改动

| 位置 | 改动 |
| --- | --- |
| `inc\hgl\graph\module\RenderPassManager.h` | 新增 `DrainDeferredPipelines()`、`PumpPipelineRetirements(oracle)`、`PendingPipelineRetirementCount()`；前向声明 `SubmissionCompletionOracle` |
| `src\SceneGraph\module\RenderPassManager.cpp` | 三个入口逐通道遍历 `RenderPassIndex` 并转发；`DrainDeferredDestroy()` 末尾成对调用 `DrainDeferredPipelines()`；`Release()` 在 `TryCloseAndTakeAlive` 之前先收割，并用 `PendingPipelineRetirementCount()` 统计未能证明完成的退役、`GLogWarning` 如实报告 |
| `src\ecs\tests\TestRenderPassOwnership.cpp` | 新增 RP-11 九条断言（三个入口存在、帧边界成对、遍历全部活通道、泵带预言机、关闭前收割与统计、告警可见） |

为什么遍历 `RenderPassIndex` 而不是槽表内部迭代：索引就是「本管理器发放过的全部活通道」的权威清单，
通道释放时先摘索引，因此不需要额外过滤失效身份；这也避免了给槽表新增一套迭代 API。

### 84.2 为什么这是「接线」而不是「改判据」

- 收割仍只取 `TakePendingReleased`，借用未归还的载荷不动；没有新增任何绕过借用的删除路径。
- 泵仍是 `PumpEnqueued(oracle)`，`Pending` / `Unknown` / 无 oracle 一律保留。
- 关闭前的统计只**报告**，不强行销毁：未证明完成的退役按既有 fail-closed 语义保留。

### 84.3 仍未闭环（明确不属于本节点）

1. `RetirePipeline` 与 `PumpPipelineRetirements` 仍**没有生产调用者**——何时退役、用哪个 token
   属于 `rh7-production-retire-wiring`；本节点只提供「有 oracle 就能泵」的入口与逐通道遍历。
2. 通道域仍是 `CpuOnly`。改为 `DeviceBound` 需要 `context_id`/`device_generation`，属既有语义债，
   归 `rh7-production-token-contract` 之后的接线阶段。
3. 关闭前不做「泵到 0」的强制重试：没有生产调用者时泵也没有可泵对象，强行重试只会变成空转。

### 84.4 验证

`TestRenderPassOwnership` 在 `build` 的 Debug 与 Release 两配置通过（含新增 RP-11）；
`TestDeferredDrainWiring`、`TestPipelineHandleLifecycle`、`TestResourceTelemetryProductionLifetime`
（真机 GPU，含 PL8 的 `ReleaseRenderPass` + `DrainDeferredDestroy` + `ReleasePipeline` 路径）在 Debug 均通过。
## 85 rh11-validation-gaps-audit：历史验证缺口的实测复现结果

`doc/resource-handle-r6-coverage-gate.md` 第 5 节列了六条「诚实边界」，其中数条被后续提交修掉或
本可复核而未复核。本节逐条实测，只记录**本次可复现**的结论。基线 `a926023a8`。

### 85.1 逐条复现

| 边界 | 本次实测 | 判定 |
| --- | --- | --- |
| `TestCaptureGroup` 链接失败（`DebugCaptureQueue` 8 个符号未解析） | `build-bridge`（`ULRE_ENABLE_DEBUG_BRIDGE=ON`）`cmake --build build-bridge --config Debug --target TestCaptureGroup` **EXIT=0**；`ctest --test-dir build-bridge -C Debug -R ^TestCaptureGroup$` **1/1 通过** | **已修复，不再复现** |
| 全量构建不可作门禁（`sndfile.lib` 全仓缺失） | `build` 的 `CMakeCache`/`.sln` 内无 sndfile 目标，`build\out` 下无任何 `sndfile*` 产物；仅在 `CMAudio\src\libsamplerate\cmake\FindSndFile.cmake` 与 `build\.cmake\api\...\target-SndFile__sndfile-*.json` 出现 | **仍成立**，但原因收窄为「ULRE 解决方案未接入 SndFile 目标」，不是无处可得 |
| `CTest -L resource_handle -N` 返回 0 项 | 同命令实测 **Total Tests: 45** | **已失效**（标签过滤可用）；`-R ^名$` 仍应作为更严的惯例保留，但不再有「过滤不可用」的理由 |
| 仓库无 `.spv`，故不执行真实绘制 | `git ls-files '*.spv'` = **0**；但 `build\cache-hot\shader-cache\stage\` 下有 **841** 个 `.spv`（运行期着色器缓存生成） | **部分失效**：源树无产物成立，但真机绘制所需 SPIR-V 可由缓存获得，故「不执行真实绘制」是策略选择而非硬阻塞 |
| CG 源码钉只覆盖已枚举文件 | 本节未改 CG 清单，无新证据 | **仍成立**（人工维护局限不变） |
| 本节点零生产代码改动 | 本节为文档型调查 | 仍成立 |

### 85.2 对后续节点的影响

1. `rh11-gpu-evidence-harness`：真机取证不再受「无 SPIR-V」限制，应把「先跑一次示例生成 shader cache，
   再按缓存取 SPIR-V」写进载体流程；`TestCaptureGroup` 可直接作为 debug-bridge 侧的可用覆盖来源。
2. `rh9-build-matrix`：全量构建仍不能整体作门禁，但可以按「解决方案内已存在的目标」逐目标构建并留证；
   把 SndFile/CMAudio 是否接入 ULRE 解决方案单独记录，不与本任务混淆。
3. `rh6-coverage-gate` 第 5 节的第 3/4/6 条应更新为上面的实测结论；该节其余条目保留。
   本节不直接改那份文档，避免与其证据的 `sources` 快照混淆，改由对应节点收口时同步。

### 85.3 修复与定向构建的边界（交接）

- 不修 `sndfile`：它不是资源生命周期链上的依赖，强行为全量构建补库会引入与本任务无关的构建面。
- 不把 841 个缓存 SPIR-V 纳入仓库：它们属于构建产物，取证时应记录生成方式与路径，而不是提交二进制。
- `TestCaptureGroup` 既已通过，后续任何节点都不得再以「它链接失败」为由把它排除在覆盖之外。
### 85.4 顺带确认的证据链深度上限

本节点把 `rh6-coverage-gate` 声明为前置时，节点门先是报「前置 `rh6-coverage-gate` 的证据文件未通过门禁」。
逐层复现后定位为**证据链深度上限 6**：`check-resource-task-evidence.ps1` 以 `RH_GATE_DEPTH` 计数，
`$depth -ge 6` 即判「证据链过深，疑似循环引用」。`rh6-coverage-gate` 的递归链正好在第 6 层收尾，
因此本身能通过；一旦在它之上再加一层引用（本节点），同一条链就被推到第 7 层而失败。

正确做法不是放宽上限，而是对**已足够深的节点改用提交捷径**：前置条目同时给出 `commit`，门禁只要
校验该提交存在、是 HEAD 祖先、且提交主题以任务 id 开头，即终止该分支递归。本节点因此把
`rh6-coverage-gate` 记为 `commit: 7f1b137e5`（其证据落盘提交，主题以任务 id 开头）。

这与 `7f1b137e5` 的提交主题「…规范化前置链深」一致——上一轮已经踩过同一个坑。后续新增节点若挂在
`rh6-coverage-gate` 或更深的位置，应直接采用提交捷径，不要试图增加深度阈值。
## 86 rh11-gpu-evidence-harness：并行取证子进程参数引用的修复

### 86.1 缺陷与根因

`scripts/ci/run-evidence-matrix.ps1` 的并行分支用
`$argList += @("-Device", $Device)` 组装后用 `Start-Process -ArgumentList $argList` 拉起子进程。
PowerShell 的 `-ArgumentList` 收到**数组**时只做空格拼接、不做命令行级引用，于是含空格的值
到子进程会变成多个独立参数：设备名 `AMD Radeon RX 6700 XT` 被子进程看到为
`-Device AMD` + `Radeon` + `RX` + `6700` + `XT`，报
`A positional parameter cannot be found that accepts argument 'Radeon'`（§80.2 已复现该现象）。

同类风险不止设备名：`$env:TEMP`、日志目录、仓库路径都可能含空格，且 `-Sources/-Tests/-Configs`
是逗号拼接后整体传入，任一元素含空格都会触发同一问题。

### 86.2 修复

| 位置 | 改动 |
| --- | --- |
| `scripts/ci/run-evidence-matrix.ps1` | 新增 `Quote-ProcessArg` / `Join-ProcessArgs`，按 Windows 命令行规则对含 `\s` 或 `"` 的值加双引号并转义尾部反斜杠；所有子进程参数改经 `Join-ProcessArgs` 生成单一命令行字符串 |
| 同文件 | 新增 `-DumpArgLine` 开关：只打印真正会交给子进程的那一行并退出（供回归测试驱动，不复制引用规则） |
| `scripts/ci/test-evidence-matrix-args.ps1` | 新增 18 项断言：含空格值整体加引号且只出现一次、不得以裸词开头；无空格值不得被加引号；10 个关键参数仍在命令行中 |

判据未放宽：不改变任何取证的构建/测试要求，只修正「参数如何交给子进程」。

### 86.3 验证

- `pwsh -NoProfile -File scripts/ci/test-evidence-matrix-args.ps1` → 18 项全过。
  其中 A1 直接断言原缺陷形态（`-Device AMD `）不再出现；A4 用对照值证明没有过度加引号。
- 真实并行路径：`-Dirs build,build-bridge -Parallel -SkipBuild -Tests TestRenderPassOwnership
  -Device "AMD Radeon RX 6700 XT"` → 两个子进程各自输出 `矩阵完成：tests=1 FAIL=0`，
  退出码 0，不再出现 `positional parameter` 报错。修复前的同一调用在两个子进程里都失败。

### 86.4 后续（仍归本节点但未在本步完成）

真机 GPU 回读取证载体（设备枚举、回读校验、日志目录约定）需要真实设备与具体用例；
按 §85.1，`.spv` 由运行期 shader cache 生成（`git ls-files '*.spv'` 为 0，
`build/cache-hot/shader-cache/stage` 下 841 个），因此载体流程应「先跑一次示例生成缓存，
再按缓存取 SPIR-V」，而不是要求仓库内提交二进制。该部分与 `rh11-gpu-{geometry,texture,pipeline}`
的具体用例一起收口，本节只交付「参数引用正确、并行子进程不再拆词」这一必要前置。
## 87 rh7-font-retire：字体数据源推迟销毁的生产收割点

### 87.1 审计口径

`doc/resource-handle-inventory.md:273` 记录的字体缺口是「未找到缓存中 `FontDataSource` 的销毁点、
无句柄、无 owner 关闭」。`rh4-text-font` 之后前三项已补齐（身份表 `FontSourceSlotMap`、借用
`FontSourceBorrow`、`ReleaseFontSource` / `CloseFontSourceCache`），但遗留一项：

- `ReleaseFontSource`（`src\SceneGraph\font\FontDataSourceManage.cpp:164`）的 `DeferredUses`
  分支只把载荷留在 `pending_released`；
- `DrainFontSourceDestroy`（`:199`）**全仓没有生产调用者**，只被 `CloseFontSourceCache` 调一次。
  而字体缓存是**进程级**静态对象，`CloseFontSourceCache` 在正常退出路径上也不一定被调用。

即：借用中释放的字体数据源会一直留到进程结束——不是 UAF（那是 fail-closed 的语义），但是
「推迟表无人收割」这一条与 `rh7-pass-retire`（§82.4 第 1 条）同构的缺口。

### 87.2 改动

| 位置 | 改动 |
| --- | --- |
| `inc\hgl\graph\font\FontSource.h` | 新增 `uint32 PendingFontSourceDestroyCount();`（只读挂起量） |
| `src\SceneGraph\font\FontDataSourceManage.cpp` | 实现为 `slots.PendingReleaseCount()`；注释明确「不得用 `TakePendingReleased` 采集」 |
| `src\SceneGraph\render\GraphicsContext.cpp` | `DrainDeferredResources()` 在本帧边界追加 `DrainFontSourceDestroy()`，并说明字体缓存是进程级、该调用对借用中的载荷无副作用 |
| `src\ecs\tests\TestFontSourceOwnership.cpp` | 新增 F5 九条断言（见 87.3） |

为什么放在 `GraphicsContext::DrainDeferredResources()` 而不是新增全局钩子：那是仓库既有的
「借用已全部退出之后的第一安全点」（最外层帧收口与 `Shutdown` 前都会调用），字体推迟表同样需要
这个时机；函数只取 `TakePendingReleased`，因此在任何位置调用都不会提前销毁在用数据源。

### 87.3 回归（F5，九条）

| 断言 | 含义 |
| --- | --- |
| 初始推迟表为空 | 起点可判定 |
| 借用成功 | 前置条件成立（非跳过路径） |
| 借用中 `ReleaseFontSource` 被受理 | 推迟而非拒绝，语义不变 |
| 释放后身份立即失效 | 句柄不指向已退役载荷 |
| 推迟表恰好 1 条 | 挂起量如实反映 |
| 借用未归还时收割保留载荷 | 不提前销毁 |
| 借用归还后收割清空推迟表 | 收割生效 |
| 收割后存活数为 0 | 物理销毁确实发生 |
| 重复收割幂等 | 不二次销毁、不报错 |

环境前提：本机存在 `微软雅黑`（`InstalledFontCollection` 实测 `Microsoft YaHei` 可用），
因此 F4/F5 走真实路径而非跳过分支。

### 87.4 仍未闭环

- **没有按提交凭据的退役**：`FontDataSource` 是 CPU 侧字形数据，其图集纹理由
  `TileFont` / 纹理管理器拥有，故本节点不引入 `GpuSubmissionToken` 形状的凭据。若后续证明
  某条路径会把数据源指针送进 GPU 侧长期引用，须另立节点，不得在此假称已覆盖。
- **`RefCount` 普查仍是第二道闸**：`ReleaseFontSource` 与 `CloseFontSourceCache` 都先普查
  `FontDataSource::RefCount()`。`FontSource` 聚合体已改为只持 `FontHandle`（`rh4-text-font`），
  该普查现为兼容层兜底，不是主判据。
- **生产退役调用点**：谁在何时 `ReleaseFontSource`（例如按 LRU 淘汰字体）属
  `rh7-production-retire-wiring`，本节点只保证「有推迟就有收割」。
## 88 rh7-sampler-retire：关闭序列先摘描述符引用再销毁采样器

### 88.1 现状核实（不重复造 S5）

`前置 B / S5` 的采样器所有权收敛已经落地，本节先确认后再找**仍未闭环**的一条：

- `SamplerManager`（`inc\hgl\graph\module\SamplerManager.h`）用 `AutoIdObjectManager` 持有 `Sampler*`；
  `Release(Sampler*)` 走计数，归零即 `rm_samplers.Release(id, true)` —— **真正删除并摘表**，
  不是只减计数（该缺陷已修）。
- `BindlessTextureManager`：`RegisterSamplerHandles`（非拥有，只写 binding=1 描述符，
  绝不 `vkDestroySampler`）与 `RegisterSamplers`（自建自毁，仅清理 `samplers_owned_` 为真时
  的旧句柄）。`samplers_owned_` 决定销毁权，避免越权。
- 生产路径：`GraphicsContext.cpp:422` 经 `sampler_manager->CreateSampler(...)` 创建，
  `:437` 经 `RegisterSamplerHandles(...)` 登记 —— 与 S5 决策一致。

### 88.2 仍未闭环：关闭顺序与描述符引用相反

`GraphicsContext::Close()` 的 `DestroyDependents` 阶段原本是：

```
SAFE_CLEAR(module_manager)              // ⇒ GraphModuleManager 析构 ⇒ SamplerManager::Release()
                                        //   ⇒ 逐个 delete Sampler ⇒ vkDestroySampler
...
SAFE_CLEAR(bindless_texture_manager_)   // 之后才拆引用这些句柄的描述符基础设施
```

即**先销毁采样器、后拆引用它的描述符基础设施**。Vulkan 的销毁约束是「不得在描述符可能仍引用该
采样器期间销毁」，这里的顺序与之相反：`bindless_texture_manager_` 里的 `samplers_` 数组在
`Destroy()` 里仍然存在，`samplers_owned_` 为假只是「不越权销毁」，并不代表引用关系已经解除。

### 88.3 改动

| 位置 | 改动 |
| --- | --- |
| `inc\hgl\vk\VKBindlessTextureManager.h` | 新增 `void ClearSamplerHandles();` |
| `src\Vulkan\VKBindlessTextureManager.cpp` | 实现：只 `samplers_.Clear()` + `samplers_owned_ = false`，**绝不** `vkDestroySampler`；若发现仍有自建句柄则 `LogWarning` 要求调用方先自行销毁 |
| `src\SceneGraph\render\GraphicsContext.cpp` | `DestroyDependents` 阶段在 `SAFE_CLEAR(module_manager)` **之前**调用 `ClearSamplerHandles()` |
| `src\ecs\tests\TestSamplerOwnership.cpp` | 新增 SM-8 五条断言（见 88.4） |

为什么不是在 `Close()` 里提前 `SAFE_CLEAR(bindless_texture_manager_)`：那样会提前拆掉其他模块
在 `Release()` 期间可能仍要用的描述符布局。摘引用是**最小充分**动作。

### 88.4 回归（SM-8，五条）

| 断言 | 含义 |
| --- | --- |
| bindless 暴露 `ClearSamplerHandles()` | 入口存在 |
| 实现只 `samplers_.Clear()` | 只放弃登记 |
| 实现内**不得**出现 `vkDestroySampler` | 销毁权仍在 SamplerManager |
| `ClearSamplerHandles()` 出现在 `SAFE_CLEAR(module_manager)` 之前 | 先摘引用 |
| 摘引用在模块销毁与 bindless 销毁之间 | 顺序落在正确窗口 |

### 88.5 诚实边界

- 本节点不新增「按提交凭据退役采样器」：采样器全部是**预设、模块生命周期**持有，
  没有逐条退役的调用方；凭空造一条 `RetireSampler(token)` 只会留下无人驱动的死代码。
- `RegisterSamplers`（自建自毁）保留为兼容入口，但生产路径已不用；其销毁仍受
  `samplers_owned_` 约束。
- 若将来出现采样器逐条淘汰的真实需求，应在 `SamplerManager` 上引入身份 + 借用 + 帧边界延迟销毁，
  而不是在 bindless 侧做第二次所有权。
## 89 rh7-target-retire：推迟回收的兜底与关闭语义复核

### 89.1 现状核实（目标侧的退役契约已相当完整）

`RenderTargetManager::Destroy`（`src\SceneGraph\module\RenderTargetManager.cpp:584`）按下列顺序处理：

1. **借用中整体拒绝**：`target_slots.BorrowCountOf(handle) != 0` ⇒ 直接返回 false，身份与设备资源都不动。
   注释写明为什么不「先失效身份再推迟」：目标没有第二份所有权记录，身份一失效而销毁又没完成，
   调用方再也无法按句柄表达「我还要它」，这与管线不同（管线是可重建的派生资源）。
2. **设备静默并计入关闭报告**：走 `RunRawQueueOp(..., WaitIdleResult)`，既完成等待又让这次未经 tracker 的
   队列操作进入关闭报告；容忍 `DEVICE_LOST`（设备已终态，但对象仍须释放）。
3. **身份失效**：`ReleaseSlot`；若在「借用检查」与「释放」之间被抢到借用（跨线程误用），
   返回 false 并把载荷留在推迟表，由 `DrainDeferredTargets` 收割。
4. **占用回收**：归还数据槽带（`slot_bands.ReleaseBand`）、解绑渲染目标纹理、销毁附件纹理。

`DrainDeferredTargets` 已由 `GraphicsContext::DrainDeferredResources()` 在最外层帧收口与 `Shutdown`
前调用（`TestDeferredDrainWiring` 钉住），因此目标侧的推迟回收**已有生产收割点**。

### 89.2 仍未闭环：登记缺失时静默丢载荷

`DrainDeferredTargets` 原实现只在 `registry` 里找到对应条目时才 `delete rt`。若条目已不存在
（登记与槽表失配、或该条目被别处先摘掉），循环体自然结束、**既不销毁也不告警**：

- 载荷已被槽表交出 ⇒ 任何句柄都解析不到它；
- 登记也已不存在 ⇒ 没有任何清单能再指认它；
- 结果是**不可观测的内存泄漏**：不报错、不计数、关闭报告也看不到。

这与其兄弟路径（`~RenderTargetManager` 的兜底、`Release()` 逐条走 `Destroy`）的「宁可告警也不静默」
口径不一致。

### 89.3 改动

| 位置 | 改动 |
| --- | --- |
| `src\SceneGraph\module\RenderTargetManager.cpp` | `DrainDeferredTargets` 增加 `found` 标记；未命中登记时 `GLogError` 报出指针并 `delete rt`，注释说明为何此时销毁是安全的（带与绑定早已处理过） |
| `src\ecs\tests\TestRenderPassOwnership.cpp` | 新增 RP-12 四条断言 |

### 89.4 回归（RP-12，四条）

| 断言 | 含义 |
| --- | --- |
| 存在 `bool found = false;` | 命中与否可判定 |
| 存在 `if (!found)` 分支 | 未命中必须显式处理 |
| 分支内有 `GLogError(` | 泄漏必须可见 |
| 分支内有 `delete rt;` | 不得把载荷留在内存里 |

### 89.5 诚实边界

- **不做「每目标凭据退役」替换现有 `WaitIdle`**：`Destroy` 现在是全设备静默，确实是停顿，但把它改成
  按 token 证明完成需要每目标一条提交记录，属跨模块改造（与 §82.4 的管线形状不同：目标是
  不可重建资源、没有第二个所有者）。未经真实用例驱动的替换会引入更难验证的窗口，故本节不承诺。
- 本节点不改借用拒绝语义（`Destroy` 在借用中一律返回 false），也不改关闭报告中 `RunRawQueueOp` 的记账。
- 登记与槽表失配本身仍应视为缺陷：本节的兜底是「可见 + 不泄漏」，不是「已修复失配」。
## 90 rh6-swapchain-use-set：交换链复用前收敛用途集合（第 7 类 choke）

`doc/resource-handle-r6-coverage-gate.md` 诚实边界第 1 条记的是「`VKSwapchainRenderTarget.cpp` 的
`TxConvergeForReuse` / `TxRetireAll` 仍未接 `TxConvergeUseSet`，只有源码钉、没有真机提交证据」。
本节补上这条接线。

### 90.1 缺口

离屏 `RenderTargetData` 有**两套账**：帧提交事务（`FrameSubmission`，记 `active_refs` 与依赖 serial）
与命令缓冲的用途集合（`VulkanCmdBuffer::ResourceUseSet`）。`TxConvergeForReuse` 里两者一起收敛：
先 `TxProveSubmitted`（事务侧），再 `TxConvergeUseSet`（用途侧，`VKRenderTargetData.cpp:245`），
最后复核「事务已证明而用途仍有在飞」即判不一致。

交换链侧只有前一半：`SwapchainRenderTarget::TxProveSubmitted`（`:199`）在依赖全同队列后直接
`TxRetireActiveRefs` 返回，**从未回报过命令缓冲的用途集合**。后果是交换链帧用到的资源
在用途侧永远挂着未证明提交 ⇒ 一旦资源退休路径按用途集合判定，会被永久挡死；
而两套账不一致本身也无法被发现（因为它只对一套账）。

### 90.2 改动

| 位置 | 改动 |
| --- | --- |
| `inc\hgl\vk\VKRenderTargetSwapchain.h` | 新增 `bool TxConvergeUseSet(uint32_t slot,FrameSubmission &tx,RenderCmdBuffer *cmd,const char *why);` |
| `src\Vulkan\VKSwapchainRenderTarget.cpp` | 实现与离屏同构：读 `GetReport` → `submits_live==0` 直接返回（覆盖「从未接入用途」「已证明完成」「reset 后历史被清空」三种情形，避免把 unknown-submission 造成误锁）→ 按 `qid` + 依赖 serial 逐条 `ReportCompletion` → 复核 `submits_live>0` 判不一致 |
| 同文件 `TxConvergeForReuse` | Submitted 分支在 `TxProveSubmitted` 之后调用 `TxConvergeUseSet(slot,tx,GetRenderCmdBuffer(),"slot-reuse")`，失败即硬阻塞该槽 |
| `src\ecs\tests\TestRetirementCredentialClock.cpp` | 新增 `TestSwapchainUseSetConvergence()` 六条断言 |

只收敛「即将被复用的那个命令缓冲」（`GetRenderCmdBuffer()` = 本帧 acquire 到的 image 的缓冲），
不遍历其它槽——它们各自在自己的 `TxConvergeForReuse` 里收敛。**`TxRetireAll` 不改**：那是销毁路径，
设备已静默且不会再有复用，用途集合残留不影响任何回收判定，此时强行回报反而要猜 slot→image 映射。

### 90.3 回归（六条）

入口存在；实现读 `GetReport`；按 `qid` 与提序号 `ReportCompletion`；复核 `submits_live>0`；
`TxConvergeForReuse` 内调用点带 `"slot-reuse"`；收敛失败硬阻塞（日志文案「用途集合未能收敛⇒硬阻塞该槽」）。

`TestRetirementCredentialClock` 在 `build` 的 Debug/Release 与 `build-bridge` 的 Debug 三配置通过
（`inc/hgl/vk/` 公共头改动按门禁要求提供 bridge 证据）。

### 90.4 诚实边界

- **没有真机 WSI 提交证据**：本仓库测试不走真实交换链 present 循环，因此本节证明的是
  「接线存在且形状与离屏一致」，不是「真机上第 7 类 choke 已被观测到收敛」。真机证据归
  `rh11-gpu-*`。
- 未改 `TxProveSubmitted` 的跨队列硬阻塞语义；未改 present 成败不改写「已提交」事实的红线（A3）。
## 91 rh6-cull-diagnostic-lifecycle：诊断缓冲区的生命周期边界与既有依据

§83.3 已把 5 个句柄拆成两件事：4 个 meshlet 工作项句柄归 `rh6-cluster-bare-cb-migration`，
`cull_diagnostic_handle_` 单列。本节按 §83.3 收窄后的三项完成。

### 91.1 已有的两条依据（先确认再补）

1. **写侧已进调度器规划**：`GPUCullSystem.cpp:1050`
   `scheduler.DeclareShadowBuffer(cull_diagnostic_buffer_,0,0,cull_stage,cull_access,true)`。
   `discard=true` 表示每轮捕获可整段作废，符合诊断语义。
2. **读回不是裸映射**：`ProcessCullDiagnosticCapture` 经 `ReadbackBuffer(device,buffer,...)`
   （`src\Vulkan\VKBufferReadback.cpp:18`）：`GetReadbackQueue()->WaitQueue()` → staging 拷贝
   （`TextureCmdBuffer`）→ `SubmitDetailed` → `WaitSubmissionComplete(token, 30s)` → `InvalidateMapped`；
   超时/设备丢失移交 `RetireReadbackResources`。

### 91.2 本次补的：把上述依据变成可判定断言

`src\ecs\tests\TestBufferHandleLifecycle.cpp` 的 `TestChokeCoverageContract` 新增 CG-9 五条：

| 断言 | 含义 |
| --- | --- |
| `DeclareShadowBuffer(cull_diagnostic_buffer_,` 恰好 1 处 | 写侧声明唯一，不得被第二条路径绕过 |
| `ReadbackBuffer(` 至少 1 处 | 读回必须走统一入口，不得裸 `Map` 生产内存 |
| `GetReadbackQueue()` 恰好 1 处 | 读回队列的取得点唯一（同物理队列假设只有一处依赖点） |
| `WaitQueue()` 恰好 1 处 | 读回前必须先让该队列静默 |
| `SubmitDetailed(` 与 `WaitSubmissionComplete(` 各 1 处 | 提交必须有界证明完成，不得无界等待 |

### 91.3 顺带修正一条已失效的断言

同一文件的 BO-36 第 36g 条原断言「交换链侧尚未接入用途收敛」（要求
`CountOccurrences(sc,"TxConvergeUseSet")==0`）。该断言在 `rh6-swapchain-use-set` 落地后**已不成立**，
继续保留会把刚修好的接线判成回归。已改为正向断言：交换链侧必须已接入（定义 + 一处调用），
且只在槽复用点、只针对本帧命令缓冲。

### 91.4 诚实边界（未闭环）

1. **「读回队列与帧提交同物理队列」仍是假设，未变成可判定事实**。`VulkanDevice::GetReadbackQueue()`
   以 `CreateQueue(name,16,false,loc)` 创建，`VKTextureReadback.cpp:489` 注释写明「与帧提交同物理队列…
   因此不需要排空」，但 `DeviceQueue` 目前**没有队列族/物理队列身份访问器**，所以只能在
   调用点数量上钉住「只有一个依赖点」，无法在运行期断言两者同队列。
2. **捕获在飞时设备重置/关闭的用例未补**：需要真实设备上的 capture + reset 交错驱动，
   归 `rh11-gpu-*` 的真机用例。
3. 诊断句柄在**退役侧**仍只有调度器声明这一层关系，尚未纳入统一用途/凭据账；
   接它归 `rh7-production-retire-wiring`（本节点只保证接线时不会把它当无主缓冲）。
## 92 rh8-reference-snapshot：引用快照的规范形式与回归判定

`rh8-snapshots` 已交付「账本 RefreshAll + 帧边界一致快照」。缺的是**可回归比对**：现值是
`ResourceTelemetryLedger::Snapshot`（行数组 + 总数字段），行序取决于发布顺序，直接比对会随
注册顺序漂移，无法作为基线。本节把它变成可判定文本。

### 92.1 规范形式

`TestResourceTelemetryLedger` 新增 `CanonicalRow` / `CanonicalSnapshot`：

- 首行输出总数字段（`total_live` / `stale` / `wrap` / `pending` / `borrowed` / `pub_rej` /
  `refresh` / `publishers` / `breach`）；
- 行**按 `kind` 数值升序**输出（不按发布顺序），字段固定顺序、全部为十进制无填充；
- 行字段覆盖 `Row` 的全部 22 项（含 `rh8-lifecycle-metrics` 的借用/推迟/预留字段），
  任一字段变化都会改变文本。

### 92.2 回归（RS-1 七条）

| 断言 | 含义 |
| --- | --- |
| 同一状态两次采集逐字节相同 | 规范形式稳定，可作基线 |
| `total_live` == 逐行 `live` 之和 | 快照内部自洽 |
| 两个 kind ⇒ 两行 | 行数不虚增 |
| 状态变化后文本必须变化 | 回归能真正捕获漂移 |
| 变化后几何 live == 2 | 变化落在预期字段 |
| 变化不改变行数 | 只是计数变化，不是结构变化 |
| 几何行 live 必须变 / 纹理行逐字段不变 | 差异可**定位到行**，且不扩散 |

### 92.3 诚实边界

- 本节交付的是**采集与比对口径 + 测试**，不新增生产侧「把基线写盘再比对」的设施；
  落盘与协议暴露（`resource.get_snapshot` 之类）归 `rh9-metrics`。
- 规范文本按 `kind` 在前 256 个数值内枚举排序；`ResourceKind` 当前取值远小于该上界，
  新增大类若越过上界会静默丢行——这是**已知边界**，加新 kind 时需同步该上界。
- 未把快照与真机 GPU 时序绑定：本节只证明「同一时刻读出的快照可回归」，不证明「快照与
  帧边界严格对应」——后者由 `rh8-snapshots` 的 `RefreshAll` 位置与 `TestDeferredDrainWiring`
  的顺序契约承担。

## 93 rh7-production-token-contract：生产 token 契约的源码级钉桩

§80.3 第 2 项把本节点定义为「统一『录制期声明用途 → 提交 token 绑定 → 未提交撤销 / 未知
隔离』的生产契约」，是原会话内 `rh7-ug1` 的权威化，前置为全部 15 个 `rh7-*-retire` 加
§81.3 的 `rh6-swapchain-use-set`。本节按 §91.2 的纯断言型 implementation 先例交付。

### 93.1 现状核实

- `ResourceUseSet` 的四态收敛（`PrepareSubmitShared` / `CommitSubmitShared` /
  `CancelSubmitShared` / `MarkSubmitUnknown`）与 `UseSetSubmitGroup` 的全有全无协议
  （`Prepare` / `Commit` / `Cancel` / `MarkUnknown` / `RollbackLocked`）**实现已在位**，
  由前序 rh5/rh6 节点落地；缺的是把这套语义**逐条钉成可回归断言**。
- `DeviceQueue::SubmitDetailed(VulkanCmdBuffer*,...)`（`src/Vulkan/VKQueue.cpp:668`）是唯一
  经 `UseSetSubmitGroup` 绑用途集的入口，三态分派 `IsSubmitted` / `IsDeterministicNotSubmitted`
  / 其余判不可判定，且分派完成后才 `return result`。
- 15 个前置退休节点的入口凭据形状**已经分化成四族**，但没有任何测试普查过这个分化：
  A 族收裸 `GpuSubmissionToken`，B 族收由成功提交序号导出的行水位，C 族按行触摸记账退休，
  D 族按 §86 / §87.4 / §88.5 / §89.5 的权威边界**刻意不收**提交凭据。
- 既有 `TestSubmissionEvidenceChain` 只覆盖 `VKQueue` → Tracker → `RenderTargetData` →
  `ClusterSelectionSlot` 的单链证据传递，不覆盖用途集状态机，也不覆盖入口形状普查。

### 93.2 仍未闭环（本节点不做）

- `RetireIBO` / `RetireVAB` / `RetireDeviceBuffer` / `RetireComputePipeline` 等入口**仍无生产
  调用点**（§79.6 / §80.2），接线归 `rh7-production-retire-wiring`。
- 「生产侧零调用者」一类否定断言**刻意不写**：后续接线后会假失败，那类门禁归 `rh7-unpin-gate`。
- 对外仍是裸指针 `RenderItem::GetShaderProgram()`；`inc/hgl/vk/VKShaderProgram.h` 的 STL 违规
  待办不在本节点范围。

### 93.3 改动

新增 `src/ecs/tests/TestProductionTokenContract.cpp`（779 行，9 个测试函数 / 198 条断言 /
24 个 `ReadSource`），并在 `src/ecs/CMakeLists.txt` 注册（`add_ecs_test` + `add_test`，
LABELS `ecs;resource_handle;contract`，TIMEOUT 120）。**不新增或修改任何生产入口签名。**

助手与 `TestSubmissionEvidenceChain` 同构（`Check` / `ReadSource` / `ContainsToken` /
`SegmentContains` / `OrderedAfter`），新增 `SegmentLacks`：段内否定断言，anchor 缺失即
fail-closed 判失败，避免整文件否定被别处同名调用误伤（例如 `vkDestroySampler` 在
`VKBindlessTextureManager.cpp` 出现两次，只能对 `ClearSamplerHandles` 段内做否定）。

needle 全部为纯 ASCII，源码中的中文注释不参与匹配。

### 93.4 回归（PT 六族 198 条）

| 族 | 条数 | 钉住的语义 |
| --- | --- | --- |
| PT-1 录制门 | 26 | 四道状态门只接受 `Recording`；预检与帧事务租约先于本地登记；租约失败归还；登记后重算闭包；`RecordDispatchUse` 状态门在转发之前 |
| PT-2 全有全无提交 | 33 | 驱动前预留组；只有 `Submitted` 才交 token；`contract_ok` 校验先于写入凭据；`++reservation_epoch`；任一预留失败整组 `RollbackLocked`；事务绑定先于集合 |
| PT-3 未提交撤销 | 28 | 撤销预留 ≠ 释放用途；`already-submitted` 拒绝丢弃；`not-command-owner` 校验；`LiveSubmitCountLocked()>0u` 禁止重置；未提交事务复用丢弃协议 |
| PT-4 未知隔离 | 27 | 不可判定先传播事务再冻结；冻结不释放用途；回报按 `(queue,serial)` 精确匹配；`Invalid` 完成置 `unproven`；驱动成功却无有效凭据整组判不可判定 |
| PT-5 退休凭据 | 17 | 凭据为必需参数；无凭据拒绝先于身份改动且可计量；`Record` 携带凭据；收割只经完成预言机；不可判定记录保留 |
| PT-6 入口形状普查 | 67 | A 族 14 条 / B 族 15 条 / C 族 21 条 / D 族 17 条 |

PT-6 的关键判定：

- B 族：`UINT64_MAX` 不是可用水位；行水位由成功提交序号导出而不接受帧计数；
  `RetireModelTemplate` 必须显式给水位与回收域，**无默认值**（漏传即编译失败）。
- C 族：`ActiveRowPool::ReleaseByEvidence` / `ReleaseRunByEvidence`
  （`src/Vulkan/buffer/ActiveRowPool.cpp:551-586`）在未知触摸序号时退化为 `UINT64_MAX`
  **永久 pin**；区间水位逐行取最大值后才释放；任一行无记账则整段永久 pin；
  `MaterialTextureReferencePool` 不得转调会退化为 `UINT64_MAX` 的通用入口。
- D 族：`GeometryAssetRegistry.h` / `FontSource.h` / `RenderTargetManager.h` 三处头文件
  **不含** `GpuSubmissionToken`；`VKBindlessTextureManager.cpp` **不存在** `RetireSampler(`
  入口，`ClearSamplerHandles` 只清登记表与所有权标记；`GraphicsContext.cpp` 关闭序列
  `:803` 几何收割 → `:943` 摘描述符引用 → `:948` 销毁模块管理器 → `:1023` 渲染目标静默收割
  → `:1028` 字形收割 顺序成立。

四配置重放：`build` 与 `build-bridge` × `Debug` 与 `Release`，7 个用例
（`TestProductionTokenContract` / `TestSubmissionEvidenceChain` / `TestRetirementCredentialClock` /
`TestClusterSelectionAbi` / `TestSubmissionTracker` / `TestBufferHandleLifecycle` /
`TestComputePipelineOwnership`）共 28 条全部 exit 0，新用例自报「198 项全部通过」。

### 93.5 取证方法约定（可复用）

1. **静态 needle 验证先于构建**：用会话内验证器解析测试文件的 `ReadSource` var→路径映射、
   每函数局部 anchor 表、`main` 实参→形参绑定，逐条模拟 `strstr` 语义判定四类谓词真假，
   要求 `problems: 0` 之后才构建。这可捕获 anchor 拼写错误导致的**假通过**（段内否定断言
   在 anchor 缺失时会退化为恒真）与假失败。核实脚本必须**从被测文件解析路径**，不得手工
   重列，否则会产生「文件不存在」的假警报。
2. **前置扇入大时一律 `commit` + `evidence` 双字段**：本节点前置 16 个，若全部走证据 JSON
   递归会超出门禁 `RH_GATE_DEPTH` 上限 6。按仓库既有 212 处前置的 `commit` 引用形式短路
   一层递归；`commit` 主题均以对应任务 id 开头，可被门禁独立复核。

### 93.6 诚实边界

- 源码契约只证明**形状与顺序**，不证明真机行为；`Failed` / `Unknown` 分支的真机覆盖仍缺。
- 本次不接线任何零调用者入口，也不宣称生产路径已使用该契约。
- D 族的四条否定断言依据 §86 几何两阶段退休、§87.4 字形、§88.5 采样器、§89.5 渲染目标的
  权威边界，是**刻意不加**未验证的凭据，不是遗漏。
## 94 rh7-texture-bindless-clock-migration：纹理与 bindless 槽的退休时钟迁到提交凭据

§71.5 边界表末行把「替换 `TextureManager` 的帧计数退休时钟及其三个消费点，连带
`BindlessTextureManager::UnregisterTexture` / `ReclaimRetiredSlots` 的帧号入参」判为
**违反 R3-G 的大基建**；§80.3 第 3 项据此立节点，理由是「TextureManager 与 Bindless 槽位
时钟是同一所有权切片，必须一起迁」。前置只有 `rh7-production-token-contract`（§93）。
本节点是**生产行为改动**，不是纯断言节点，故取证含真机 GPU 用例。

### 94.1 迁移前的现状核实

- `TextureManager` 自增 `texture_frame_serial_`，`Destory` 以
  `retire_frame = texture_frame_serial_ + HGL_FRAME_SLOT_TOTAL` 造阈值，
  `UpdateUploadQueue` 用同一帧号判到期 —— 与 §71 认定的 F1 同型缺陷。
- `BindlessTextureManager` 另有独立 `frame_serial_`，`UnregisterTexture(unique_id, frame)`
  与 `ReclaimRetiredSlots(frame)` 都收帧号；`BindlessSlotAllocator::Retire` 在槽位层
  **再加一次**帧宽限。同一次纹理销毁因此在三个模块里各自算了一遍阈值。
- geometry 侧已在 `rh7-geometry-retire` 迁到 `DeviceQueue` 提交凭据
  （`GetSubmitCount` / `GetProvenCompletedSerial`），生产接线只有
  `geometry_registry->SetRetireClockQueue(queue)`。纹理侧仍是帧计数 ⇒ **同一帧内两条退休
  时钟不同域**，违反 R3-G 的「阈值与水位同域」要求。
- `Destory` / `UpdateUploadQueue` **已有生产调用者**，不属 §80.2 的零调用者清单，
  所以本节点必须做真机验证，不能只钉源码形状。

### 94.2 改动

新增 `inc/hgl/vk/TextureRetireClock.h`（74 行），把阈值算法收敛成**唯一一份**纯函数三件套：

- `kTextureRetireEpochDelay = 3`（`:42`）—— 与 geometry 侧同口径的宽限；
- `TextureRetireEpochFromSubmit(submit_serial)`（`:53`）—— `submit_serial == 0` 时返回
  `UINT64_MAX`（**永久 pin**），否则 `submit_serial + 宽限`；
- `TextureRetireEpochProven(ready_epoch, proven_completed_epoch)`（`:67`）——
  比 geometry 版多一条 `0ull != proven_completed_epoch` 守卫：**水位 0 是「没有凭据」**，
  不是「第 0 次提交已完成」。

生产侧七个文件的口径统一：

| 位置 | 改动 |
| --- | --- |
| `src/SceneGraph/module/TextureManager.cpp:230` | `Destory` 只算**一次** `ready_epoch`，`:235` 交给 bindless、`:240` 写入待删记录 —— 同一所有权切片共用同一凭据 |
| `src/SceneGraph/module/TextureManager.cpp:574` / `:579` | `GetRetireSubmitSerial` / `GetProvenCompletedEpoch` 分别走 `GetSubmitCount` / `GetProvenCompletedSerial`，未绑定队列返回 `0ull` |
| `src/SceneGraph/module/TextureManager.cpp:588-597` | `UpdateUploadQueue` 顶部取一次 `proven_epoch`，`:591` 回收槽位、`:597` 判纹理本体到期，两边同一个水位 |
| `inc/hgl/graph/module/TextureManager.h:56` / `:62` / `:227` | `PendingTextureDelete.ready_epoch` 默认 `UINT64_MAX`；`retire_clock_queue` 成员；`SetRetireClockQueue` / `GetRetireClockQueue` 与 `GeometryAssetRegistry` 同一约定 |
| `inc/hgl/vk/VKBindlessSlotAllocator.h:105` / `:118` / `:136` / `:145` | `Retire(handle, ready_epoch=UINT64_MAX)` **原样记录**调用方凭据、不再自加宽限；`Reclaim(proven_completed_epoch)` 两遍扫描都只认 `TextureRetireEpochProven` |
| `src/Vulkan/VKBindlessTextureManager.cpp:515` / `:531` / `:534` | 两函数改收凭据并透传；`IsOwner` 主人校验保留（非主人只摘映射，不退休槽位） |
| `src/ecs/support/render/WorldRenderRunner.cpp:2150` | `PumpRetirementAfterSubmit` 追加纹理时钟绑定，与 `:2155` 的 geometry 取**同一个** `DeviceQueue`；target/queue 取值上移到注册表早退之前 —— 纹理回收不依赖 geometry / row 注册表是否存在 |

`texture_frame_serial_` 与 `BindlessTextureManager::frame_serial_` 两个成员**整体删除**，
不是保留后弃用。

### 94.3 语义边界（S1 未消除，本节点不声称消除）

- **固定宽限不是完成证明**。`kTextureRetireEpochDelay` 只是「阈值必须落在若干次成功提交
  之后」的下界，真正的 token 租约与完成预言机接线归 `rh7-production-retire-wiring`。
  这一边界写在 `TextureRetireClock.h` 的注释里，避免后来者把宽限当成安全性证明。
- **双重 fail-closed**：未绑定队列时两个读数都返回 0 ⇒ 阈值退化为 `UINT64_MAX`、水位为 0，
  两道守卫各自都足以阻止回收。无凭据的记录**永不放行**，而不是「立刻放行」。
- **永久 pin 的兜底不是泄漏**：`TextureManager::Release()` 在 `RetireAllowed` 放行后
  **不看凭据**整体 `delete` 全部待删记录；未放行则整体保留并计残留（O1 = leak_and_report）。
  `BindlessTextureManager::Destroy()`（`:321`）只释放描述符缓冲与显存，槽位分配器是纯 CPU
  记账（无 `Clear()` 入口），随管理器析构消失 ⇒ 永久 pin 只意味着**槽号不再复用**，
  不构成 GPU 对象泄漏。

### 94.4 回归

| 用例 | 条数 | 钉住的语义 |
| --- | --- | --- |
| `TestBindlessSlotAllocator` SB-1..SB-5 | 38（3 / 10 / 8 / 8 / 8，另 1 条前置） | SB-3 改写为凭据水位语义；**SB-4** 纯函数边界 8 条（提交计数 0 不得造凭据、宽限相等、阈值单调、水位只到提交点不得判完成、水位 0 不得放行）；**SB-5** 永久 pin 8 条（默认阈值与 `FromSubmit(0)` 都不得被任何有限水位放行，有限水位只放行有界阈值那一条） |
| `TestRetirementCredentialClock::TestTextureRetireClock` | 14 条 / 6 个源 | 三件套存在且点名提交计数口径；**负向钉** `HGL_FRAME_SLOT_TOTAL` / `texture_frame_serial_` / `retire_frame` / `frame_serial_` 在三个文件中都不得回流；两读数函数段内钉 `GetSubmitCount` / `GetProvenCompletedSerial` / `0ull`；`Destory` 段只算一次阈值且两边共用；`UpdateUploadQueue` 段共用 `proven_epoch`；槽位层原样记录 + 只认判定纯函数；runner 段钉 `texture_manager->SetRetireClockQueue(queue);` |
| `TestTextureUploadRetireGPU`（真机） | 自报 77 项 | R1 完成/内容、R2 Queued 取消、R3 InFlight 撤销、R4 派发失败 + 重试，四轮全部改由**真实空提交**推进凭据时钟 |
| 既有钉子保绿 | — | `TestBindlessHandleOwnership` / `TestTextureHandleLifecycle` / `TestGeometryRetirement` / `TestGlobalSSBORowRange` / `TestReadbackTrackedGPU` 全部未改动而通过 |

四配置重放：`build` 与 `build-bridge` × `Debug` 与 `Release`，8 个用例共 32 条全部 exit 0。
真机设备 `AMD Radeon RX 6700 XT`，无验证层报错。

**GPU 时钟泵的硬教训**：首跑 `0xC0000005` + `VUID-vkFreeCommandBuffers-pCommandBuffers-00047`。
`delete RenderCmdBuffer` 会调 `vkFreeCommandBuffers`，命令缓冲仍在 pending 状态时释放即违规。
`tick_clock` 的顺序必须是 `Begin/End` → `SubmitDetailed` → `device->WaitIdle()` → `delete cmd`。
空命令缓冲可以成功提交，因此「推进时钟」不需要伪造任何渲染工作。

### 94.5 仍未闭环（本节点不做）

- 真正的 token 租约 / 完成预言机接线归 `rh7-production-retire-wiring`；本节点只保证
  **口径同域**与 fail-closed，不保证宽限期的安全性证明。
- §80.2 的零调用者入口（`RetireIBO` / `RetireVAB` / `RetireDeviceBuffer` /
  `RetireComputePipeline` 等）仍无生产调用点，不在本节点范围。
- 帧计数负向断言只覆盖本次三个纹理相关文件；**全仓**「帧计数不得作为退休凭据」的门禁归
  `rh7-unpin-gate`。

### 94.6 取证方法约定（可复用）

1. **时钟推进必须用真实提交**：把测试里的 `pump_frames(n)` 换成 `pump_retire(n)` 时，
   每一轮都要走一次真实的 `SubmitDetailed`，否则 `GetSubmitCount` 不动、阈值永远追不平，
   用例会以「保留」假通过。宽限轮数取 `kTextureRetireEpochDelay + 余量`。
2. **同一所有权切片只算一次阈值**：跨模块（管理器 → bindless → 槽位）传递凭据时，
   阈值在最上游算一次并原样透传，下游不得再加宽限 —— 否则两层宽限叠加，
   表面上更「安全」，实际让阈值与水位脱域，且掩盖接线缺失。
3. **先提交、再取证、再写证据**（§75.2）：证据 source 相对 HEAD 不得有漂移，
   实现提交完成后才跑矩阵与自检。

## §95 `rh7-production-retire-wiring`：把零调用者入口接到真实提交凭据上

### 95.1 §80.2 的三处就地改正（先调查、后接线）

本节点开工前把 §80.2 的每一条都重新 `git grep` 复核，结果推翻两条、补记两条：

| 条目 | 原说法 | 实测 |
| --- | --- | --- |
| `RenderPass::DrainDeferredPipelines` | 唯一调用者是测试 | **错**。生产链 `RenderPassManager.cpp:326` ← `:317` ← `:249 Release()` / `:314 DrainDeferredDestroy()` ← `GraphicsContext.cpp:1012`，早已接线 |
| B 族行回收泵 | 缺泵 | **错**。`RenderCollectSystem.cpp:363` → `WorldRenderData.cpp:237` 已在驱动；缺的是**受理侧** |
| `PumpComputePipelineRetirement` | 未列 | 补记：`ShaderProgramManager.cpp:660`，零生产驱动者 |
| `PumpPipelineRetirements` | 未列 | 补记：`RenderPassManager.cpp:330`，零生产驱动者 |

结论：本节点的真实工作面是 **「拒绝分支丢句柄」+「资产泵无驱动者」+「行租约受理侧无证据入口」**，
而不是文档一度以为的「RenderPass 管线收割未接线」。

### 95.2 凭据来源：`IRenderTarget::GetLastQueueSubmission()`

一度把本节点判为「无凭据来源」而阻塞，这个判断是错的。`inc/hgl/vk/VKRenderTarget.h`
早已持久保存真实提交凭据：`protected: GpuSubmissionToken last_queue_submission{}` +
`PublishQueueSubmission(...)`，发布点在 `VKSwapchainRenderTarget.cpp:1264` 与
`VKOffscreenRenderTarget.h:212`；对外 `GetLastQueueSubmission()` /
`HasValidQueueSubmission()`（后者 = `IsValid() && status == Submitted`）。

**语义边界必须写死**：上一帧的 token 覆盖不了「本帧已录制、尚未提交」的命令。
因此凭据派发**只能发生在提交完成之后的帧边界**，不能放在录制期或提交前。

### 95.3 A：`CredentialRetireBook`（`inc/hgl/graph/core/CredentialRetireBook.h`，新建）

五列 typed `ValueArray`（IBO / VAB / DeviceBuffer / ComputePipeline / TextureAsset），
**只存句柄、不存 token**。理由：park 发生在「还没有凭据」的时刻，此时写下的任何 token
都是伪造；token 只能在派发那一刻由调用方现取。

- `Park*`：无效句柄 → `false`；已存在 → `true`（幂等，重复拒绝不堆积）；
  达到 `kMaxPendingPerKind = 4096` → `false`（有界，拒绝无限增长）。
- `Remove*At(int)` 走 `ValueArray::Delete(index, 1)`，**保序**；派发时倒序遍历，
  摘除不影响尚未访问的下标。
- 非拥有、非线程安全：与 `GraphicsContext` 同生命周期、同线程。

### 95.4 B/C/D：三类「拒绝即丢句柄」的分支改为 park

| 位置 | 原行为 | 改后 |
| --- | --- | --- |
| `BufferManager::ReleaseIBO/ReleaseVAB/ReleaseDeviceBuffer` | 未证明静默 ⇒ 报错 + `Failed`，句柄就此丢失 | 先 `Park*`，**日志与返回值一字未改** |
| `ShaderProgramManager::DestroyComputePipeline` | 未证明静默 ⇒ 退回 `ReleaseComputePipeline`，后者直接 `delete` | 先 `ParkComputePipeline`，成功则 `return true` |
| `TextureManager::Destory(Texture*)` | 只有裸指针，拿不到句柄 | `TextureAssetTable::FindHandleByTexture` 反查后 `ParkTextureAsset` |

共同约束：**未挂簿 / 簿满 ⇒ park 失败 ⇒ 原样退回旧路径**，接线前的行为逐字保留。
`fallback_tex_manager_`（无设备兜底）刻意不挂簿，因此自动走旧路径。

`DestroyComputePipeline` 返回 `true` 的所有权论证：`true` 的语义是「本管理器已接管该指针，
调用方不得再触碰」，而不是「VkPipeline 已销毁」。park 成功后所有权确实已转入簿 + 槽表，
`ReleaseComputePipeline` 的 `DeferredUses` 分支同样返回 `true`，口径一致。
唯一生产调用者 `GPUCullSystem.cpp:447/:452` 忽略返回值，不存在语义回归。

### 95.5 E/F：每帧泵与帧边界派发

- `GraphicsContext::PumpAssetRetirement()`：与 `PumpBufferRetirement` **同规格**——
  预言机是栈上局部量，两条上传通道（`GetTransferQueue()` / `GetGraphicsQueue()`）都纳入判定。
  依次驱动 `PumpTextureRetirement` / `PumpShaderProgramRetirement` /
  `PumpComputePipelineRetirement` / `PumpPipelineRetirements`——后两个正是 §95.1 补记的孤儿泵。
- `GraphicsContext::DispatchCredentialRetires(token)`：`!token.IsValid()` ⇒ 一条都不派发（fail-closed）。
  五列各倒序遍历；`RejectedStale` ⇒ 摘除（身份已失效，留着就是永久残留）；
  `Retired` / `RetiredPendingUses` ⇒ 摘除并计数；其余（`RejectedNoToken` / `RejectedQueue` /
  `RejectedDependents`）**保留**，等下一次真实提交重试。
- `WorldRenderRunner::PumpRetirementAfterSubmit()`（`:2127`，调用点 `:895` 在提交块之后）：
  `target->HasValidQueueSubmission()` 守卫 → `DispatchCredentialRetires(target->GetLastQueueSubmission())`
  → `PumpAssetRetirement()`。两者都放在 geometry / row 注册表早退**之前**——资产退休不依赖它们存在。
  **不得**在此出现 `row_registry->CollectRetiredRowPools`（`TestGlobalSSBORowRange.cpp:941` /
  `TestGeometryRetirement.cpp:943` 的负向钉仍然成立）。

### 95.6 G：行租约证据兜底，范围刻意收窄

原设计打算给所有「退休被拒」的分支加 `RetireByEvidence()` 兜底。核对
`GlobalSSBOBufferRegistry.h` 后收窄到 **3 处**：

- `RetireBounded(ready_epoch)`（`:1047`）失败时 **`return false` 且不清租约**——受理成功才清。
- `RetireByEvidence()`（`:1068`）**无论 accepted 真假都清租约**；未记账时整段退回 pin，等价 `Release()`。

⇒ 兜底只能加在**原本就无条件 `Release()` / 摘账**的分支上，否则会把「刻意保留租约」改成「悄悄放弃」。
落地三处：`MaterialDataBlockAsset::MarkFailed(reason, serial)`、
`InstanceCustomDataRowTable::Retire` / `ClearAll`。

**`MaterialDataBlockAsset::RetireRows` 的失败分支刻意不加兜底**：它保留租约是为了让调用方重试，
加了兜底就等于把可重试的失败变成不可逆的放弃。新测试 PW-6a4 已把这一点钉成负向断言。

### 95.7 关闭路径：资产侧有界收敛

`GraphicsContext::Close` 在 IBO 收敛块之后、`report.stage = DestroyDependents` 之前插入资产收敛块：
`kAssetRetireClosePumpLimit = 1024` 次 `PumpAssetRetirement()`，返回 0 即停。
随后 `PendingCount() != 0` 报错、`Clear()`。

必须在此处的理由：上传队列一旦随模块销毁，它名下的凭据身份就再也查不到；
而簿只是**请求**清单、不持载荷，此刻静默已证明，各模块自己的关闭释放路径会按 quiesced 语义
销毁这些身份。残留请求必须清空，否则旧域句柄会跨设备代际派发到新域上。

### 95.8 验收测试与两条断言的修正

新增 `src/ecs/tests/TestProductionRetireWiring.cpp`（PW-1..PW-6）。
PW-1 是**真实 CPU 行为**测试（簿的幂等 / 有界 / 保序摘除 / 清空）；
PW-2..PW-6 是接线源码契约。**没有**并进 `TestProductionTokenContract.cpp`——
该文件头注释明写「本文件不改变任何生产行为……接线归 `rh7-production-retire-wiring`」，
混进去会破坏它自身的定位。

首轮 10 用例 8 通过 2 失败，两条都查清了根因：

1. **PW-2a4（新测试自身的探针缺陷）**：`OrderedAfter` 是「从 anchor 起 `strstr` 首次出现」语义，
   而 `BufferManager.cpp:149` 的前置守卫 `return BufferSlotMap::ReleaseResult::Failed;`
   与拒绝分支的返回**同文本**且位置更早，于是误判「park 晚于返回」。
   改为以 park 语句自身为 anchor，比较「拒绝日志 → 拒绝返回」的顺序，语义更准且无歧义。
2. **BO-13（既有测试的计数口径需要随接线扩展）**：原钉是全局
   `CountOccurrences(ctx_src, "oracle.Add(upload->GetTransferQueue());") == 1`。
   新增的资产泵是**第二个独立现场装配点**，全局计数变成 2。
   **没有**把阈值放宽成 2 了事（那样「一个泵双源、另一个漏源」也能过），
   而是新增 `CountInSegment`（定位失败返回 `-1`，fail-closed），
   对 buffer 泵与资产泵**各自**要求两条通道各恰好 1 次。安全语义只增不减。

修正后 `TestProductionRetireWiring` 报「90 项全部通过」。实现提交 `b290a6fdd` 之后重放
四配置矩阵（`build` / `build-bridge` × Debug / Release，18 个用例），
**72 条测试记录全部 `exit_code=0` / `passed=true` / `skipped=false`**，预检 FAIL=0 WARN=0；
逐条记录见 `scripts/ci/evidence/rh7-production-retire-wiring.json`。
矩阵刻意不含 GPU 用例，也不含下节的既有失败用例。

### 95.9 已知无关失败

`TestCSMIncrementalPass` Test 21「引擎回读 API 不完整」是**先存失败**：
它读的 `inc/hgl/vk/VKTextureReadback.h` / `src/Vulkan/VKTextureReadback.cpp` 本节点一行未动
（`git status` 为空），实测头文件三个入口声明 `ReadbackTexture(` / `ReadbackColorTarget(` /
`ReadbackDepthTarget(` 全为 0 次、实现里 `vkQueueWaitIdle(` 为 0 次。归回读节点处理，不在本节点范围。

## §96 rh7-open-geometry-gate：Geometry 侧凭据化开闸（S3）

### 96.1 本节点的边界与口径裁定

§80.3 第 5 项把「Geometry 开闸」列为本节点，而 §70.6 边界表、§72.8、§73.5 把
「生产开闸 / 时钟替换 / 帧末水位收行」归 `rh7-unpin-gate`。两处口径冲突，本节裁定：

- **本节点做**：Geometry 退休记录的凭据化（不可变提交 token + 完成证明）、
  凭据 scoped 的单资产卸载准入、凭据簿第 6 列与帧边界派发接线、
  四步池归还路径在凭据证明下的收敛证明。
- **仍留 `rh7-unpin-gate`**：行池 stamp 语义、帧末水位收行（`CollectRecyclable` 的
  驱动策略与成本护栏）、其它资产域的水位时钟替换。
- **禁改区**：`ActiveRowPool::CollectRecyclable` 的 R3-G 时钟语义、R5-d 每帧记录预算。

### 96.2 「四条消费路径」的裁定

§80.3 第 5 项的「四条消费路径」在全文档只出现一次且无展开。本节裁定为
`GeometryRetireAdvance` 内 ⓪ 之后的四步池归还路径：

1. ① 基行清零 —— `GeometryRetireClearBaseRow`（`MeshDrawParams` 基行）；
2. ② Cluster 六段 —— `GeometryRetireReleaseRanges` 的 ClusterMeta/Descriptor/Bounds/Group/Member/LeafId；
3. ③ Meshlet 四段 —— 同函数的 MeshletDescriptor/Bounds/Vertex/Triangle；
4. ④ `MeshDrawParams` ID —— `GeometryRetireReleaseID`。

另把两条依赖边（`primitive.geometry` @ `PrimitiveAssetRegistry.cpp:282-283`、
`template.geometry` @ `GlobalSSBOBufferRegistry.cpp:93/:228`）作为**准入侧**证明一并记录：
它们决定 `BeginRetire` 是否受理，与四步归还路径分属两个层次。

### 96.3 为什么不在生产调用 `OpenGeometryUnloadGate()`

`OpenGeometryUnloadGate()` 是**全局**标志，一旦置真：

- `SingleAssetUnloadAllowed` 对所有调用者放行，包括**没有凭据**的调用者；
- `IsBoundedRetireEvidenceActive()` 变真，泵开始采信 `GetProvenCompletedEpoch()`
  这条 legacy 水位通道 —— 而 §S1 已经证明该水位在运行期不可信。

因此本节点采用**凭据 scoped 准入**：全局标志恒 closed，
`IsBoundedRetireEvidenceActive()` 恒 false ⇒ 泵内 `proven_completed_epoch` 恒 0 ⇒
legacy 水位通道天然死掉，S1 的三条负向源码钉原样保绿。
开闸只发生在「这一次退休带了不可变提交凭据」的记录上。

落地形状（`GeometryAssetRegistry.cpp:674 SingleAssetUnloadAllowed`）：
凭据有效即放行，其余逻辑（全局标志、`++refuse_single_unload`、一次性 warning）逐字不变。
生产侧 `OpenGeometryUnloadGate` 的调用者仍然只有测试；
`GraphicsContext` 关闭序列里的 `SetGPURetireOpen(true)` 与 0 参泵调用一字未改。

### 96.4 实现形状与「零既有断言改写」的约束

几何域已有大量逐字源码钉（`GeometryRetireProbeGate(record, proven_completed_epoch)`、
`GeometryRetireAdvance(record,&gate,proven_completed_epoch)`、
`int PumpGeometryRetirement(int max_records = INT_MAX);`）。为满足它们：

- 判据函数与推进函数**签名完全不变**，只在 `silent` 分支之后、
  `GeometryRetireEpochProven` 之前插入凭据分支；
- 泵用**重载**而非改签名：保留 1 参版（薄转发 nullptr），新增 2 参 oracle 版；
- 完成证明缓存进记录（`credential_proven`），因为完成证明单调、不会退回。

具体落点：

| 文件 | 改动 |
|---|---|
| `inc/hgl/graph/asset/GeometryRetirement.h` | `:5` include token；record `:208 credential` / `:217 credential_proven`；`:293-298` 纯函数 `GeometryRetireCredentialGate` |
| `src/SceneGraph/asset/GeometryRetirement.cpp` | `:73-74` ProbeGate 凭据分支 |
| `inc/hgl/graph/core/CredentialRetireBook.h` | 第 6 列 `geometry_requests` + Park/访问器/保序摘除，仍不出现 `GpuSubmissionToken` |
| `inc/hgl/graph/asset/GeometryAssetRegistry.h` | `:85` 簿指针、`:94` pending 凭据、`:236/:237` setter/getter、`:454-456` 凭据入口、`:479` 2 参泵 |
| `src/SceneGraph/asset/GeometryAssetRegistry.cpp` | park 分支、⑩ 凭据阈值、2 参泵真身、1 参薄转发、凭据入口、scoped 准入 |
| `src/SceneGraph/render/GraphicsContext.cpp` | `:459` 挂簿第 4 行、`:262-280` 几何派发列 |
| `src/ecs/support/render/WorldRenderRunner.cpp` | 帧边界栈上 oracle + 2 参泵调用 |

**泵的定义顺序必须是「2 参真身在前、1 参薄转发在后」**：
`TestGeometryRetirement.cpp:1097/:1102` 与 `TestGeometryAssetOwnership.cpp:641`
都用 `"int GeometryAssetRegistry::PumpGeometryRetirement"` 这个前缀定位泵体，
取的是**第一次出现**。若薄转发在前，这些段钉会锚到 3 行的转发体上而全部落空。

**凭据只在一次 `BeginRetire` 期间可见**：`RetireGeometryAssetByCredential` 先
`BorrowGeometry` 解析句柄，再置 `pending_retire_credential`，调用 `BeginRetire`，
返回前立刻 `Reset()`。否则下一条走普通 `BeginRetire` 的资产会误继承别人的提交凭据。
无效句柄 / 无效凭据一律 `return false` —— 没有不可变凭据就不受理，退回 pin 比
「凭水位放行」安全；句柄已失效时同样 false，派发端据此摘除请求。

### 96.5 ready_epoch 必须有限：阈值下传池的推理链

`GeometryRetirement.h` 的权威注释与 `GeometryRetirement.cpp:118` 的
`record.pool->ReleaseRowRange(type, first, count, record.ready_epoch)` 表明：
**记录里的 `ready_epoch` 会随四步归还一起下传给行池**。而
`GlobalSSBOBufferRegistry` / `ActiveRowPool` 把 `UINT64_MAX` 定义为
「永久 pin，只在关闭期已证明静默时回收」，`RetireRowRangeBounded` 更是把
`0` 与 `UINT64_MAX` 都 fail-closed 成 pin。

⇒ 若凭据记录沿用默认 `UINT64_MAX`，即使 ⓪ 放行、①~④ 全部执行，
行在池里仍是永久 pin，开闸没有实效。故凭据记录必须带**有限**阈值
（`GeometryAssetRegistry.cpp:518-524`，凭据优先于 legacy 水位）：

```
record.ready_epoch = GeometryRetireEpochFromSubmit(credential.submit_serial);
```

`submit_serial` 与行池 R3-G 时钟同域（主图形队列已成功提交计数），
且来自**不可变凭据**而非竞态计数器读数 —— 这正是 S1 要求的替换。
oracle 证明该提交 Complete ⇒ 同队列更早提交必已完成 ⇒ `serial + 3` 阈值可证。
行池真正的复用由既有水位泵（`RenderCollectSystem` → `WorldRenderData`）完成。

### 96.6 借用导致的一帧延迟

`RetireGeometryAssetByCredential` 必须经 `BorrowGeometry` 解析句柄（本表不提供
无租约的裸指针解析入口）。借用期内 `InvalidateAssetIdentity` 返回 `DeferredUses`
⇒ 记录置 `identity_deferred`，泵停步；借用归还后下一轮
`ReclaimDeferredIdentities()`（`:149` 清位）接回载荷，记录继续推进。
这是既有借用契约的正常路径，不是缺陷；新测试显式覆盖。

另实测确认：`ReleaseSlot` 返回 `DeferredUses` 时 `IsAlive(handle)` 已为 false
（身份先失效、载荷后移交），GG-4e11 钉住这一点。

### 96.7 PT-6d3 契约演进的论证

`TestProductionTokenContract.cpp` 原 PT-6d3 是 S1 期写的负向钉：
「几何注册表头不得出现 `GpuSubmissionToken`」，理由是当时几何域刻意不带 token。
S3 的核心恰恰是**让凭据随几何退休记录走**，两者直接冲突。

处置：**把该钉演进为 S3 正向契约**，而不是绕过它。

```
PT-6d3  几何注册表提供凭据 scoped 退休入口（bool RetireGeometryAssetByCredential(）
PT-6d3b 全局卸载门禁仍默认关（hgl::atom_bool   geometry_unload_gate_open {false};）
```

`TestProductionTokenContract` 断言数 198 → 199。理由：

1. 原钉保护的是**语义**（「不得把全局开闸偷换成 token 开闸」），不是字面量。
   PT-6d3b 用更强的方式继续保护该语义：全局标志仍默认 false，且生产无自动解除路径。
2. 明确**否决**「给 token 起别名结构体以规避字面量匹配」的文字规避路线 ——
   那会让断言与实现脱钩，属于对门禁的欺骗。
3. 同族负向钉（PT-6d7 `target_hdr` / PT-6d10 `font_hdr` / PW 的 `book_hdr`）
   原样保留：这些域本节点确实不该出现 token。
4. §75.2 的漂移判据是 `git diff --quiet HEAD -- <src>`，只禁**未提交**的工作区改动。
   本文件的历史证据引用只要随实现一起提交即不破历史节点。

同理，`TestGlobalSSBORowRange.cpp:935` 的帧末预算钉原为
`"geometry_registry->PumpGeometryRetirement(kRecordBudgetPerFrame)"`（含右括号），
新增 oracle 实参后不再命中。改为 `"...(kRecordBudgetPerFrame,"`：
仍然钉住「预算是第一个实参」这一原意（避免突发退休卡住一帧），
只是不再钉整条实参表。**没有删除任何钉，也没有放宽任何安全语义。**

### 96.8 新用例 `TestGeometryGateCredential`（146 项）

无设备 CPU 台架 + 源码契约，六组：

| 组 | 内容 |
|---|---|
| GG-1 | record 凭据字段：默认 token 无效、`credential_proven=false`、5 参构造不携带凭据 |
| GG-2 | `GeometryRetireCredentialGate` 真值表（无效/有效 × 未证明/已证明） |
| GG-3 | 凭据簿第 6 列：无效拒绝、重复幂等、保序摘除、上限、与其它五列互不覆盖 |
| GG-4 | scoped 准入与四步收敛：无效凭据/无效句柄拒绝、真实 token 受理、⓪→④ 收敛、身份失效 |
| GG-5 | 证明单调性：无 oracle 不刷新、Pending 不置位、Complete 置位、之后不回退 |
| GG-6 | 接线源码契约：判据分支位置、泵真身/薄转发、凭据入口、scoped 准入、派发列、帧边界 |

两处必须记下的取证事实：

- **⓪ 的短路语义**：`GeometryRetireProbeGate` 第 2 步就是
  `if (!record.HoldsPoolResources()) return Ready;`。空载荷记录根本走不到凭据分支。
  因此 GG-4 证明的是「**准入 + 四步收敛**」，不是「凭据分支在空载荷上生效」；
  凭据分支本身由 GG-2 真值表 + GG-6b 源码钉覆盖。
  权威限制见 `TestGeometryRetirement.cpp:674-678`：无设备拿不到真
  `GlobalSSBOBufferRegistry`，凭据 ⓪ 分支无法用活池做行为测试。
- **必须用真实 token**：`DeviceQueueCompletionOracle` 对「结构成立但
  `submit_serial > proven`」判 **Unknown**。伪造 `serial=41` 而只提交过 1 次
  会被判 Unknown，测不出 Complete。故 GG-4/GG-5 走真实
  `SubmissionTracker` + `BenchSource`/`BenchProbe`（蓝本：`TestDeferredRetirementQueue.cpp:617-687`），
  用 `BenchSubmit` 产出的 token。
- **GG-5 制造 Unknown 的方式**：记录一旦被判 Complete 就**永久** Complete，
  把探针改回 `all_complete=false` 不会回到 Pending。故改用
  `source.registered=false` 让 oracle 因身份查不到而判 Unknown，
  以此证明 `credential_proven` 不回退。

### 96.9 四配置矩阵

`scripts/ci/run-evidence-matrix.ps1 -Task rh7-open-geometry-gate -Commit ba5e20ea6
-PrimaryTarget TestGeometryGateCredential -Parallel -Timeout 300`：
预检通过；**84 条测试记录全部 `exit_code=0` / `passed=true` / `skipped=false`**，
覆盖 21 个用例 × 4 个配置（`build` / `build-bridge` × Debug / Release）。
逐条记录见 `scripts/ci/evidence/rh7-open-geometry-gate.json`。

用例集 = `rh7-production-retire-wiring` 的 18 个 + `TestGeometryGateCredential`
+ `TestGeometryAssetOwnership` + `TestDeferredRetirementQueue`。
刻意不含 GPU 用例（本节点不引入新的 GPU 提交路径），
并排除两个既有失败：`TestCSMIncrementalPass`（§95.9）与 `TestModelStreamingSystem`。

### 96.10 已知无关失败：`TestModelStreamingSystem` 链接失败

`TestModelStreamingSystem` 在本环境无法链接：168MB 的 `ULRE.ECS.Render.lib`
触发 `LNK1235: corrupt or invalid COFF symbol table`，同一根因也连带
`build\example\**`。该失败与本节点改动无关（本节点未触及该用例及其被断言文件），
按 §78.5「全量构建不作为放行依据」排除出矩阵，不为其修改任何源码。

### 96.11 残余风险

oracle 只证明**图形队列**提交完成（帧边界只登记 render target 的 `queue`）。
compute / transfer 队列对 cluster 池的引用沿用既有 R5-c 设计假设，
本节点不扩大整改范围；跨队列凭据化的完整证明留给后续节点。
凭据缺失或证明不成立时一律继续拒绝（资产保活可复用），
优于「受理后永久 pin 泄漏」。拒绝也不再丢弃请求：park 进凭据簿等下一次真实提交后重放。
## §97 rh7-unpin-gate：退休阈值统一 fail-closed，材质数据块行解除永久 pin

本节点是 `rh7-*` 退休链的收口节点（关键路径 §76：
`rh7-texture-bindless-clock-migration` → `rh7-production-retire-wiring` →
`rh7-open-geometry-gate` → `rh7-unpin-gate`）。目标不是新增退休通道，而是把前面
各节点留下的两类「安全但泄漏」形态收敛掉：**没有凭据时算出有限阈值（fail-open）**，
以及**有凭据也不按阈值退休、直接永久 pin**。

### 97.1 §70.6 边界表的过期项更正（先普查、后动手）

§70.6 把四项列为「归 rh7-unpin-gate」，本节点开工前逐项实读源码复核，其中三项
**在更早的节点里已经接线**，边界表已过期，据实更正：

| §70.6 原述 | 实测结论 | 证据 |
|---|---|---|
| `RetireByEvidence` 全仓零生产调用 | 已接线 | `InstanceCustomDataRowTable.h:123` 与 `:155`、`MaterialDataBlockAsset.cpp:90` |
| `RetireRowRangeByEvidence` 全仓零生产调用 | 已接线 | 声明 `GlobalSSBOBufferRegistry.h:624`，生产调用点同文件 `:1073` |
| 帧末泵不按水位收行 | 已接线 | `WorldRenderData::CollectRetiredSSBORowPools`（`WorldRenderData.cpp:220`，声明 `.h:192`），生产驱动点 `RenderCollectSystem.cpp:363` 每帧调用；`TestGlobalSSBORowRange.cpp:744` 与 `:1051-1076` 已钉住 |
| 自定义行无有界退休 | 已接线 | `WorldRenderData.cpp:86`，由 `Context.cpp:705` 驱动 |

`WorldRenderRunner` 里 S1 期「③ 已移除」的注释是**刻意去重**（帧末收行已在
`RenderCollectSystem` 侧），不是缺口，三重负向钉
（`TestGlobalSSBORowRange.cpp` 的 `runner_defers_row_collect`）继续保绿。

于是本节点的真实缺口收敛为两项：六个裸加法阈值站点，与材质数据块行的永久 pin。

### 97.2 A：六个 fail-open 阈值站点收敛为单一换算函数

`MaterialTextureReferencePool.h:17` 的 `MaterialTextureConfigurationRetireEpochDelay = 3u`
原先在六处被写成裸加法 `serial + Delay`。`serial` 取的是「已成功提交数」（R3-G），
CPU 台架或设备尚未起来时它是 0，裸加法于是算出 `3` —— 一个**有限**阈值。
回收水位线一旦从别处推进到 3，仍在被引用的配置就会被收走，这是 fail-open。

同文件 `:25-30` 新增唯一换算入口：

```cpp
inline uint64_t MaterialTextureConfigurationRetireEpoch(const uint64_t submit_serial)
{
    return (submit_serial > 0ull)
        ? (submit_serial + MaterialTextureConfigurationRetireEpochDelay)
        : UINT64_MAX;
}
```

语义与 `GlobalSSBOBufferRegistry.h` 里既有的 `MaterialDataRowRetireEpoch`（`:54-56`）、
`CustomDataRowRetireEpoch`（`:74-76`）逐字一致：无凭据 ⇒ `UINT64_MAX`（永久 pin），
宁可泄漏也不提前回收。

六个站点全部改走该函数，**实参表达式一字未动**（这是既有源码钉的硬要求）：

| 站点 | 行 | 保留的实参表达式 |
|---|---|---|
| `MaterialRuntimeTable.cpp` | 59 | `render_data->GetGraphicsSubmitSerial()` |
| `ModelTemplateBuilder.cpp` | 684 | `context->RenderData().GetGraphicsSubmitSerial()` |
| `ModelTemplateMaterialTable.cpp` | 382 | `render_data->GetGraphicsSubmitSerial()` |
| `TextRenderPipeline.cpp` | 101 | 同上取法 |
| `TextRenderPipeline.cpp` | 548 | 同上取法 |
| `RenderCollect_Materialize.cpp` | 505 | `world->Environment().GetGraphicsSubmitSerial()` |

`TestRetirementCredentialClock.cpp:247/:251/:255/:259` 四条钉分别要求这四种取法
逐字存在，因此换算只能包在外层，不能顺手「统一」实参。改完全库 grep 确认
生产侧已无裸加法。

### 97.3 B：材质数据块行不再永久 pin

`MaterialDataBlockRegistry::Clear()` 原先在闸门放行后直接 `blocks.Clear()`。
句柄析构走 `GlobalSSBORowRangeLease::Release()`，`ready_epoch` 恒为 `UINT64_MAX`
⇒ 行永久 pin，行池只增不减。这正是「pin 换安全」的最后一处集中形态。

材质数据块与几何资产不同：**它没有逐资产的凭据退休入口**，退休粒度是整表
（`Clear`）。因此需要一个「最近一次成功提交」基准：

- `MaterialDataBlockRegistry.h:46` 新增 `uint64_t retire_submit_serial = 0;`；
  `:184` `NoteSubmitSerial()` **只接受前进的值**（0 与回退值都忽略，不得抹掉已有凭据），
  `:190` 提供只读 getter。
- `src/SceneGraph/render/GraphicsContext.cpp:154` 在 `DispatchCredentialRetires`
  的 `token.IsValid()` 守卫之后注入 `token.submit_serial`。帧边界是唯一生产派发点
  （§95.5），因此基准与几何/纹理侧同源。
- `Clear()`（`:150`）改为倒序逐块退休：`:164` `for(int i = blocks.GetCount() - 1; i >= 0; --i)`，
  `:168` `asset->RetireRows(retire_submit_serial)` 成功即 `:170` `DeleteAt(i)`，
  被拒则 `:174` `DetachAt(i)` 并 `++retained_block_count`（O1=leak_and_report 语义不变）。
  倒序是必需的：`ManagedArray` 注释明写 `Pointer order may change on erase.`，
  倒序时每轮 `i` 恒为末元素，不会把未处理元素换进来。

`MaterialDataBlockAsset::RetireRows`（`MaterialDataBlockAsset.cpp:95`）**一行未改**
（`TestProductionRetireWiring` PW-6 段钉保护）：无租约返回 true，
`RetireBounded(MaterialDataRowRetireEpoch(submit_serial))` 失败则保留租约返回 false。

### 97.4 无凭据时与旧行为等价（回归排除）

关键在 `GlobalSSBOBufferRegistry.h:594-600`：

```cpp
bool RetireRowRangeBounded(GlobalSSBOType type, uint32_t first, uint32_t count, uint64_t ready_epoch)
{
    const uint64_t epoch = (ready_epoch > 0ull && ready_epoch != UINT64_MAX) ? ready_epoch : UINT64_MAX;
    return ReleaseRowRange(type, first, count, epoch);
}
```

`UINT64_MAX` 不是拒绝条件，而是「按永久 pin 归还租约」，**仍返回 true**。
所以没有凭据时 `MaterialDataRowRetireEpoch(0) == UINT64_MAX`，
`RetireRows(0)` 走的是与旧 `blocks.Clear()` 完全等价的路径：句柄照样销毁，
不会把原本能销毁的句柄变成残留。有凭据时才升级为真正的有界退休。

### 97.5 关闭期补一次行池收割

`GraphicsContext.cpp:1088` 材质块 `Clear()` 与 `:1089` retained 上报之后，
`:1099` 新增第二次 `global_ssbo_registry->CollectRetiredRowPools(UINT64_MAX)`。
理由：行在上面刚被有界退休，若不再收一次，池要等下一次收行才归还，而模块随后就销毁。
此处仍处在「已证明静默 + 退休位已开」的同一窗口（`:1005` 是本窗口的第一次收行）。

顺序钉安全性已复核：`TestGeometryRetirement.cpp:1260-1265` 与
`TestGlobalSSBORowRange.cpp:810-812` 用的都是 `OrderedBefore` 的**首次出现**语义
（开闸 → 几何泵 → 收行），追加第二次调用不改变首次出现的相对次序。

### 97.6 裁定不在本节点接线的入口（附理由）

| 入口 | 裁定 | 理由 |
|---|---|---|
| `StampRowRangeTouch`（`GlobalSSBOBufferRegistry.h:611`） | 不接线，并加负向安全钉 | 唯一可能的生产者是 `GetRowBinding`，而它只在**加载期**被调用（`src/SceneGraph/mesh/LoadStaticMesh.cpp:1131`、`WorkObject.cpp:94`）。用加载期时刻当「最后一次使用」会**低估** ready_epoch，到期先于 GPU 真实放手 ⇒ UAF。正确做法需要「每帧行使用集」，属独立渲染特性，不是本节点的收口范围 |
| `NoteMaterialTextureConfigurationReferenced`（`SSBOBufferRegistry.h:112`/`.cpp:251`） | 不接线 | 同上：没有每帧引用集就半接，等于把 fail-closed 改成 fail-open。既有负向钉已禁止半接，本节点再加三处 |
| `RetireCustomDataRow`（`.h:682`） | 判为冗余入口 | 表路径 `InstanceCustomDataRowTable` 已替代它，零调用者是设计结果而非缺口 |
| 六处 `MarkFailed(reason)` 改 2 参 | 不做 | `MaterialDataBlockRegistry.cpp:147/:176/:220/:239/:271/:287` 全是**解析期**失败，此时 `row_lease` 尚未建立，2 参版走的分支与 1 参版完全相同，改动纯装饰性 |

### 97.7 全局卸载门禁保持默认关闭

`OpenGeometryUnloadGate`（`GeometryAssetRegistry.h:559`/`.cpp:700`）生产仍零调用者，
`IsBoundedRetireEvidenceActive()`（`.h:547`）生产恒 false。本节点**不解除**它：
§96 的凭据路径已经让 scoped 单资产卸载在有效凭据下直接放行，全局闸不再是开闸的必要条件，
它降级为诊断与关闭期用途。全仓无任何测试断言它为 true，
`TestGeometryRetirement` 的 S1 三条负向钉与 `TestProductionTokenContract` PT-6d3b 继续保绿。

### 97.8 一处负向钉按授权演进

`TestGeometryRetirement.cpp:1152` 原钉「`ModelTemplateMaterialTable.cpp` 不得出现
`MaterialTextureConfigurationRetireEpoch(`」属 S1 期的零调用者门禁。
§93.2（本文档 `:6357`）已明写这类门禁在后续接线后会假失败、归 `rh7-unpin-gate` 处理。
据此把该 token 演进为**正向** fail-closed 契约钉（必须出现），不删钉、不放宽语义。

### 97.9 新用例 `TestUnpinGateContract`（53 项）

`src/ecs/tests/TestUnpinGateContract.cpp`（356 行），工具函数逐字沿用
`TestProductionRetireWiring.cpp:1-130` 的 `Check`/`ReadSource`/`ContainsToken`/
`SegmentContains`/`SegmentLacks`/`OrderedAfter`：

| 段 | 内容 |
|---|---|
| UG-1（`:123`） | 换算函数的真值行为：0 给 `UINT64_MAX`、1 给与 Delay 之和、与两个既有同族函数逐值一致 |
| UG-2（`:148`） | 注册表序号簿真值：初值 0、单调前进、忽略回退、忽略 0；空表在退休位关/开两种状态下 `Clear` 都不产生残留，且 `Clear` 不抹掉凭据序号 |
| UG-3（`:186`） | 六个站点源码契约：必须走统一换算，且不得留裸加法 |
| UG-4（`:233`） | 材质块 unpin 接线：序号簿成员、`Clear` 的有界退休与倒序、`GraphicsContext` 注入与关闭期第二次收行 |
| UG-5（`:294`） | 未接线入口的负向安全钉：`StampRowRangeTouch` 与 `NoteMaterialTextureConfigurationReferenced` 保持零生产调用者 |

读 10 个真实源文件（五个站点 + 注册表头 + `MaterialDataBlockAsset.cpp` +
`GraphicsContext.cpp` + `LoadStaticMesh.cpp` + `MaterialDataBlockRegistry.cpp`）。
`src/ecs/CMakeLists.txt:811` `add_ecs_test` 与 `:1464-1468` 显式
`add_test` + `set_tests_properties`（`LABELS "ecs;resource_handle;contract"`，`TIMEOUT 120`）
双处注册，CTest 编号 **227**。

刻意**不**断言「极大序号不回绕」：三个 RetireEpoch 函数都没有饱和守卫，
`UINT64_MAX - 1` 会回绕。真实提交计数不可能接近 2^64，判为超范围（见 §97.12）。

### 97.10 四配置矩阵

实现提交 `ca6d954940f7d528ef873c4fe42e8a6edaf9ef70`（11 文件，+439 / -16）。
`scripts/ci/run-evidence-matrix.ps1 -Task rh7-unpin-gate -PrimaryTarget TestUnpinGateContract
-Parallel -Timeout 300`：预检通过，**96 条测试记录全部 `exit_code=0` / `passed=true` /
`skipped=false`**，覆盖 24 个用例 × 4 个配置（`build` / `build-bridge` × Debug / Release）。
矩阵不含 GPU 用例：本节点不引入新的 GPU 提交路径，只改阈值换算与整表退休粒度。

### 97.11 构建坑：`TestMaterialRuntimeTable` 的 LNK1235

首轮批量重链时 `TestMaterialRuntimeTable` 报
`LNK1235: corrupt or invalid COFF symbol table`，根因是 168,957,880 字节的
`build\out\Windows_64_Debug\ULRE.ECS.Render.lib` 增量产物受损
（既有记录：`resource-handle-baseline.md` §6.1/§8.1/§9.1，本文档 §25.4）。
按 §25.4 的规避方式串行重链即恢复：
`MSBUILDDISABLENODEREUSE=1` + `cmake --build build --config Debug --target TestMaterialRuntimeTable -- /m:1 /p:BuildInParallel=false`
⇒ EXIT=0。因此该用例**未被排除**，仍计入 24 用例矩阵。
另需注意：单目标失败会中断同批次后续目标，失败点之后的目标必须单独补建。

### 97.12 残余风险

- 行身份仍是裸 `uint32`，无世代位 ⇒ 透传 ABA 不免疫（§77、§78）。
- 域 policy 仍是 `CpuOnly`，未改真实语义；通道关闭前排空退役队列未做。
- 跨队列凭据化未做（§96.11：oracle 只证明图形队列）。
- `AcquireCustomDataRow` 仍无生产启用点，属后续渲染特性节点（§78）。
- 「每帧行使用集 / 按提交记账」通道未建，`StampRowRangeTouch` 因此保持不接线（§97.6）。
- 三个 RetireEpoch 换算函数都无溢出饱和守卫；判为超范围，不在本节点加。
- `CollectRecyclable` 的 R3-G 时钟语义与 R5-d 成本护栏、
  `ReleaseByEvidence`/`ReleaseRunByEvidence` 语义，本节点一字未动。

## §98 rh8-dangling-audit：实体级悬垂引用审计结案

本节记录 `rh8-dangling-audit` 的实现、取证与能力边界。实现提交
`bc0ebd220570457ccce0b3ae6ad3a7d25132ac67`（10 文件 / +945 / -10）。

### 98.1 权威范围

| 权威出处 | 原文要点 |
|---|---|
| `doc/resource-handle-migration-plan.md:305` | `resource.audit_dangling` 的实体级扫描；只报账本计数不够，需要世界提供不可变引用快照 |
| `doc/resource-handle-migration-plan.md:192` | P4-2 DebugBridge 协议 `resource.get_metrics` / `audit_dangling`，验收「可测的协议序列化」 |
| `doc/resource-handle-r4-correction.md:5547` | §80.1 验收表：`rh8-dangling-audit` 结案条件是「悬垂引用全仓审计结案」 |
| `doc/resource-handle-r4-correction.md:3790` | §61.3：实体级（per-resource）快照需要 world 访问，账本只有按 kind 聚合 |
| `doc/resource-handle-r4-correction.md:3853` | §62.3：`audit_dangling` 的实体级扫描，能力边界仍写在 `limitation` 里 |
| `doc/resource-handle-lifecycle-metrics-fields.md:129` | 实体级审计需要 world 访问，属本节点 |

`doc/resource-handle-handoff.md` 在仓库与会话归档中均不存在，故以上表为权威。

### 98.2 前置已交付与本节点的增量

| 前置节点 | 已交付 | 本节点新增 |
|---|---|---|
| `rh8-snapshots` | 帧边界统一重读、多发布者同一时刻、Unpublish 不复活 | 世界侧真正的发布者（ECS 实体树） |
| `rh8-reference-snapshot` | `CanonicalRow` / `CanonicalSnapshot`，按 kind 升序、字段固定顺序 | 引用簿与站点级判定，粒度从 kind 降到「持有者 + 站点」 |
| `rh8-lifecycle-metrics` | 生命周期字段、只读采集、健康判据 | 审计文档实体级扫描段与 `dangling_sites` |

三份前置证据全部按 kind 聚合，没有实体级归因，本节点不重复声称其验收项。

### 98.3 A：引用簿 `ResourceReferenceBook`

新增 `inc/hgl/core/ResourceReferenceSnapshot.h`（292 行，header-only，纯 HGL）。

| 元素 | 行号 | 语义 |
|---|---|---|
| `ResourceReferenceSite` | 头部结构 | `ref` / `world` / `holder` / `site` 四元组，`site` 是编译期字符串常量 |
| `MakeResourceHolderId(index, generation)` | `:43` | `(uint64(index) << 32) | uint64(generation)`，实体身份不丢代际 |
| `kMaxWorlds` / `kMaxSitesPerWorld` | `:61` / `:62` | 16 个世界、每世界 4096 个站点，固定上限不动态扩张 |
| `AllocateWorld()` | `:98` | 占名额并分配单调世界号；满表累加 `publish_rejected` 并返回 0 |
| `Publish(world, sites, complete)` | `:125` | 整帧覆盖式写入；超量截断并把 `complete` 置否；`sequence` 自增 |
| `Retire(world)` | `:152` | 清站点、释放名额；找不到世界返回 false，重复调用不复活 |
| `GetSnapshot()` | `:170` | 一次加锁遍历全部在世世界，任一世界不完整即 `truncated` |
| `ClassifyResourceReference(ref)` | `:274` | 五态判定，见 98.4 |

全部临界区用 `hgl::MutexLock guard(&lock);`，无 STL 同步原语。

### 98.4 B：类型无关的存活判定

`inc/hgl/core/ResourceAuthority.h:55` 新增纯虚 `IsLiveRaw(low_word, high_word)`，
`:263` 由 `SlotMapAuthority` 实现，转发到 `store->IsAlive(handle)`。

为什么不复用既有 `PeekRaw`：

- `ResourceControlStore.h:458-472` 的 `PeekUnleased` 每次调用都会 `++stats.unleased_peek_count`；
- `Resolve` 失败会 `++stats.stale_resolve_count`（`ResourceControlStore.h:1140-1150`）；
- 审计是观测行为，若走这两条路会自己制造「可疑计数」，让 `healthy` 永远为否。

`ResourceControlStore.h:474-477` 的 `IsAlive` 是不计数原语，内部 `ResolveSlot`
（`:1176` 起）保持 fail-closed 全链：句柄有效性与 kind、domain 非零且匹配、
域权威存活、设备代际匹配、index 越界、`slot->alive && slot->payload`、代际比对。
`IsLiveRaw` 只返回 bool、不外泄裸指针，因此不违反 `:1129-1133` 禁止「第二条静默解析路」的契约。

全仓 `ResourceAuthority` 的唯一实现者就是 `SlotMapAuthority`，故加纯虚在编译期安全。

五态判定（`ResourceReferenceSnapshot.h:240` 枚举，`:274` 判定）：

| 状态 | 触发条件 | 计入悬垂 |
|---|---|---|
| `invalid_reference` | `IsStructureValid()` 为否 | 否（空句柄是「没握东西」） |
| `authority_absent` | 名录 `Find(ref.high)` 为空 | 是 |
| `kind_mismatch` | `authority->Kind() != ref.Kind()` | 是 |
| `dangling_slot` | `IsLiveRaw` 为否 | 是 |
| `live` | 以上皆不成立 | 否 |

`ResourceRef::Kind()` 从 LOW word 解码，`high` 只是 domain，因此
`ResourceRef(texture_handle.LowWord(), geometry_map.GetDomain())` 是构造 `kind_mismatch` 的正确方式。
域权威在 `GenerationalSlotMap` 析构时经 `UnregisterAuthority()`（`GenerationalSlotMap.h:295-302`）
从名录摘除，所以「表已销毁但句柄还在」会落到 `authority_absent` 而不是崩溃。

### 98.5 C：审计文档的实体级扫描段

`src/Vulkan/ResourceTelemetryJson.cpp:272` 的 `BuildResourceDanglingAuditJSON()`
在原有账本 suspects 之后追加实体级扫描（`:297` 取引用簿快照）：
逐站点 `ClassifyResourceReference`，非悬垂跳过；句柄文本走类型擦除的
`EncodeResourceHandleWords`（`ResourceHandleCodec.h:49-70`，缓冲 33 字节、32 位小写 hex），
因为 `FormatResourceHandleText` 是 `template<typename Tag>`，无法用于 `ResourceRef`。

新增 5 个顶层键与 1 个站点字段清单：

| 键 | 含义 |
|---|---|
| `reference_publishers` | 已占名额的世界数（含本帧尚未发布的世界） |
| `reference_sites` | 快照内站点总数 |
| `reference_dangling` | 判定为悬垂的站点数 |
| `reference_truncated` | 任一世界快照不完整 |
| `dangling_sites` | 悬垂站点数组，每项 6 字段 |

- `kDanglingTopFields`（`:39`）12 项，`kDanglingSiteFields`（`:48`）6 项：
  `handle` / `world` / `holder` / `site` / `status` / `kind`。
- 文档键共 17 个：12 个业务键 + `schema` / `schema_version` / `schema_hash` / `fields` / `site_fields`。
- `healthy = suspects.empty() && dangling_sites.empty() && !references.truncated`。
- schema 名升为 `ulre.resource.dangling/2`（`inc/hgl/vk/ResourceTelemetryJson.h:37`）；
  三份文档共享的 `kResourceProtocolSchemaVersion` 仍为 1，未动。
- `GetResourceDanglingSchemaHash()`（`:103`）改为 top 与 site 两份清单异或：
  `HashFieldNames(kDanglingTopFields) ^ (HashFieldNames(kDanglingSiteFields) * 0x9E3779B97F4A7C15ull)`，
  哈希一律走 `hgl::hash::FNV1aHasher64`，无手写实现。
- `limitation` 明确写 `entity_component_holders_only_system_and_table_holders_not_scanned`。

协议入口未改：`src/Vulkan/DebugBridgeServer.cpp:1456` 仍把
`resource.audit_dangling` / `audit_resource_dangling` 路由到同一函数。

### 98.6 D：世界侧接线与 ECS 分层边界

`inc/hgl/ecs/core/Context.h:178` 新增 `reference_world_id`，`:181` / `:184` 声明两个方法。
实现落在 **Render 层** 的 `src/ecs/core/ContextRender.cpp:63` / `:123`：

- `ForEachAliveEntity`（`:79`）遍历存活实体，`holder` 由 `EntityID` 的 index 与 generation 拼出；
- 精确覆盖 4 个实体级句柄持有者：`GPUModelRefComponent.template_handle`、
  `GeometryData.primitive_handle`、`ModelRefComponent.asset_handle`、`Sprite2DComponent.texture_handle`；
- 空句柄不入快照；站点数达 `kMaxSitesPerWorld` 时置 `complete` 为否而不是静默丢弃；
- 簿满（`AllocateWorld()` 返回 0）时本帧不发布，也不冒名顶替别的世界号；
- 帧末一次 `book.Publish`（`:120`）整帧覆盖。

`src/ecs/core/Context.cpp` 三处接线：`Tick` 末尾 `:541` 发布；
`Shutdown` 终态成功分支 `:483` 退休；析构 `:87` 兜底退休。

为什么不改 `ECSCoreContext.cpp`：`GeometryData.h` 与 `ModelRefComponent.h` 的 include
闭包触达渲染侧，而 `src/ecs/CMakeLists.txt:518` 的 `ULRE.ECS.Core` 只链
Jolt / CMCore / CMMath / ULRE.Debug。按 `:103-113` 的分层判定口径，把这两个组件头
拉进 Core 会破坏 Core-only 链接闸门（`TestECSCoreBoundary` / `TestHeadlessGameplayWorld`）。
因此发布逻辑整体落在 Render 层，Core 层零改动。

### 98.7 E：`TestDanglingReferenceAudit`

新增 `src/ecs/tests/TestDanglingReferenceAudit.cpp`（430 行），**70 项全部通过**。

| 用例 | 判据 |
|---|---|
| DA-1（`:104`） | 世界号单调互异；发布覆盖旧快照；`publishers` 计已占名额世界；Retire 幂等；摘除后发布被拒并记账 |
| DA-2（`:137`） | 超量发布截断到 4096 且 `truncated`；显式 `complete` 为否的小快照同样 `truncated` |
| DA-3（`:159`） | 世界表满时恰好分配 16 个，第 17 次返回 0 且拒绝数为 1 |
| DA-4（`:171`） | 五态判定全覆盖，含裸字往返；表析构后判 `authority_absent` 且名录查不到该域 |
| DA-5（`:225`） | 审计报出 1 个悬垂站点，`status` / `site` / `kind` / hex 与编码器一致，`holder` 按 uint64 读回不截断 |
| DA-6（`:266`） | 审计前后 `total_stale_resolve` 与 `rows[0].unleased_peek` 完全相等且为 0，证明审计不污染计数 |
| DA-7（`:273`） | 无设备 `ECSContext` 帧边界发布：置空句柄后站点归零；三类句柄释放后判 3 个悬垂；销毁实体后归零；世界析构后 publishers 归零 |
| DA-8（`:354`） | 两个世界并存，世界号互异，审计 `reference_publishers` 与 `reference_dangling` 均为 2 |
| DA-9（`:380`） | schema 名、scope、limitation；剔除 5 个 schema 键后顶层键与 `fields` 逐项一致；站点键与 `site_fields` 一致；干净态 `healthy` |

注册走 `add_ecs_test(... LIBS ULRE.Vulkan)`（`src/ecs/CMakeLists.txt:880`）而非
`add_ulre_unit_test`：后者只链 CMCore，建真实 `ECSContext` 会 LNK1120。
ctest 注册在 `:1639-1642`，标签 `ecs;resource_handle;telemetry;debug_bridge`。

两处编译期陷阱已处置：`hgl::ecs::GeometryData` 与 `hgl::graph::GeometryData` 同名，
测试里必须写全限定名（否则 C2872）；`nlohmann::json::value(key, default)` 的返回类型由
默认值推导，读 `holder` 必须写 `value("holder", uint64(0))`，写 `0` 会按 int 截断。

### 98.8 既有协议测试的键清单同步

`src/ecs/tests/TestResourceTelemetryJson.cpp` 的 `compare_keys`（`:279-330`）要求
文档每个键要么在 `fields` 里，要么命中传入的 schema 键名表前 `extra_count` 项。
审计文档的 schema 块末位从 `row_fields` 变成 `site_fields`，
因此只改 `extra_count` 不够，必须另立一份键名表：

```cpp
const char *const audit_schema_keys[] = { "schema", "schema_version", "schema_hash", "fields", "site_fields" };
Check(compare_keys(audit, audit_schema_keys, 5, "J7 审计文档"), "J7 审计文档键清单");
```

今后给审计文档加顶层键，必须同时改 `kDanglingTopFields`、`extra_count` 与这份键名表。

### 98.9 构建与取证处置

- **LNK1235**：`ULRE.ECS.Render.lib` 在并行构建下瞬时损坏，两个目录的 Debug 全目标批构建
  都在 `TestPrimitiveHandleLifecycle` 处报 `corrupt or invalid COFF symbol table`。
  按 §25.4 处置：逐目标串行重链（`/m:1 /p:BuildInParallel=false`）后重放矩阵。
- **bridge-only 用例**：`ResourceTelemetryJson.h/.cpp` 属 `VK_DEBUG_BRIDGE_FILES`
  （`src/Vulkan/CMakeLists.txt:321-326`），基线 `build` 不编译，
  `TestDanglingReferenceAudit` 与 `TestResourceTelemetryJson` 只存在于 `build-bridge`。
  沿用 `rh8-lifecycle-metrics` 的先例：主矩阵只跑四配置都存在的通用用例，
  这两个用例另跑一次 `-Dirs build-bridge -Configs Debug` 矩阵，再合并 tests 数组。
- **Core 闸门两目标**：`TestECSCoreBoundary` 与 `TestHeadlessGameplayWorld` 只有
  `add_executable`（`src/ecs/CMakeLists.txt:723` / `:727`），没有 `add_test` 注册，
  ctest 清单里查不到。故二者只作为构建目标参与矩阵（证明 Core-only 链接不破），不进 tests 数组。

### 98.10 能力边界

本节点只扫描实体组件持有者。系统与表级持有者仍在 `limitation` 之外，包括
`MaterialBatch.h:69`、`ShaderProgramPipelineKey.h:59`、`StaticMeshModelInstance.h:85`、
`ClusterCutProbe.h:267`、`ClusterWorkItemGen.h:238`、`GPUCullSystem.h:763`、
`MaterialAuthoringSideTable.h:72`、`MaterialRuntimePipelineTable.h:83`。
生产落盘与画像聚合归 `rh9-metrics`，GPU 真机取证归 `rh11-gpu-*`。

## §99 rh9-audit：suspects 四层分级收录与生命周期上下文（schema /3）

本节结案 `rh9-audit`。实现提交 `083483826e8dce611f6c4fa71fefa4a3c242d067`（4 文件 / +245 / -21），
取证 `scripts/ci/evidence/rh9-audit.json`（20 条测试，四配置）。权威依据是
`doc/resource-handle-lifecycle-metrics-fields.md` §4（:90-101）与 §5（:103-115）的冻结判据，
以及 §80.1 验收表（:5548）对 `audit_handles` 明细的要求。

### 99.1 权威范围

冻结契约只要求两件事：每条 suspect 追加 `borrowed_slots` / `pending_releases` /
`blocked_release` / `deferred_released` 四个上下文字段；suspects 的收录判据按
`stale_resolve > 0` → breach 相关 → `borrowed_slots > 0 且 live == 0` → `pending_releases > 0`
的顺序分层。本节点不改 `Publish` 签名、不改发布时机（归 `rh9-metrics`）、不引入 per-resource 指标、
不改 `peak` 语义、不动 `limitation` 与 `scope` 原文。

### 99.2 四层判据的实现

`src/Vulkan/ResourceTelemetryJson.cpp:95` 的 `DanglingSuspectTierOf(row)` 返回层号：

| 层 | 判据 | 语义 | 参与 healthy |
|---|---|---|---|
| 1 | `stale_resolve > 0` 或 `generation_wrap > 0` | 身份被伪冒过 | 是 |
| 2 | `blocked_release > 0` | 释放曾被借用挡回（行级 breach 痕迹） | 否 |
| 3 | `borrowed_slots > 0` 且 `live == 0` | 全被借走，消费者可能长期持有 | 否 |
| 4 | `pending_releases > 0` | 推迟表仍有未收割载荷，回收链未推进 | 否 |

返回 0 表示该行没有值得列出的事实，不收录。`BuildResourceDanglingAuditJSON`（:312）用
`:321` 起的四遍扫描按层输出，层内保持账本快照行序：一份最多几十行的快照不值得引入排序设施，
而稳定定序也让「同层两行谁在前」可被测试钉住。

### 99.3 tier2 为什么取 blocked_release

契约把第 2 层写作「breach 相关」，没有指定字段。本节点定为 `blocked_release > 0`：

- 它是行级「释放被借用挡回」的累计痕迹，`inc/hgl/core/ResourceControlStore.h:885` / `:1003` / `:1069`
  三处递增，语义与 breach 直接对应；
- 它已经是 suspect 的输出字段，消费方能在同一条明细里自解释为什么这行被收录。

备选 `borrow_rejected_closing > 0` 未采纳：该计数不在输出字段集内，前端看到行被收录却在明细里找不到依据，
要么补字段（超出冻结的四字段集），要么让判据不可解释。

### 99.4 第 3 / 4 层在 CPU 台架上的可达性

控制存储的口径决定了这两层在当前实现下总被第 2 层抢先：

- `pending_released.Add` 只出现在 `ResourceControlStore.h:1302`，位于 `CompletePendingRelease`（:1296 起），
  即**最后一次借用归还**时才把载荷移入推迟表；
- 因此 `pending_releases > 0` 必然伴随 `blocked_release > 0`；
- `borrowed_slots > 0` 且 `live == 0` 的行同样已经经历过一次被挡回的释放，`blocked_release > 0`。

结论：第 3 / 4 层是契约要求的兜底层（例如将来出现绕过 `ReleaseSlot` 的推迟路径时仍能收录），
不是当前可达路径。J10 只覆盖第 1 / 2 层与层序，本节如实记录该可达性分析，不以「未覆盖」冒充「已验证」。

### 99.5 healthy 的分工

`:317` 引入 `safety_suspect`，仅在 `:330` 命中第 1 层时置真；`:378` 的判据是

```
healthy = !safety_suspect && dangling_sites.empty() && !references.truncated
```

metrics 侧 `healthy`（:213 / :219）一字未动，仍是 `total_stale_resolve`、`breach_close`、
`publisher_rejected` 三项全零。理由与 §4 一致：借用与推迟释放是正常中间态，算进健康视图会让任何
正在渲染的进程永远报红。J10 用「只有借用阻塞、无身份痕迹」的场景断言 suspects 非空而 healthy 仍为真，
再制造一次代际失配断言 healthy 翻假。

### 99.6 pending_releases 的真实来源与借用口径

链路：`ResourceControlStore::PendingReleaseCount()`（:827，返回 `pending_released.GetCount()`）
→ `ResourceTelemetryLedger.h:414` 的 `row.pending_releases` → 审计输出。只读接口，
不是消费式的 `TakePendingReleased`，采集不破坏回收链（契约 §7 明禁「解析时估算」）。

J10 钉住两阶段口径：

| 阶段 | borrowed_slots | pending_releases | blocked_release | live |
|---|---|---|---|---|
| 释放被借用挡回、借用未归还 | 1 | 0 | 1 | 0 |
| 借用已归还、载荷未收割 | 0 | 1 | 1 | 0 |

累计量 `blocked_release` 不因归还而清零，`deferred_released` 只在真正收割后抬升。

### 99.7 schema /3 与第三乘子

`inc/hgl/vk/ResourceTelemetryJson.h:40` 的 schema 名由 `ulre.resource.dangling/2` 升为 `/3`。
升 major 而非 minor 的理由是**收录语义变化**：旧消费方把「出现在 suspects 里」等同于「不安全」，
扩层后同一份数据会被读错，属破坏性变更。三份文档共享的 `kResourceProtocolSchemaVersion` 仍为 1。

`GetResourceDanglingSchemaHash`（:140）改为三项异或，第三份清单用不同乘子：

```
HashFieldNames(kDanglingTopFields)
  ^ (HashFieldNames(kDanglingSiteFields)    * 0x9E3779B97F4A7C15ull)
  ^ (HashFieldNames(kDanglingSuspectFields) * 0xC2B2AE3D27D4EB4Full)
```

只改 suspect 明细列也会让 hash 变化，前端能察觉列集合漂移。哈希一律走
`hgl::hash::FNV1aHasher64`（:118 的 `HashFieldNames`），无手写实现。

### 99.8 18 个文档键的归属

`suspect_fields` 与 `site_fields` 同性质：它们是 schema 块键，**不进** `kDanglingTopFields`（:39 仍 12 项）。
审计文档键共 18 个 = 12 个业务键 + `schema` / `schema_version` / `schema_hash` / `fields` /
`site_fields` / `suspect_fields`。这不是风格选择而是硬约束：

- J7 的 `compare_keys` 要求 `实际键数 == fields 项数 + extra_count`，把 `suspect_fields` 同时塞进
  两处会让恒等式不成立；
- DA-9 的「剔除 schema 键后顶层键与 fields 逐项一致」也要求它只在剔除清单里出现一次。

`kDanglingSuspectFields`（:55）8 项：`kind` / `stale_resolve` / `generation_wrap` / `live` /
`borrowed_slots` / `pending_releases` / `blocked_release` / `deferred_released`。

### 99.9 用例判据与实测锚点

- `TestResourceTelemetryJson`（ctest 254，仅 build-bridge）：J4 断言四个新字段与 8 项 `suspect_fields`；
  J7 的 `audit_schema_keys` 扩为 6 项、`extra_count` 为 6；新增 J10（:544 起）覆盖层序、
  「只有回收压力时 healthy 仍为真」、归还前后 pending / borrowed / blocked 口径。
  锚点 `=== TestResourceTelemetryJson: 102 项全部通过 ===`。
- `TestDanglingReferenceAudit`（仅 build-bridge）：DA-9（:380 起）schema 名跟到 `/3`，
  剔除清单加入 `suspect_fields`。锚点 `=== TestDanglingReferenceAudit: 70 项全部通过 ===`。
- J4 / J5 / DA-4 / DA-5 的造场景不含借用与推迟释放，扩层后既有断言逐条保持成立。
- `src/Vulkan/DebugBridgeServer.cpp` 未改：协议入口仍把 `resource.audit_dangling` 与
  `audit_resource_dangling` 路由到同一函数。

### 99.10 构建取证处置

`ResourceTelemetryJson.h` / `.cpp` 属 `VK_DEBUG_BRIDGE_FILES`（`src/Vulkan/CMakeLists.txt:321-326`），
基线 `build` 不编译，两个用例只存在于 `build-bridge`。故分两次矩阵再合并 `tests`：

- `build` 目录 Debug / Release 各 4 条通用用例（`TestResourceTelemetryLedger`、
  `TestResourceTelemetryProductionLifetime`、`TestTextureHandleLifecycle`、`TestPrimitiveHandleLifecycle`）= 8 条；
- `build-bridge` 目录 Debug / Release 各 6 条（上述 4 个加两个 bridge-only 用例）= 12 条。

合计 20 条全绿，配置分布 4 / 4 / 6 / 6。`run-evidence-matrix.ps1` 的 `-Parallel` 不传播子进程失败，
完整性判据取自行统计条数与 `--test-dir` / `-C` 分布，而不是只看退出码。

## §100 rh9-metrics：生产基线设施与三条资源遥测协议入口

本节结案 `rh9-metrics`。实现提交 `271aca2d383910b7bc8bfc8d08c7218170b6a1b7`（6 文件 / +1266 / -5），
取证 `scripts/ci/evidence/rh9-metrics.json`（20 条测试，四配置）。

### 100.1 权威范围与发布时机的口径归并

本节点兑现三处明写的 deferral：

| 出处 | 原文要点 | 本节点的兑现 |
|---|---|---|
| §35.3 表（:2365） | 指标聚合与协议字段归 `rh8-lifecycle-metrics` / `rh9-metrics` | `ResourceSourceLedger` 的协议暴露（`resource.get_sources`） |
| §92.3（:6323-6335） | 不新增生产侧「把基线写盘再比对」的设施，落盘与协议暴露归 `rh9-metrics` | `ResourceTelemetryBaseline.h` 全套 + `resource.get_snapshot` / `resource.save_baseline` |
| §98.10（:7233） | 生产落盘与画像聚合归 `rh9-metrics` | `BuildResourcePressureProfile` / `BuildResourceSourceAggregate` / `WriteResourceTelemetryBaseline` |

**第四处需要归并而非兑现**：§99.1（:7247）写「不改发布时机（归 `rh9-metrics`）」，
而冻结契约 `doc/resource-handle-lifecycle-metrics-fields.md` §6 把发布时机优化归 `rh8-snapshots`。
以已交付事实为基准：`rh8-snapshots` 已交付帧边界
`GraphicsContext::DrainDeferredResources()`（`src/Vulkan/GraphicsContext.cpp:1232`）内的
`GetResourceTelemetryLedger().RefreshAll()`，调用点为 `GraphicsContext.cpp:1211`（Shutdown）与
`src/Vulkan/WorldRenderRunner.cpp:694`（帧边界）；其证据 notes 只把「受影响 kind 的增量重读」
列为**可选**后续优化项。因此本节点**不新增发布点、不改 `RefreshAll` 位置、不改 `Publish` 签名**，
三条协议入口一律是读侧：一次请求内取一次快照，写侧仍只在属主线程。
两处文档不再互相指向，以本节为准。

同样不在本节点范围：工具侧调用方与端到端串联归 `rh10-tool-metrics`，GPU 真机取证归 `rh11-gpu-*`。

### 100.2 生产侧基线头文件

新建 `inc/hgl/core/ResourceTelemetryBaseline.h`（519 行，`namespace hgl`，header-only inline，纯 HGL，
只依赖 CMCore 四个基础库）。此前快照规范文本只以 `static` 形式存在于
`src/ecs/tests/TestResourceTelemetryLedger.cpp:123`（`CanonicalRow`）与 `:145`（`CanonicalSnapshot`），
生产侧无法复用；本节点把它提升为公开设施，并**逐字保持格式**（BM-1 用同一份快照断言两侧逐字节相同）。

| 行 | 符号 | 职责 |
|---|---|---|
| 41 | `kResourceBaselineKindLimit` | 256，与 `ResourceKind` 的 uint8 值域一致 |
| 46 | `BuildResourceSnapshotRowText` | 单行 22 字段规范文本 |
| 69 | `BuildResourceSnapshotCanonicalText` | 首行 8 总数 + 按 kind 升序的行 |
| 110 | `ResourcePressureOf` | 压力口径（两个瞬时量之和） |
| 141 | `BuildResourcePressureProfile` | 按 kind 聚合压力画像 |
| 176 | `BuildResourceProfileCanonicalText` | 画像规范文本 |
| 224 | `ResourceSourceAggregate` | 来源聚合结果结构 |
| 235 | `BuildResourceSourceAggregate` | 按 kind 汇总来源快照 |
| 280 | `BuildResourceSourceCanonicalText` | 来源规范文本（不含 name） |
| 310 | `kResourceBaselineSnapshotSection` 等三个段名常量 | 三段基线的段标记 |
| 314 | `BuildResourceTelemetryBaselineText`（三参） | 三段合成 |
| 336 | `BuildResourceTelemetryBaselineText`（无参） | 读进程级两本账后合成 |
| 351 | `WriteResourceTelemetryBaseline` | 建目录 + 临时文件 + 原子重命名 |
| 402 | `ReadResourceTelemetryBaseline` | 整文件回读 |
| 438 | `ResourceBaselineDiff` | 差异定位结果 |
| 450 | `SplitResourceBaselineLines` | 保留空行的切分 |
| 470 | `CompareResourceTelemetryBaseline` | 逐行比对 |

### 100.3 压力口径下沉与两种定序

`ResourcePressureOf(row)` = `pending_releases + borrowed_slots`，**只累加两个瞬时量**，
刻意排除 `live` 与累计量 `blocked_release` / `deferred_released`——这沿用 `rh8-profile`
被 J8「归还后压力应归零」断言抓出后修正的口径。`src/Vulkan/ResourceTelemetryJson.cpp:151`
的 `ProfilePressureOf` 改为委托该函数，`resource.get_profile` 的输出逐字节不变。

两种定序刻意不共用：

- **基线 `[profile]` 段按 kind 数值升序**：基线要能被逐行 diff，定序必须与数据无关。
- **协议 `resource.get_profile` 按压力降序排名**：协议要给人看谁压力最大。

`BuildResourcePressureProfile` 外层按 kind 0 到 255 枚举、内层遍历行求和，压力等于 0 的行跳过；
`BuildResourceProfileCanonicalText` 首行给 `pressure_total` 与 `kinds`，每行 8 字段。

### 100.4 来源账本聚合与两个 rejected 口径

`BuildResourceSourceAggregate(snapshot, ledger_rejected)` 按 kind 升序汇总，`sources` 等于 0 的
kind 跳过；三个总数取自快照，`ledger_rejected` 由调用方透传；任一行 `live` 大于 0 则
`has_live_leak` 置真。

**基线文本刻意不含来源名**：`ResourceSourceLedger::Row.name` 是调用方给的任意 `AnsiString`
（只拒空），可能含空格或换行，写进逐行文本会破坏行结构、让 diff 失去意义。来源身份在基线里
由 kind 承担，逐来源明细（含名字）由协议文档 `resource.get_sources` 的 `rows` 段承担。

**两个 rejected 口径必须分开呈现**：`inc/hgl/core/ResourceSourceLedger.h` 中 `Row.rejected`
从未被递增（恒 0），被递增的只有账本级 `rejected_total`，权威读数是 `GetRejectedCount()`（:288）。
因此聚合结构同时给出 `total_rejected`（行内求和）与 `ledger_rejected`（账本级），
协议文档也同时输出这两个键，避免读者把恒 0 的行内值误当作「没有拒绝发生」。

### 100.5 三段合成与 kind 上界

`BuildResourceTelemetryBaselineText` 依次拼 `[snapshot]`、`[profile]`、`[sources]` 三段；
无参重载读进程级两本账，把 `GetResourceSourceLedger().GetRejectedCount()` 作为
`ledger_rejected` 传入。`kResourceBaselineKindLimit` 为 256，沿用 §92.3 已记录的**已知边界**：
新增大类若越过上界会静默丢行。本节点不改 `ResourceKind` 值域，也不引入动态上界。

### 100.6 落盘与回读，以及 FileRename 的形参方向

`WriteResourceTelemetryBaseline` 的顺序是：空路径直接拒绝 → `filesystem::GetParentPath`
（`CMCore/inc/hgl/filesystem/Filename.h:751`）取父目录 → 非空则 `MakePath`（对已存在目录幂等）→
在独立作用域内用 `io::OpenFileOutputStream` 写 `path` 加 `.tmp` 后缀的临时文件（出作用域即关闭）→
写失败则 `GLogError` 并 `FileDelete` 临时文件 → 成功后 `FileDelete` 旧目标再 `FileRename`。
这套「建目录 + 临时文件 + 原子重命名」范式沿用 `src/Vulkan/DebugCaptureQueue.cpp:488-545` 的 `SaveRange`。

**形参方向踩坑**：`CMCore/src/Platform/Win/File.cpp:52` 的实现是
`FileRename(newname, oldname) { return ::MoveFileW(oldname, newname); }`，
即**第一参数是目标名、第二参数是源名**；该函数上方的 doxygen 注释把 `oldname` 写在前面，
与形参顺序矛盾。以实现与既有先例为准（`DebugCaptureQueue.cpp:548`、`DebugSnapshotQueue.cpp:402`
均为目标名在前）。本节点 `:391` 写作 `FileRename(path, tmp)`，首版写反已在提交前修正。

`ReadResourceTelemetryBaseline` 起手 `out.Clear()`，用 `io::OpenFileInputStream` 打开、
`GetSize()` 取长度（负值拒绝、零长度视为成功空文本），读入 `ValueArray<char>` 后按实际长度构造
`AnsiString`，读短即失败。

### 100.7 逐行比对

`SplitResourceBaselineLines` 自写切分：**保留空行**、末尾换行不产生额外空行、空文本产出 0 行。
不采用 `CMCore/inc/hgl/type/SplitString.h`，因其虚回调实现会丢弃空段，会让行号错位。

`CompareResourceTelemetryBaseline` 先切分两侧，逐行比较前先更新当前段名，命中差异即填
`ResourceBaselineDiff` 的 `same` / `line` / `section` / `expected` / `actual` 并返回；
行数不同则把 `line` 指向首个缺失行，`expected_lines` / `actual_lines` 同时给出。

### 100.8 三条协议入口与 schema

`src/Vulkan/DebugBridgeServer.cpp` 在 `resource.get_profile`（:1458）之后追加三条双名路由：

| 行 | 方法名（及别名） | 实现 |
|---|---|---|
| 1460 | `resource.get_snapshot` / `get_resource_snapshot` | `ResourceTelemetryJson.cpp:476` |
| 1462 | `resource.get_sources` / `get_resource_sources` | `ResourceTelemetryJson.cpp:515` |
| 1464 | `resource.save_baseline` / `save_resource_baseline` | `ResourceTelemetryJson.cpp:583` |

全库检索确认只有一个分派点，无方法白名单、能力清单或工具侧枚举需要同步。

- **snapshot**：一次 `GetSnapshot()` 同时产出 `rows`（走 `:234` 抽出的 `MakeTelemetryRows`，22 字段）
  与 `canonical`（走核心层规范文本），两者同源。`healthy` 沿用冻结三项
  （`total_stale_resolve`、`breach_close`、`publisher_rejected` 全零）。顶层 13 键，`row_fields`
  复用 `kMetricsRowFields`，schema 块 5 键。
- **sources**：`rows` 按账本原序输出 8 字段（含 name），`kinds` 按 kind 升序输出 7 字段（不含 name）。
  `healthy` 判据是 `has_live_leak` 为假且 `total_over_release` 等于 0。顶层 10 键，schema 块 6 键。
- **save_baseline**：文件名模板在 `:590`，用 `hgl::Sprintf` 拼 `.ulre-captures` 目录加
  `resource_baseline_` 微秒时间戳（`hgl::GetTimeUs()`）加 `.txt`，路径经 `ToOSString`
  （`CMCore/inc/hgl/utf.h:85`，无 `AnsiString` 重载故传 `c_str()`）转换。
  **不接受任意路径参数**：桥内此前无任意路径写盘先例，目录沿用既有落盘约定
  （`DebugSnapshotQueue.cpp:386`、`DebugCaptureQueue.cpp:500`、`FrameDebugger.cpp:96`）。
  文档 6 键 `valid` / `path` / `bytes` / `line_count` / `canonical` / `error`，成功时 `error`
  输出空串以满足键表自洽判据，失败时为 `baseline_write_failed`；无 `row_fields`。

三个 schema 名在 `inc/hgl/vk/ResourceTelemetryJson.h:43` / `:44` / `:45`：
`ulre.resource.snapshot`、`ulre.resource.sources`、`ulre.resource.baseline`；
`:46` 的 `kResourceProtocolSchemaVersion` 仍为 1——本次是新增文档而非改既有字段，
按冻结的版本规则不升既有版本。三个摘要在 `ResourceTelemetryJson.cpp:194` / `:201` / `:209`：
snapshot 为顶层清单异或行清单乘 `0x9E3779B97F4A7C15ull`；sources 再异或 kind 清单乘
`0xC2B2AE3D27D4EB4Full`；baseline 只有顶层清单。哈希一律走 `hgl::hash::FNV1aHasher64`。

### 100.9 三处 HGL API 事实（本节点踩坑记录）

1. **`ValueArray` 要求元素平凡可拷贝**：`CMCore/inc/hgl/type/ValueArray.h:29` 的 `static_assert`
   使 `ValueArray<AnsiString>` 编译失败（C2338）。字符串列表必须用 `AnsiStringList`
   （`CMCore/inc/hgl/type/StringList.h`），且其拷贝构造被删除，只能按引用传参。
2. **`kInvalidSource` 是类内常量**：`inc/hgl/core/ResourceSourceLedger.h:44` 的
   `static constexpr uint32 kInvalidSource = 0;` 是 `class ResourceSourceLedger` 的 public 成员，
   类外引用必须写 `ResourceSourceLedger::kInvalidSource`（首版按命名空间常量写，4 处 C2065）。
3. **`DeleteTree` 有声明无实现**：`CMCore/inc/hgl/filesystem/FileSystem.h:45` 声明了
   `void DeleteTree(const OSString&)`，但 `CMCore/src/FileSystem/FileSystem.cpp:262` 起整段实现被
   `//` 注释掉，链接必失败（LNK2019）。测试清理改用 `FileDelete` 加逐层 `DeletePath`
   （`DeletePath` 底层是 `RemoveDirectoryW`，只能删空目录）。**头文件有声明不等于能链接**。

### 100.10 取证与实测锚点

公共头 `ResourceTelemetryBaseline.h` 与 `ResourceTelemetryJson.h` 均被改动，且协议实现属
`VK_DEBUG_BRIDGE_FILES`（`src/Vulkan/CMakeLists.txt:321-326`），基线 `build` 不编译，
故矩阵分两次跑再合并（`run-evidence-matrix.ps1` 对 `-Dirs build` 中不存在的目标直接判失败）：

| 目录 | 配置 | 用例数 | 条数 |
|---|---|---|---|
| build | Debug | 4 | 4 |
| build | Release | 4 | 4 |
| build-bridge | Debug | 6 | 6 |
| build-bridge | Release | 6 | 6 |

合计 20 条全绿，全部退出码 0、`passed` 为真、未跳过。`-Parallel` 不传播子进程失败，
完整性判据取自行统计条数与 `--test-dir` / `-C` 分布，而不是只看退出码。

新增测试与实测锚点：

- `TestResourceTelemetryLedger`（Core-only，只链 CMCore）新增 `TestProductionBaselineFacility()`
  （`:1184`，注册在 `:1452`），BM-1（`:1201`）规范文本一致性、BM-2（`:1222`）画像四阶段、
  BM-3（`:1264`）来源聚合与两个 rejected 口径、BM-4（`:1320`）三段顺序、
  BM-5（`:1350`）落盘回读与失败路径、BM-6（`:1384`）逐行比对与切分语义。
  **181 项 → 256 项（+75）**。
- `TestResourceTelemetryJson`（bridge-only）新增 J11（`:728`）、J12（`:786`）、J13（`:863`）
  与 namespace 级 `CheckFieldRegistry` 助手（`:80`）。刻意不改 J6 / J7 原有的局部
  `compare_keys` lambda，避免动既有断言源码。**102 项 → 189 项（+87）**。
- J1 到 J10 全部保持通过（含 J7 键表不重复、J8 压力口径归还后归零、J10 suspects 层序），
  `TestDanglingReferenceAudit` 的 70 项亦全绿，印证 `MakeTelemetryRows` 抽取与
  `ProfilePressureOf` 委托是纯重构。

遗留边界：kind 上界 256 越界静默丢行（§92.3 已记录）；`Row.rejected` 恒 0；
基线与真机 GPU 时序的绑定仍由 `rh8-snapshots` 的 `RefreshAll` 位置与
`TestDeferredDrainWiring` 的顺序契约承担，真机取证归 `rh11-gpu-*`。

## §101 rh9-dispatch-lifecycle：派发窗的生产侧普查、如实阻塞与可上报

本节结案 `rh9-dispatch-lifecycle`。实现提交 `713146758d4b2c807f50f6e9f2d6f64463ba66f0`
（7 文件 / +337 / -8），取证 `scripts/ci/evidence/rh9-dispatch-lifecycle.json`
（24 条测试，build 与 build-bridge × Debug 与 Release）。

### 101.1 权威范围：没有前序节点把具体工作显式延后给本节点

本节点在全文中的唯一范围描述是 §80.1 表（`:5549`）的一行：「派发期生命周期实现与取证」。
与 `rh9-metrics`（§100 兑现三处明写 deferral）不同，本次对全 doc 与全部历史证据 `notes` 做了普查：

- 「归 rh9」「留给 rh9」的延后声明共 6 处，**全部指向 `rh9-metrics`**，已在 §100 结案；
- 全部证据 `notes` 中检索「派发期」「dispatch-lifecycle」**零命中**。

因此本节点的范围由**已交付事实的缺口**反推确定，而不是由某条 deferral 指定。缺口是实证出来的：
`ResourceCloseBlockage::recording_units` 自 `rh3-close-protocol` 起就存在，但**从来没有生产侧写入者**——
唯一真实贡献者 `GraphicsContext::ContributorSampleResources`
（`src/SceneGraph/render/GraphicsContext.cpp:722`）只填 `borrow_slots` / `pending_release_tasks` /
`dependency_leases` 与域计数，从不写 `recording_units`；而「已录制未提交」这一派发窗状态
连字段都没有。本节点补的就是这两件事：**让派发窗在生产侧可数，让残余在静默点之前如实阻塞**。

不在本节点范围：GPU 真机取证（归 `rh11-gpu-*`）、工具侧调用方（归 `rh10-*`）、
`GraphicsContext.cpp:799` Buffer 域 `TryClose` 的 `nullptr` 依赖普查缺口、跨队列凭据化。

### 101.2 就地更正 rh3-close-protocol 的范围声明：只是部分过时

`scripts/ci/evidence/rh3-close-protocol.json` 的 `notes[5]` 有两句需要分别处置。

**第一句（域迁移）只是部分过时，不得记为「全部过时」。** 逐文件实证：

| 域 | 权威位置 | 现状 |
|---|---|---|
| `VKRenderPass::pipeline_slots` | `src/Vulkan/VKRenderPass.cpp:61` | 已迁移：`TryCloseAndTakeAlive(alive, nullptr, &close_blockers)` |
| `MaterialRecipeRegistry` | `inc/hgl/mtl/MaterialRecipeRegistry.h:258` | 已迁移：`CloseAll()` 走 `slot_map.TryCloseAndTakeAlive(handed, nullptr, out_blockers)` |
| `TextureAssetTable` | `inc/hgl/graph/module/TextureAssetTable.h:89` | **仍未迁移**：析构只调 `slot_map.CloseDomain()` |
| `GlobalSSBOBufferRegistry::model_template_slots` | `src/SceneGraph/module/GlobalSSBOBufferRegistry.cpp:118` | **仍未迁移**：析构只调 `model_template_slots.CloseDomain()` |

`MaterialRecipeRegistry` 的析构（`:89-99`）先 `CloseAll()` 再 `files.Clear()` 再 `slot_map.CloseDomain()`，
末尾那次 `CloseDomain` 只是收尾标记，不是准入关闭的替代；`:283-284` 另有注释说明
`Clear()` 与 `CloseAll()` 的本质区别（`Clear` 绝不调准入关闭，否则再登记会永久 `NotAdmitted`）。
后两个域的迁移沿用原归属声明，本节点不动。

**第二句（`recording_units` 没有生产侧生产者）在本节点被兑现**：见 101.3 与 101.6。
历史证据文件本身不改写，更正以本节为准。

### 101.3 普查设计：命令单元自己数，翻转位保证幂等

**口径**：「命令单元」是 `ResourceUseSet`，不是 `FrameSubmission`。依据 `rh3-recording-uses` 的定义
（本步只交付命令单元粒度的使用集合，设备无关、不创建 Vulkan 对象）；`FrameSubmission` 是**帧事务**，
可被多个命令单元共享，把派发窗计数挂在它上面会串味。

**与既有蓝本的差异**：`src/Vulkan/VKFrameSubmission.cpp:1-22` 的进程级 `TxAudit` 计数由统一外部持有者维护，
`FrameSubmission` 自身不改。命令单元没有统一外部持有者（`ResourceUseSet` 大量以栈对象形式存在于
各录制路径），故本节点让 `ResourceUseSet` **自身**维护计数。这一差异已写进
`inc/hgl/vk/VKResourceUseSet.h` 的设计注释。

实现（`src/Vulkan/VKResourceUseSet.cpp`）：

- `:2` 新增 `#include<hgl/sync/Atomic.h>`；`:59-60` 两个 `hgl::atom<int64_t>`；
  `:62-66` 四个自由函数 `UseSetAuditAddRecording` / `UseSetAuditAddRecorded` /
  `UseSetAuditRecording` / `UseSetAuditRecorded`，导出声明在头文件 `:457-460`。
- private `uint8_t census_flags`（头 `:207`）记录本对象**已计入**的两个位。
  `SyncDispatchCensusLocked()`（`:126` 定义）由当前 `state` 算出目标位掩码，
  与 `census_flags` 相同即直接返回，只对不同位做加一或减一。
- `DropDispatchCensusLocked()`（`:141` 定义）在析构末尾（`:121`）退还仍在窗内的位，
  避免栈对象或提前销毁的对象留下永久残余。

**插桩覆盖完全性证明**：对 `\bstate\s*=[^=]` 做正则普查得到**恰好 12 处真实赋值**，逐处紧随其后同步：

| 行 | 迁入状态 | 所在路径 |
|---|---|---|
| 306 | `Quarantined` | `FreezeLocked`（`MarkSubmitUnknown` 等未知路径） |
| 381 | `Retired` | 退休 |
| 575 | `Open` | `Open` 尾部（`last_diag` 复位之后） |
| 606 | `Recording` | `BeginRecording` |
| 629 | `Recorded` | `EndRecording` |
| 1069 | `Submitted` | 提交观察落地 |
| 1135 | `Quarantined` | 未知/丢失 |
| 1201 | `Closing` | `BeginClosing` |
| 1234 | `DiscardPending` | `RequestDiscard` |
| 1263 | `DiscardConfirmed` | `ConfirmDiscard` |
| 1304 | `Reset` | `ConfirmReset` |
| 1329 | `Quarantined` | `MarkDeviceLost` |

另 3 处含 `state` 与等号的行是 `ToString`、日志格式串与 `out.state=state;` 读出，不是赋值。
类内无整体赋值，拷贝构造与赋值运算符已删除，故 12 处即全覆盖。
`CancelSubmit` / `CancelSubmitShared` 不改 `state`，`BindTransaction` 只改 `tx`，均无需插桩。

**幂等性**：`BeginRecording` 的 `already-recording` 与 `EndRecording` 的 `already-recorded`
走 `Already` 分支不改状态，即使调用者重复调用，翻转位比较也不会重复计数。
`Open` 允许从 `Invalid` / `Reset` / `DiscardConfirmed` / `Retired` 重入，
重入时目标位为 0，会先退还旧位再置新位，故 `ConfirmDiscard` 后重开只计一次（DL-7 钉住）。

**锁与依赖**：头 `:31-33` 声明的锁顺序是本类 `state_lock` 先于 `FrameSubmission::state_lock`。
两个新方法与 12 处插桩都在已持有 `state_lock` 的临界区内执行（方法名以 `Locked` 结尾明示前置条件），
内部只做 `hgl::atom` 的 `fetch_add` / `load`，不取任何锁、不回调外部 ⇒ **不新增锁边**。

**刻意不做统一 `SetState()` 重构**：`TestProductionTokenContract.cpp:351` 与 `:362`
钉死两条字面 `state=ResourceUseSetState::...;` 赋值语句，收进 setter 会破坏源码钉。
两个新方法定义放在析构之后、`FindUseLocked` 之前，落在 PT-1 到 PT-4 全部段界之外；
插桩语句不含任何被禁 token。该用例四配置均 **199 项全部通过**。

### 101.4 阻塞语义：recorded_units 成为真实闸门（fail-closed）

`inc/hgl/vk/VKDeviceClose.h`：

- `:91` 在 `recording_units` 与 `dependency_leases` 之间新增 `uint32_t recorded_units`
  ——**已录制未提交**的命令单元数。全库检索确认无 `ResourceCloseBlockage{...}` 聚合初始化，
  中间插字段不会静默错位。
- `:100-102` `BlocksBeforeQuiesce()` = `borrow_slots` 或 `recording_units` 或 `recorded_units`
  或 `dependency_leases` 任一非零。`BlocksClose()` 仍在其之上再或 `pending_release_tasks`。
- `:112-116` `Accumulate` 逐字段求和并加入新字段；`:77` 设计注释把 `recorded_units`
  归入**外部持有者占用**。三层分层语义不变：外部持有者占用在静默点前阻塞（不构成循环）；
  协议自身收敛的 `pending_release_tasks` 只报告不阻塞；域仅仅存活不算阻塞。

**这是一次有意的语义收紧**：原先派发窗未收敛也可能关闭成功，现在会给出 `Blocked`。
方向是正确的——命令单元必须先于设备关闭收敛。实测 `TestEcsCloseStateMachine` 与
`TestAppFrameworkClose` 的关闭日志均为 `res_blockage=0/0/0/0/0`，正常关停路径不受影响；
其余 GPU 关闭路径的真机验证归 `rh11-gpu-*`。

**文本（`src/Vulkan/VKDeviceClose.cpp`）**：

- `ToString()`（`:84-93`）`res_blockage=` 由四段扩为**五段**，顺序
  `borrow_slots / recording_units / dependency_leases / pending_release_tasks / recorded_units`。
  **新段一律追加在末尾、前四段位置与取值不变**，因此
  `doc/resource-handle-rp-gate.md:352-370`、`scripts/ci/evidence/rhp-gate.json:34` 与
  `rh3-close-protocol.json:742` 内嵌的历史四段样本无需改动，子串断言
  （如 `TestSubmissionTracker.cpp:3421` 的 `res_blockage=1/0/0/0`）继续成立。
- `EvaluateDomainClose` 归因（`:270-271`）与静默点前占用串（`:389-390`）在 `recording=`
  之后插入 `recorded=`，使 `Blocked` 原因能区分「录制中」与「已录制未提交」。
- 拼接一律走 `AnsiString` 的 `operator+`，避免 `operator+=(StringView)` 的重载歧义。

**踩坑记录（必须记住）**：`TestSubmissionTracker.cpp:3393` 是全库**唯一**对合并归因做
**精确等值**比较的断言（不是子串匹配），改 reason 格式必须同步它——本次已加 `recorded=0`。
全库检索 `resource occupancy:` 与 `domain close blocked:` 确认
`GraphicsContext.cpp:831` / `:847` 是生产侧构造而非断言。
另需澄清：锚点检索里 `recorded=0` 在 `:1858` 的命中是 `FakeCloseHooks` 观测字段
`resolve_recorded=0u` 的子串巧合，不是断言钉。

### 101.5 ResolveRecorded 契约更正：不代为放弃录制，也不用返回值表达阻塞

`inc/hgl/vk/VKDeviceClose.h:38-40` 的注释更正为：普查命令单元派发窗 + 把已完成未观察的提交记录
落到 `Complete`；**设备层不持有首录制者身份，不代为 `ConfirmDiscard`**；
残余由 `recorded_units` 在静默点之前如实阻塞。

`src/Vulkan/VKDevice.cpp:346` 的 `CloseResolveRecorded` 保留原有
`ResolveSubmittedRecords()` 调用与 `return true`，只新增更正注释与残余日志（`:360` 读计数，
非零时 `GLogInfo` 打印 `recording` 与 `recorded`）。

**为什么不能改成返回 false 表达阻塞**：`VKDeviceClose.cpp:151-173` 的 `FailStage` 只在
`blocked_allowed` 为真时给 `Blocked`；`StopAdmissions` / `StopProducers` / `ResolveRecorded` /
`Quiesce` / `RetireResources` / `CloseDomains` / `DestroyDependents` / `DestroyDevice`
**全部传 false**，只有 `DrainSubmitted` 的耗尽重试传 true。所以 `ResolveRecorded` 返回 false
会被判成 **Error** 而不是 Blocked。正确的阻塞通道是 `io.resource_blockage` 加静默点前闸门
（`:352-398`），这正是下一节注入点的由来。

### 101.6 设备层注入点：两条分支都覆盖

`src/Vulkan/VKDevice.cpp:7` 新增 `#include<hgl/vk/VKResourceUseSet.h>`。
`CloseSampleResidual`（`:618` 定义）在遍历 `close_contributors` 并 `Accumulate` 之后、
在 `if(!attr || !attr->submission_tracker)` 早退分支**之前**（`:639-646`）读一次两个进程级计数，
大于 0 时按 `uint32_t` 累加进 `io.resource_blockage.recording_units` 与 `.recorded_units`。

注入点刻意放在早退分支之前：**无 tracker 的设备与有 tracker 的设备都能拿到派发窗残余**。
这是 `recording_units` 的第一个生产侧写入者，补上 101.2 第二句的缺口。

### 101.7 CPU 取证：DL-1 到 DL-8 与 35h / 35i

`src/ecs/tests/TestFrameSubmission.cpp:1970` 新增 `ScenarioUseSetDispatchCensus`，
main 表驱动在 `:2504` 注册为 `useset_dispatch_census`：

| 段 | 钉住的行为 |
|---|---|
| DL-1 | `Open` 不进窗 |
| DL-2 | `BeginRecording` / `EndRecording` 的幂等分支不重复计数 |
| DL-3 | `UseSubmitOnce` 后出窗 |
| DL-4 | `Recording` 与 `Recorded` 两种状态直接 `RequestDiscard` 都出窗 |
| DL-5 | `MarkDeviceLost` 出窗 |
| DL-6 | 栈对象析构退还残余 |
| DL-7 | `ConfirmDiscard` 后重开只计一次 |
| DL-8 | 两个命令单元同时进窗计数为二（`:2080`） |

全部断言写成相对进入场景时基线的**增量**，场景首尾都校验基线复原，
故不依赖进程内其它场景的遗留状态（该测试的 `ResourceUseSet` 全为栈对象）。

`src/ecs/tests/TestSubmissionTracker.cpp`：

- **35h**（`:3806`，rc 630）：`recorded_units=1` ⇒ 两个闸门皆真；静默点已证明时
  `EvaluateDomainClose` 给 `can_close=false` / `Blocked` / reason 含 `recorded=1`；
  只有 `pending_release_tasks=1` ⇒ `BlocksBeforeQuiesce()` 为假（分层未破）；
  `Accumulate` 把 2 与 20 累成 22，与空对象累加保持恒等。
- **35i**（`:3842`，rc 631）：五字段取 1..5 ⇒ 含 `res_blockage=1/2/3/4/5` 且其后紧接 `res_domains=`；
  只设 `borrow_slots=1` ⇒ 同时含历史四段串 `res_blockage=1/0/0/0` 与新五段串 `res_blockage=1/0/0/0/0`。
- Scenario 35 头注释（`:3683`）由 rc 620-629 更新为 **rc 620-631**；
  35c 占用的 rc 622-625 与 35d 的 626 未动（新增段刻意避开编号冲突）。

**四配置矩阵（24 条全绿）**：本节点改动两个公共头，故必须双目录覆盖。

| 用例 | build-Debug | build-Release | bridge-Debug | bridge-Release |
|---|---|---|---|---|
| TestFrameSubmission | 944 项 | 944 项 | 944 项 | 944 项 |
| TestProductionTokenContract | 199 项 | 199 项 | 199 项 | 199 项 |
| TestSubmissionTracker | PASS | PASS | PASS | PASS |
| TestEcsCloseStateMachine | PASS | PASS | PASS | PASS |
| TestRetirementCredentialClock | PASS | PASS | PASS | PASS |
| TestDeferredRetirementQueue | PASS | PASS | PASS | PASS |

`TestSubmissionTracker` 无项数锚点，只打印 `[TestSubmissionTracker] PASS`。
含 `ReadSource` 的 `TestProductionTokenContract` 直接运行 exe 时须以仓库根为当前目录，
经 ctest 运行无此限制，故可纳入双目录矩阵。

### 101.8 先存失败与构建竞态的处置

**`TestAppFrameworkClose` 是先存崩溃，不纳入证据。** Debug 下以 `0xC0000005` 结束，
停在「Step 5: Deleting ECSContext」之后。判定方法是拿
`build/out/Windows_64_Debug/TestAppFrameworkClose.exe`（LastWriteTime 2026-12-08 10:50:30，
改动前二进制）实跑对照：**同样崩溃、同样停在 Step 5**，且其前一条关闭日志为
`status=Closed` 与 `res_blockage=0/0/0/0/0`，证明与本节点普查无关。
与 §95.9 的 `TestCSMIncrementalPass` Test 21 同类处置。

**矩阵首跑 LNK1235 与串行预构建规避。** 首次运行在 `build-Debug` 一次构建六个用例时失败
（105s，exit=1），唯一错误是
`ULRE.ECS.Render.lib : fatal error LNK1235: corrupt or invalid COFF symbol table`
（报错项目 `TestEcsCloseStateMachine`）。根因是多项目并行链接同时读写同一静态库，
`/nodeReuse:false` 不足以规避。

规避方式（已二次实证）：先设 `MSBUILDDISABLENODEREUSE=1`，再对 24 个「目录 × 配置 × 用例」组合
**逐个串行单目标构建**（附 `/m:1` 与 `/p:BuildInParallel=false`），实测全部 exit=0；
随后原样重跑矩阵，其「一次建全部用例」的步骤降为增量 no-op（8~9s）并成功，
主目标重放 1s 产生真实的 `build.command`。

**刻意不用 `-SkipBuild`**：它会跳过整个构建块，从而丢失 `build.command` 的真实执行记录。
本次矩阵补传了 `-PrimaryTarget TestFrameSubmission`（首跑漏传）。
构建竞态属工具链问题，不影响本节点的代码结论。

### 101.9 遗留边界

- `TextureAssetTable` 与 `GlobalSSBOBufferRegistry::model_template_slots` 两个域仍只走
  `CloseDomain`（101.2），沿用原归属声明。
- `GraphicsContext.cpp:799` Buffer 域 `TryClose(nullptr, &buffer_blockers)` 的依赖普查缺口仍在。
- 派发窗残余在 GPU 真机多队列时序下的表现未验证，归 `rh11-gpu-*`；
  工具侧对五段 `res_blockage` 与 `recorded=` 的消费归 `rh10-*`。
- 普查是**进程级**计数，不区分设备实例。单设备进程下语义精确；多设备共进程时残余会被合并计入
  每台设备的采样，方向仍是 fail-closed（宁可多阻塞不可漏阻塞），若将来需要按设备分账，
  应在命令单元上引入设备归属标识，而不是把计数挂回帧事务。

## §102 rh9-build-matrix：Profile 非桥接覆盖与逐目标构建矩阵

`doc/resource-handle-baseline.md:174` 把「Profile 相关的非桥接配置组合」明确划给本节点，
§85.2 第 2 条又把验收口径从「全量构建整体作门禁」收窄为「按解决方案内已存在的目标逐个构建并留证」。
本节记录载体、第三配置目录的由来、解决方案成员判定的一次实测纠错，以及矩阵结果。

### 102.1 为什么必须新建第三个构建目录

`ULRE_ENABLE_PROFILING` 不是 CMake 的 configuration，而是 `CMakeLists.txt:107-127` 的 option，
经 `add_compile_definitions` 变成**顶层全局宏**。现有两个目录的开关组合是：

| 目录 | DEBUG_BRIDGE | PROFILING | 覆盖的组合 |
| --- | --- | --- | --- |
| `build` | OFF | OFF | 非桥接 + 非 Profile |
| `build-bridge` | ON | ON | 桥接 + Profile |
| `build-profile`（本节点新建） | OFF | ON | **非桥接 + Profile** |

翻转全局宏会导致近乎全量重编，且 `src/Vulkan/CMakeLists.txt:281-283`（PROFILING=OFF 清空
`VK_QUERY_PROFILER_FILES`）与 `src/ecs/CMakeLists.txt:483-488`（PROFILING=OFF 移除
`FrameProfiler.cpp` / `ProfOverlaySystem.cpp`）会**条件删源**。因此不能靠临时改 `build` 的 cache
来「顺便」覆盖 Profile：那会破坏 `build` 既有证据的可复现性。新建 `build-profile` 是唯一不污染
既有两目录的做法，configure 命令与 `build` 完全镜像，只改两个开关：

```
cmake -S . -B build-profile -G "Visual Studio 18 2026" -A x64 \
  -DCMAKE_TOOLCHAIN_FILE=E:/vcpkg/scripts/buildsystems/vcpkg.cmake \
  -DVCPKG_TARGET_TRIPLET=x64-windows \
  -DULRE_ENABLE_DEBUG_BRIDGE=OFF -DULRE_ENABLE_PROFILING=ON \
  -DULRE_ENABLE_DEBUG_VIEW=ON -DULRE_BUILD_ECS_TEST_TARGETS=ON \
  -DULRE_ENABLE_GPU_MODEL_STRESS_TEST=ON -DULRE_ENABLE_TEXCONV=ON \
  -DULRE_GLTF_CONFIG_FILE=E:/ULRE/GLTFConvert.ini
```

`.gitignore` 同步加入 `/build-profile`，与既有 `/build`、`/build-bridge` 同级，构建产物不入库。

### 102.2 门禁只认两个目录，第三目录的结果如何入库

`scripts/ci/check-resource-task-evidence.ps1` 把构建目录硬编码为 `build` / `build-bridge`：
`:175-176` 的 `ctest --test-dir`、`:221-222` 的直接运行 exe 路径、`:631-632` 的 `build.config`
都只接受这两个值。因此 `build-profile` 的结果**不能**写成 ctest 条目或 `build` 块。

唯一合法通道是 `Assert-TestCommand` 的 pwsh 分支（`:199-215`）：命令以 `pwsh` 开头、带 `-File`
且脚本文件存在，再叠加 `exit_code` 为 0、`passed` 为 true、非 skipped。本节点据此把两次载体运行
（两目录矩阵、`build-profile` 矩阵）作为两条 pwsh 测试条目入库，脚本本体
`scripts/ci/run-build-matrix.ps1` 则是本节点的 `sources` 与交付物。

### 102.3 解决方案成员判定：一次实测纠错

第一版载体按目录扫磁盘上的 `.vcxproj` 来判定目标是否存在，结果 `build` 目录「有」
`TestCaptureGroup`——而该目录 `ULRE_ENABLE_DEBUG_BRIDGE=OFF`，`src/ecs/CMakeLists.txt:733-741`
根本不会生成这个目标。根因是 **CMake 重新配置不删除上一次配置留下的工程文件**：
`build` 目录下有 1076 个 `.vcxproj`、669 个唯一 basename，其中
`build\src\ecs\TestCaptureGroup.vcxproj` 就是陈旧残留。

改为读解决方案文件后又踩第二个坑：仓库里**没有 `.sln`**，Visual Studio 18 2026 生成的是 XML 格式
`ULRE.slnx`；而 `[xml]` 的 `$xml.Solution.Project` 只取 `<Solution>` 的**直接子节点**，
绝大多数工程嵌在 `<Folder>` 里，于是三个目录都只数出 32 个工程。改用
`$xml.SelectNodes("//Project")` 取全部后代后得到权威成员数：

| 目录 | 解决方案工程数 | SndFile 命中 | CMAudio 命中 |
| --- | --- | --- | --- |
| `build` | 647 | 0 | 1 |
| `build-bridge` | 660 | 0 | 1 |
| `build-profile` | 647 | 0 | 1 |

这同时复证了 §85.1 的判定：**SndFile 未接入 ULRE 解决方案**（三目录命中皆为 0），
**CMAudio 已接入**（命中 1）。按 §85.3 第 1 条，本节点不修 sndfile，只把命中情况单独记在
载体输出的 `solution_membership` 字段里，不与构建结果混淆。

### 102.4 目标集与条件缺席

目标集 = `-FromLabel resource_handle` 推导 ∪ `-AlsoTargets` 显式并入，共 58 个名字。
`-AlsoTargets` 里无条件并入 `TestCaptureGroup`：§85.3 第 3 条禁止任何后续节点再以「它链接失败」
为由把它排除在覆盖之外。

某目录解决方案里没有的名字记入 `absent`，**不算失败，也不静默丢弃**。Debug 配置下的缺席清单：

| 目录 | 缺席名字 |
| --- | --- |
| `build` | `TestCaptureGroup` / `TestDanglingReferenceAudit` / `TestResourceTelemetryJson` / `TestSyncTrace` / `TestTemplateBlockedDestructor` |
| `build-bridge` | `TestTemplateBlockedDestructor` |
| `build-profile` | `TestCaptureGroup` / `TestDanglingReferenceAudit` / `TestResourceTelemetryJson` / `TestSyncTrace` / `TestTemplateBlockedDestructor` |

缺席有两类正当理由，都不是构建失败：

1. **条件编译**。`src/ecs/CMakeLists.txt:733-741` 的 `if(ULRE_ENABLE_DEBUG_BRIDGE)` 内才有
   `TestCaptureGroup` 等用例，`:1232-1244` 的 `add_test` 同样是桥接专属；
   `:751-753` 的 `TestSyncTrace` 要求 BRIDGE **且** PROFILING，故 `build` 与 `build-profile` 都没有它。
   `TestDanglingReferenceAudit` / `TestResourceTelemetryJson` 亦仅桥接目录注册，
   这与 `ctest -L resource_handle -N` 的 49（`build`）对 51（`build-bridge`）一致。
2. **CTest 名不等于工程名**。`src/ecs/CMakeLists.txt:1832-1839` 的
   `TestTemplateBlockedDestructor` 是 `cmake -P ExpectBlockedDestructor.cmake` 驱动
   `TestTemplateBindingIdentity` 可执行文件的 CTest 条目，三个目录都没有同名工程，属正常缺席。

### 102.5 串行单目标构建

载体固化了 §101.8 实证的 LNK1235 规避：`$env:MSBUILDDISABLENODEREUSE = "1"`，
且一次 `cmake --build` 只给一个 `--target`，附 `/nologo /v:m /m:1 /p:BuildInParallel=false`。
多目标单次调用会让多个项目并行链接读写同一 `.lib`，产生
`ULRE.ECS.Render.lib : fatal error LNK1235`。

### 102.6 矩阵结果

两目录（`build` / `build-bridge`）× Debug / Release：
构建 220 条，通过 220 条；CTest 220 条，通过 220 条；
缺席 12 条；失败 0 条。

`build-profile` × Debug / Release：
构建 106 条，通过 106 条；CTest 106 条，通过 106 条；
缺席 10 条；失败 0 条。

`TestCaptureGroup` 在 `build-bridge` 的 Debug 与 Release 均构建成功并通过 CTest，
§85.3 第 3 条的要求已满足。

### 102.7 SPIR-V 与产物边界

按 §85.3 第 2 条，运行期着色器缓存里的 841 个 `.spv` 不纳入仓库。它们由示例运行时的着色器编译
流程生成，落在 `build\cache-hot\shader-cache\stage\`；`git ls-files '*.spv'` 仍为 0。
本节点只记录生成方式与路径，不提交二进制，也不改动缓存内容。

### 102.8 遗留边界

- 本节点只覆盖 CPU 侧构建与测试。真机 GPU 时序仍归 `rh11-gpu-*`。
- `build-profile` 的 GPU 相关用例未运行；`-RunTests` 只跑该目录 CTest 清单内的名字。
- 载体不做跨目录并行调度，三个目录的矩阵由调用方分进程串行或并行发起；
  同一目录内始终串行单目标，避免 LNK1235。

### 102.9 取证时序：先入库再跑矩阵

`check-resource-task-evidence.ps1:620-685` 要求 `build.verified_at` 不早于任一 `sources` 的最后
提交时间。本节点的 `sources` 就是载体脚本与 `.gitignore`，因此**必须先提交实现，再跑矩阵**；
否则每一条构建记录都会被判「取证早于源码入库」。

实际执行顺序是：先跑一轮把三个目录的产物建热（首轮 `build` 与 `build-bridge` 合计
879.0 秒、`build-profile` 773.2 秒，两轮皆零失败），随后落实现提交
`fbfe0ee31c5db2b17c31d41af4cdad579b957f64`，再以**完全相同的命令**重跑两个矩阵覆盖同名 JSON。
入库证据取自重跑那一轮，时间戳晚于实现提交；首轮只作为产物预热，不引用其时间戳。
这与 §101.8「预构建后重跑」的处理同构。

## §103 rh10-tool-metrics：工具读侧指标与离线基线回归

`:5551` 给本节点的验收口径是「工具读侧指标与回归」，`:7395` 把工具侧分工划为
指标（本节点）、悬垂审计（`rh10-tool-audit`）、契约（`rh10-tool-contract`）、
端到端（`rh10-tool-e2e`）。本节记录工具侧实现、契约镜像的取舍、与 C++ 文本语义的逐字对齐，
以及把既有离线验证入口固化成门禁可接受载体的过程。

### 103.1 接入面：五读一比对

`tools/ulre-mcp-server/mcp_server.py` 新增六个工具：

| 工具 | 参数 | 对端 |
| --- | --- | --- |
| `get_resource_metrics` | 无 | 引擎 `get_resource_metrics` |
| `get_resource_profile` | 无 | 引擎 `get_resource_profile` |
| `get_resource_snapshot` | 无 | 引擎 `get_resource_snapshot` |
| `get_resource_sources` | 无 | 引擎 `get_resource_sources` |
| `save_resource_baseline` | 无 | 引擎 `save_resource_baseline` |
| `compare_resource_baseline` | `expected_path` / `actual_path` | 纯本地文本比对，不经引擎 |

前五个在 `TOOLS` 里声明为空 `properties`，分派链插在 cull 透传组之前
（`mcp_server.py:2255`），统一走 `resource_telemetry.read_resource`。
`audit_resource_dangling` **不在本节点注册**，留给 `rh10-tool-audit`。

### 103.2 契约镜像：只校验结构，不校验数值

`resource_telemetry.py` 的 `CONTRACTS` 逐字镜像 `src/Vulkan/ResourceTelemetryJson.cpp:21-118`
的字段清单：metrics 12 顶层 / 22 行，profile 7 顶层 / 8 行（数组键是 `kinds`），
snapshot 13 顶层 / 22 行（顶层多一个 `canonical`），sources 10 顶层 / 8 行 / 7 kind，
baseline 6 顶层且无行清单。校验内容是：

1. `schema` 名与 `schema_version` 逐字相等，`schema_hash` 必须是 int 而非 bool，
   且落在 0 到 2 的 64 次方之间；
2. 三张字段清单**顺序敏感**地逐字相等，清单为 None 的键若出现即 `unexpected`；
3. 顶层与逐行的键集缺项 / 多项（sorted 后报告）；
4. 值类型：bool 域、文本域、计数域分别判定。

刻意**不做**的三件事：不硬编码 `schema_hash` 的具体值、不做跨字段算术不变量
（例如 `total_live` 是否等于逐行 `live` 之和）、不硬编码 kind 名表。
这三类都会把引擎的正常演进误判成工具缺陷；契约漂移只针对结构、顺序与类型。

类型判定顺序是先类型后取值：`kind` 先要求 `str`（否则 `not_text`），
再要求非空且非纯数字（否则 `kind:not_kind_name`）。引擎以 `%d` 打印 kind 枚举值，
工具侧若把数字当名字就会掩盖枚举漂移。

### 103.3 失败透传与参数拒绝

`validate_document` 在 `valid is not True` 时**原样返回**引擎文档，不补零、不追加字段。
引擎的 `{"valid": false, "error": "bridge_unavailable"}` 是失败响应而不是契约缺陷，
工具若把它判成 drift 就会掩盖真实故障。`test_engine_failure_is_passed_through_unchanged`
断言原样返回、`isError` 为真、且不出现 `total_live`。

`read_resource` 在 `arguments` 为真值时返回 `unexpected_arguments`，**且不调用引擎**。
`test_read_tools_reject_arguments_without_calling_engine` 断言转发记录为空数组，
证明拒绝发生在调用之前而不是之后。

### 103.4 规范文本：与 C++ 逐字对齐

`inc/hgl/core/ResourceTelemetryBaseline.h` 的三段文本共九行，行号布局是：

| 行 | 内容 |
| --- | --- |
| 1 | `[snapshot]` |
| 2 | snapshot totals |
| 3 | snapshot row |
| 4 | `[profile]` |
| 5 | profile totals |
| 6 | profile row |
| 7 | `[sources]` |
| 8 | sources totals |
| 9 | sources row |

`split_lines` / `parse_canonical` / `compare_baseline` 镜像
`SplitResourceBaselineLines`（`:449`）与 `CompareResourceTelemetryBaseline`（`:470`）：

- 行号 **1 起**；行数不等时指向 `common + 1`，缺失侧取空串；
- 段名**只从期望侧更新，且在比较之前更新**，故段名行本身出错时报告的是期望侧的新段名
  （`test_section_header_difference_reports_expected_side_section`）；
- 尾部空行保留：`"a\n\n"` 切成 `["a", ""]`，`""` 切成 `[]`，`"\n"` 切成 `[""]`；
- 段名后紧跟空行会因 totals 尚未读到而报 `canonical_bad_totals`，
  totals 已读到后的空行才报 `canonical_blank_line`；
- 字段解析用 `split(" ")` 加 `partition("=")`，要求分隔符存在、键非空不重复、值 `isdigit()`，
  并以 `tuple(values) != keys` 校验键序。

### 103.5 回归是发现，不是错误

`compare_resource_baseline` 在 `same=false` 时仍返回 `valid=true`、`isError=False`，
照 `buffer_snapshot.py` 的既有惯例：回归是要被看见的发现，不是工具调用失败。
`test_compare_files_reports_regression_as_a_finding` 断言 `changed_fields` 指出第 6 行的
`live` 差异。基线文件读取有三道守卫：非字符串或空路径 `invalid_baseline_path`、
`getsize` 失败 `baseline_read_failed`、超过 4 MiB `baseline_too_large`（附 path / bytes / limit），
超限是拒绝而不是截断。

### 103.6 离线验证入口固化为 pwsh 载体

`doc/resource-handle-tool-source.md` 第 3 节早已给出两条离线入口，但裸 `python` 命令
无法作为门禁证据：`Assert-TestCommand`（`check-resource-task-evidence.ps1:157-235`）
只接受 ctest、cmake、pwsh 或两目录下的 exe。本节点新增
`scripts/ci/run-tool-tests.ps1`（146 行），把两条入口包成 pwsh `-File` 通道，
产出 `ulre.tool-tests/1`：

- `unittest`：`python -B -m unittest discover -s tools/ulre-mcp-server -p test_*.py`，
  解析 `Ran N tests`、`OK (skipped=N)`、`FAILED`；`passed` 要求退出码 0、有 OK 行、
  无 FAILED 且用例数大于 0；
- `selftest`：`python -B tools/ulre-mcp-server/selftest.py`，数 `[PASS]` / `[FAIL` 与末行标记；
- `-ResourceOnly` 把 pattern 收窄到 `test_resource_telemetry.py`；
- 退出码 0 全通过 / 1 有失败 / 2 参数阻断；所有命令串不含管道。

失败路径已实证：以 `-Pattern test_no_such_module.py` 运行得退出码 **1**，
`unittest` 项 `exit=5 tests=0 passed=False`，`summary.failure_count=1` 且 `failures` 列出该项。
载体不是恒真橡皮章。

### 103.7 Windows 大小写导致 git add 静默失效

磁盘上根目录实名是 `Tools`（大写），而索引与远端跟踪路径是小写 `tools/`，
`core.ignorecase=true`。此时 `git add tools/ulre-mcp-server/<新文件>` **静默成功但不入索引**，
`git status` 仍列出 `?? Tools/...`。`git check-ignore -v` 退出码 1，证明不是忽略规则。

解法是 plumbing 逐文件写入小写路径，零文件系统改动：

```
git hash-object -w tools/ulre-mcp-server/resource_telemetry.py
git update-index --add --cacheinfo 100644 <blob-sha> tools/ulre-mcp-server/resource_telemetry.py
```

`--cacheinfo` 必须用**三参数形式**；写成 `100644,$sha,$path` 会被 PowerShell 当数组拆开而报
`option 'cacheinfo' expects <mode>,<sha1>,<path>`。写入后 `git diff --cached --name-only`
显示小写路径，`git status` 的大写未跟踪项自动消失（git 对已跟踪文件做大小写不敏感匹配）。
刻意**不做目录改名**：根 `Tools` 下还有被忽略的本地内容，改名会波及无关工作区。

### 103.8 实测结果

环境 Windows，Python 3.14.7。

| 入口 | 结果 |
| --- | --- |
| 全量 unittest | `Ran 259 tests`，`OK (skipped=11)`，退出码 0，6.6 秒 |
| `-ResourceOnly` | `Ran 36 tests`，`skipped=0`，退出码 0，0.2 秒 |
| `selftest.py` | 7 项 `[PASS]`，退出码 0 |
| `cmake --build build-bridge --config Debug --target TestResourceTelemetryJson` | 退出码 0，1.0 秒 |
| `ctest --test-dir build-bridge -C Debug -R ^TestResourceTelemetryJson$` | 退出码 0 |

新增 36 项分四个测试类：`ResourceTelemetryRegistrationTest` 3、
`ResourceContractDriftTest` 18、`CanonicalTextTest` 6、`BaselineCompareTest` 9。
既有基线 223 加 36 得 259；11 项 skip 仍是既有环境相关跳过，不是本轮引入。
`selftest.py` 不枚举 `TOOLS`，故新增工具不需要改它；`test_debug_coverage.py` 默认 skip，
亦不在本节点改动范围。

本节点只改工具与 CI 脚本，未触引擎源；上表后两行用于证明对端契约仍可构建并通过。

### 103.9 取证时序

与 §102.9 同构：先落实现提交
`0e765a974822c4b418ea77e6fd1ca91059f70945`（4 文件 / 1273 行），
再以完全相同的命令重跑载体与构建，入库数据取自重跑那一轮。
提交前的预热产物不引用其时间戳。

### 103.10 遗留边界

- 本节点只覆盖**离线**读侧与文本比对。真实引擎进程与 GPU 上的端到端验收归 `rh10-tool-e2e`。
- `audit_resource_dangling` 归 `rh10-tool-audit`；工具与引擎的协议一致性文档归 `rh10-tool-contract`。
- 工具侧不复制引擎的 healthy 判据（metrics 看 stale / breach / publish_rejected，
  sources 看 has_live_leak / over_release），只透传引擎给出的 `healthy`。

## §104 rh10-tool-audit：悬垂审计读侧闭环

`:5552` 给本节点的验收口径是「审计闭环」，§103.10 把 `audit_resource_dangling`
明确留给本节点。本节记录该工具的注册、契约镜像、清单槽位通用化，以及
「不健康文档不是工具错误」这一口径在读侧的落地。

### 104.1 接入面：第六条读侧工具

`mcp_server.py` 的 `TOOLS` 新增一项无参声明：

| 工具 | 参数 | 对端 |
| --- | --- | --- |
| `audit_resource_dangling` | 无 | 引擎 `resource.audit_dangling` / `audit_resource_dangling` |

分派**不需要新增代码**：§103 已把读侧分派写成
`name in resource_telemetry.RESOURCE_READ_TOOLS`，而该元组由 `tuple(CONTRACTS)` 派生，
故只要契约表里多一条，注册与转发同时生效。`ResourceTelemetryRegistrationTest`
的三项测试把该工具加入 `READ_TOOLS` 后自动覆盖它，无需复制断言。

### 104.2 审计文档比其余读侧文档多一张行清单

`BuildResourceDanglingAuditJSON`（`src/Vulkan/ResourceTelemetryJson.cpp:378-476`）
输出两份行数组，字段集完全不同：

| 数组 | 行清单 | 来源 |
| --- | --- | --- |
| `suspects` | `kDanglingSuspectFields` 8 项 | 账本快照按 tier 1..4 逐层扫描，层内保持快照顺序 |
| `dangling_sites` | `kDanglingSiteFields` 6 项 | 实体级引用簿快照，按 `IsDanglingResourceReferenceStatus` 过滤 |

因此不能复用 `row_fields` 一个槽位。工具侧新增三份冻结清单，顺序逐字对齐
`ResourceTelemetryJson.cpp:42-61`：

- `DANGLING_TOP_FIELDS` 12 项：`valid healthy scope limitation total_stale_resolve
  total_generation_wrap suspects reference_publishers reference_sites
  reference_dangling reference_truncated dangling_sites`
- `DANGLING_SITE_FIELDS` 6 项：`handle world holder site status kind`
- `DANGLING_SUSPECT_FIELDS` 8 项：`kind stale_resolve generation_wrap live
  borrowed_slots pending_releases blocked_release deferred_released`

顶层自描述清单是 `fields` / `site_fields` / `suspect_fields` 三张，
**没有** `row_fields` 与 `kind_fields`。

### 104.3 清单槽位从三键扩到五键

`FIELD_LIST_KEYS = ("fields", "row_fields", "kind_fields", "site_fields", "suspect_fields")`
成为唯一的槽位顺序来源，`_schema_block_keys` 与 `validate_document` 的清单相等循环
共用它，取值改用 `contract.get(key)`：

- 契约声明了该槽位 ⇒ 文档必须带同名清单且顺序逐字相等，否则 `field_list_drift` 加键名；
- 契约未声明（取 None）⇒ 文档出现该键即报 `unexpected` 加键名。

选择 `contract.get` 而不是给既有五条契约各补两个 None 键：前者改动集中在两个循环，
后者要改五处契约字面量且容易漏。两种写法对既有文档的判定完全等价，
由既有 18 项漂移测试与 6 项文本测试、9 项基线测试保持通过来证明；
新测试另行断言审计文档里出现 `row_fields` 或 `kind_fields` 均被拒。

### 104.4 major 后缀属于名字，不是协议版本

`inc/hgl/vk/ResourceTelemetryJson.h:40` 的 schema 名是 `ulre.resource.dangling/3`，
但 `schema_version` 发射的仍是 `kResourceProtocolSchemaVersion` 即 1。
`/3` 是 rh9-audit 引入的 major 后缀（判据从两层扩到四层时递增），与协议版本是两件事。
`test_major_suffix_is_part_of_the_name_not_the_version` 断言：去掉后缀或退回 `/2`
都报 `schema_name` 漂移；把 `schema_version` 写成 3 则报 `schema_version` 漂移。

### 104.5 字段分类：world 与 holder 是计数

`inc/hgl/core/ResourceReferenceSnapshot.h:34-40`（在 `core` 而不是 `vk`）：

```
ResourceRef ref; uint64 world=0; uint64 holder=0; const char *site="";
```

据此 `_TEXT_FIELDS` 只加 `scope` / `limitation` / `handle` / `site` / `status`，
`world` 与 `holder` 保持计数校验。`reference_truncated` 必须进 `_BOOL_FIELDS`：
它在引擎侧是 `references.truncated` 的 bool，若留在计数集，`false` 会被判
`not_count` 而误报漂移。`site` 允许空串——引擎默认值就是空串，
`_check_value` 只对 `kind` 做非空与非纯数字检查，其余文本字段只查类型。

### 104.6 不健康是发现，不是错误

引擎判据是
`healthy = !safety_suspect && dangling_sites.empty() && !references.truncated`。
读侧**不复制**这条判据，只透传 `healthy`：`healthy=false` 且带悬挂站点的文档
仍返回 `isError=False`，与 §103 基线比对「回归是发现」的口径一致。
`valid=false`（例如 `bridge_unavailable`）才原样透传并置 `isError=True`。
测试夹具默认带一条站点因而 `healthy=false`，另有干净文档（两数组空、`healthy=true`）
一并断言被接受。

### 104.7 新增测试

`ResourceDanglingAuditContractTest` 7 项：

| 测试 | 判定 |
| --- | --- |
| `test_clean_and_unhealthy_documents_are_both_accepted` | 两种健康状态都不置 isError |
| `test_major_suffix_is_part_of_the_name_not_the_version` | 名字后缀与协议版本分别校验 |
| `test_three_field_lists_are_checked_and_row_lists_are_rejected` | 三清单重排/缺失、两张多余清单被拒 |
| `test_site_rows_are_checked` | 站点行字段类型与键集 |
| `test_suspect_rows_are_checked` | 嫌疑行字段类型与键集 |
| `test_top_types_and_both_arrays_are_checked` | 顶层类型、两份数组形状 |
| `test_engine_failure_and_row_limit` | 失败透传、`MAX_ROWS` 上限 |

### 104.8 实测

环境 Windows，Python 3.14.7；载体为 `scripts/ci/run-tool-tests.ps1`。

| 入口 | 结果 |
| --- | --- |
| 全量 unittest | `Ran 266 tests`，`OK (skipped=11)`，退出码 0，7.1 秒 |
| `-ResourceOnly` | `Ran 43 tests`，`skipped=0`，退出码 0，0.6 秒 |
| `selftest.py` | 7 项 `[PASS]`，退出码 0 |
| `-Pattern test_no_such_module.py` | 退出码 1，`failure_count=1`，`failures` 列出 `unittest` |
| `cmake --build build-bridge --config Debug --target TestResourceTelemetryJson` | 退出码 0，1.0 秒 |
| `ctest --test-dir build-bridge -C Debug -R ^TestResourceTelemetryJson$` | 退出码 0 |

按类计数：注册 3、契约漂移 18、悬垂审计 7、规范文本 6、基线比对 9，合计 43；
既有 259 加 7 得 266，11 项 skip 仍是既有环境相关跳过。
本节点只改工具三个文件，未触引擎源；后两行用于证明对端契约仍可构建并通过。

### 104.9 边界与取证时序

「审计闭环」按最小合理范围落地：**注册 + 契约镜像 + 离线测试**。
工具与引擎的协议一致性文档归 `rh10-tool-contract`，真实进程与 GPU 端到端归 `rh10-tool-e2e`。
读侧仍不做跨字段算术不变量（例如不校验 `reference_dangling` 是否等于
`dangling_sites` 长度），不硬编码 `schema_hash` 值与 kind / status 名表。

取证时序与 §103.9 同构：先落实现提交
`8cdbf7b2d0652408017c0ffc1a86df402749a88b`（3 文件 / 193 行新增 / 10 行删除），
再以完全相同的命令重跑构建与三条载体命令，入库数据取自重跑那一轮。
本节点无新增文件，三个改动文件均已跟踪，故不触发 §103 记录的
Windows 大小写导致 `git add` 静默失效问题。

## §105 rh10-tool-contract：工具与引擎的协议一致性

`:5540-5560` 给本节点的验收口径是「契约测试 + 证据」，§103.10 与 §104.9 把
「工具与引擎的协议一致性文档」划归本节点。仓库既有 21 份 `resource-handle-*.md`
中没有这份文档，故本节点新增 `doc/resource-handle-tool-contract.md`，并新增
`tools/ulre-mcp-server/test_tool_engine_contract.py` 把文档、引擎、工具三方钉在一起。

### 105.1 三方一致性：谁说了算

既有 `test_resource_telemetry.py` 测的是「给定一份文档，读侧判定对不对」，用夹具；
它无法发现**夹具与引擎一起过时**。本节点补的是另一问：「读侧手里的那份契约，
还是不是引擎正在发射的那一份」。

| 层 | 文件 | 冻结的内容 |
| --- | --- | --- |
| 引擎发射 | `src/Vulkan/ResourceTelemetryJson.cpp` | 13 份 `k*Fields[]`、实际发射的键与行数组 |
| 引擎命名 | `inc/hgl/vk/ResourceTelemetryJson.h` | 六个 schema 名常量与 `kResourceProtocolSchemaVersion` |
| 引擎入口 | `src/Vulkan/DebugBridgeServer.cpp` | `resource.X` 与工具名两条别名指向同一构造函数 |
| 规范文本 | `inc/hgl/core/ResourceTelemetryBaseline.h` | 三段段名与四份格式串的键名列序 |
| 工具契约 | `tools/ulre-mcp-server/resource_telemetry.py` | `CONTRACTS` 与 `RESOURCE_READ_TOOLS` |
| 工具声明 | `tools/ulre-mcp-server/mcp_server.py` | `TOOLS` 的工具名与空参 `inputSchema` |
| 协议文档 | `doc/resource-handle-tool-contract.md` | §2 映射表（人读的那一份，同时被测试解析） |

字段名的唯一事实来源是引擎源码。文档**不复制字段清单**，只登记清单常量名与映射
关系，避免文档自身成为第四份会漂移的副本。

### 105.2 映射表是机器可读输入

文档 §2 的六列映射表列序冻结，测试逐行解析后与两侧源码比对：

| 工具名 | 引擎 method | 引擎构造函数 | schema 常量 | 顶层清单常量 | 行数组映射 |
| --- | --- | --- | --- | --- | --- |
| `get_resource_metrics` | `resource.get_metrics` | `BuildResourceMetricsJSON` | `kResourceMetricsSchemaName` | `kMetricsTopFields` | `rows=kMetricsRowFields` |
| `get_resource_profile` | `resource.get_profile` | `BuildResourceProfileJSON` | `kResourceProfileSchemaName` | `kProfileTopFields` | `kinds=kProfileRowFields` |
| `get_resource_snapshot` | `resource.get_snapshot` | `BuildResourceSnapshotJSON` | `kResourceSnapshotSchemaName` | `kSnapshotTopFields` | `rows=kMetricsRowFields` |
| `get_resource_sources` | `resource.get_sources` | `BuildResourceSourcesJSON` | `kResourceSourcesSchemaName` | `kSourcesTopFields` | `rows=kSourcesRowFields; kinds=kSourcesKindFields` |
| `audit_resource_dangling` | `resource.audit_dangling` | `BuildResourceDanglingAuditJSON` | `kResourceDanglingSchemaName` | `kDanglingTopFields` | `suspects=kDanglingSuspectFields; dangling_sites=kDanglingSiteFields` |
| `save_resource_baseline` | `resource.save_baseline` | `SaveResourceTelemetryBaselineJSON` | `kResourceBaselineSchemaName` | `kBaselineTopFields` | `-` |

多数组用 `; ` 分隔，无行数组写 `-`。`get_resource_metrics` 与 `get_resource_snapshot`
共用 `MakeTelemetryRows`，故两者 `row_fields` 同指 `kMetricsRowFields`；
`save_resource_baseline` 的构造函数是 `SaveResourceTelemetryBaselineJSON` 而不是
`Build...`，命名不规整这一点必须由表登记而不是靠猜前缀。

### 105.3 解析器：从源码取事实

测试不启动引擎、不连命名管道，因此在没有设备的台架上也能跑。解析 primitives：

- `function_body`：按签名定位函数体，签名必须**唯一命中**，再按花括号配平取体；
- `field_list` / `field_list_slots`：取 `k*Fields[]` 字面量与 `MakeFieldNameArray` 实参；
- `emitted_keys` / `emitted_array_keys` / `emitted_row_keys`：取 `document{...}` 与
  `push_back({...})` 里实际发射的键；
- `schema_constants` / `bridge_aliases` / `format_keys`：取头文件常量、桥别名对、
  `Sprintf` 格式串里的键名。

两个实测陷阱：其一，`_skip_literal_and_comment` 必须先用
`re.match(r"'(?:\\.|[^'\\])'", ...)` 认出**字符字面量**，否则 C++ 数字分隔符
`1'000` 会被当成字符串起点，后续解析全乱；其二，桥附近 `inspect_render_pipeline`
的 `result` 是三元表达式，别名正则须锚定 `DebugJsonFromText(Build...())` 形状，
否则会把它误收进别名表。

### 105.4 声明与发射双向比对

只比「工具契约 ↔ 引擎清单」不够：引擎可能加了字段却忘了登记进 `k*Fields[]`。
故另有一组用例直接比对**实际发射的键**与声明清单：顶层键集对 `k*TopFields`、
行键序对行清单、数组键集对契约 `arrays`。`MakeTelemetryRows` 的 22 个行键
（首键 `kind`，末键 `registration_rejected`）与六份 `document{...}` 的顶层键
都在比对范围内。自描述块键序冻结为 `schema` / `schema_version` / `schema_hash`
加五个清单槽位，槽位实参名还要与映射表登记的常量名相符。

### 105.5 规范文本列序

`ResourceTelemetryBaseline.h` 用 `hgl::Sprintf` 拼规范文本，键序即列序：

| 函数 | 总数行 | 数据行 |
| --- | --- | --- |
| `BuildResourceSnapshotRowText` | 无 | 22 键，与 JSON 行清单同源 |
| `BuildResourceSnapshotCanonicalText` | 9 键 | 按 kind 数值升序重排，上限 `kResourceBaselineKindLimit` |
| `BuildResourceProfileCanonicalText` | `pressure_total kinds` | 7 键 |
| `BuildResourceSourceCanonicalText` | 6 键，末键是 `leak` | 6 键 |

工具侧四份键元组是这些格式串的逐字镜像，测试按格式串里键名出现顺序精确有序比较，
因此**调换列序**会被检出——这是 hash 与键集比对都抓不到的一类漂移。

### 105.6 解析失败必须失败

「解析不到就跳过」会让契约测试在重构后静默变成空测试。故源文件缺失、清单名找不到、
函数体解析不出来一律 `AssertionError`，并有三条负路径用例钉住：
`test_missing_engine_source_fails_closed`、`test_unknown_field_list_fails_closed`、
`test_unknown_builder_fails_closed`。

### 105.7 变异用例：证明比对不是恒真

五项变异只改**内存里的源码文本**，不碰仓库文件，用完立即还原：

| 变异 | 目标文件 | 改坏的一处 |
| --- | --- | --- |
| 未登记的顶层键 | `ResourceTelemetryJson.cpp` | `total_live` 键名改为 `total_live_x` |
| 改名的行键 | `ResourceTelemetryJson.cpp` | 行首键 `kind` 改为 `kind_name` |
| 指错的桥构造函数 | `DebugBridgeServer.cpp` | sources 别名改指 `BuildResourceMetricsJSON` |
| 调换的规范文本列序 | `ResourceTelemetryBaseline.h` | sources 数据行 `sources` 与 `acq` 列序互换 |
| 漂移的 schema 名 | `ResourceTelemetryJson.h` | `ulre.resource.snapshot` 改名 |

实现过程中踩到两类假阳性，值得记下来：

1. **锚点不唯一或不存在**时，`assert count == 1` 自身失败会让用例
   `wasSuccessful()` 为假，被误读成「漂移被检出」。正解是先独立校验锚点存在
   （`assertGreaterEqual(count, 1)`），注入只替换首处，且目标用例必须
   `assertRaises(AssertionError)`——失败必须来自被测断言，而不是来自注入代码。
2. **`setUpClass` 缓存派生事实**会让 header 与 bridge 的变异无效：别名表与 schema
   常量表若在类初始化时算好，变异改的是源码文本而缓存不动。故这两项改为用例内
   即时计算，`setUpClass` 只缓存五份原始文本。

### 105.8 实测

环境 Windows，Python 3.14.7；载体为 `scripts/ci/run-tool-tests.ps1`。

| 入口 | 结果 |
| --- | --- |
| 全量 unittest | `Ran 288 tests`，`OK (skipped=11)`，退出码 0，7.2 秒 |
| `-Pattern test_tool_engine_contract.py` | `Ran 22 tests`，`skipped=0`，退出码 0，0.5 秒 |
| `selftest.py` | 7 项 `[PASS]`，退出码 0 |
| `-Pattern test_no_such_module.py` | 退出码 1，`failure_count=1` |
| `cmake --build build-bridge --config Debug --target TestResourceTelemetryJson` | 退出码 0，1.0 秒 |
| `ctest --test-dir build-bridge -C Debug -R ^TestResourceTelemetryJson$` | 退出码 0，0.1 秒 |

288 = §104 的 266 加新增 22；11 项 skip 与 §103 / §104 同源，
未新增跳过。新增 22 项 = 17 项基础契约 + 5 项变异。
后两行用于证明本节点未破坏引擎对端：契约测试只**读**引擎源码，不改发射逻辑。

### 105.9 边界与取证时序

本节点不改引擎、不改 `resource_telemetry.py` 的判定逻辑、不改载体脚本。
载体的 `-ResourceOnly` 在 `scripts/ci/run-tool-tests.ps1:49` 把 Pattern 固定为
`test_resource_telemetry.py`，语义是「资源遥测模块」而非「资源相关全部模块」；
新契约模块文件名匹配默认的 `test_*.py`，自动纳入全量，聚焦运行改用
`-Pattern test_tool_engine_contract.py`。**刻意不改该开关语义**，以免 §103 / §104
已入库的 4.1 / 4.2 记录失真。

端到端连真实引擎与 GPU 的验证仍归 `rh10-tool-e2e`。

取证时序与 §103.9 / §104.9 同构：先落实现提交
`f2f8dc2ab89ef49e5517e8b76ae7661f3ee6d5ac`（2 文件 / 532 行新增 / 0 行删除），
再以完全相同的命令重跑构建与三条载体命令，入库数据取自重跑那一轮。
新增的 `test_tool_engine_contract.py` 位于 `tools/`，触发 §103 记录的 Windows
大小写问题（磁盘实名 `Tools`、索引路径 `tools/`、`core.ignorecase=true`），
故入库走 `git hash-object -w` 加 `git update-index --add --cacheinfo 100644`，
再以 `git diff --cached --name-only` 核对。

## §106 rh10-tool-e2e：六条资源工具的实机端到端验收

### 106.1 离线三层为何不够

§103 的读侧指标与基线、§104 的悬垂审计、§105 的协议一致性，都只**读源码或喂合成文档**：
不启动引擎、不连命名管道、不碰 GPU。因此「工具在真实进程上到底答不答、答的是不是同一份契约」
这一层始终未被证明。本节点补这一层，且只补这一层。

### 106.2 载体与门控

新增两个文件，不改任何既有文件的语义：

| 文件 | 行数 | 职责 |
| --- | --- | --- |
| `scripts/ci/run-resource-e2e.ps1` | 163 | 构建 fixture、设门控 env、复用载体、取设备名、输出 `ulre.resource-e2e/1` |
| `tools/ulre-mcp-server/test_resource_e2e.py` | 318 | 六条实机用例，`ULRE_RESOURCE_E2E_EXE` 门控 |

fixture 目标要求 `ULRE_ENABLE_DEBUG_BRIDGE` 与 `ULRE_ENABLE_DEBUG_VIEW` 同时为 ON
（`example/Debug/CMakeLists.txt:7-8`）。实测只有 `build-bridge` 满足，`build` 目录
BRIDGE=OFF 且无该 exe，故 wrapper 把 `-BuildDir` 限制在 `build` 与 `build-bridge`
两个已配置目录，缺 `CMakeCache.txt` 直接退出 2。

wrapper 的七项检查：`build_fixture`、`fixture_exe`、`tool_tests_exit`、`no_skip`、
`tests_ran`、`no_failure`、`gpu_device`。七项全过才退出 0。

### 106.3 fail-closed 的两条实证

| 场景 | 命令 | 结果 |
| --- | --- | --- |
| 无门控 env | `run-tool-tests.ps1 -Pattern test_resource_e2e.py` | 退出码 0，`Ran 6 tests`，`skipped=6` |
| 缺 fixture | `run-resource-e2e.ps1 -BuildDir build` | 退出码 1，checks 0/3，`fixture_exe` 与 `gpu_device` 均 FAIL |

第一行说明**载体本身不因 skip 失败**：`run-tool-tests.ps1` 的 `passed` 只看
退出码、`OK` 行、无 `FAILED` 与 `testCount>0`，`skipped` 不参与判定。
因此「整类被跳过也算绿」这个漏洞必须由 wrapper 的 `no_skip`（`skipped==0`）与
`tests_ran` 承担，不能指望载体。第二行说明缺 fixture 时 wrapper 在 0.1 秒内失败，
不会退化成空跑；该轮不触发编译，`build` 目录的 cache 未被改动。

### 106.4 实机文档的三处真实形状

草稿阶段按离线契约做的三个假设，被实机测量推翻，定稿据此改写：

1. **snapshot 的 canonical 无段头**。`inc/hgl/core/ResourceTelemetryBaseline.h:69`
   的真实形式是「一行总数 + 每 kind 一行」，`kind=` 是**枚举整数**且按**数值升序**
   （实测 2、3、4、5），与 JSON 里的注册顺序（texture、material_recipe、model_template、
   pipeline）不同。三段合成只发生在 `BuildResourceTelemetryBaselineText`。
   故 `rt.parse_canonical` 对 snapshot canonical 必返回 `canonical_missing_section`，
   **这不是缺陷**；定稿用 `rt.split_lines` 加 `rt._parse_line(rt.SNAPSHOT_SECTION, ...)`
   逐行解析，并且禁按下标比、禁比 kind 名序列、禁硬编码枚举名表。
2. **来源账本空集是真实状态**。生产侧只有 `src/Vulkan/ResourceTelemetryJson.cpp:517`
   与 `:519` **读**账本，`RegisterSource` / `RecordAcquire` / `RecordRelease` 的调用方
   全在测试文件里。故 `get_resource_sources` 返回 `rows=[]`、`total_sources=0` 是当前
   真实状态，不是工具失效；测试只断言 valid、schema、healthy 与两条求和自洽，
   来源登记的生产接线不在本节点范围。
3. **跨调用计数会漂移**。`unleased_peek` 随帧变化：texture 由 2037 变 2001、
   model_template 由 14763 变 14839。故数值一致性只在**同一份文档内**断言，
   跨调用与跨别名只比**结构签名**（schema 三键、五个清单槽位、行键集、kind 序列）。

### 106.5 六条用例

| 用例 | 断言口径 |
| --- | --- |
| `test_six_tools_answer_with_contract_documents` | 六条工具 valid=true，schema 与 schema_version 相符，键集与契约完全一致 |
| `test_tool_name_and_engine_method_agree_structurally` | 五条读侧别名（save 不参与）结构签名相等，不含计数 |
| `test_extra_arguments_rejected_before_touching_engine` | 先证无引擎时 `call_engine` 返回 `ULRE bridge unavailable`，再证六条工具对非空 arguments 返回 `unexpected_arguments` |
| `test_snapshot_canonical_matches_its_own_rows` | 9 个总数与 21 个非 kind 行字段按多重集等于同文档 JSON，行数相等、kind 互异且升序 |
| `test_baseline_file_roundtrip_and_structural_stability` | 落盘往返三项相等；相隔 0.2 秒二次落盘路径不同、`compare_resource_baseline` 判 valid、各段 kind 序列稳定 |
| `test_dangling_audit_reports_clean_fixture` | healthy、`reference_truncated=false`、`dangling_sites=[]`、`reference_dangling=0`，逐 suspect 要求 `stale_resolve==0` 且 `generation_wrap==0` |

### 106.6 关闭崩溃只记录不门禁

fixture 退出码实测 **3221225477（0xC0000005）**，两轮一致。日志尾显示崩溃发生在
`GraphicsContext::Close：完成` **之后**的销毁尾段（`RenderPass destroyed` →
`GraphModuleManager 已销毁` → contributor 注销 → Close 完成 → 崩溃），
与 `TestAppFrameworkClose` 的 0xC0000005 同族，归 `rh11-multiworld-close`。

因此测试与 wrapper **都不把 `exit==0` 当验收条件**，只把 `exit_code` 与 `device`
写进 `resource-e2e-fixture.json` 留证。另注：`EnumWindows` 加 `PostMessageW(0x0010)`
关闭时 `windows_closed` 实测可能是 7 也可能是 1，取决于可见窗口的枚举时机，
故该数字不写成断言、也不写成文档里的固定值。

### 106.7 实测

环境 Windows，Python 3.14.7，设备 **AMD Radeon RX 6700 XT**，warmup 3.4 秒。

| 入口 | 结果 |
| --- | --- |
| `run-resource-e2e.ps1`（官方取证轮） | 七项检查 7/7，`Ran 6 tests`，`skipped=0`，退出码 0，17.6 秒 |
| `run-tool-tests.ps1` 全量 | `Ran 294 tests`，`OK (skipped=17)`，selftest 7 项 `[PASS]`，退出码 0，7.1 秒 |
| `cmake --build build-bridge --config Debug --target RenderDiagnosticsFixture` | 退出码 0，1.7 秒 |
| `run-resource-e2e.ps1 -BuildDir build` | 退出码 1，checks 0/3 |
| 清 env 后 `-Pattern test_resource_e2e.py` | 退出码 0，`skipped=6` |

294 = §105 的 288 加新增 6；17 = 既有 11 加 6（无门控 env 时整类 skip）。

实机文档的关键数字（取自提交后重跑那一轮）：

| 文档 | schema | schema_hash | 要点 |
| --- | --- | --- | --- |
| metrics | `ulre.resource.metrics` | 10852805756500187223 | rows 4，`total_live=10` 等于各行 live 之和，healthy |
| profile | `ulre.resource.profile` | 18334424763240807105 | `kind_count=0`、`pressure_total=0`、refresh 120、publishers 6 |
| snapshot | `ulre.resource.snapshot` | 10560860095637796093 | 总数行 `total_live=10 stale=0 wrap=0 pending=0 borrowed=0 pub_rej=0 refresh=120 publishers=6 breach=0` |
| sources | `ulre.resource.sources` | 10220270368915317177 | rows 0、`total_sources=0`、`has_live_leak=false` |
| dangling | `ulre.resource.dangling/3` | 4272263742750824936 | suspects 空、`reference_sites=3`、`reference_publishers=1`、`reference_dangling=0` |
| baseline | `ulre.resource.baseline` | 17583834589596330719 | `bytes=962`、`line_count=10`、`error` 为空，三段 `[snapshot]`/`[profile]`/`[sources]` |

审计的 `scope=ledger_counters_and_reference_snapshot`、
`limitation=entity_component_holders_only_system_and_table_holders_not_scanned`
如实声明只扫 entity component 持有者，system 与 table 持有者不在扫描范围。

### 106.8 边界与取证时序

本节点只新增上述两个文件，不改引擎源、不改 `resource_telemetry.py`、`mcp_server.py`、
`render_regression.py`、`run-tool-tests.ps1` 的既有语义，故不触发公共头双配置强制要求。
来源登记的生产接线与 fixture 关闭崩溃的修复都不在本节点。

落地前唯一实测缺陷在 wrapper：第一版把 `-Out` 直接 `Join-Path` 到仓库根，绝对路径被拼成
以 `E:\ULRE\C:` 开头的非法路径，`New-Item` 报文件名语法错误。
**PowerShell 的 `Join-Path` 不会因 child 是绝对路径而丢弃 parent**，故改为先
`IsPathRooted` 判断再 `GetFullPath`，与 `run-tool-tests.ps1` 同口径，修后 7/7。

取证时序与 §103.9 / §104.9 / §105.9 同构：先落实现提交
`f5e07065633e09dce78f8b3007b806419ca459b9`（2 文件 / 481 行新增 / 0 行删除），
再以完全相同的命令重跑 wrapper 与全量载体，入库数据取自重跑那一轮。
新增的 `test_resource_e2e.py` 位于 `tools/`，触发 §103 记录的 Windows 大小写问题，
入库走 `git hash-object -w` 加 `git update-index --add --cacheinfo 100644`，
再以 `git diff --cached --name-only` 核对。
## §107 rh11-gpu-geometry：几何在飞退休的真机验收与三处静默泄漏

### 107.1 既有测试为何不足以验收

§80.1 对本节点只写了一句「真机 GPU 校验 + 证据」。落地前先把既有资产盘了一遍：
`TestGeometryRetirement` 是纯离线的判定次序台架，`TestGeometryGateCredential` 是源码契约，
`TestBufferRetireGPU` 只覆盖裸缓冲、不经过几何资产析构，`TestHotUnloadStressGPU` 走的是
纹理与模型模板热卸载。**没有任何一条用例让「几何资产带着在飞绘制被退役」这件事在真机上跑完。**
因此本节点新增 `src/ecs/tests/TestGeometryRetireGPU.cpp`（598 行），并注册进
`src/ecs/CMakeLists.txt` 的两个注册区（LABELS `ecs;render;gpu;geometry;retire`，
TIMEOUT 180，RUN_SERIAL TRUE）。

### 107.2 两轮结构

| 轮次 | 资产 | 链路 |
| --- | --- | --- |
| `RunInflightRound` | A | 内建 `GeometryAssetSpec` 建几何 → 上传 → 在飞提交 → 请求退役 → 证明完成 → 泵释放 |
| `RunDispatchRound` | B | 负路径：设备未静默时拒绝释放 → 句柄进派发簿 → `DispatchCredentialRetires` 带 token 入队 → 关闭期兑现 |

`Probe` 的 `obs_queue` 由 `device->CreateQueue` 产出、调用方拥有；`GraphicsContext::Close()`
排在 `Teardown` 之前，故关闭期 `obs_queue` 仍活、环仍在册。`delete cmd` 一律排在
`WaitProven` 之后，避免 VUID-vkFreeCommandBuffers-pCommandBuffers-00047。

两处按实读推翻的草稿假设：`AssetAdmissionGate` 的 `gpu_retire_open_` **默认为 true**，
测试无需显式开闸；`GeometryAssetSpec` 的 `cluster_count == 0` 是合法输入
（`VKGeometry.cpp:495-560` 据此决定是否置 `HasDag`），故不对 DAG 标志做硬断言，
改用三条非空洞断言链证明资产确实建成了可绘制几何。

### 107.3 首跑泄漏与三层因果

首跑 134 项里 2 项失败，`vkDestroyDevice` 报 **32 个泄漏对象**（VkBuffer 16 加
VkDeviceMemory 16），并触发 VUID-vkDestroyDevice-device-05137。逐层读源码后定性为
**同一根因的三层**，全部是生产缺陷而非台架问题：

| 层 | 位置 | 缺陷 | 后果 |
| --- | --- | --- | --- |
| 1 | `BufferManager::Release(BufferOwner*)` | 拒绝分支只 `GLogWarning` 不 park | 三个 VAB 句柄无人接管 |
| 2 | `GraphicsContext::Close` | 对派发簿只 `Clear()` 不兑现 | 连走句柄入口的 IBO 也泄漏 |
| 3 | 两条退休泵 | oracle 只覆盖纹理上传队列 | 已 park 的记录永远判 Unknown |

第 1 层的关键事实：`GeometryDataPrivateBufferBM` 析构对三个 VAB 调的是**通用对象入口**，
只有 IBO 调 `ReleaseIBO(handle)`。rh7 的 park 接线只接了三个**句柄**入口，漏了通用入口。
日志文案 `buffer kept in handle map for later pump` 听着像有推迟泵，实读拒绝分支什么都没做。

第 3 层的关键事实：`DispatchCredentialRetires` 受理**任意队列**的凭据，而
`PumpBufferRetirement` / `PumpAssetRetirement` 现场装配的 `MultiQueueCompletionOracle`
只 `Add` 了 TextureManager 的两条上传队列 wrapper。生产唯一派发点
`src/ecs/support/render/WorldRenderRunner.cpp:2160` 用的是**渲染目标队列**，不在名单内。
**接受面大于证明面**，记录永远 Unknown，静默泄漏。

修完前两层后重跑仍 2 项失败，但 `Found N undestroyed buffers` 消失、存活对象由
**32 降到 16**。这个中间形态是定位第三层的直接依据：判修复见效要看形态，不能只看 PASS/FAIL。

### 107.4 修法：设备级完成预言机

不继续往 `MultiQueueCompletionOracle` 里 `Add` 队列，原因是
`VKDevice.cpp:1076-1112` 明确写明**不追踪 wrapper、调用方拥有其生命周期**，
引擎侧没有任何可枚举的队列集合。故在 `inc/hgl/vk/DeviceQueueCompletionOracle.h` 新增：

```cpp
class TrackerCompletionOracle final : public SubmissionCompletionOracle
{
    SubmissionTracker *tracker = nullptr;

    struct RingQuerySource final : public ISubmissionQuerySource
    {
        SubmissionTracker *tracker;
        uint64_t ring_id;
        // 四个方法都返回实时状态，不做快照
    };

public:
    SubmissionCompletion Query(const GpuSubmissionToken &token) const override
    {
        if (tracker == nullptr || !token.IsValid())
            return SubmissionCompletion::Unknown;
        const RingQuerySource source(tracker, token.queue_instance);
        const DeviceQueueCompletionOracle single(&source);
        return single.Query(token);
    }
};
```

按凭据自带的 `queue_instance` **现场绑定**查询来源，复用既有九条判定次序，
覆盖设备全部在册环。两条泵改为：

```cpp
TrackerCompletionOracle oracle(device ? device->GetSubmissionTracker() : nullptr);
const int released = buffer_retire_ring_.Pump(&oracle);
```

`MultiQueueCompletionOracle` 类本身保留未删。`RingQuerySource` 有基类，
C++17 聚合 brace-init 会把首元素当基类初始化器，故显式写构造函数。

第 1 层按 `buf->GetBufferKind()` 分派 `ParkIBO` / `ParkVAB` / `ParkDeviceBuffer`，
`Unknown` 保持原行为（未纳入句柄表所有权语义）。第 2 层在 `device->IsQuiesceProven()`
成立时用 `drain_parked` 对三列逐条走 `RetireQuiesced`，`RejectedStale` 与
`Retired` / `RetiredPendingUses` 都从簿里移除对应行，随后才进入既有 IBO 收敛块。

### 107.5 环身份永不可复用

离线台架 `TestDeferredRetirementQueue.cpp` 新增 TQ-1 / TQ-2 / TQ-3：

| 用例 | 钉住的事 |
| --- | --- |
| TQ-1 | 三条环零登记即可逐环释放；带缺陷对照块：旧式 oracle 对渲染队列凭据释放 0 条、`unknown_kept` 加 1，换设备级后立刻清空 |
| TQ-2 | 空跟踪器、无效 token、未登记身份、旧代际、伪造 `fence_index`、`MarkDeviceLost` 全部 Unknown 且全程零释放 |
| TQ-3 | 环注销后旧凭据 Unknown；同身份重登记必被拒；恢复只能走新 `queue_instance`，新环水位不外溢 |

TQ-3 第一版按直觉断言「同身份可重登记」，实跑 4 项失败。失败日志里的生产
`LogError` **提交环 9103 重复注册**直接指向 `VKSubmissionTracker.cpp:385`：

```cpp
if(FindRing(ring_id)!=nullptr)
{
    LogError(u8"提交环 %llu 重复注册", (unsigned long long)ring_id);
    return false;
}
```

`UnregisterRing` 只翻 `wrapper_registered=false`，`FindRing` 仍能找到，
故同身份重登记必然失败。**这是「旧凭据不会被后来者背书」的结构性保证。**
实读实现后把后半段改写为 9 条断言。另注：离线台架只把 `Check` 失败计数，
生产 `LogError` 不计入失败，故可以故意触发被拒路径。

### 107.6 源码契约测试同步

本项目大量测试逐字断言生产源码文本，改生产源必须同步：

| 断言 | 改写后要求 |
| --- | --- |
| `TestBufferHandleLifecycle` BO-13（三条） | 两条泵现场装配设备级预言机；覆盖全部在册环；不得再出现 `oracle.Add(upload->` |
| `TestProductionRetireWiring` PW-3c1 | 预言机栈上装配设备级跟踪器，绝不长期持有 wrapper |

### 107.7 实测

环境 Windows，设备 **AMD Radeon RX 6700 XT**。10 个目标在两个目录各自**串行**构建
（规避 LNK1235），全部 exit 0；取证矩阵在实现提交之后运行。

| 测试 | build | build-bridge |
| --- | --- | --- |
| `TestGeometryRetireGPU` | Passed 1.17 sec | Passed 1.16 sec |
| `TestDeferredRetirementQueue` | Passed 0.02 sec | Passed |
| `TestBufferHandleLifecycle` | Passed 0.04 sec | Passed |
| `TestProductionRetireWiring` | Passed 0.06 sec | Passed |
| `TestBufferRetireGPU` | Passed 0.39 sec | Passed |
| `TestGeometryGateCredential` | Passed 0.06 sec | Passed |
| `TestHotUnloadStressGPU` | Passed 0.57 sec | Passed |
| `TestRenderPassOwnership` | Passed 0.01 sec | Passed |
| `TestGeometryRetirement` | Passed 0.04 sec | Passed |
| `TestDeferredRetirementGPU` | Passed 0.19 sec | Passed |

断言总数：`TestGeometryRetireGPU` **134 项全部通过（真实设备）**、
`TestDeferredRetirementQueue` **444 项**、`TestBufferHandleLifecycle` **741 项**、
`TestProductionRetireWiring` **89 项**。

真机日志末尾三条关键行：`No live objects at device destruction`、
`=== TestGeometryRetireGPU: 134 项全部通过（真实设备） ===`、`Passed`。
validation 消息 0 条，`vkDestroyDevice` 前 undestroyed 对象 0 个。
关闭期 `[CLOSE] residual after quiesce 已逐条归因: records=6 (complete=6 provable=0 abandoned=0)`，
`res_blockage` 五个计数全为 0。

**中途告警不是泄漏**：日志中途出现的 `27 objects still alive at device destruction`
发生在 `GraphicsContext::Shutdown()` 销毁 GraphModuleManager 期间（命令池、fence、
TransferSrcBuffer、8 个 Sampler、3 个 CmdBuf），随后逐条销毁。
判泄漏只看 `vkDestroyDevice` 前的最终那条；中途快照是既有告警时机偏早，不属本节点范围。

### 107.8 边界与取证时序

本节点改了 `inc/hgl/vk/DeviceQueueCompletionOracle.h`，命中门禁的公共头双配置正则，
故证据必须含 `build-bridge` 配置的测试命令，实测 10 条。
`inc/hgl/graph/...` 不在该正则内，但同样在两个配置下验证过。

两个构建目录的 ctest 编号不同（`TestGeometryRetireGPU` 在 `build` 是 234、
在 `build-bridge` 是 243），门禁按名字校验而非编号。

取证时序与 §103.9 / §105.9 / §106.8 同构：先落实现提交
`320ab855839dfd0501579ccac36813e67368794d`（10 文件 / 971 行新增 / 49 行删除），
再跑双配置矩阵，入库数据取自该轮。`build.verified_at` 晚于全部 source 的最后提交时间。

不在本节点范围：`rh11-gpu-pipeline` 与 `rh11-gpu-texture` 各自的真机验收、
fixture 关闭崩溃（归 `rh11-multiworld-close`）。本次 oracle 修复很可能一并补上了
它们的收敛缺口，但仍须各自取证，不得以本节点的绿代偿。

## §108 rh11-gpu-pipeline：图形管线在飞退休的真机验收与受理侧缺口定性

实现提交 `8d8f7b39d7da5de12fe7323f7148e94f2e61c913`（2 文件 / 670 行新增 / 0 行删除）。
交付物只有一个新测试 `src/ecs/tests/TestPipelineRetireGPU.cpp`（656 行）与
`src/ecs/CMakeLists.txt` 的双区注册，**未改任何生产源码或公共头**。

### 108.1 用例造的是真管线，不是手搓 create info

`PipelineFixture::Build` 逐字沿用 `TestResourceTelemetryProductionLifetime` 的 PL8 段配方：
`InitShaderCompiler` → `InstallDomainShaderBuildBackend` → `UnlitSolid` recipe 经 `NormalizeRecipe`
→ `GetStandardGeometryVertexFormat` → `MaterialBuildRequest{Triangles, ForwardColor}`
→ `ResolveMaterialFromRecipe` → `SelectCurrentScenePassProfileRequest` → `AcquireShaderProgram`
→ `RenderbufferInfo(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_D32_SFLOAT)` → `AcquireRenderPass`
→ `pass->CreatePipeline(program, config)`。建成即断言设备跟踪对象数上升，
再取 `HandleOfPipeline` 做身份四断言与 `live_count == 1` / `pending_count == 0`。

`RenderPass` / `RenderPassManager` / `OffscreenRenderTarget` 的构造函数都是 protected/private
加 friend，测试不能直接 new，必须走管理器 acquire —— 这也是配方只能抄生产链的原因。

### 108.2 范围决策：本节点不新增生产接线

`git grep` 实测：`RenderPass::RetirePipeline` 与 `ReleasePipeline` 在生产侧**零调用点**，
只有声明、定义与测试引用。同族对照：`ShaderProgramManager::RetireShaderProgram` 同样零生产调用点，
而 compute 管线在 `GraphicsContext::DispatchCredentialRetires`（`:222`）里已被派发。
即「图形管线未接线」与 shader program 同构，是既有普遍现状，不是本节点独有的新缺陷。

引擎走 `BeginRendering` 动态渲染，图形管线是**通道生命周期缓存**（`pipeline_memo` + `pipeline_slots`），
随通道销毁而非按帧退役。且 `GraphicsContext::Close` 在 `SAFE_CLEAR(module_manager)`（`:1190`）
之前已有资产侧收敛泵（`:1150-1176`，`kAssetRetireClosePumpLimit` 循环），
`RenderPassManager::Release` 的 fail-closed 告警只在真未证明时触发。
故本节点只验证「在飞退役证据链本身成立」，把受理侧缺口写进 §80.2 补记，留给后续节点决定是否接线。

### 108.3 在飞窗口：真凭据 + 可稳定观测的 Pending 区间

`InflightWindow::Open` 在同一 `DeviceQueue` 上建 128 MiB `GPUDeviceLocal` TRANSFER_DST 缓冲，
命令缓冲里录 8 轮 `vkCmdFillBuffer` 后 `SubmitDetailed`，断言 `IsSubmitted()`、凭据有效，
并用 `DeviceQueueCompletionOracle` 断言该凭据判 `Pending`——**先证明窗口还在飞，再受理退役**。
`Close` 未证明时先 `device->WaitIdle()`，然后 `delete cmd` 再 `delete fill`，
避免 VUID-vkFreeCommandBuffers-pCommandBuffers-00047。

### 108.4 四轮断言口径（152 项）

| 轮次 | 被测面 | 关键断言 |
|---|---|---|
| R1 | 通道级泵 + 三类 fail-closed 负例 | 无效句柄拒 / 活动 CPU 借用期间拒且 `pending_count` 保持 0 / 它通道句柄拒；受理后身份失效但物理仍在；`Pump(nullptr)` 返回 0；证明后泵返回 1、对象数回落；再泵返回 0 |
| R2 | 管理器级泵 | `PendingPipelineRetirementCount` 与通道口径一致；`PumpPipelineRetirements(nullptr)` 返回 0；设备级 `TrackerCompletionOracle` 判 `Complete` 后泵返回 1 |
| R3 | 生产帧泵 | `GraphicsContext::PumpAssetRetirement() >= 1`，`pending_count` 归 0 且对象数回落 |
| R4 | 关闭期收敛 | 已证明未泵动时只交给三次 `GraphicsContext::Close`；`IsClosed()` 为真且对象数低于关闭前 |

「句柄已失效」必须用 `ResolvePipeline == nullptr` 或 `!IsValid()` 证明：
`IsPipelineCurrent` 对无效句柄返回 `true`（`VKRenderPass.h:113`），单独取反不能作证。

### 108.5 首轮 5 项失败的定性：台架基线错，不是生产缺陷

首轮真机 5/152 失败，全部集中在 `GetTrackedObjectCount() == objs_after` 这一族
（4 次「受理不等于销毁」+ 1 次「无预言机泵动后物理管线必须仍在」），
而**释放后 `== objs_before` 的断言全部通过**。这个对照形态直接说明物理销毁本身是对的。

根因：`InflightWindow` 自己创建的 `VkBuffer` / `VkDeviceMemory` / 命令缓冲同样是被设备跟踪的对象，
在飞期间计数 = 建管线后计数 + 窗口自身对象数。修法是给窗口加 `objs_open`，
在 `Open` 末尾（`Pending` 断言之后、受理之前）取基线，两处「物理仍在」断言改用它；
`objs_after` 只保留 `Build` 里的上升断言。**教训：用设备跟踪对象数作物理销毁判据时，
基线必须紧贴被测事件取，不能跨过一个会创建其它跟踪对象的步骤。**

### 108.6 R4 的干扰信号：无关资源应照常归还

R4 第一版把材质程序与通道都不归还，日志出现
`[ShaderProgramManager] 关闭时仍有 1 个材质程序被借用`。材质程序与管线退役无关，
改为照常 `Release`，只留通道给关闭路径，告警消失。
关闭期用例要刻意保留的只有被测资源，否则会引入与被测点无关的 fail-closed 噪声。

### 108.7 两处 API/路径实测纠正

- `InitNativeWindowSystem()` 与 `InitVulkanInstanceProperties()`（`inc\hgl\vk\VKInstance.h:102`）
  **都返回 `void`**，写成 `if (!InitNativeWindowSystem())` 报 C2171 / C2451。
  兄弟测试 `TestGeometryRetireGPU` 用的是裸调用，已对齐。
- include 路径不等于类名：`hgl/ObjectNameBuilder.h` 的真实路径是 `hgl/vk/VKObjectNameBuilder.h`，
  `hgl/vk/VKDeviceBuffer.h` 的真实路径是 `hgl/vk/buffer/DeviceBuffer.h`，
  `hgl/core/ResourceUsage.h` 与 `hgl/vk/GpuResourceUse.h` 并不存在。
  C1083 一次只报第一个缺失头，故新测试的 include 清单应先抄同目录已编译通过的兄弟测试，
  再用 `os.path.exists` 批量核验。

### 108.8 取证结果与时序

`build` 与 `build-bridge` 各 10 条 ctest 全绿，共 20 条。断言总数实测：
`TestPipelineRetireGPU` **152**、`TestGeometryRetireGPU` 134、`TestProductionTokenContract` 199、
`TestProductionRetireWiring` 89、`TestBufferHandleLifecycle` 741、`TestDeferredRetirementQueue` 444、
`TestResourceTelemetryProductionLifetime` 111；`TestRenderPassOwnership` /
`TestComputePipelineOwnership` / `TestShaderProgramOwnership` 三条源码契约测试同样 exit 0。
真机日志末尾为 `No live objects at device destruction`，validation error 0 条。

ctest 编号：`TestPipelineRetireGPU` 在 `build` 是 235、在 `build-bridge` 是 244。
本节点未改公共头，不触发门禁的双配置强制规则，但仍主动提供了 `build-bridge` 的 10 条测试证据。
注册在 GPU 串行区（`RUN_SERIAL TRUE` / `TIMEOUT 180`），`WORKING_DIRECTORY` 为仓库根；
`ULRE_ENABLE_SHADER_PROGRAM_BUILD` 关闭时整段用例不编入，只打一条 `GLogWarning`。

取证时序与 §107.8 同构：先落实现提交，再跑双配置矩阵，入库数据取自该轮，
`build.verified_at` 晚于两个 source 的最后提交时间。

不在本节点范围：图形管线受理侧的生产接线决策、`rh11-gpu-texture` 的真机验收、
fixture 关闭崩溃（归 `rh11-multiworld-close`）。

## §109 rh11-gpu-texture：纹理资产在飞退休的真机验收与两套 Stats 口径

实现提交 `0f0df1356f47799dd19c735143adeaf540d0dc24`（2 文件 / 662 行新增 / 0 行删除）。
交付物只有一个新测试 `src/ecs/tests/TestTextureRetireGPU.cpp`（648 行）与
`src/ecs/CMakeLists.txt` 的双区注册，**未改任何生产源码或公共头**。

### 109.1 用例造的是真纹理，走生产上传链

`make_asset` 不手工 `vkCreateImage`：用 `ColorTextureCreateInfo(PF_RGBA8UN, {16,16}, U8String(name))`
填 `pixels` / `total_bytes = w*h*4` / `origin_mipmaps = 1` / `target_mipmaps = 1`（刻意不加
`TRANSFER_SRC`，因为不做逐字节回读），像素按 `FillPattern` 写成确定图案，再
`TextureManager::CreateTexture2DAsync(..., UploadPriority::High, 0, OnUpload, &rec)`，
轮询到 `UploadTaskState::Completed` 且回调恰好触发一次后取得 `Texture*`，
最后 `WrapTextureAsset` 拿到 `TextureHandle`。这条链与 `TestTextureUploadRetireGPU` 的造法一致，
保证被退役的是生产意义的资产而不是台架仿造品。

`Probe` 里 `retire_clock_queue` 取 `GetGraphicsQueue()`，缺失时退到 `GetTransferQueue()`，
随后 `SetRetireClockQueue` 把它交给 `TextureManager`。`pump_retire(extra)` 就是
`kTextureRetireEpochDelay + extra` 次 `tick_clock()` 加 `UpdateUploadQueue`，
因为固定 3 次延迟本身不是完成证明，证明必须来自 `GpuSubmissionToken`。

### 109.2 四轮设计

- **R1 受理侧与负例**：取 `tracked_r1` / `assets_r1` / `stats_r1` 基线后造资产，
  `ResolveTextureAsset` 非空、资产计数加一、`FindHandleByRequest` 回表有效；
  随后打开在飞窗口，跑三条 fail-closed 负例，再断言身份、计数、待证明条目与队列级统计全不变；
  清理在途标记后断言受理返回 true，`ResolveTextureAsset` 立即变空、反查失效、资产计数回落、
  `PendingTextureRetirementCount()` 为 1，而 `GetTrackedObjectCount()` 仍等于 `win.objs_open`。
  `PumpTextureRetirement(nullptr)` 在证明前必须返回 0；`WaitProven` 后关窗口，
  用 `TrackerCompletionOracle(device->GetSubmissionTracker())` 泵返回 1、pending 归 0、
  再泵返回 0，队列 `total_enqueued` 与 `total_released` 各加一；最后 `Destory` 加
  `pump_retire(2)` 让资产计数回落到基线。
- **R2 生产链**：`Destory(Texture*)` 之后断言 `CredentialRetireBook::PendingCount()` 加一、
  `TextureAssetRequests()` 非空，而 `ResolveTextureAsset` 仍非空（泊入不等于受理）；
  在飞窗口打开后 `GraphicsContext::DispatchCredentialRetires(token)` 返回不小于 1，
  簿计数回落、句柄变空、pending 为 1；关窗口后 `PumpAssetRetirement()` 先 0 后不小于 1，
  再泵返回 0。
- **R3 时钟门**：受理后不推进退休时钟，只做六次 `WaitIdle` 加 `UpdateUploadQueue()`，
  断言对象数仍等于 `pinned`；补两次 `pump_retire` 后回落到装纹理前基线。
- **R4 关闭期**：受理后 `WaitProven` 并关窗口，既不手工泵也不 `Destory`，
  直接 `close_terminal()` 并断言 `IsClosed()`，验证关闭段资产收敛泵先于
  `SAFE_CLEAR(module_manager)` 兑现记录。关闭后不再查询 `TextureManager`。

### 109.3 关键发现：同名统计字段属于两个不同 Stats 结构

`ResourceRetirementRing<...>::Stats`（`inc/hgl/vk/ResourceRetirementRing.h:47-55`）的字段是
`retire_rejected` / `rejected_stale` / `rejected_token` / `rejected_queue`，另有 `live`
（`GetStats()` 回填 `slots->GetStats().live_count`）。
`DeferredRetirementQueue::Stats` 用的是完全不同的十二个字段：
`rejected_no_token` / `rejected_capacity` / `rejected_reservation` / `rejected_binding` /
`rejected_commit_injected` / `rejected_no_release` / `rejected_foreign_queue` / `unknown_kept` /
`total_enqueued` / `total_released` / `released_last_pump` / `pending_count`。

生产暴露链只有队列那一套：`TextureManager::GetTextureRetirementStats()`
（`src/SceneGraph/module/TextureManager.cpp:764-766`）→
`TextureAssetTable::GetTextureRetirementStats()`
（`inc/hgl/graph/module/TextureAssetTable.h:183` 内联 `return texture_retirement_.GetStats();`）。
**环 Stats 没有任何公共出口**。

`RetireTextureAsset` 的三类拒绝（无效句柄 / 无凭据 / 在途异步请求）都发生在环的
`RetireDetailed`（`ResourceRetirementRing.h:274-290`）里，计的是环自有计数。
因此「无凭据拒绝必须计入 rejected_no_token」这个断言在生产公共 API 面上不成立，
本节点的首轮真机唯一失败正是它：判定为**台架口径错，非生产缺陷**。
改法是把断言收窄为「环内拒绝不得让任何队列级计数变化」，同时钉住
`total_enqueued`、`pending_count` 与五个 `rejected_*` 全等。

顺带记一条次序差异：`RetireDetailed` 先判 `!slots->IsAlive`（stale）再判
`!token.IsValid()`（no_token），而 `RetireQuiesced`（`:471-538`）次序相反。
同名近义函数的拒绝次序不保证一致，断言不能跨入口套用。

### 109.4 Destory 会自动泊入凭据簿

`TextureManager::Destory(Texture*)`（`TextureManager.cpp:223-256`）依次：
`ready_epoch = TextureRetireEpochFromSubmit(GetRetireSubmitSerial())` →
bindless `UnregisterTexture(unique_id, ready_epoch)` → `pending_texture_deletes_.Add({tex, ready_epoch})` →
**`FindHandleByTexture` 命中则 `credential_retire_book->ParkTextureAsset(handle)`** → `Release(tex)`
（只从 `texture_set` / `image_set` / `by_id` 摘除，不 `delete`）。
所以 R2 不需要手工泊入，直接验证从 `Destory` 到 `DispatchCredentialRetires` 到
`PumpAssetRetirement` 的整条生产链。

### 109.5 资产退役不等于物理销毁

`TextureAsset.cpp:73-80` 的 `OnUnloadPayload()` 只做 `texture = nullptr`、
`async_requested = false`、`async_request_id = 0`，**不销毁 VkImage**。
物理销毁有两条路径：`UpdateUploadQueue`（`TextureManager.cpp:598-655`）里
`TextureRetireEpochProven(ready, proven)` 为真才 `delete pending.texture`；
以及 `TextureManager::Release()`（`:60-110`）里对 `texture_set` 的稳定快照逐个 `delete`。
注意关闭期兜底在 `Release()` 而**不在 `~TextureManager()`**（析构只清
`upload_queue` / `texture_queue` / `texture_cmd_buf`），这与陷阱 #90/#91 一致：
HGL 管理器普遍是 `Release()` 加析构两段式，判断泄漏必须同时读两者。

所以本用例的判据分两侧：句柄侧看 `ResolveTextureAsset` 与资产计数，
物理侧看 `VKDevice::GetTrackedObjectCount()`。

### 109.6 可构造性边界（写进文件头 doxygen 的「不声称」）

1. **借用中负例不可经生产公共 API 构造**。`RetireTextureAsset` 的第四道拒绝是
   `slot_map.BorrowCountOf(handle) > 0`，但 `TextureAssetTable` 没有公共 Borrow 入口，
   `slot_map` 私有，`ResolveAsset` 走 `PeekForDiagnostics`。故只钉三类可构造负例。
2. **不自建 bindless 管理器**。`UpdateUploadQueue` 需要非空 `BindlessTextureManager*`
   才走 `ReclaimRetiredSlots` 分支，但 bindless 是能力型子系统，兄弟用例也不自建；
   本用例传空指针，只验证非 bindless 路径的 epoch 门与回收。
3. **不做逐字节回读**，因此创建信息不加 `TRANSFER_SRC`。

### 109.7 排错记录

- **C3861 `InitLogger` 未找到**：不是全局函数，正确写法是
  `hgl::logger::InitLogger(OS_TEXT("TestTextureRetireGPU"))`，与 `TestPipelineRetireGPU.cpp:635` 一致。
- **C2181 悬垂 else**：`GLogInfo` 宏展开自带 `if`，所以
  `if (cond) GLogInfo(...); else GLogError(...);` 不合法。总结分支改成花括号加 early-return
  （照抄 `TestPipelineRetireGPU.cpp:649-656`）。
- **三处预热都必要**：`Probe` 里先造一次非空读回负载、先 `tick_clock()` 一次、
  再开一个在飞窗口证明后关闭。这三步把观察队列的 fence 环、命令池、传输设施这些
  懒创建对象建起来，否则第一次取 `GetTrackedObjectCount()` 会把它们算进基线，
  导致「物理仍在」的断言假失败（陷阱 #71 / #89）。
- **泄漏判读**：日志中段出现
  `[BufferManager::Release] WARNING: Found tracked Vulkan objects still alive before cleanup`
  与 `46 objects still alive at device destruction` 及分类清单，那是清理前的中间快照，
  随后对象逐个析构；权威判据是 `=== VulkanDevice Destructor Called ===` 之后打印的
  `No live objects at device destruction`。两套配置下该行都出现一次（陷阱 #42）。

### 109.8 取证时序与不在范围

取证时序与 §103.9 / §105.9 / §106.8 / §107 同构：先落实现提交
`0f0df1356f47799dd19c735143adeaf540d0dc24`，再跑正式计时构建与双目录矩阵，
入库数据取自该轮；`build.verified_at` 为 `2026-12-09T10:27:33`，晚于两个 source 的最后提交时间。
`build` 与 `build-bridge` 各 10 条 ctest 共 20 条全绿，`TestTextureRetireGPU` 的 ctest 编号
分别是 236 与 245（`build-bridge` 总测试数 372），门禁按名字校验而非编号。

不在本节点范围：多世界关闭期的 fixture 崩溃（归 `rh11-multiworld-close`）、
性能与多世界并行（归 `rh11-performance`）、最终交接（归 `rh11-final-handoff`）。

## §110 rh11-multiworld-close：多世界关闭期悬垂宿主借用的根因、修复与真机验收

实现提交 `e532222c3076a15d15dc30eeaf04f56fb485bbe0`（5 文件 / 423 行新增 / 9 行删除）。
三处生产修复 + 一个新测试：

| 文件 | 改动 |
| --- | --- |
| `src/Work/AppFramework.cpp` | `DestroyDependents` 阶段销毁次序改为「先世界、再 RenderContext、最后 GC」 |
| `src/ecs/core/Context.cpp` | `ECSContext::Close` 终态出口解除对宿主对象的四个借用指针 |
| `src/Vulkan/VKTexture.cpp` | `Texture::~Texture` 的 VkImage 注销与 `TrackTexture` 对称（不再限定 `owns_image`） |
| `src/ecs/tests/TestMultiWorldCloseGPU.cpp` | 新增真机用例（55 项断言，MW-1..MW-5） |
| `src/ecs/CMakeLists.txt` | 双区注册 `TestMultiWorldCloseGPU` |

### 110.1 崩溃根因（cdb 二次机会异常栈）

`TestAppFrameworkClose` 长期以 `0xC0000005` 收场（§78.5 记为已知失败，§106.6 记为
fixture 关闭尾段崩溃的同族）。用 `cdb -o -g -G -cf <cmds>` 抓到的 12 帧栈是决定性的：

```
00 WorldRenderEnvironment::GetGraphicsSubmitSerial+0x2b   call qword ptr [rax+48h]
01 WorldRenderData::GetGraphicsSubmitSerial+0x22
02 WorldRenderData::Clear+0x9a
03 WorldRenderData::~WorldRenderData+0x14
04 ECSContext::~ECSContext+0x19f
05 ECSContext::`scalar deleting destructor'
06 AppFramework::Close+0x8a5
```

`rax` 的值是 `0xfeeefeee`——Windows 堆释放后的填充图案。也就是说
`render_environment` 里的 `render_target` 裸指针指向已释放对象，而
`WorldRenderData::Clear()` 用 `GetGraphicsSubmitSerial()` 当行表退休阈值，
在析构路径上仍然去 `render_target->GetQueue()`。

日志侧的对应事实：最后一次成对输出的尾部是 `Step 5: Deleting ECSContext`，
此后既没有 `Step 7: Deleting VulkanDevice` 也没有 `P1 通过`。

### 110.2 两层修复，缺一不可

只改宿主顺序**不彻底**：交换链目标随 `SwapchainModule` 在
`GraphicsContext::Close()`（RetireResources 阶段）就随 `SAFE_CLEAR(module_manager)`
销毁了，那时世界还没被 delete。所以：

1. **世界侧（根本修复）**：`ECSContext::Close` 的终态出口在注销贡献者与关闭依赖之后，
   把 `render_target` / `render_context` / `graphics_context` / `gpu_device` 四个借用指针置空。
   这是 fail-closed，不是掩盖：`GetGraphicsSubmitSerial()` 返回 0 走的是
   `WorldRenderData::Clear` 注释里写明的「无凭据 ⇒ 退化成 Release() 的永久 pin，
   由关闭期静默收敛」；`InstanceCustomDataRowTable::ClearAll` 在 registry 为空时同样走
   `RetireByEvidence()`/`Release()` 分支。既不伪造凭据，也不制造泄漏。
2. **宿主侧（次序正确性）**：`AppFramework::Close` 的 `DestroyDependents` 改为
   `delete default_ecs_context` → `render_context.reset()` → `SAFE_CLEAR(graphics_context)`，
   与「ECSContext 借 RenderContext 与 GraphicsContext」的依赖方向一致。旧次序是
   GC → ECS，与 RetireResources 阶段的 ECS → GC 正好相反。

### 110.3 用例设计（MW-1..MW-5，55 项断言）

三个世界共享同一 GraphicsContext / RenderContext / 交换链目标——追加世界的取法与
生产里 `OffscreenWorld::Init` 一致（`main_world->Environment().GetRenderContext()`）。

- **MW-1** 默认世界 + BenchWorld2 + BenchWorld3 同时存活：贡献者表计数 = 基线 + 2，
  设备跟踪对象数严格大于基线（每个世界的相机行存储 + 世界地址表是真实 GPU 对象）。
- **MW-2** 逆序关闭 w3：终态、状态位、贡献者表注销、四个借用指针全为空、
  完成凭据 fail-closed 为 0、二次 `Close()` 幂等回放同一报告、对象数下降。
- **MW-3** 关 w2 后对象数继续下降；随后做**复用轮**（建 w4 → 关 w4）证明关闭必使对象数下降。
- **MW-4** 宿主先关：仍有活动世界时 `AppFramework::Close()` 必须 `Blocked`、
  状态位不置终态、设备不被销毁；世界关完后重试达 `Closed` / `DestroyDevice`。
- **MW-5** 正序关闭给出同样的收敛结果（关闭次序无关）。
- **MW-6**（体现在关闭清单）宿主关闭后设备销毁打印 `No live objects at device destruction`。

关闭后的世界对象析构是历史 AV 的回归点：MW-3 在 `delete w2/w3/w4` 之后仍能继续断言宿主关闭。

### 110.4 「回到 init 后基线」不是有效口径

实测对象数：init 后 **113**，三世界并存 **137**，关 w3 后 **135**，关 w2 后 **133**，
复用轮建 w4 后 **145**，关 w4 后 **143**。即每个世界 +12、关闭时只**同步**释放 2 个。

原因有两层，都不构成本节点的缺陷：

1. 世界初始化会懒创建设备级共享设施（布局 / 描述符池 / 命令池），它们随图形上下文而不是
   随世界释放；
2. 世界持有的缓冲按**完成凭据**延迟退休；本台架不提交帧 ⇒ 没有凭据 ⇒ 条目保持 pin，
   直到宿主关闭期的静默收敛（与 §109.5 的行表口径同源）。

因此断言收窄为「每次关闭必使对象数下降」，最终零残留由设备销毁清单作证——
三个 AppFramework 实例都以 `No live objects at device destruction` 收尾，
关闭报告 `status=Closed stage=DestroyDevice lost=0 rings=0 domains=0 records=0 leases=0 vk=0`，
全程 0 条 VUID / 0 条 Validation Error。

### 110.5 顺带修正：交换链 color 附件的对象登记不对称

修复前每次关闭恒报 **3 个 VkImage 存活**（`Texture_0` / `Texture_2` / `Texture_4`），
与三图像交换链的图像数一一对应。根因：

- `TextureManager::Add()` 对**每个** Texture 都调用 `dev->TrackTexture(tex, "Texture_" + ID)`；
- `Texture::~Texture()` 只在 `data->owns_image` 为真时才 `UntrackObject`；
- `SwapchainColorTextureCreateInfo` 显式设 `owns_image = false`（图像归 `VkSwapchain`，
  由 `vkDestroySwapchainKHR` 统一销毁）。

于是一半的登记永远注销不掉——这是**登记不对称**导致的假阳性，不是 GPU 泄漏
（若真泄漏，`vkDestroyDevice` 会触发验证层报错，而实测 0 条）。

修法是把注销与登记对齐：只要有 `image` 且有合法 `vk_dev` 就注销，`vkDestroyImage`
仍只在 `owns_image` 为真时执行。修正后同一路径变为 `No live objects at device destruction`。

这条与 §109.3 的两套 Stats 是同一类陷阱：**同名/同形的东西可能属于不同生命周期所有者**，
判泄漏必须同时看「谁登记」与「谁销毁」，只看一个会得出相反结论。

### 110.6 排错记录

1. **`cdb -c` 的分号会被 `.sympath+` 吃掉**：首次尝试
   `-c ".symfix; .sympath+ E:\ULRE\build\out\Windows_64_Debug; sxe av; g; .ecxr; kb 60; q"`
   得到 5 条 `Whitespace at start of path element`，符号路径把后续命令全吞了。
   改用 `-cf <命令文件>` 一次拿到完整栈。
2. **`-SkipBuild` 的矩阵要求每个声明目标都在该目录重建过**：首轮 build-bridge 有 2 条失败
   （`TestAppFrameworkClose` / `TestOffscreenUsesGPU` exit=8），日志里仍是旧的
   `Step 3: Resetting RenderContext` 次序 ⇒ 说明这两个 exe 还是修复前的链接产物。
   逐个重建后重跑 24 条全绿。这与陷阱 #76（新用例需先真实构建触发重配）是同一条规则的
   两个侧面：**矩阵声明的每个目标都要在该目录构建过，不只是新增的那个**。
3. **`u8"..."` 不能传给 `const char *` 形参**：`Skip(const char*)` 收 `u8` 字面量报 C2664
   （`const char8_t[]` → `const char*`）。兄弟用例 `TestTextureRetireGPU` 的 `Skip` 调用
   用的是不带 `u8` 的窄字面量，已对齐；`GLogXxx` 的格式化参数仍用 `u8`。

### 110.7 取证时序与不在范围

先落实现提交 `e532222c3`，再跑正式计时构建（`verified_at = 2026-12-09T11:12:01`，
晚于五个 source 的最后提交时间）与双目录矩阵；`build` 与 `build-bridge` 各 12 条
ctest 共 24 条全绿。`TestMultiWorldCloseGPU` 的 ctest 编号分别是 237 与 246
（build-bridge 总测试数 373）。

不在本节点范围：性能与多世界并行（归 `rh11-performance`）、最终交接（归 `rh11-final-handoff`）、
逐世界 GPU 缓冲的提前回收策略（当前按完成凭据延迟退休，属设计口径而非缺陷）。

## §111 rh11-performance：资源凭据退休链的真机性能回归

实现提交 `56b959bf69a9a8d80fce55abb0253277b39c75fd`（2 文件 / 553 行新增 / 0 行删除）。
交付物只有一个新测试 `src/ecs/tests/TestResourceRetirePerfGPU.cpp`（540 行）与
`src/ecs/CMakeLists.txt` 的双区注册，**未改任何生产源码或公共头**。

### 111.1 度量的是资源生命周期机器，不是绘制吞吐

台架不建 mesh 管线、不出画面，因此 p50/p95 反映的是
「创建 → 包装 → 受理 → 泵走 → 物理销毁」这条链的单轮耗时，与帧率无关。
这一点写进文件头 doxygen 的「不声称」段，避免被当成渲染性能基线引用。

每轮走完整生产链：`CreateTexture2DAsync(Priority=High)` → `WrapTextureAsset` →
`DeviceQueue::SubmitDetailed` 取真凭据 → `RetireTextureAsset` 受理 →
`TrackerCompletionOracle` + `PumpTextureRetirement` 泵走 → `Destory` →
`DispatchCredentialRetires` + `PumpAssetRetirement` → 推进退休时钟完成物理销毁。
资产链与物理链分别驱动且都在同轮内闭合，与 §109.5 的结论一致。

### 111.2 参数与判据

54 轮 = 6 热轮 + 48 计分轮，每轮 4 个资产。为何必须预热：读回托管队列、命令池、
fence 环都是懒创建的常驻设施，若让首轮触发，它们会落在 `tracked_base` 之外，
令「回到基准」判据失真（与 §109 三处预热、`TestBufferHandleLifecycle` 的 CG-6 同源）。

五条断言口径（共 16 项）：

| 口径 | 判据 |
| --- | --- |
| 每轮闭合 | `cycle_failures == 0`（54 轮无失败轮） |
| 待证明有界 | `pending_max == 4`，且全部轮次后 `PendingTextureRetirementCount() == 0` |
| 守恒 | `total_enqueued == total_released`（216 == 216） |
| 无残留 | 资产壳体计数回到 `asset_base`；设备跟踪对象数 87 → 87 |
| 无退化 | `p95 ≤ 4×p50+1ms`，`后半程≤ 1.5×前半程+1ms` |

### 111.3 实测数据（AMD Radeon RX 6700 XT）

```text
ulre.resource-perf/1 {"rounds":48,"assets_per_round":4,"warmup":6,
"p50_ms":7.9510,"p95_ms":10.1930,"max_ms":16.0660,"pending_max":4,
"total_enqueued":216,"total_released":216,"first_half_mean_ms":6.9295,
"second_half_mean_ms":9.3568,"tracked_base":87,"tracked_final":87}
```

另一次独立运行（提交后的首轮）为 `p50=7.4280` / `p95=9.5670` / `max=9.9640`。
两轮对比说明绝对值有约 7% 拖动；而 p95/p50 与前后半程的比值在同一机器上稳定。
这正是退化判据用自相对而非绝对预算的理由。

两条判据的实测余量：p95 10.193 不超过 4×7.951+1 = 32.804（约 3.2 倍）；
后半程 9.3568 不超过 1.5×6.9295+1 = 11.394（约 1.2 倍）。

物理残留以设备销毁清单为准：`No live objects at device destruction`，
且 `GetTrackedObjectCount() == 0` 被断言。

### 111.4 为何预热轮也计入守恒判据

`total_enqueued` 为 216 = 54 轮 × 4 资产，包含预热轮。这不是口径漏洞而是有意为之：
入队/归还的守恒判据必须在全量轮次上成立，否则「预热期泄漏」会被排除在证据之外。
只有耗时统计度（p50/p95/前后半程）才排除预热轮。

### 111.5 取证时序

先落实现提交 `56b959bf6`，再跑正式计时构建（`verified_at = 2026-12-09T11:54:28`，
晚于两个 source 的最后提交时间）与双目录矩阵；`build` 与 `build-bridge` 各 9 条
ctest 共 18 条全绿。`TestResourceRetirePerfGPU` 的 ctest 编号分别是 238 与 247
（build-bridge 总测试数 374）。

不在本节点范围：并发多队列口径（归 `rh3-multi-queue`）、
长期驻留压测与稳态内存增长（归关闭期收敛判据 §109/§110）、
最终交接（归 `rh11-final-handoff`）。

## §112 rh11-final-handoff：全链路交接结论与验证手册

交付物为新文档 `doc/resource-handle-final-handoff.md`（**未改任何生产源码、
测试或公共头**——本节点的人工就是交接本身，所以交付物填该文档）。

### 112.1 交接文档的九个部分

| 小节 | 内容 |
| --- | --- |
| 1 结论摘要 | 图 142/568/141、已验收 141、146 份证据、2827 条测试、958 条验收、93 项门禁自测；三个阶段分布表 |
| 2 权威契约 | 七层：句柄/128 位、借用与退休三态、完成凭据、在飞退役、关闭协议、宿主销毁次序、遥测三协议 |
| 3 数据流 | 一条纹理的完整生命周期 mermaid 图 + 五条「易错分界」表 |
| 4 证据导航 | 证据 JSON 结构、文档 §NN 对应、真机用例清单（含断言数） |
| 5 已修复缺陷 | 跨节点汇总的 9 条生产缺陷（症状 / 修复 / 节点） |
| 6 已知边界 | 8 条有意保留的「不声称」 |
| 7 验证手册 | 四个命令（单节点门禁 / 全量自检 / 双目录矩阵 / 计时构建）+ 5 条硬规则 + 环境事实 |
| 8 剩余动作 | `rh11-push-remotes` 的前置与授权要求 |
| 9 一页速查 | 14 行精简不可引申的权威句 |

### 112.2 为何交接文档不写在 §112 而是单独成文件

§1..§111 是**按实现顺序追加的现场记录**（含实测数据、排错过程、被推翻的旧说法），
长度已超 9100 行。接手人需要的是**结论形态**的一页入口，而不是从第一节开始读。
因此拆成两个文件：

- `resource-handle-r4-correction.md`：质证式记录（审计时看）；
- `resource-handle-final-handoff.md`：接手式结论（开工时看）。

两者不重复叙述：交接文档只给结论与指向，实验数据与排错现场仍留在 §NN。

### 112.3 全链路结论（与 §107..§111 合并得到的结论）

1. **句柄层**：128 位带域口的句柄已覆盖 17 个资源大类；存活判据只能走
   `GenerationalSlotMap::IsAlive()`，取数据只能走 `ResourceBorrow`。
2. **退休层**：三态 + 预留 + 事务；受理只失效句柄、不销毁物理对象。
3. **凭据层**：退休阈值统一取成功提交计数，不再用帧计数；无凭据即永久 pin。
4. **泵层**：三级泵完整覆盖（资源 → 管理器 → 生产帧边界），且接受面不大于证明面。
5. **关闭层**：状态机 + 唯一静默点 + 贡献者逆序；宿主销毁次序与依赖方向一致。
6. **证据层**：每节点都有可复现的结构证据；全量自检在 142/568/141 与
   图↔证据一致两项上绿。

### 112.4 不在本节点范围

`rh11-push-remotes`（图内剩余唯一节点，**需用户明确授权**）。
