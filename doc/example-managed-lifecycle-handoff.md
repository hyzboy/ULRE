# 示例自动生命周期迁移交接：统一释放请求与禁止业务层手动销毁

## 1. 交接目的与用户要求

本交接供另一会话继续实施：将全部示例迁移到 ECS／ResourceManager 自动管理生命周期，
最后从业务接口与检查门禁上禁止手动销毁，而不是逐个给示例析构函数补清理顺序。

用户需求归纳：

- 有了统一的 ECS／ResourceManager，业务层只提交释放或退出请求；
  由管理侧自动释放，宿主等待关闭完成后再退出程序。
- 将所有示例全部迁移到自动处理，最后彻底禁用业务层手动 `delete`。

本文是**需求与实施方向交接**，不是“全部示例已经迁移”的完成报告。
文中 `RequestRelease`、`RequestClose`、请求票据等名称均为**概念或建议**，
不得当作现有 API 直接调用；接手后应先查找已有等价接口，优先复用。

关联文档：

- `doc\meshlet-lod-device-lifecycle-refactor-plan.md`：原生命周期重构设计及安全不变量。
- `doc\resource-handle-final-handoff.md`：ResourceHandle、借用、退休、完成证明及关闭机制的既有交接。

旧文档反映其撰写时的状态；实施前必须以当前源码和实际验证为准。
本任务是收紧业务层的所有权边界，**不另建一套与既有退休和关闭状态机并行的系统**。

## 2. 此次问题为何说明需要结构性迁移

`CascadeShadowMap` 退出时出现：

```text
[Geometry] 析构绕过退休泵，拒绝立即归还（转 pin）
[CLOSE] 退休已关，拒绝并保留 Geometry::~Geometry(live)
[BufferManager::Release] device quiesce not proven
```

已确认的原因不是 GPU 等待时间不够，而是示例自行控制了不属于它的销毁顺序：

1. `CascadeShadowMapApp::InitVDM()` 直接创建 `VertexDataManager`。
2. 示例析构调用 `GetGeometryAssetRegistry()->Clear()`，清空上下文持有的共享几何。
3. 随后 `SAFE_CLEAR(vdm)`，手动删除共享顶点池。
4. `RunFramework` 此时尚未执行后面的 `AppFramework::Close()`；
   设备尚未证明静默、退休许可尚未打开，保护逻辑因此拒绝归还。

“退休已关”在这里是**退休许可还未打开**，不是已经完整关闭后才迟到释放。
这些报警是正确的 fail-closed 防线，不能通过降级日志、提前开闸、补裸等待或
删除保护判断消除。

### 本会话已经完成的局部修复

`example\Shadow\CascadeShadowMap.cpp`：

- 改为调用 `GeometryManager::CreateVertexDataManager()`，示例仅借用返回的池。
- 删除示例析构中的全局几何注册表 `Clear()` 和 `SAFE_CLEAR(vdm)`。
- 让 `GraphicsContext::Close()` 在已证明静默的关闭阶段先清理几何资产，
  再由模块管理侧释放顶点池。
- 保持原有顶点格式、池容量和场景行为。

这与 `example\Material\PBRMeshTextureArrayGrid.cpp` 已采用的共享池托管方式一致。
**只修复了本示例，不代表其他示例没有同类问题。**

本地证据：

| 场景 | 结果 |
| --- | --- |
| 修复前，12 帧正常退出 | 11 条 Geometry 析构拒绝、1 条退休许可关闭报警、4 条 buffer 静默未证明报警 |
| 修复后，120 帧自动镜头移动并正常退出 | 上述目标报警为 0，最终 `No live objects at device destruction` |
| 最终重新构建后，12 帧正常退出 | 上述目标报警为 0，最终无活 Vulkan 对象 |
| 既有 `TestAppFrameworkClose` | 构建并运行通过，包含共享顶点池比 WorkObject 活得久的场景 |

不要把这些结果扩大成“所有关闭日志都无报警”。既有宿主关闭台架仍有其他 buffer
拒绝诊断；本次没有修改它们。关闭中间阶段的 `[LEAK]` 快照也不等于最终设备泄漏结论。

