# 资源同步、诊断与两阶段 Hi-Z 修复清单

## 1. 目的和现状

本文供另一会话独立实施。它合并本会话的两阶段 Hi-Z 计划、`doc\resource-sync-debugbridge-migration-plan.md` 的未完成门禁，以及对后续提交的 Review。本文是**修复与验收计划**，不表示所列缺陷已经修复。

基线：`41c06939d`；开始实施前重新核对 HEAD、子模块与工作区，保留用户及其他会话的改动。代码位置和行号仅供定位，实施前以当前代码为准。`res`、`src\Tools\GLTFConvert` 和 `src\Tools\TexConv` 在本次审查时存在子模块内改动，不属于本清单的清理对象。

已有成果：

- `FramePassScheduler`、资源登记与范围规划器、shadow 对照、附件及 HZB 外层依赖的自动试点已落地；`vksyncauto` 默认关闭。
- 同步 trace、`get_sync_trace`、`inspect_sync_trace`、`audit_sync_trace` 已接通；S7 已对部分手动屏障作分类和边界评估，**不是**全域自动化。
- P5-A 的两阶段诊断采集和比较器已有实现，D7 测试台和三模式基准脚本已有实现；但端到端验收并未完成。
- 此次审查重建后相关 C++ 测试 8/8、Python 测试 22/22 通过；不能据此推断下述缺陷不存在。本次未重跑 GPU 实机验收。
- 既有报告中 two-phase automatic 的 synchronization validation 为 0 条、legacy 为 20 条，特定静态场景的颜色 dump 相同；该证据只适用于当时的场景和配置，不证明其他场景、事务失败或全部 shader 访问正确。

相关资料：`doc\resource-sync-baseline-inventory.md`、`doc\resource-sync-range-model.md`、`doc\phase5-execution-plan.md`、`doc\phase5-two-phase-diagnostics-and-acceptance-spec.md`、`doc\phase5-acceptance-summary.md`。这些文档有不同时间点的历史描述；如与实际代码或本文 Review 冲突，先核实，不把历史状态当成当前事实。

## 2. 全局约束与执行顺序

1. 先完成 R1–R4 的同步正确性和事务闭环；R5–R10 的诊断修复可与其独立进行，但最终集成验收依赖二者完成。
2. D1–D4 的 D7/诊断验收与 P1 查询调查可并行；P2 基准依赖有效 GPU history，P3 默认启用还依赖 D7、HZB 和性能全部真实门禁通过。
3. E1–E2 是覆盖边界盘点与后续迁移前置条件，不要求把所有硬编码屏障迁移。未证明覆盖和生命周期的手动屏障保持原样。
4. 所有失败路径显式返回错误或 UNKNOWN；不能将缺声明、不可采集、空参考、丢事件或未提交伪装成 PASS。不得用 GPU 完成状态推断队列提交结果，也不得把已提交当作已完成。
5. 不引入无界等待、设备 `WaitIdle`、诊断专用强制同步或无界采集。任何示例/探针先配置有限帧、自退出和外部超时；超时核实并仅终止本次启动的具体 PID。检查现有脚本内部启动参数，不能仅给外层脚本加有限帧而让子进程无界运行。
6. 保留 Vulkan RH、Z-up、ZO、现有 viewport 约定；引擎代码使用 HGL 类型与日志。不得为追求通过门禁关闭 validation、放宽渲染语义或删除保守屏障。
7. 每项记录实际基线、命令、构建配置、设备/驱动、结果、证据路径和未覆盖项；只在用户授权时提交。分段完成不等于生产可启用。

## 3. P0：同步状态与依赖

### R1. 修正 discard 与前序访问的执行依赖

**位置**：`src\Vulkan\SyncPlan.cpp` 的 `ApplyImageUse`、`ApplyBufferUse`；`src\ecs\tests\TestSyncPlan.cpp` 用例 21–23；`doc\resource-sync-range-model.md` §4、§7.5.3。

