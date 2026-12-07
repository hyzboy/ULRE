# rh5-cull-history：剔除/LOD 历史代际锚定与帧槽流生产门

状态：**通过**。本文档是 `rh5-cull-history` 的退出证据：R1–R6 六步改动摘要、
验收四出口条件逐条落点、门机制、命名口径纠正、关键决策与残余事项。
提交链：`9280d66f1`(R1) → `e6bf58596`(R2) → `bba86701f`(R3) → `f607bd117`(R4) → `98a0774eb`(R6)。
可复跑测试条目见 `scripts/ci/evidence/rh5-cull-history.json`。

## 0. 任务范围

修改对象（交接文档验收表原文）：RenderItem、ModelPartRow 对应 CPU 发布、
ClusterWorkItem 生产者、cull/LOD 历史。

核心问题：两阶段剔除的跨帧历史（`HistoryVisibilityBuffer` /
`PartHistoryVisibilityBuffer`）此前只锚定**实体代际**（generation）。当模板行
（template row）或部件行被回收复用、同址重建时，实体 generation 不变而历史所
指的模板/部件身份已换——上一帧可见性会污染重用的行号（ABA）。同时
ClusterWorkItem 帧槽流（Stream*）尚无生产接线，却可被误当成已生产能力。

## 1. 验收四出口条件与落点

| # | 出口条件（原文） | 落点 |
| :-- | :-- | :-- |
| ① | CPU 历史用资源版本身份 | **双代际锚**：实体代际 `generation`（既有）+ 模板注册代际 `epoch`（本节点新增）。R1 在 `ModelTemplateRow` 增 `template_generation`（offset 80，`_pad1[11]` 吸收，行宽仍 128B），由 `GlobalSSBOBufferRegistry::Write` 咽喉统一盖写（R1）；R2 在 `PartHistoryVisibilityBuffer` 布局增 epoch 区（header 新增 `part_epoch_offset`@28）。 |
| ② | GPU 索引由发布闭包保护 | 模板行写入只经 `Registry::Write` 单点盖戳（R1），CPU 侧无法绕过发布闭包伪造代际；行号→GPU 索引映射仍由既有发布闭包门（rh2-registry-commit、rh5-template-links、rh5-range-allocations）保护，本节点在其上叠加身份校验，未旁路任何既有门。 |
| ③ | geometry/cluster 区间重用不得污染上一帧 | R3 将 epoch 接入 GLSL 历史读写：`part_history_was_visible` 在 generation 校验后**严格比较** `epochs.values[entity_slot] != part_epoch` ⇒ 失配即保守拒绝复用历史；`part_history_mark_visible` 随可见位同步写入 epoch。行号回收复用后模板代际必然不同（`Registry::Write` 盖新值），旧帧可见位不再命中。展开路径两处调用传 `tpl.template_generation`；legacy 路径两处传 `0u`（无模板代际上下文，0==0 放行，行为不变）。 |
| ④ | 无生产 cluster 消费者的路径明确 disabled，不用假路径宣称完成 | R4 帧槽流生产门：`ClusterWorkItemGen::SetStreamProductionEnabled` 静态开关**默认 false**，`StreamPrepare` 顶部拒绝未启用调用（一次性 GLogError 提示需显式 opt-in），`StreamRun` 等全部经 Prepare 覆盖。全仓仅 `ClusterCutProbe::Init` 与 example `os_main` 两处验证消费者显式开启。 |

## 2. R1–R6 改动摘要

| 步 | 提交 | 内容 |
| :-- | :-- | :-- |
| R1 | `9280d66f1` | `ssbo::ModelTemplateRow` 增 `template_generation`@80 + `_pad1[11]`；`GlobalSSBOBufferRegistry.h` Write 咽喉盖写；GLSL 镜像 `model_template_row.glsl` 同步（12 字段/仍 128B）；buffer_gen 三产物（`BufferToml.gen.h`、`buffer_schema.fbs`）同步。 |
| R2 | `e6bf58596` | `PartHistoryVisibilityBuffer` 布局 v2：header `reserved` → `part_epoch_offset`（static_assert offset==28）；`Calculate` 增 epoch 区（默认参数下 part_epoch_offset=8437792、total_bytes=8454176）；新增 `PartEpochMatches` 谓词；读写 API 增 epoch 形参。 |
| R3 | `bba86701f` | GLSL 接线：`entity_gpu_cull.glsl` 的 `PartHistoryVisibilityHeaderData.reserved` → `part_epoch_offset`；`part_history_was_visible`/`part_history_mark_visible` 增 `part_epoch` 参数并实现严格相等校验；4 调用点（expand 传 `tpl.template_generation`、legacy 传 `0u`）。 |
| R4 | `f607bd117` | `ClusterWorkItemGen` Stream 生产门（默认关闭 + 显式 opt-in）；`ClusterCutProbe`（库内 + example）两处验证消费者开启。 |
| R5 | —（本文档） | CPU 分区路径核实：`BuildPartition`/`GetSeedSet` 目前仅测试调用（见 §4 命名口径纠正），生产 CPU 剔除路径无跨帧历史污染面；无需代码改动，以文档记录。 |
| R6 | `98a0774eb` | 测试钉：`TestPartHistoryVisibilityBuffer` 布局三钉（epoch 区数值 + `offsetof(part_epoch_offset)==28`）+ `PartEpochMatches` 五用例；`TestGPUModelTemplate` kCases 镜像字段 11→12 + `offsetof(ssbo::ModelTemplateRow, template_generation)==80` 运行期钉。 |

