# 资源生命周期与驻留：阶段 A 盘点基线

本文是 [总体路线图](resource-lifecycle-residency-roadmap.md) 的阶段 A 交付，不是迁移完成报告。基于当前工作树和 `55b89dd50393d010ad8ce52f8e476f614e61880e` 附近的源码调查；工作树还包含未提交的用户修改。清单覆盖 17 个 `ResourceKind` 和主要内部载荷，但**尚未穷举所有创建、持有及释放调用路径**。下表的测试只是相关入口，不代表覆盖已完整，更不代表本次全部运行。

约定：`A → B` 表示 A 需要 B；迁移先 B 后 A，真实释放先 A 后 B。`已登记` 指找到实际登记代码，但不保证所有分支都登记；`持有/使用` 不是自动等价于持久依赖；`待核实` 不能作为安全释放证明。

## 1. 统一术语和目标契约

| 术语 | 目标含义 |
|---|---|
| 资源身份 | 域、种类、槽及代际组成的可验证身份；拷贝句柄本身不增加持有权。内部子资源不必独立公开身份。 |
| owner | 唯一的物理销毁权威，可为管理器、注册表或明确的父资源；资源对象和业务调用者不是第二个销毁权威。 |
| 持有权 | 一个使用者可单独归还的权益；共享对象仅最后一份权益归还后申请全局退休，缓存是否持有权益须明示。 |
| 依赖、借用、用途 | 长期依赖、短期 CPU 借用、异步任务、已录制命令和各队列提交用途分别记录；任一不可用引用计数代替。 |
| 退休请求 | 成功受理意味着请求及责任可靠保存、停止新增持有者和依赖，并能自动重试；不是物理释放完成。容量不足、错误身份或线程违规须明确失败且不能丢失调用者权益。 |
| 既有依赖者 | 退休受理后允许依既有授权完成工作和归还；授权解析、借用范围及关闭准入须在阶段 B 设计实现，不能仅保留裸指针。 |
| 驻留 | 生命周期、CPU 驻留、GPU 驻留和内容版本是正交维度；`MetaOnly` 仅保留重建所需信息，不保证 URI 本身足够。 |
| 完成证明 | 每个实际使用域的录制、提交、完成或取消有来源可靠的证据；未知时保留载荷并报告阻塞，不能用固定帧数或另一条队列的 token 替代。 |

建议状态模型：生命周期 `Live → RetireRequested/Waiting → Released`；CPU 侧 `MetaOnly / Loading / Resident / Unloading / Failed`；GPU 侧 `Absent / Uploading / Resident / Evicting / Failed`。这是**目标模型而非当前实现**，具体转换必须以资源能力、源版本、任务终态及提交证明为条件。已受理请求幂等；还原/重载期间要区分逻辑身份与 CPU/GPU 内容版本。无法无损重建且没有有效镜像时拒绝无损卸载；允许丢弃内容必须显式授权。

关闭顺序目标：停止新增生产和持有 → 停止/取消 IO 并派发已受理请求的唯一终态 → 排空或取消上传及录制工作 → 逐队列证明在飞用途完成 → 按依赖反序退休 → 对账后关闭管理器与设备。无后续帧仍需关闭泵；阻塞、容量不足、device lost、无证明或设备不可用要如实报告，不能将漏删包装为成功。

## 2. 17 类资源盘点

表中“线程/队列”只记录已经定位的边界；未说明的每一调用路径及跨线程约束须在对应迁移任务继续核对。CPU/GPU 列表达常见载荷，不意味着同一类型的所有实例均具备这些载荷。