## 3. 目标所有权规则

### 3.1 业务层声明意图，管理层执行销毁

业务层可以：

- 请求创建、加载或获取资源。
- 持有 ResourceHandle、具有明确语义的借用／租约，以及 CPU 值对象。
- 放弃自己的持有，或请求移除自己拥有的实体、世界、资源作用域。
- 请求停止应用，并读取关闭进度和最终报告。

业务层不可以：

- 对托管资源执行 `delete`／`delete[]`，或调用间接销毁宏。
- 清空共享注册表、手动拆除管理器、删除管理器返回的借用指针。
- 通过销毁自建包装对象、默认删除器或自定义删除器，间接销毁仍被管理侧使用的资源。
- 自行销毁 Vk 对象、调用设备静默等待来绕过统一关闭协议。
- 将同一资源同时交给注册表、另一管理器和业务 RAII 容器多重拥有。

**禁止的是业务层越权销毁，不是禁止引擎内部实现最终销毁。**
资源管理器、退休执行器、设备后端等明确授权的内部所有者仍需执行物理销毁，
但入口应当受限，且遵守统一状态机和完成证据。

普通 CPU 辅助对象也不应保留业务层手写 `delete`；可以使用 HGL 提供的合适 RAII
或容器。不能因此把托管 GPU 资源简单包进 `AutoDelete`：
自动调用析构不等于经过统一资源退休。

### 3.2 必须分清四种动作

| 动作 | 语义 |
| --- | --- |
| 归还借用／租约 | 结束本调用方的使用期，不等于资源全局销毁 |
| 释放本方持有 | 不再由本方保活；共享资源可能仍被其他世界或实体使用 |
| 请求退休／卸载 | 由权威所有者封锁新使用并处理现存依赖，不保证立即物理回收 |
| 请求应用关闭 | 由宿主协调整棵依赖树停止、收敛、退休和设备销毁 |

不能把“我不用了”实现成全局 `Clear()`；不能把资源请求“已受理”当成“GPU 已不用”；
也不能因关闭报告中的诊断计数非零就自行删除对象。

## 4. 运行期与退出期协议

### 4.1 运行期资源释放

```text
业务层归还本方持有／发出释放意图
    → 权威所有者决定是否进入退休
    → 封锁新使用，处理已有借用、依赖与录制引用
    → 已录制命令实际提交，或由命令所有者证明丢弃
    → 依据所有相关提交域的完成证明推进退休
    → 回收资源及其池区间、ID、描述符等依赖
    → 可查询的完成／阻塞／失败结果
```

共享资源仍有合法持有者时，不得强制释放，也不应让普通业务调用同步等到所有共享
使用者消失。具体是否需要“请求票据”、如何表达“已归还持有”与“物理退休完成”，
由接手会话结合已有接口确定，不预设必须新增一套请求队列。

### 4.2 应用退出

复用现有阶段协议及实际依赖关系：

```text
业务层发出退出意图
    → 宿主关闭准入并停止生产者
    → 收敛业务持有、子世界、借用及命令录制事务
    → 处理已录制未提交工作，排空已提交工作
    → 设备权威静默点
    → 按依赖顺序退休资源、关闭资源域
    → 销毁依赖对象、共享池、设备与实例
    → 返回关闭报告，宿主决定程序退出
```

这是职责顺序，不要求另建一个包办一切的巨型 ResourceManager，也不能直接按上图
重写现有 `AppFramework::Close()`：宿主、ECS、GraphicsContext、设备之间已有分层
协调和贡献者回调，必须先理解其接线。

关闭行为要求：

- 窗口关闭、定帧退出、初始化失败、业务请求退出，最终进入同一关闭仲裁。
- 幂等；重入应明确拒绝，不能递归拆树。
- 所有等待有界，不能固定等若干帧后假定安全。
- 需要退休泵／事件循环继续推进时，不能阻塞唯一负责推进它的线程。
- 非设备丢失的超时或错误不能伪装成 device lost。
- `Blocked`／`Error` 返回明确阶段、身份和阻塞原因，保留仍需存活的依赖树。
- 保留现有析构兜底的失败策略；不能让非终态对象继续隐式成员析构。
- 正常关闭不能依赖析构兜底报警或进程结束时操作系统代收资源。

