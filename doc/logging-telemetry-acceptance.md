# 日志遥测与查看器端到端验收记录

验证对象：`log-p4-09`（DebugBridge 遥测集成测试）与 `log-p5-09`（查看器端到端验收）。

## 构建与测试环境

- Windows x64，Debug 配置，`ULRE_ENABLE_DEBUG_BRIDGE=ON`、`ULRE_ENABLE_PROFILING=ON`
- 图形设备：AMD Radeon RX 6700 XT（Vulkan 1.4）
- 测试场景：`ChessboardStress.exe`，工作目录 `E:\ULRE`，`CSTRESS_FRAMES=1500`，
  `ULRE_DEBUG.toml` 中 `[channels] debugbridge = true`、`[log] timestamp = true`
- 命名管道：`\\.\pipe\ulre_render_debug`

## 1. DebugBridge 集成测试（`TestDebugBridgeLifecycle`）

测试源：`src/ecs/tests/TestDebugBridgeLifecycle.cpp`，退出码 `0`。新增断言覆盖：

- `get_logs` 首次读取 `known_dict_seq=0`：返回 `dict_delta.full=true`、非空
  `files/categories/threads`、有效 `boot_wall_time_us`；日志条目只含 ID 与数值字段
  （`file_id/category_id/thread_id/level` 等），不包含可读字符串字典字段。
- 分页与游标：`after_sequence` + `max_count` 逐页读取，`next_sequence` 等于最后一条日志的
  `sequence_id` 且严格递增，页间不重复、不遗漏。
- 字典增量：切换线程名后 `known_dict_seq` 只收到新增线程字典项，已同步过的
  `files/categories` 为空；无新字典时 `seq` 保持不变。
- 时间采样屏蔽：`SetLogTimestampEnabled(false)` 下写入的日志 `timestamp_us=0`，恢复后
  `timestamp_us>0`；两者都保持严格 `sequence_id` 顺序。
- `set_log_filter`：非法级别、缺少目标、无效 category 分别返回
  `invalid_log_level` / `missing_filter_target` / `filter_update_failed`；将 `DebugChannel`
  设为 `error` 后 Info 日志被拦截、Error 日志进入 RingBuffer，随后恢复 `verbose`。
- `get_telemetry_frame`：带 `frame_serial=77` 时只返回该帧日志，并返回
  `cpu_profile` / `gpu_profile` / `render_health` 对象；无帧参数时仍返回完整结构。
- 恢复能力：客户端断开后重连可继续按游标读取；`DebugBridgeServer::StopServer()` /
  `StartServer()` 重启后 `dict_delta.seq` 与游标状态保持，继续拉取成功。

构建说明：切换到 `ULRE_ENABLE_DEBUG_BRIDGE=ON` 后 CMake 重新生成项目树，旧 `build/` 下陈旧工程
被新路径引用取代；同时修正了 `DebugCaptureQueue.cpp` 两处 `CaptureErrorText` 的
`std::format` 参数（显式 `.c_str()`）。

## 2. 查看器端到端验收

查看器：`tools/ulre-telemetry-viewer/`（Python 3 标准库）。真实运行结果：

- 在线采集：`get_logs` 增量拉取到 2068 条日志，`dict_seq=131`，`boot_wall_time_us` 有效；
  查看器还原出 `file` / `category_name` / `thread_name` / `level` / `wall_time_us`。
- 曲线与统计：采集到 5 个 telemetry frame，`frame_serial` 依次为
  `[17, 42, 68, 94, 120]`，CPU `total_us` 序列为
  `[1468959, 2349573, 280122, 1177210, 6655]`；`cpu_profile.valid=true`、25 个时间槽、
  5 个计数槽，`gpu_profile` 与 `render_health` 均存在且有效。
- 过滤：`min_level=warning` 返回 59 条；`category=Vulkan` 返回 45 条；
  `keyword=GpuQueryProfiler` 返回 10 条；结果均满足对应过滤条件。
- 运行时控制：`set_log_filter` 将 `DebugChannel` 设为 `info` 再恢复 `verbose` 均返回
  `valid=true`；HTTP `POST /api/control` 同样成功。
- HTTP 接口：`GET /api/snapshot?min_level=error` 返回仅含 Error/Fatal 的记录；
  `POST /api/control` 返回 `valid=true`。
- 录制/回放：`--record` 将字典与墙钟基准写入 JSONL `meta`；`--replay` 回放后日志条数、
  帧数、字典版本与解析字段一致。裁剪后的样例录制提交在
  `tools/ulre-telemetry-viewer/samples/chessboard-stress.jsonl`（36 条日志、5 帧、81 KB），
  回放可还原文件/类别/线程与本地墙钟时间。
- 单元测试：`python -m unittest discover -s tools/ulre-telemetry-viewer -p "test_*.py" -v`
  共 6 项通过，包含新增的“实时录制持久化字典元数据”回归用例。

## 3. 复现命令

```powershell
# 运行 DebugBridge 集成测试
build\out\Windows_64_Debug\TestDebugBridgeLifecycle.exe

# 启动带 DebugBridge 的真实场景（ULRE_DEBUG.toml: debugbridge = true）
$env:CSTRESS_FRAMES="1500"
build\out\Windows_64_Debug\ChessboardStress.exe

# 另开终端录制/回放查看器
python tools/ulre-telemetry-viewer/viewer.py --record session.jsonl
python tools/ulre-telemetry-viewer/viewer.py --replay tools/ulre-telemetry-viewer/samples/chessboard-stress.jsonl --once
python -m unittest discover -s tools/ulre-telemetry-viewer -p "test_*.py" -v
```

## 说明

- 离线回放只依赖 JSONL 中的 `meta`/`log`/`frame`；若历史录制缺少 `meta.dictionary`，
  已解析的 `file/category_name/thread_name/wall_time_us` 字段仍会保留（无法解析的 ID
  回退为 `thread <id>` 或空字符串）。
- `get_telemetry_frame` 未显式传 `frame_serial` 时使用当前引擎日志帧号，避免连续采样点
  全部落到帧号 0。
- 独立测试/工具不参与最终游戏产品，允许使用 Python 标准库/测试侧 STL；引擎 `src/inc`
  代码仍遵守 HGL 编码规范。