**问题与原因**：当前 `discard` 清除重叠段的 writer/reader stage 和 access，image 同时设为 `UNDEFINED`；即使已知前一读取或写入仍可能在执行，也不会产生相应 WAR/WAW。丢弃旧数据只说明不需要保留内容，**不证明前序操作结束**。现有用例 23 固定了“已知前序读 + discard 写不产生 WAR”的行为，而不是证明该行为安全。实际 cull 路径还保留手动屏障，不能据此宣称已观察到 GPU hazard。

**实施**：

- 分离“内容可丢弃/layout 可从 `UNDEFINED` 开始”与“无需等待历史”。对已知重叠前驱保留执行前沿；按照真实用途生成必要 WAR/WAW、layout transition 依赖及合法 stage/access。不要默认把所有历史 memory access 都当成需要保留旧数据；各掩码按同步2语义和实际用途验证。
- 对没有已知历史的首次 use，只有资源确为新建、已完成或有明确外部同步凭据时才可无前驱；未知但可能仍被使用的资源应拒绝自动接管或为 UNKNOWN，不能因 discard 自动认定安全。
- 保持 reader 并集、范围分段、generation 和不重叠区间语义。更新契约与实际实现，不只修改测试的文字。

**验收**：测试已知读→discard 写 WAR、已知写→discard 写 WAW、image `UNDEFINED` 转换仍等待前序访问、多个读者、部分/不重叠区间、真新资源无前驱、未知来源拒绝；逐项断言 barrier 的范围、reason 和 stage/access。保留 cull 手动屏障直至其所有依赖另行证明。

### R2. 跨帧状态按实际提交事务发布

**位置**：`src\ecs\support\render\FramePassScheduler.cpp` 的 `Execute`、`NoteAttachmentFinalLayout`、`NoteBufferFinalLayout`、`BuildAutomaticPlan`；`src\ecs\support\render\WorldRenderRunner.cpp` 的帧录制及提交链。

**问题与原因**：`Execute` 在录制结束但 `EndFrame`/queue submit 尚未成功时就回写跨帧附件和 buffer 状态。若录制中止或提交失败，后续 automatic 计划可能使用 GPU 未达到的 layout/访问历史。`90694c986` 使 legacy/回退帧也回写，修复了另一类旧状态问题，但扩大了未提交状态污染的适用范围。录制期间的 `Texture2D::SetImageLayout` 等 CPU 镜像状态也须一并审查，不能只回滚规划器表。

**实施**：

- 区分 committed 与当前 command buffer 的 pending 状态；录制内允许使用 pending，但只有收到**实际 queue submit 成功**后才按受控队列顺序发布为后续提交的前提。提交成功不代表 GPU 完成。
- 录制失败、命令缓冲丢弃/reset、提交失败时丢弃 pending，并恢复可信 CPU 镜像或使相关状态显式 unknown；处理资源销毁、swapchain/device generation 变化，防止悬空指针及旧代际复用。
- legacy、shadow、automatic 和自动计划失败后的整帧回退都走一致的提交/回滚约定；不可在帧中混合不同所有者。若顺序或外部同步无法证明，禁止复用状态并回退/报 UNKNOWN。

**验收**：模拟录制失败、`EndFrame` 失败、queue submit 成功/失败、成功提交后 present 失败、重建、模式切换、连续多帧在途；断言下一帧实际输入和 `oldLayout`。测试须覆盖真实事务入口而非仅测试状态表的 getter/setter。

### R3. 分离 queue submit、present 和重建结果

**位置**：`WorldRenderRunner::EndManagedRenderFrame`、`SubmitFrameToRenderTarget`；`src\Vulkan\VKSwapchainRenderTarget.cpp`、`SwapchainSubmitSystem`；`SyncTrace::EndFrame` 和 submit 回调。

**问题与原因**：`SubmitFrameToRenderTarget` 返回 `submit_ok || recreated`，并经目标/系统路径合并 present 等结果；该布尔值不是单纯 queue submit 结果。用它设置 trace 的 `submitted/failed` 可能把未提交记作已提交，或把已提交但 present 失败记作提交失败。`EndFrame` 还可能覆盖底层实际提交事件。