| Kind | owner、创建/释放入口与持有者线索 | CPU/GPU、线程/队列及缺口 | 相关测试入口 |
|---|---|---|---|
| Geometry | [GeometryAssetRegistry](../inc/hgl/scene/vulkan/assets/GeometryAssetRegistry.h) 持有资产；注册、`BeginRetire`、`RetireGeometryAssetByCredential` 和泵；Primitive、ModelTemplate 等使用几何。 | CPU 资产与几何、GPU 私有缓冲/全局池段；异步流送和提交证据需分别核验，图外几何路径尚在。 | `TestGeometryAssetOwnership`、`TestGeometryRetirement`、`TestGeometryRetireGPU` |
| Texture | [TextureManager](../inc/hgl/scene/module/TextureManager.h) 及 TextureAssetTable；资产句柄退休与纹理载荷、bindless 释放是不同环节；材质、RT 等消费。 | 资产元数据、image/view、槽及 staging；文件 IO、上传和渲染队列用途须分别追踪。 | `TestTextureHandleLifecycle`、`TestTextureRetireGPU`、`TestTextureUploadRetireGPU` |
| MaterialRecipe | [MaterialRecipeRegistry](../inc/hgl/scene/vulkan/assets/MaterialRecipeRegistry.h) 加载/解析、查询与 `Clear`；Primitive 变体等消费。 | CPU 配方可能引用纹理、数据及程序信息；解析/异步编译和实际持有边待核实。 | `TestMaterialRecipeHandleLifecycle`、`TestRecipeConsumers` |
| ModelTemplate | [ModelTemplateManager](../inc/hgl/scene/vulkan/assets/ModelTemplateManager.h) 与 [GlobalSSBOBufferRegistry](../src/Scene/module/GlobalSSBOBufferRegistry.cpp) 管理模板及池行；模型装配使用。 | 模板行和几何身份关联；行退休要与 GPU 提交及池代际对应；未绑定图或几何无身份时不登记边。 | `TestModelTemplateHandleLifecycle`、`TestMultiMaterialModelTemplate` |
| Pipeline | RenderPass 持有 graphics pipeline 的管理路径，[ShaderProgramManager](../inc/hgl/scene/module/ShaderProgramManager.h) 另有 compute pipeline；创建、退休及泵各自实现。 | GPU 管线及 CPU 缓存/身份；pass、shader 在创建期与在飞的要求不能混为永久边；调用方逐路径核验。 | `TestPipelineHandleLifecycle`、`TestPipelineRetireGPU`、`TestPipelinePassTeardownGPU` |
| Font | [FontSourceCache](../src/Scene/font/FontDataSourceManage.cpp) 为进程级数据源缓存，支持 handle/borrow/释放；[FontSourceLease](../inc/hgl/scene/font/FontSource.h) 拥有聚合体，文本组件消费。 | 数据源与聚合体不同 owner，既有引用和借用并存；图集纹理/设备作用域及直接来源须核实。 | `TestFontSourceOwnership` |
| Primitive | [PrimitiveAssetRegistry](../inc/hgl/scene/vulkan/assets/PrimitiveAssetRegistry.h) 管理注册项、借用与 `Clear`；实体/模型装配消费。 | CPU 资产引用几何及材质变体；几何边有条件登记，材质及其他字段需审计。 | `TestPrimitiveHandleLifecycle`、`TestPrimitiveAssetFile` |
| ModelAsset | [ModelAssetRegistry](../inc/hgl/scene/vulkan/assets/ModelAsset.h) 提供 `RequestHandle`、借用及 `Clear`；模型流送与实例化使用。 | CPU 模型包/装配数据、异步 IO 和下游 GPU 资产分属不同 owner；取消和引用转移待核实。 | `TestModelAssetOwnership`、`TestModelStreamingSystem` |
| RenderPass | [RenderPassManager](../inc/hgl/scene/module/RenderPassManager.h) 提供 Acquire、借用、`ReleaseRenderPass` 与延迟泵；Framebuffer、Pipeline 使用。 | Vulkan pass 与 CPU 缓存；释放 pass 与释放其管线不是同一动作；在飞及依赖全路径需核实。 | `TestRenderPassOwnership`、`TestPipelinePassTeardownGPU` |
| Buffer | [BufferManager](../inc/hgl/scene/module/BufferManager.h)、GraphicsContext buffer 域与 [BufferOwner](../inc/hgl/vk/buffer/BufferOwner.h)；VAB、IBO、DeviceBuffer 等创建/退休入口不完全相同。 | CPU staging/映射与 GPU 分配、池区间；上传、读回和多队列须逐路径验证；当前销毁不等于支持保身份卸载与恢复。 | `TestBufferHandleLifecycle`、`TestBufferRetireGPU`、`TestBufferUploadUsesGPU` |
| Sampler | [SamplerManager](../inc/hgl/scene/module/SamplerManager.h) 管理采样器并提供 `Release`；纹理和 descriptor 使用关系需追查。 | Vulkan sampler、缓存及描述符引用；在飞使用和共享权益尚未证明闭环。 | `TestSamplerOwnership` |
| RenderTarget | [RenderTargetManager](../inc/hgl/scene/module/RenderTargetManager.h) 创建、`Destroy` 和租约；附件、Framebuffer、捕获与 resize 消费其载荷。 | Vulkan 附件和目标；销毁可能因借用被拒或等待静默，租约析构不是可靠排队证明；重建时旧版在飞关系待核实。 | `TestLifecycleOrderInvariants`、`TestPipelinePassTeardownGPU`（非完整 RT 门禁） |
| ShaderProgram | [ShaderProgramManager](../inc/hgl/scene/module/ShaderProgramManager.h) 按缓存权益 `Release` 或带 token `RetireShaderProgram`；管线创建使用。 | CPU 程序/缓存与 GPU 对象；最后权益和借用、在飞证据须分开；旧无凭据释放路径仍需收口。 | `TestShaderProgramOwnership` |
| MaterialData | [MaterialDataBlockRegistry](../inc/hgl/scene/vulkan/assets/MaterialDataBlockRegistry.h) 管理解析块与全局 SSBO 行；材质绑定消费。 | CPU 数据与 GPU 池行；`Clear` 按提交序号退休，受阻可能保留并报告，不等于可靠请求队列。 | `TestMaterialDataBlockAsset`、`TestMaterialDataRowBinding` |
| Level | [LevelAssetRegistry](../inc/hgl/scene/vulkan/assets/LevelAssetRegistry.h) 管理 `LevelSpec`，`GetOrLoad`/`Clear`；LevelLoader 实例化消费。 | CPU 规格数据按名称引用其他资产；当前接口返回指针，不应仅凭枚举认为已具统一句柄和依赖边。 | `TestLevelFile` |
| Environment | [EnvironmentAssetRegistry](../inc/hgl/scene/vulkan/assets/EnvironmentAssetRegistry.h) 主线程注册、URI 查找及 `Clear`；EnvironmentSystem 装配消费。 | CPU 环境规格、相关纹理引用；接口返回指针，实际装配关系、释放和重载时序待核实。 | 对应环境测试及装配调用方需在迁移前进一步定位 |
| SyncResource | [SyncResourceRegistry](../inc/hgl/vk/SyncResourceRegistry.h) 登记/失效 image、buffer 的同步描述，设备换代或 Reset 使身份失效。 | **纯 CPU 描述，不拥有 GPU 对象**；不得把同步身份表误当 semaphore/fence 或底层资源的 owner，映射及失效时序需核实。 | `TestSyncResourceHandleMapping`、`TestSyncPlan` |

