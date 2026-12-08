# 资源遥测读侧工具协议一致性契约（rh10-tool-contract）

本文件是 MCP 读侧工具与引擎调试桥之间的**协议一致性说明**，同时是
`tools/ulre-mcp-server/test_tool_engine_contract.py` 的机器可读输入：§2 的映射表被
该测试逐行解析，与引擎源码、工具契约表三方比对。改协议必须同时改这三处，否则
契约测试失败。

分工：`resource-handle-tool-source.md` 记「工具怎么跑、跑到什么数」；本文件记
「协议长什么样、谁说了算」。字段名的**唯一事实来源是引擎源码**，本文件不复制字段
清单，只登记清单常量名与映射关系，避免文档自身成为第四份会漂移的副本。

## 1. 事实来源与流向

| 层 | 文件 | 冻结的内容 |
| --- | --- | --- |
| 引擎发射 | `src/Vulkan/ResourceTelemetryJson.cpp` | `k*Fields[]` 字段名与顺序、实际发射的键、行数组、healthy 判据 |
| 引擎命名 | `inc/hgl/vk/ResourceTelemetryJson.h` | 六个 schema 名常量、`kResourceProtocolSchemaVersion`、版本升级规则 |
| 引擎入口 | `src/Vulkan/DebugBridgeServer.cpp` | `resource.X` 与工具名两条别名分派到同一构造函数 |
| 规范文本 | `inc/hgl/core/ResourceTelemetryBaseline.h` | 三段段名、每段总数行与数据行的键名与列序 |
| 工具契约 | `tools/ulre-mcp-server/resource_telemetry.py` | `CONTRACTS` 镜像上述清单，`validate_document` 逐项校验 |
| 工具声明 | `tools/ulre-mcp-server/mcp_server.py` | `TOOLS` 中的工具名与空参 `inputSchema` |

读侧只做「转发 + 契约校验」：不补字段、不补零、不做跨字段算术、不硬编码
`schema_hash` 的取值（hash 由引擎按清单计算，工具只校验它是 64 位无符号整数）。

## 2. 映射表（被契约测试解析，列序冻结）

| 工具名 | 引擎 method | 引擎构造函数 | schema 常量 | 顶层清单常量 | 行数组映射 |
| --- | --- | --- | --- | --- | --- |
| `get_resource_metrics` | `resource.get_metrics` | `BuildResourceMetricsJSON` | `kResourceMetricsSchemaName` | `kMetricsTopFields` | `rows=kMetricsRowFields` |
| `get_resource_profile` | `resource.get_profile` | `BuildResourceProfileJSON` | `kResourceProfileSchemaName` | `kProfileTopFields` | `kinds=kProfileRowFields` |
| `get_resource_snapshot` | `resource.get_snapshot` | `BuildResourceSnapshotJSON` | `kResourceSnapshotSchemaName` | `kSnapshotTopFields` | `rows=kMetricsRowFields` |
| `get_resource_sources` | `resource.get_sources` | `BuildResourceSourcesJSON` | `kResourceSourcesSchemaName` | `kSourcesTopFields` | `rows=kSourcesRowFields; kinds=kSourcesKindFields` |
| `audit_resource_dangling` | `resource.audit_dangling` | `BuildResourceDanglingAuditJSON` | `kResourceDanglingSchemaName` | `kDanglingTopFields` | `suspects=kDanglingSuspectFields; dangling_sites=kDanglingSiteFields` |
| `save_resource_baseline` | `resource.save_baseline` | `SaveResourceTelemetryBaselineJSON` | `kResourceBaselineSchemaName` | `kBaselineTopFields` | `-` |

两条别名必须指向同一构造函数：`resource.X` 是协议侧命名，工具名是 MCP 侧命名，
不存在「只认其中一条」的路径。`save_resource_baseline` 虽会落盘，但仍是无参读侧
工具：路径由引擎固定在 `.ulre-captures` 下并带微秒时间戳，调用方不能传路径。

`get_resource_metrics` 与 `get_resource_snapshot` **共用** `MakeTelemetryRows` 这一份
行实现，因此两者的 `row_fields` 都指向 `kMetricsRowFields`；快照顶层额外带
`canonical` 与 `rows`，其余总数键与 metrics 同值同源（同一次快照）。

## 3. schema 名与版本规则