**实施**：沿真实提交路径传递结构化结果或等价的明确状态：queue submit、present、recreate 分开；无法获得真实提交结果时用 unknown，不从重建成功猜测。R2 与 trace 使用同一事实来源；保持既有调用方对综合帧结果的语义不被无意改变。录制、提交及 GPU completion 分开表达。

**验收**：覆盖 queue 成功/present 失败、queue 失败/重建成功、录制中止、状态未知和正常成功；分别断言 committed 状态、trace 和上层帧返回值。

### R4. 完成 U8 跨帧读写证明

**位置**：`GPUCullSystem::DeclareCullBufferRanges`、`RecordInlineMainCull`、`Update`；`PartHistoryVisibilityBuffer`；`PipelineMaterialRenderer::ProcIndirectRender`；`WorldRenderRunner` 的提交与 frame-slot 等待。

**问题与原因**：part-history 是双缓冲，帧 N 读 A、后续帧可能写 A；indirect command buffer 的 graphics 读取也未纳入完整计划。当前测试仅证明 CPU 索引交替，不能证明 GPU WAR 安全。同一队列的提交顺序或双缓冲本身不能代替对执行依赖的证明。

**实施与验收**：记录资源、实际范围、读写阶段、frame slot、queue submit、fence/semaphore 与每条现存 barrier 的覆盖；分别检查主视图与 shadow 路径。通过分析和有限帧多帧在途/延迟 GPU 回归证明依赖，或显式补齐同步/拒绝接管。不得仅凭 CPU 录制时间推断 GPU 已退休；在证据完整前不删全局或清零屏障。

## 4. P1：DebugBridge / MCP 数据可信度

### R5. 修复 capture 历史槽位并发读写

**位置**：`src\Vulkan\VKSyncTrace.cpp` 的 `AcquireFrame`、`AcquireCapture`、写槽申请/发布和 read lease。

**问题与原因**：读取方在检查 `writing` 前访问非原子的 `published`、`capture_id` 等字段；写方占槽后在锁外修改字段，槽位复用时可能并发读写。

**实施**：在共享互斥协议下先确认槽不在写入，再读取元数据并建立 lease；保证写方检查 reader 数与占槽、发布及释放互相协调。检查两种读取入口、淘汰与中途失败，不能仅移动一处判断却留下其他读写竞争。服务线程序列化应使用稳定 lease 或有界副本，不触碰活跃 Vulkan 对象。

**验收**：并发发布/读取、8 槽回绕、长持有 lease、发布被跳过与释放后恢复；断言 capture 内容不可跨帧混合，具备竞态检测条件时运行相应工具。

### R6. 保证分页和按 ID 精确查询

**位置**：`src\Vulkan\DebugBridgeServer.cpp` 的 `ParseSyncTraceCursor`、`MakeSyncTraceJSON`；`tools\ulre-mcp-server\mcp_server.py` 的 `fetch_sync_trace_pages`。

**问题与原因**：cursor 解析将其中的 capture ID 写回请求 ID，未比较两者；客户端按 ID 审计时先取最新帧再比较，历史中仍存在的旧 capture 也可能被误报 expired。

**实施**：

- 独立解析并比较请求 ID 与 cursor ID，不一致返回明确 invalid argument，绝不静默切换 capture；校验整数上界、非法字符、嵌入 NUL、offset 和异常输入。
- 扩展协议以支持 `capture_id` 单独选择该 capture 的第一页；既有 `capture_id + cursor` 续页和 world/frame 选择保持兼容，明确拒绝歧义组合。所有页绑定同一不可变 capture，仅真正淘汰才返回 `capture_expired`。
- MCP 按 capture ID 直接取第一页，再使用返回 cursor 翻页；核对每页 ID、schema 和状态。保留页数/事件/字节硬上限、无进展 cursor 检测和旧 Bridge method/schema 的 UNKNOWN 兼容处理。

**验收**：读取仍在 8 帧历史中的非最新 capture、实际淘汰、ID/cursor 不一致、跨页无混帧、末页、空页、溢出及旧服务；检查编码后响应大小和命名管道限制。

