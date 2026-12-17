# 文本三表原子发布与失败重试（阶段四）

本文记录对文本扩容风险的核实结论、修复方案与验证范围。

## 1. 核实结论（缺陷成立）

沿 `TextRenderPipeline::ProcessInputs`、三表 SSBO 重建点、`last_draw_char_count`、
`input.processed` 与 `RunSync` 追踪，确认以下缺陷：

1. **过早消费脏位**：布局 `End()` 后、三表重建/写入之前就执行 `input.processed = true`。
   若随后任一表创建/映射/写入失败，`RunSync` 仍会清掉组件脏位，不会自动重试。
2. **过早更新绘制数量**：`last_draw_char_count` 在新表构建前就改为新字符数。失败后若旧表容量不足，
   后续写入仍按新数量对旧容量视图执行 `memcpy`，存在越界写风险；同时 Render 按新数量绘制旧表，
   属于旧/新混合状态。
3. **三表独立替换非原子**：三张 SSBO 分别“先建即换”。第一张成功后第二/第三张失败时，
   旧版本已经被部分替换并与旧 `mesh_draw_params` 行或旧绘制数量不一致。
4. 原先 `TestTextBufferCoverageGPU` 只调用 `world->Tick()`，没有走渲染管线 Build 阶段；
   它检查的设备对象数不能证明上述路径正确，属于未真正触发文本缓冲重建的弱验收。

## 2. 修复方案

在 `TextRenderPipeline.cpp` 中使用事务式三表发布：

1. **Prepare**：按需为 `CharInfo`、`CharStyle`、`CharInstance` 各自准备独立的
   `vk::Buffer + ArrayView` 候选，不触碰任何当前 slot。任何候选创建/映射失败即失败。
2. **预检现有表**：不需要扩容的表必须已有有效、可写视图。
3. **预映射参数行**：在提交前确保 `mesh_draw_params` 缓冲存在并成功 Map 到 `MeshDrawParams*`；
   失败同样在切换三表前返回。
4. **Commit**：只有全部候选和参数行均就绪才统一提交：旧视图先 reset、旧 buffer 连同
   `ready_epoch` 进入 `retired_ssbo`、候选再成为当前 slot；随后清零/写入三张新数据，
   MarkDirty，最后写 `mesh_draw_params` 行并 Unmap。
5. **发布版本**：全部成功后才更新 `last_draw_char_count`、`input.processed = true`、
   `last_string_count`。任何失败都会回滚/丢弃所有候选，旧三表、旧参数行、旧绘制数量保持不变，
   `input.processed` 保持 false，组件脏位由 `RunSync` 保留，下一帧自动重试。
6. `CharInfo/CharStyle/CharInstance` 的旧退休阈值与 `FlushRetiredSSBOs` 证明水位机制保持不变。

辅助函数由 `RebuildTextSSBO` 收敛为：

- `PrepareTextSSBO<T>`：创建并校验候选；
- `CommitTextSSBO<T>`：统一提交替换与旧 buffer 退休挂表；
- `DiscardTextSSBOCandidate<T>`：先释放视图再销毁候选 buffer。

新增仅用于诊断/测试的 `GetResourceStats` 与 `FailNextTextSSBORebuildForTesting(table)`；
前者只读，后者只让下一次事务指定表的候选准备失败一次后自动复位。

## 3. 验证

- `TestTextBufferCoverageGPU` 已改为 `OffscreenWorld + RenderTo` 真实驱动文本管线：
  26 项全部通过（AMD RX 6700 XT，Debug）。
  - 首帧 140 个重复字符建立三表（图集容量 140，可覆盖后续 135 个唯一字符）；
  - 改为 164 字符/135 唯一字符长文本，注入 `CharInstance` 候选失败（此前 `CharInfo` 候选已成功准备）：
    失败后旧绘制数量 140、旧容量 `(2,1,140)`、退休表数量 0 全部保持不变；
  - 下一帧无注入自动重试成功：发布 161 个实际绘制字符、容量 `(133,1,161)`，旧表 2 张进入退休队列；
  - 再次增长触发扩容并发布更多字符；同容量更新为 22 字符时不重建三表；
  - 世界关闭门控与宿主关闭终态成功，无残留缓冲/凭据请求。
- `TestTextTeardown` 通过（源码契约已更新为 Prepare/Commit 事务结构）。
- `TestTextRectLayout` 通过。
- `TestBufferHandleLifecycle` 中文本相关源码契约通过；该大测试仍报告 8 项与本改动无关的
  `GPUCullSystem`/cull 使用登记既有失败，不将其算作通过。

## 4. 未覆盖边界

- 未注入 `CharInfo`（首表）和 `CharStyle`（中间表）失败；结构上三者走同一 Prepare/Commit 循环，
  但只实测了“前表候选已准备、后表失败”的整体回滚。
- 未注入底层 SSBO 分配失败、Map 失败、部分 memcpy 失败（当前视图写入本身不返回失败码）。
- 仍不是局部/增量排版：任一输入脏位都会重新布局并整表重写三表；本次只修复失败原子性与脏位保留。
- TileFont 图集容量仍按首次创建时文本规模确定；后续文本增长受该图集上限约束，本次未改写字体图集扩容机制。
