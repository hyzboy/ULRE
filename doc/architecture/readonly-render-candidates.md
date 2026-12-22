# 只读渲染候选与执行身份解析

- 生产收集扫描 `CollectPrimitiveCandidates` 仅输出 `PassCandidateIdentity`（实体 ID + 来源），不把 `Entity*` 存入候选表；模板准备失败记录也使用 `EntityID`。
- 预扫描与主收集循环在各自执行点通过 `world->GetEntity(candidate.entity_id)` 重新解析实体，实体在扫描后失效时代际检查 fail-closed。
- 无设备候选事实由 `PresentationFacts.h` 的 `BuildPresentationCandidates` 构造：过滤不可渲染项，保留实体/变体/拓扑/Pass 事实并按稳定排序键排序，不保存注册表、租约或设备指针。
- 系统组启用按世界的 `SystemRegistry` 保存；`TestSystemReplaceAndPoolLiveness` 覆盖两个世界互不影响的启用状态。

回归证据：`TestPresentationFacts`（仅 `ECS.Render` 的无设备夹具）验证候选过滤、变体/拓扑、Pass 路由与顺序无关；`TestPassCandidateExtraction` 验证身份提取顺序与代际拒绝；`TestPrimitiveHandleLifecycle` 的源码契约钉住生产扫描/执行分离；`TestSystemReplaceAndPoolLiveness` 与模块边界检查通过。