### R7. 使依赖审计有证据，不生成虚假 PASS

**位置**：`mcp_server.py` 的 `audit_sync_trace_entries`；`VKSyncTrace.h/.cpp`、`FramePassScheduler::RecordPassUses`、自动 barrier 发射和 Bridge 序列化。

**问题与原因**：当前 `dependency_direction` 主要检查 barrier 自身字段，没有比较生产者/消费者与覆盖它们的 barrier；同一资源 write→read 而无 barrier 也可能显示 PASS。barrier 与 use 的稳定身份、范围、时序或因果信息不足时，不能自动得出完整依赖结论。

**实施**：

- 先定义版本化事件契约：稳定 resource ID/generation、资源种类与规范范围、统一顺序、pass、producer/consumer 关联及可观测 coverage。自动与手工 barrier 能关联的如实关联；未知原因、全局 memory barrier、BDA、跨队列和外部边界不得虚构。
- 只对声明完整、资源身份及先后关系可靠、范围受支持的区域核对 RAW/WAR/WAW、stage/access、layout 和 barrier 覆盖。任何关键证据缺失或不受支持为 UNKNOWN；明确冲突且证据足够才 FAIL。
- 保留有界审计、事件 ID 和原因；不同 schema 的能力不同，应按版本降级，不能把旧数据当作新数据完整。

**验收**：有覆盖的 write→read PASS；已知完整范围缺必要依赖 FAIL；声明/身份/手工原因/外部同步缺失 UNKNOWN；多读者、部分交集、不重叠、不同 generation 和同 pass 内未建模顺序均有负例。

### R8. 子资源布局连续性

**位置**：`mcp_server.py` 的 `layout_continuity`；Bridge 的 image barrier 身份和范围字段。

**问题与原因**：当前按 native handle 串起整张 image 的转换，不区分 aspect/mip/layer；互不重叠的两个 mip 可被误判为布局冲突。native handle 也不足以区分资源重建与 generation。

**实施与验收**：按稳定身份及精确重叠子资源维护布局，处理部分交集、范围拆分和合法 `UNDEFINED` 重锚；缺身份/范围或超出可分析能力时 UNKNOWN。测试不同 mip 不冲突、相同 mip 真实不连续、部分重叠、aspect/layer、重建代际和缺数据。

### R9. 完整性与访问意图

**位置**：`mcp_server.py` 的 `capture_completeness`、`_mask_hex`；`FramePassScheduler::RecordPassUses` 的 `make_access`。

**问题与原因**：仅检查 dropped 数量会把 partial 或不支持的 pNext 误报完整；读掩码漏掉 `VK_ACCESS_2_SHADER_STORAGE_READ_BIT`，读写可能被标成仅写。缺失或非法 mask 不能静默转换为可信的零。

**实施与验收**：统一处理 partial、事件/use 丢弃、unsupported pNext、录制中止、截断和字段缺失；覆盖不足时 UNKNOWN。优先复用声明本身的真实意图，或完整维护支持的 access 分类；未知位不能猜测为 read。测试 storage read、write、read-write、未知位及各类 partial。

### R10. Trace 与协议回归门禁

- 补测录制/提交失败、真实 submit 状态、capture 并发复用、分页选择器、数值范围、输出上限、schema 兼容以及 P1 各反例。
- 有限帧运行真实应用，记录同一 capture 的首尾页、use/barrier 关联与逐规则结果；诊断开关不应增加 GPU 等待或改变生产命令。
- GPU completion 未观测时仍为 UNKNOWN；正常 capture 的整体 UNKNOWN 不能被当成失败，也不能证明 GPU 已执行。更新 `.ai\skills\SKILL_RENDER_DIAGNOSTICS.md` 和协议文档。

## 5. P1：D7、两阶段诊断与 HZB 真值

### D1. 修复 `cull_identity` 目标不可用（U11）