- `schema_version` 是**协议版本**，当前为 `1`，六条工具同值。
- 追加可选字段：升 minor，即 `schema_version + 1`，schema 名不变。
- 改名 / 删除字段 / 改语义：升 major，即**换 schema 名**并带 `/N` 后缀。
  `ulre.resource.dangling/3` 的 `/3` 属于名字的一部分，不是版本号；它的
  `schema_version` 仍是 `1`。
- `schema_hash` 由引擎按清单计算：顶层清单 hash 与行清单 hash 按固定乘子异或组合
  （审计文档是顶层与 site、suspect 两份行清单三者组合，基线只有顶层）。工具侧
  只校验取值范围，不复算、不硬编码。

## 4. 自描述清单槽位

文档尾部的自描述块键序冻结为：`schema`、`schema_version`、`schema_hash`，随后按
`fields`、`row_fields`、`kind_fields`、`site_fields`、`suspect_fields` 的顺序**只发射该
契约实际使用的槽位**。契约未使用的槽位取 `None`：文档里出现该键即漂移，而不是
「可选字段」。每个槽位的取值必须与对应 `k*Fields[]` **逐字同序**相等。

## 5. 取值类型域

- 布尔域：`valid`、`healthy`、`has_live_leak`、`reference_truncated`。
- 文本域：`kind`、`name`、`canonical`、`path`、`error`、`scope`、`limitation`、
  `handle`、`site`、`status`。行里的 `kind` 必须是名字文本，退化成枚举数字即漂移。
- 其余顶层标量为计数，须是非负整数且不超过 64 位无符号上界。
- 行数组的元素必须是对象；行数上界与明细条数上界由工具侧常量限制，超限显式报错。

## 6. 错误与参数语义

| 情形 | 工具行为 |
| --- | --- |
| 引擎返回 `valid=false` | **原样透传**并置 `isError`；不补零、不补字段、不改写 error |
| `healthy=false` | 是**发现**，`valid` 仍为 true，不置 `isError` |
| 基线比对 `same=false` | 同上：回归是发现，不是工具错误 |
| 传入任何参数 | 报 `unexpected_arguments`，**不调用引擎** |
| 契约不符 | 报 `resource_schema_drift`，明细带路径前缀与键名 |

审计文档的 `healthy` 只由三件事决定：tier-1 身份线索、实体级 dangling 站点、参考
快照被截断。借用槽位与延迟释放是正常中间态，不参与 `healthy`。

## 7. 规范文本三段

段名与列序冻结于 `ResourceTelemetryBaseline.h`：`[snapshot]`、`[profile]`、
`[sources]`。每段先一行总数，随后数据行；快照段的数据行按 kind 数值升序重排，
避免随发布者注册顺序漂移。工具侧的键元组是这些格式串的逐字镜像，契约测试直接从
`Sprintf` 格式串里按出现顺序取键名比对，因此列序改动会被检出。

## 8. 契约测试的覆盖面

`test_tool_engine_contract.py` 离线读源码，不启动引擎、不连命名管道：

1. 映射表覆盖全部读侧工具，且与 `CONTRACTS`、`RESOURCE_READ_TOOLS` 同集。
2. MCP 声明存在且为空参。
3. 两条桥别名与构造函数逐条相符。
4. schema 名与协议版本取自引擎头常量。
5. 顶层与行字段清单与引擎字面量逐字同序相等。
6. 清单槽位实参与映射表登记的常量名相符。
7. **实际发射的键**与声明清单相等（抓「加了字段忘登记」）。
8. 发射的数组键集与契约 `arrays` 相等；行键与行清单相等。
9. 规范文本段名与四份格式串的键序相符。
10. 解析失败必须失败：源文件缺失、清单名找不到、构造函数找不到都断言失败，
    并有负路径用例钉住这一点——不允许「解析不到就跳过」。
11. 变异用例把协议改坏一处（未登记的顶层键、改名的行键、指错的桥构造函数、
    调换的规范文本列序、漂移的 schema 名），要求对应用例确实失败，证明上述比对
    不是恒真。变异只改内存里的源码文本，不碰仓库文件，用完立即还原。

## 9. 边界

- 本节点不改引擎发射逻辑，只补一致性测试与本文件；引擎侧字段语义见
  `resource-handle-lifecycle-metrics-fields.md` 与 `resource-handle-r4-correction.md` §103 / §104。
- 端到端连真实引擎的验证属 `rh10-tool-e2e`，不在本文件与本测试范围内。