设备丢失按现有 `DeviceLostFinalized` 契约处理，不是普通失败的强制释放捷径。

## 5. 已有能力与需要补齐的边界

| 位置 | 当前可复用的能力／注意事项 |
| --- | --- |
| `inc\hgl\framework\WorkManager.h` | `RunFramework` 创建 WorkObject，作用域结束后显式调用 `app.Close()`；WorkObject 当前先于宿主关闭析构 |
| `src\Work\WorkManager.cpp` | 原生循环依据窗口状态及 `IsDestroy()` 退出；退出意图不是关闭完成报告 |
| `inc\hgl\framework\WorkObject.h` | 已声明 `GetGeometry()` 等返回注册表拥有的观察对象，不允许调用方删除；仍暴露管理器／注册表访问口 |
| `src\Work\AppFramework.cpp` | 显式分层关闭、幂等报告、重入保护、非终态保留依赖树、析构兜底 |
| `inc\hgl\vk\VKDeviceClose.h` | 关闭阶段、有限等待策略、报告、外部占用与内部退休任务的分离 |
| `src\SceneGraph\render\GraphicsContext.cpp` | 停生产者、驱动退休、清理几何资产、最后销毁模块与共享池 |
| `inc\hgl\graph\module\GeometryManager.h` | `CreateVertexDataManager()` 返回托管池的借用指针 |
| `src\SceneGraph\module\GeometryManager.cpp` | 保有共享池，未证明静默时拒绝释放，允许阶段内统一清理 |
| `inc\hgl\vk\DeviceQueueCompletionOracle.h` | 完成证明统一判定，包含合法历史提交记录回收后的证明处理 |
| `src\ecs\tests\TestAppFrameworkClose.cpp` | 宿主关闭、幂等、重入、初始化边界与共享池寿命台架 |
| `inc\hgl\core\ResourceTrace.h` | 资源跟踪入口仍有预留空接口，不能假定已具备全资源完整事件链 |

**当前的缺口主要是公共 API 仍允许业务层越权，而非完全没有统一释放机制。**

特别需要复核：

1. `WorkObject` 先析构的既有约定不能机械反转：部分示例拥有子世界，曾依赖其早于设备
   结束。应把必要动作纳入显式作用域关闭／注销协议，再决定宿主对象析构时机。
2. 示例成员中的 recipe、PrimitiveAsset、回调和其他 CPU 数据可能被 ECS 观察；
   托管 GPU 池不代表这些借用关系已经自动安全。要确定观察方何时解绑。
3. 外部窗口／GUI 事件循环的宿主需要走相同协议，不能只修改 `RunFramework`。
4. `GeometryAssetRegistry.h` 的共享创建器说明仍含“先 Clear 再销毁创建器”的旧建议；
   应复核创建器与底层池的真实寿命并更新说明，不能把它当业务层清全局表的授权。
5. 不要为了等待旧 token 而长期钉住整个历史记录环，也不要用裸 serial 比较绕过
   `DeviceQueueCompletionOracle` 的身份、代际及结构校验。

## 6. 分阶段实施方向

### A. 盘点所有入口和真实所有权

建立逐示例清单，不要只迁移默认启用的几个目标。每项记录：

- 示例与构建目标、是否默认启用、是否有外部事件循环或子世界。
- 创建入口、权威所有者、业务层实际持有类型、管理侧释放入口。
- 显式析构、宏、智能指针删除器及失败回滚中的间接销毁。
- 正常退出、运行期移除、初始化中途失败分别由谁收尾。
- 需要补齐的自动管理能力、验证方式和结果。

扫描范围至少包含全部 `example` 源文件、共享辅助头及其直接依赖的业务封装。
禁用构建和 `_Obsolete` 项也必须记录，不能静默漏掉；仍保留为可用示例的须迁移，
若决定正式归档或移除须单独明确，不能通过缩小扫描范围制造“全部完成”。