**现象**：fixture 可构建运行并请求 `cull_identity`，但后续 `get_debug_view` 显示 `requested_mode=off`、`target_id=0`；D7 的 25 项为 `no_cull_identity_target` / UNKNOWN。不同历史文档对请求复位路径和可能的材质不支持给出不同描述，**尚不能确定根因**。

**实施**：沿 `CullAcceptanceFixture` → `DebugViewController::RequestMode` → `DebugViewState` → `DebugViewPass` 的实际 world、生命周期、状态写入与错误分支定位首个复位点；同时验证格式、材质变体和 interstage 语义。把真实错误及原因传到 Bridge，必要时修复相应变体，不预设某一个原因。

**验收**：请求持续有效或失败原因明确；目标创建并可捕获，world/frame/camera/viewport/generation 与待测帧对齐；测试初始化、空场景、失败、resize、切换和销毁。空或不支持的参考始终 UNKNOWN。

### D2. 核查 P5-A 采集与比较器

**现状**：已有 Early/Late 相位及追加采集、联合比较器和注入入口，但交付不等于真实 GPU 全链路验收。

**实施与验收**：核对同帧只初始化一次、Late 不覆盖 Early、两阶段追加同步、C++/GLSL ABI、缓冲容量与 overflow、身份/generation 和帧槽。测试 Early 命中、Late 补画、双拒绝、重复/不同代际、缺阶段、截断和无参考；缺观察不能当作拒绝或通过。逐项确认 fault injection 确实进入真实渲染链而非仅构造合成 comparator 输入。

### D3. 完成 D7 真实场景与负例

依赖 D1、D2 和 D4 所需真值能力。固定种子、相机、帧和资源就绪条件，分别保存参考与待测 capture：

- E1 多部件静态/绕转；E2 遮挡墙、实例群与可见边缘；E3 遮挡移开当帧经 Late 实际补画；E4 急转、瞬移、历史失效、generation、resize/世界切换；E5 Alpha-Test 孔洞及透明不污染深度。
- 对 opaque-only 的身份参考，不得声称已覆盖 alpha/透明；先补可靠参考或独立像素/深度 oracle。
- 对 `wrong_z_comparison`、`shrink_bounds`、`reverse_cone`、`force_hzb_miss` 各自证明注入生效、受影响身份非空并被检出；无效注入或空集为 UNKNOWN。

**验收**：每项有非空参考、同帧可比性、完整覆盖和真实判定结果；记录 PASS/FAIL/UNKNOWN，不把脚本退出码 2 当 PASS。

### D4. 双时机 HZB 真实深度对拍

**实施与验收**：为 `EarlyDepth → HZBearly` 与 `LateDepth → HZBfinal` 分别捕获实际同帧源深度和每个可采样 mip，与现有 reversed-Z oracle 比较；覆盖首帧、空 Early、非空 Late、奇数分辨率、resize 与资源重建。确认捕获和读回自身没有改变待测同步；无法捕获的阶段保持 UNKNOWN。

## 6. P2：GPU 查询、性能与默认模式

### P1. 查询池生命周期及 `no_gpu_history`（U9/U10）

**位置**：`src\Vulkan\VKQueryProfiler.cpp`、`WorldRenderRunner`、队列提交及 fence、`example\Instancing\GPUModelChessboard.cpp`。

**现象与原因边界**：已有证据表明部分 pass 查询 `VK_NOT_READY`，整帧在 `PushHistory` 前返回，导致 history 为空；为何查询持续未就绪尚未证明。最近修改只降低合法 `VK_NOT_READY` 的日志级别，不解决采集。不能归因于驱动、present 实验或同步迁移。

**实施与验收**：按 query pool、slot、pass、frame serial 追踪 reset、begin/end、queue submit、fence、结果读取和复用；检查 FIFO 未就绪时是否阻塞后续可用帧。修复已证实的生命周期问题，正确处理 unsupported 和 not-ready，不用无限等待。验证时间戳单位、来源帧和统计可用性，off/single/two-phase 均取得足够真实样本；缺失仍报告 UNKNOWN。

### P2. 三模式可重复基准

