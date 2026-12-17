# ULRE Telemetry Viewer

独立的日志 / 帧遥测查看器，通过 DebugBridge 命名管道读取 CMCore 结构化日志与
`FrameProfiler` / `GpuQueryProfiler` / `RenderHealthLedger` 数据；支持离线 JSONL 回放。

## 使用

```powershell
# 在线查看（默认 http://127.0.0.1:8765/）
python tools/ulre-telemetry-viewer/viewer.py

# 同时录制会话（字典/启动墙钟随 meta 记录写入 JSONL）
python tools/ulre-telemetry-viewer/viewer.py --record session.jsonl

# 离线回放（只读）
python tools/ulre-telemetry-viewer/viewer.py --replay session.jsonl

# 只取一次快照
python tools/ulre-telemetry-viewer/viewer.py --once --limit 100

# 回放仓库内样例录制（36 条日志 + 5 帧 CPU/GPU/健康数据）
python tools/ulre-telemetry-viewer/viewer.py --replay tools/ulre-telemetry-viewer/samples/chessboard-stress.jsonl --once
```

依赖 Python 3 标准库，无需第三方包；Windows 下使用 DebugBridge 默认管道
`\\.\pipe\ulre_render_debug`，可用 `--pipe` 指定其他实例。

## 功能

- 日志表：级别 / 类别 / 线程 / 帧号 / 关键字过滤，增量游标，截断与 `dropped_count` 显示
- 线程泳道：按时间排列各线程日志事件，点击错误/告警点按帧过滤
- Profile 曲线：`FrameProfiler::Snapshot` 的 `total_us` 及各 slot 曲线，点击采样点联动帧过滤
- Stat / Health：`FrameProfileCount`、GPU pass 摘要、`RenderHealthLedger` 告警
- 运行时控制：调用 `set_log_filter` 调整 category/outputter 阈值（回放模式只读）
- 录制/导出：JSONL 包含 `meta` / `log` / `frame` 三类记录；`meta` 内嵌字典与墙钟基准，
  回放时重新解析 `file_id/category_id/thread_id/level/timestamp_us`
- 样例录制：`samples/chessboard-stress.jsonl`（真实 `ChessboardStress` 会话裁剪）

## 测试

```powershell
python -m unittest discover -s tools/ulre-telemetry-viewer -p "test_*.py" -v
```

真实设备端到端验收记录见 `doc/logging-telemetry-acceptance.md`。

## 协议依赖

- `get_logs`、`set_log_filter`、`get_telemetry_frame`
- 详见 `doc/logging-telemetry-evolution.md`

## 边界

- 命名管道在非 Windows 平台不可用，但离线回放与数据模型跨平台可用。
- 仅读取；不会修改引擎场景/资源，`set_log_filter` 只改变运行期日志阈值。