`ResourceKind` 的定义见 [ResourceHandle.h](../inc/hgl/core/ResourceHandle.h)；枚举存在只证明分类，不证明注册、依赖、退休或观测的生产路径完整。

## 3. 内部子资源与异步责任

| 载荷/用途 | 当前证据与需完成的核查 |
|---|---|
| Vulkan buffer、内存、映射、VAB/IBO、共享池区间 | BufferOwner 管理的载荷、GlobalSSBO 池和区间租约属于不同层；区间归还不等于 Vulkan 分配减少。核实共享内存、映射解除、描述符和各队列使用次序。 |
| Image、ImageView、Sampler、descriptor/bindless 槽 | 纹理和 RT 涉及多个内部对象与槽；按实际绑定和 Vulkan 要求验证持有及在飞范围，避免重复拥有和提前复用槽。 |
| Geometry 基行、Cluster/Meshlet 区间和 ID | [GeometryRetirement.cpp](../src/Scene/vulkan/assets/GeometryRetirement.cpp) 的现行次序是证据闸门 → 基行清零 → 区间归还 → ID → Geometry → Asset；迁移须保留分步、幂等和池代际检查。 |
| Framebuffer、RT 附件、capture/readback | Framebuffer 创建会用到 pass 和 image view；分别核验 Vulkan 生命周期、引擎 CPU 持有、resize 旧版本和命令在飞用途，不能仅由创建调用推断永久图边。 |
| IO job、staging、上传/回读作业 | [LoadedFileManager](../CMAssetsManage/src/LoadedFileManager.cpp) 的 `Stop` 与 `Pump` 不同，析构可丢未派发 job；[TextureStreamingSystem](../src/ecs/systems/render/streaming/TextureStreamingSystem.cpp) 的 worker 可写映射 staging。先证明 IO 结束及所有权交接，再按 GPU 证据回收；现有 staging 残留根因未证明。Geometry 的上传排空不证明文件 IO 已排空。 |
| 同步对象、录制命令、提交凭据 | SyncResource 只描述身份；真正的队列、semaphore/fence、录制中命令和提交 token 的 owner、丢弃/完成证据另行盘点。 |
| 字体聚合体、纹理图集及直接来源 | 进程缓存的数据源与 `FontSourceLease` 所有聚合体不是同一个 owner；直接来源和图集需要独立迁移边界。 |

