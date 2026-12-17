# 日志诊断遥测协议（RingBuffer / DebugBridge）

## 数据流

```
ObjectLogger/宏
  -> LogMessage{LogMessageMeta + UTF-8/UTF-16 正文}
  -> WriteLog（按 category/outputter 级别过滤）
     -> Console / File / Dialog Sink（Sink 侧组装前缀）
     -> RingBufferLogger（定长结构化槽，DebugBridge 读取）
```

`LogMessageMeta` 携带：`sequence_id`、`timestamp_us`、`thread_id`、`thread_name`、`frame_serial`、
`category_id/category_name`、`level`、`source_location`、`object_logger_id/object_id/object_type_id`。
渲染线程在 `WorldRenderRunner::PrepareRenderPassSetup` 每帧设置 `SetLogFrameSerial()`，日志与
`GpuQueryProfiler`/`FrameProfiler` 的帧号对齐。

`RingBufferLogger` 默认 2048 条、正文截断 1024 字节；初始化 `InitLogger()` 时自动挂入 Logger 列表。
结构化记录不依赖 Console/File 是否开启，供 DebugBridge 增量拉取。
`RingBufferLogger::Record` 仅保存 `file_id`/`category_id`/`thread_id`/整数 `level` 与 `timestamp_us`
（不再复制文件名/类别名/线程名字符串）；`CMCore` 用 `LogInternFileName` 驻留表分配稳定 `file_id`，
并由 DebugBridge 维护增量字典。

### 时间采样屏蔽

`ULRE_DEBUG.toml` 的 `[log] timestamp = false`（或环境变量 `ULRE_LOG_TIMESTAMP=0`，运行期
`SetLogTimestampEnabled(false)`）关闭后：

- `ObjectLogger::EmitRaw` 跳过 `GetUptimeUs()`，`timestamp_us` 恒为 0；
- Console/File 前缀跳过日历时间 `ToDateTime()`；
- `sequence_id` 仍严格递增，外部查看器泳道自动退化为按 `sequence_id` 排列。

## DebugBridge RPC

以下方法复用现有命名管道 `\\.\pipe\ulre_render_debug` JSON-RPC 2.0 信封：

### `get_logs`

| 参数 | 类型 | 说明 |
|---|---|---|
| `after_sequence` | uint64 | 游标，仅返回 `sequence_id > after_sequence` |
| `max_count` | uint64 | 返回上限，默认 256，服务端上限 1024 |
| `min_level` | string | `verbose/debug/info/notice/warning/error/fatal` |
| `category_id` / `category` | uint64 / string | 按类别过滤 |
| `thread_id` | uint64 | 按线程过滤 |
| `frame_serial` | uint64 | 按帧号过滤 |
| `known_dict_seq` | uint64 | 客户端已持有的字典版本；0/省略返回全量字典 |

返回：`valid`、`logs[]`（每条为 ID 化紧凑记录：`sequence_id/timestamp_us/thread_id/frame_serial/
object_logger_id/object_id/object_type_id/category_id/file_id/line/level/text/text_length/text_truncated`，
其中 `level` 为整数枚举 `0..6`）、`count`、`next_sequence`、`latest_sequence`、`dropped_count`、
`ring_capacity`、`dict_delta`。

`dict_delta` 结构：`seq`（本次字典版本）、`full`（是否全量）、`boot_wall_time_us`（进程启动墙钟
Unix epoch 微秒，用于本地时间换算：`wall_time_us = boot_wall_time_us + timestamp_us`）、
`files/categories/threads`（各为 `[{id,name}]` 增量数组，仅包含 `known_dict_seq` 之后新增或变更项）。

### `set_log_filter`

参数：`level`（必填，级别名）、`category` 或 `category_id`、`outputter` 或 `outputter_id`。
category 与 outputter 至少提供一个；两者同时提供时调用 `SetLogCategoryOutputterLevel`，仅 category
时调用 `SetLogCategoryLevel`，仅 outputter 时调用 `SetLogOutputterLevel`。无效级别/类别/输出器返回
`valid:false` 与明确 `error`。该接口只改运行期过滤状态，不修改 `ULRE_DEBUG.toml` / DebugChannel 默认值。

### `get_telemetry_frame`

参数：`frame_serial`（可选）、`max_count`（关联日志上限，可选）、其余日志过滤参数同上。
返回：`valid`、`frame_serial`、`cpu_profile`（`FrameProfiler::Snapshot`：全部 slot 耗时、统计计数、
`total_us`、`samples`、`dropped`，通过互斥锁保证并发读不撕裂）、`gpu_profile`（现有 `get_pass_metrics`
的 GPU pass 数据）、`render_health`（`RenderHealthLedger` 状态）与 `logs`（按帧过滤的日志页）。
`frame_serial` 省略时返回引擎当前日志帧号（`GetLogFrameSerial()`），便于查看器把连续采样点关联到
对应帧；显式传入时按该帧过滤 `logs`。未启用/无数据时对应块返回 `valid:false`，不静默伪造数值。

## 已知边界

- 引擎帧号 0 表示“未设置帧上下文”，`frame_serial=0` 过滤只匹配未关联帧的日志。
- `get_logs` 游标按全局 `sequence_id` 递增；当前 `EmitRaw` 用串行化发射锁保证跨 Sink 顺序一致。
- 独立外部查看器位于 `Tools/ulre-telemetry-viewer/`（`python viewer.py` 启动 HTTP 仪表盘，
  支持 `--record` / `--replay`）；MCP 工具层已暴露 `get_logs` / `set_log_filter` /
  `get_telemetry_frame`。
- `ULRE_DEBUG.toml` 的 `[log] timestamp` / `[log_levels]` / `[log_outputters]` 在 `AppFramework`
  初始化日志后应用，不修改 `[channels]` 的热路径门控语义。
- 独立查看器（`tools/ulre-telemetry-viewer/`）本地缓存 `dict_delta` 并还原 `file_id/category_id/
  thread_id/level/timestamp_us`；`--record` 会把字典/启动墙钟快照写入 JSONL `meta` 记录，回放时
  可直接还原文件、类别、线程名与本地墙钟时间。若 `[log] timestamp=false`，查看器显示 `-` 时间并按
  `sequence_id` 排列线程泳道。
- 真实设备验收记录与复现命令见 `doc/logging-telemetry-acceptance.md`，样例录制位于
  `tools/ulre-telemetry-viewer/samples/chessboard-stress.jsonl`。
