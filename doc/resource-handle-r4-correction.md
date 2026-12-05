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
          -> rh4-buffer-family-indirect
            -> rh4-buffer-consumer-migration
              -> rh4-decouple-retirement
                -> rh4-buffer-refs / rh4-reference-gate / rh7-buffer-retire
```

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
  `ArrayView::Bind` / `SetBuffer(nullptr)` / `MoveFrom` / `BindReleaseContext`），
  但修复点在 `CMCore/inc/hgl/type/Smart.h`，属基础层，**等待授权**后才动手；
  授权后的第一个动作是先写一个必然失败的回归用例，而不是先改库。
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
- `rh0-tool-source`（外部工具源码缺失）仍是 `rh11-push-remotes` 的阻塞项。