## 4. 依赖图与迁移先后

| 关系 | 已确认事实与证据等级 | 迁移与释放注意 |
|---|---|---|
| Primitive → Geometry | **已登记但有条件**：[RegisterEntry](../src/Scene/vulkan/assets/PrimitiveAssetRegistry.cpp) 在图已绑定且几何身份有效时同事务登记 `primitive.geometry`；否则跳过。 | 先补齐 Geometry 及无身份来源，再迁 Primitive；释放反序。 |
| ModelTemplate → Geometry | **已登记但有条件**：[BindModelTemplateGeometry](../src/Scene/module/GlobalSSBOBufferRegistry.cpp) 可返回 `Unavailable`/`NoIdentity`。 | 先底层几何/池段，再模板；不能将缺身份分支视为受图保护。 |
| Geometry → buffer/池段/ID | **载荷与退休顺序已确认**，具体各创建分支及使用证明仍需逐条核验。 | 先基础 buffer/池段，再 Geometry；按 §3 的既有内部次序回收。 |
| 纹理/RT → image、view、descriptor；材质等 → 纹理/采样器 | **对象使用及部分 owner 已定位；完整图登记和每条持有边未证实**。 | 先底层，再纹理与消费者；descriptor 使用、共享和在飞提交需建账。 |
| Pipeline/Framebuffer 使用 pass、program、view；RT 管理附件 | **创建及使用路径存在；持久边、Vulkan 有效期和在飞范围需核实**。 | 先基础 pass/program/image，再管线/RT；不要无条件永久保活创建输入。 |
| Primitive/Model/Level/Environment → 材质、模板和几何等 | **字段或装配候选关系；非全路径已登记**。 | 逐字段核验身份、持有时段、释放与异步转移，再确定强边或临时借用。 |
| 字体聚合/文本 → Font 数据源；图集 → 纹理 | **数据源缓存与租约已定位；全链及图集作用域待核实**。 | 先图集底层、纹理与数据源，再迁移聚合与文本消费者。 |
| 上传/读回任务 → staging、目标 buffer/texture | **异步用途，不默认是持久资源图边**。 | 完成、取消或放弃证明必须先到，且分离 IO 和 GPU 两套证据。 |

依赖关系可能随创建模式、设备作用域和版本变化；发现环时区分父子拥有与有限用途，不强行增加循环强边。实际任务以已验证图和可构建的兼容适配为准。

## 5. 可复用基础设施及缺口

- [ResourceControlStore](../inc/hgl/core/ResourceControlStore.h)、`ResourceBorrow` 与 `GenerationalSlotMap` 提供代际身份和借用，控制块可比 owner 活得更久；借用保护物理存活，不保证逻辑身份一直可解析，控制块本身不拥有 payload。明确 owner 线程契约。
- [ResourceDependencyGraph](../inc/hgl/core/ResourceDependencyGraph.h) 支持边、反查、租约及循环拒绝；当前依赖阻塞时拒绝不等于请求已排队。阶段 B 需补统一准入、可靠持久请求、既有依赖者授权及解除阻塞后自动推进。
- [CredentialRetireBook](../inc/hgl/scene/core/CredentialRetireBook.h) 只有 IBO、VAB、DeviceBuffer、ComputePipeline、TextureAsset、Geometry 六列，单线程且每列上限 4096；park 失败不是受理成功。`GraphicsContext::PumpAssetRetirement` 已接 Texture、ShaderProgram、ComputePipeline 和 graphics Pipeline 泵，但不证明所有释放入口、所有队列或无帧关闭已经闭环。
- [MetaObject](../CMAssetsManage/inc/hgl/object/MetaObject.h) 已有 MetaOnly 等状态，但其同步卸载与 `RefObject::OnRefZero`/`OnRelease` 不能直接等价于“引用归零后仍可恢复”。重建还需内容版本、生成规约及有效源；GPU 写入后的 CPU 镜像可能过期。
- `StagedBuffer` 的 staging 与设备分配、`ReBarBuffer` 的共享 CPU/GPU 分配不是同一模型；统一 copy/sync/readback 需按 usage、队列、内存属性和内容版本逐项声明能力，不能承诺全部 buffer 可卸载或读回。
- [ResourceTelemetryLedger](../inc/hgl/core/ResourceTelemetryLedger.h)、[ResourceSourceLedger](../inc/hgl/core/ResourceSourceLedger.h)、GPU profiler、DebugBridge 与 `ulre-render` 可复用。当前估算字节不是实际显存；调试捕获只覆盖注册且满足条件的资源。新指标须标注真实/估算/未知、覆盖度及归属，避免共享池和 ReBAR 双计；默认查询不得强制 GPU 等待或读回。