依赖 P1 和 D3/D4 的正确性证据。相同设备、构建、负载、分辨率、资源就绪和固定相机轨迹，对 off、single、two-phase 设置有限热身和测量帧，多轮采样，记录样本数、分布、每 pass 与总 GPU 成本，以及可用的 task/mesh/fragment 统计。包括两次 cull、depth 和 HZB 的全部成本；不以 CPU 时间、缺失数据或单次静态颜色哈希替代。

**验收**：真实性和可比性成立后报告收益或退化；不足时 UNKNOWN。已有 `no_gpu_history` 不证明有收益或无收益。

### P3. 生产证据与默认值

核实 `HZBProductionEvidence` 的 `hzb_mip_match`、`reference_identity_match`、`zero_misculled`、`dynamic_recovery_valid`、`performance_gain_valid` 来源、场景/设备适用范围及有效期。测试任一缺失、过期或不匹配均拒绝启用，不手工将生成头中的 false 改为 true 冒充证据。

仅在 D3、D4、P2 和完整证据门禁均通过后，单独评估切换默认并回归 off/single/two-phase；否则保持 **Single** 和现有显式覆盖能力。

## 7. P2：范围边界与后续迁移

### E1. 完善资源访问与 WSI 盘点

逐 shader 核对 U1 的真实 stage/access、U2 的 device-address 与全局屏障消费者、U3 的 HZB SSBO 每 mip offset/size，以及 U5 的 shadow cull 执行时机。记录 U4 实际 acquired image index、swapchain generation、acquire/submit/present 与 readback 顺序；不以 frame slot 代替 image 身份。无法取得证据时明确列 UNKNOWN。

### E2. 分域决定是否迁移

对 shadow/offscreen、Debug View、上传、纹理 mip、readback 分别记录 queue、资源生命周期、所有者、实际同步和覆盖前提；当前规划器不支持跨队列 ownership transfer，不得将其当作已支持。全局 memory barrier 和 pass 内逐 dispatch/mip barrier 在相应消费者和顺序未明确前保留。每条准备迁移的边须先补测试、初态、单一所有者与回退，再比较 legacy/shadow/automatic；不要求为清零硬编码数量而迁移。

### E3. 文档与证据收口

同步更新 `doc\resource-sync-range-model.md`、`doc\resource-sync-baseline-inventory.md`、原迁移计划、Phase 5 验收报告及诊断操作文档。区分“已提交”“已通过特定场景”“未证明”“不在范围”；修正 discard、提交事务和回退等过时契约。列出仍保留的 manual-observed、manual-unobserved、external 与原因。

## 8. 建议验证与完成定义

以本机实际 CMake 配置和已发现的 CTest 名称为准；下面是当前相关目标的起点，而非完整 GPU 验收：

```powershell
cmake --build build --config Release --target TestSyncTrace TestSyncPlan TestSyncShadowContrast TestSyncAutomatic TestSyncHZBDependency TestFramePassScheduler TestDebugBridgeLifecycle TestPartHistoryVisibilityBuffer
ctest --test-dir build -C Release --output-on-failure -R "^(TestSyncTrace|TestSyncPlan|TestSyncShadowContrast|TestSyncAutomatic|TestSyncHZBDependency|TestFramePassScheduler|TestDebugBridgeLifecycle|TestPartHistoryVisibilityBuffer)$"
python -m unittest discover -s tools\ulre-mcp-server -p test_sync_trace_mcp.py
```

新增针对 R1–R10 的失败前可复现测试，并按变动加入相关测试目标。实机矩阵至少覆盖 single/two-phase 与 legacy/shadow/automatic、诊断开关、失败注入、多帧在途、resize、capture 和 synchronization validation；保存配置、退出码、日志与同帧证据。运行 D7 和 benchmark 前检查脚本及子进程的帧上限与超时。

**完成定义**：R1–R10 各项修复与负例通过；已接管范围的提交、回退和同步证据成立；D7、HZB 与性能分别给出真实结果；未完成或不支持的能力保留 UNKNOWN 和清单。任一生产证据缺失时，整体不能宣称两阶段可默认启用。