初步词法扫描已在 Material、Geometry、Environment、Instancing、Offscreen、Shadow、
Texture、Text、Physics、ApiValidation 等目录命中。**命中不等于缺陷**：
包括注释、CPU 所有者和合法的请求式 Release，需要逐项判定。

### B. 先补公共能力，再成批迁移示例

优先复用已有 factory、ResourceHandle、借用和退休接口。确有缺口才补能力：

- 由 manager／world 接收资源所有权，业务层不再自建需要手动拆除的资源树。
- 明确资源作用域的注销／释放请求、共享资源保活和子世界收敛。
- 将请求受理、等待中、完成、阻塞、失败区分清楚。
- 向业务层提供必要的进度和诊断，而不是让其访问原始销毁入口。

建议按共享模式成批迁移：共享几何池与资产、材质／程序／管线、纹理和渲染目标、
buffer／compute／读回、文本字体、子世界与外部宿主。
每批保持原渲染效果、拓扑、功能开关和错误处理语义，不借机做无关渲染重构。

### C. 收紧接口，让错误写法不能继续出现

示例迁移完成后，收紧面向业务的能力，而不是仅增加“禁止 delete”的注释：

- 构造、接管和最终销毁入口分层；必要时通过受限构造／析构、friend 或内部实现隐藏
  权威销毁能力，兼容管理器自己的 HGL 容器／删除器需求。
- 业务 API 只暴露需要的查询、借用与请求；整表 `Clear()`／`ReleaseAll()`、
  直接 Vk 销毁及设备管理接口不得成为日常业务入口。
- 能用受限 facade／借用类型表达时，不继续暴露可随意拥有的裸指针。
- 保证异常路径或 Init 返回失败时同样由权威所有者收尾，不能把手动删除藏进回滚。
- 不得用 C++ 全局关键字宏改写 `delete`，也不得破坏第三方头文件和后端实现。

这里列的是待选的封装手段，不要求每个资源都新造一套包装类型。

### D. 最后启用强制门禁

先建立存量清单和禁止新增违规，再逐批清零，最终将业务层手动销毁设为硬错误。
门禁应同时覆盖：

- `delete`、`delete[]`、实际展开为删除的宏。
- 业务层对托管资源的 `SAFE_CLEAR`、默认删除器／自定义删除器和其他所有权伪装。
- 全局注册表 `Clear()`、管理器销毁和直接 `vkDestroy*`／`vkFree*` 绕过路径。
- 新增无所有权说明的资源创建和移交。

可以用词法扫描作快速门禁，但不能只靠 grep；结合编译期访问限制、必要的语法检查
和运行期证据。合法的 lease reset／借用归还不能误判为越权销毁。

最终 `example` 不应靠逐文件白名单保留违规。引擎内部权威销毁、第三方代码和明确
故障注入测试需要精确限定边界；不能把整个测试树或整个业务模块一概豁免。
`src\Tools\TexConv` 是独立工具且有 STL／CRT 特例，不要用本任务的示例门禁顺手
改变其既有发布与库依赖约定。

## 7. 验收标准

完成条件不是“grep 没有 delete”或“画面出来了”，而是同时满足：

1. 全部保留的示例有迁移清单、明确权威所有者、构建与退出证据。
2. 业务层不再直接或通过包装间接销毁托管资源，也不清空全局资源表。
3. 正常窗口退出与自动定帧退出都走显式统一关闭，报告达到合法终态。
4. Init 中途失败、重复关闭、重入、运行期实体／资源移除均不会双重释放或绕开管理侧。
5. 共享资源仍被另一实体／世界使用时不会提前释放；单个示例作用域退出不影响无关作用域。
6. 已录制未提交、在途提交、借用未归还、依赖租约、超时与设备丢失分别覆盖；
   普通未知／超时必须保活并说明阻塞，不假成功。
7. 关闭推进自身所需的退休任务不会被当成必须先由外部解除的占用，避免互等。
8. 未出现本次 Geometry／buffer 越权释放报警、无相关 Vulkan validation 错误；
   最终设备对象确实清理完成。中间快照与终态结论分开。
9. 原示例效果、运行期操作及多世界／离屏行为不回退。
10. 编译期／CI 负例证明业务层手动删除、整表清空等错误入口会被拒绝。