## 6. 最小验收基线与缺口

### 本次观测

在已有 `build` 目录执行 `ctest --test-dir build -C Debug --output-on-failure -R "^(TestResourceBorrow|TestResourceDependencyGraph|TestUnloadAdmission|TestDeferredRetirementQueue|TestGeometryRetirement|TestSubmissionEvidenceChain)$"`：6/6 已有测试通过。**未重新构建**，所以只能说明当前目录中的既有测试二进制通过，不能证明其与当前源码及用户未提交改动一致；也不能证明真实 GPU、异步 IO 或全部资源关闭行为。

`TestLifecycleCompileFence` 和 `TestResourceTelemetryJson` 未出现在本次 CTest 选择结果，不按通过计算。`TestPipelinePassTeardownGPU` 只构建空 depth-only pass 并关闭，不证明真实管线在飞销毁；`TestCloseComponentDetachGPU`、`TestUploadCancelStagingGPU` 在当前测试目录及 CMake 中未找到，不能把它们作为已有覆盖。

### 后续每项迁移必须补充的行为门禁

1. CPU：两个共享持有者各自归还；依赖及借用阻塞时受理记录不丢、禁止新准入、既有依赖者可完成，最后阻塞解除自动重试；覆盖重复、代际/域错误、容量或分配失败及线程契约。
2. GPU：真实生产接线覆盖录制未提交、提交失败/放弃、多队列仅部分完成、证明 Unknown、没有后续帧的关闭；证明前存活、证明后恰好释放一次，Vulkan validation 错误显式报告。无设备的跳过不计通过。
3. 异步：IO 成功/失败/取消、停止后待派发、上传拒绝、迟到回调和 GPU 使用；每个受理请求唯一终态与一次所有权交接，IO 写入或 GPU 读取期间 staging 不回收。
4. 驻留：可重建来源和版本一致时卸载/恢复；源不存在、镜像过期或不可恢复时明确拒绝；ReBAR、共享池及 GPU 写入单独覆盖。
5. 关闭与观测：依赖反序、重建/设备换代、零可证明残留或明确阻塞；统计按真实、估算、未知及覆盖范围对账，DebugBridge/`ulre-render` 快照不触发隐式等待。
6. 编译期与调用方：每迁移一类封闭业务直接析构/拥有型销毁的旁路，兼容入口只转发同一权威；词法扫描只能辅助定位，不能代替生产行为测试。

## 7. 阶段 B 输入及待核实问题

1. 制定持有权、依赖授权、请求受理/失败、状态转换和事务边界；确定复用现有域、控制块、图及退休环的方式，容量满时确保责任不丢失。
2. 核实注册前、注册后、关闭中与 device lost 的完整异步/GPU 证据；确定无帧泵、关闭阻塞和设备终态的明确结果。
3. 在 Buffer 纵向试点前选定具体可重建类型及来源，明确 CPU 镜像有效性、不可恢复错误和 GPU 版本；不把试点扩成一次性全量迁移。
4. 对表中每类逐项追踪真实调用方、线程、owner、资源图边与测试；特别核实 Environment/Level 的句柄路径、FrameBuffer Vulkan 有效期、字体图集、材质与描述符的实际持有。
5. 先为已知 staging 残留补能区分 IO、终态派发、上传和 GPU 完成的轻量门禁；其具体故障原因仍待复现，不预设修复。