## 3. 门机制（R4）

- `ClusterWorkItemGen::SetStreamProductionEnabled(bool)`：静态总开关，默认 false。
- `StreamPrepare` 未启用时直接拒绝并一次性 `GLogError` 提示；`StreamRun`/取回/清理
  路径均经过 Prepare 门，无旁路。
- 显式 opt-in 消费者（仅验证工程）：`src/ecs/support/cull/ClusterCutProbe.cpp::Init`、
  `example/Geometry/ClusterCutProbe/ClusterCutProbe.cpp`（os_main）。
- 后续生产帧接入须先完成 C4 接线（ClusterWorkItemGen.h 注记），届时由 rh6 节点承接。

## 4. 命名口径纠正（对早期方案文档的更正）

1. **`queue_items` 字段不存在**：ClusterWorkItemGen 实际数据结构为候选数组
   （candidate array），早期方案提及的 `queue_items` 系臆造名，验收时不应查找该字段。
2. **`PartHistoryVisibilityBuffer` 不是行池**：它是按实体槽位图的跨帧可见位缓冲
   （fast/slow 位区 + generation 区 + 本节点新增 epoch 区），不分配/回收行号。
3. **`VisibilityDataStorage` 不是行池**：其本体是负 EntityID 集合的可见性存储，
   行号回收语义与之无关。
4. **CPU 分区逻辑休眠**：`BuildPartition` / `GetSeedSet` 仅被测试调用，生产路径
   未启用；本节点的历史锚定针对 GPU 两阶段剔除路径，CPU 分区若未来启用须重走
   同一代际口径（归 rh6 观察项）。

## 5. 关键决策

- **`PartEpochMatches` 采用严格相等语义**：`0 == 0` 放行（legacy 路径双侧无代际），
  非零不等保守失配。不引入“部分匹配/掩码”放宽，避免重新打开 ABA 窗口。
- **`CullDiagnosticIdentity` 不扩展**：其有 21 个消费者且受 64B ABI 钉约束；本节点
  已通过 epoch 区解决了 cull 路径的 ABA 污染，诊断身份扩展无必要收益、风险不对称，
  决策为不扩展（诊断增强归后续节点按需处理）。
- **epoch 与 generation 分离而非合并位域**：模板代际与实体代际生命周期不同
  （模板行注册表 vs 实体创建销毁），合并会在任一侧盖写时误伤另一侧校验。

## 6. 残余事项

| 事项 | 归属 |
| :-- | :-- |
| cluster 生产接线（C4）：帧槽流从“默认关闭 + 验证工程 opt-in”转生产启用 | rh6（rh6-compute / model-indirect 线） |
| HZB 生产未启用：`GPUCullSystem.cpp:2909` 处为注释态，历史锚定对 HZB 路径的影响待其启用时复验 | rh6 |
| `TestCSMIncrementalPass` / `GPUModelChessboardStress` 为全量回归既有基线失败（与本节点无关，改动前后一致） | 既有基线 |
| `TestTextureUploadRetireGPU` R1 宽限泵追踪对象回基线断言在 build-bridge Debug 稳定失败；本节点区间（f5536cd87..HEAD）零纹理/GpuUpload/readback/device 文件改动，失败链与 rh6-readback（3fde875e0 托管提交+token 退休，当时未复跑该测试）的退休时序改动吻合 | rh6 既有回归 |
| `BidirectionalMap*DebugTest/StressTest` 超时项来自 CMCore 子模块 examples（`build-bridge/CMCore/examples/datatype/collection/Map/BidirectionalMap`），Debug 下固有慢速，非本分支测试代码，与本节点无关 | CMCore 环境 |
| CPU 分区路径（`BuildPartition`/`GetSeedSet`）启用时须按 §1① 双代际口径复验 | rh6 观察项 |

## 7. 测试证据

目标 ctest（`build-bridge`，Debug，全部通过，16/16）：

```
ctest --test-dir build-bridge -C Debug -R "^(TestHistoryVisibilityBuffer|TestPartHistoryVisibilityBuffer|TestModelTemplateHandleLifecycle|TestGPUModelTemplate|TestTemplateBindingIdentity|TestCullOutputStreamContract|TestDebugViewLifecycle|TestClusterWorkItemGen|TestClusterCutProbe|TestCullDiagnostic.*|.*Cluster.*)$" --timeout 120
```

覆盖：#200 TestHistoryVisibilityBuffer、#201 TestPartHistoryVisibilityBuffer
（epoch 布局钉 + `PartEpochMatches` 五用例）、#294 TestModelTemplateHandleLifecycle、
#333 TestGPUModelTemplate（GLSL 镜像 12 字段 + `template_generation`@80 钉，
GPU 测试于仓库根运行，设备 AMD Radeon RX 6700 XT）、#266 TestTemplateBindingIdentity、
#221 TestCullOutputStreamContract、Cluster 系与 CullDiagnostic 系、#203 TestDebugViewLifecycle。

全量回归与构建验证结果以 `scripts/ci/evidence/rh5-cull-history.json` 记录为准。