`DeviceCloseReport` 的 `domains_left`、`records_left` 等包含纯诊断信息；
以现有终态与阻塞字段契约判定，不要求所有原始计数机械归零。
对确实无法运行的示例，记录原因与未验证范围，不能标成“已通过”。

所有真实窗口、游戏、Vulkan 探针都必须预设有限帧数和外部进程超时；
超时先查询状态，再按具体 PID 终止。不能无界启动后等待人工关窗。

## 8. 推荐起点与已知命令

接手顺序：读取本交接与当前 worktree → 复核既有关闭协议 → 建立逐示例清单 →
选一个共享模式验证公共接口 → 批量迁移 → 收紧接口 → 启用最终门禁。

Windows 下已验证可用的目标：

```powershell
$msb = 'C:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\MSBuild.exe'
& $msb build\example\Shadow\CascadeShadowMap.vcxproj /p:Configuration=Debug /p:Platform=x64 /m /v:quiet /nologo
& $msb build\src\ecs\TestAppFrameworkClose.vcxproj /p:Configuration=Debug /p:Platform=x64 /m /v:quiet /nologo
```

执行时逐条检查 `$LASTEXITCODE`，构建失败不得继续拿旧 exe 作通过证据。
不要照抄不存在的 `build\ULRE.sln` 路径；本地使用具体 `.vcxproj` 最可靠。

CSM 的有界运行条件为 `CSM_FRAMES`、`CSM_CLEAN_EXIT=1`，
快速镜头移动可设 `CSM_AUTOWALK=300`。
`<PREFIX>_CLEAN_EXIT` 很重要：其他定帧捷径未必执行统一关闭，不能用其证明退出正确。
其他示例是否支持相同方式，须查 `example\Shared\ExampleAppBase.h` 和目标源码。

使用 `Start-Process -PassThru`、单独 stdout／stderr 日志和有限 `WaitForExit(...)`；
超时仅在进程仍存活时 `Stop-Process -Id <该进程 PID>`，禁止按名称批量杀进程。

## 9. 本地状态与证据交接

撰写时，当前分支为 `feat/resource-handle-infrastructure`，
HEAD 短标识为 `42c2c2b9f`。这些是交接定位信息，不是切换分支或覆盖当前工作树的指令。

本会话的以下改动**尚未提交**：

- `example\Shadow\CascadeShadowMap.cpp`：本文所述共享顶点池与退出所有权修复。
- `inc\hgl\ecs\support\cull\CullComputeUse.h`
- `src\ecs\support\cull\CullComputeUse.cpp`
- `src\ecs\support\cull\GPUCullSystem.cpp`
- `src\ecs\tests\TestBufferHandleLifecycle.cpp`
- `src\ecs\tests\TestComputeUsesGPU.cpp`

后五项属于前一轮 compute／cull 完成证明修复，不是本次全示例迁移的成果，不要覆盖、
重做或误归类。工作树另有子模块与未跟踪残留，接手时以 `git status --short` 为准，
不要 reset、stash、删除或顺手提交无关内容。提交和推送需遵循用户另行授权。

本地证据目录：

```text
C:\Users\hyzbo\.copilot\session-state\0d94ab6d-3fb6-4fdc-8126-7e2c19015b8d\files
```

相关文件：

| 文件 | 用途 |
| --- | --- |
| `csm-exit-before.log`／对应 `.stderr.log` | 本次退出问题修复前复现 |
| `csm-exit-after.log`／对应 `.stderr.log` | 修复后 120 帧运行与退出 |
| `csm-exit-final.log`／对应 `.stderr.log` | 最终构建后的 12 帧退出复核 |
| `csm-exit-host-close.log`／对应 `.stderr.log` | 既有宿主关闭台架结果 |
| `cull-recycled-before.log`、`cull-recycled-after.log` | 前一轮历史提交记录回收问题的真机回归 |

这些是本机、当前会话的外部证据，不应提交到仓库，也不保证其他机器能访问。
接手会话应把新证据保存在自己的 artifacts 目录，并清楚区分历史结论与本轮实际验证。
