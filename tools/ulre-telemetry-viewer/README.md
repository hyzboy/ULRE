# ULRE Telemetry Viewer

独立的日志 / 帧遥测查看器，通过 DebugBridge 命名管道读取 CMCore 结构化日志与
`FrameProfiler` / `GpuQueryProfiler` / `RenderHealthLedger` 数据；支持离线 JSONL 回放。

## 使用

```powershell
# 在线查看（默认 http://127.0.0.1:8765/）
python Tools/ulre-telemetry-viewer/viewer.py

# 同时录制会话
python Tools/ulre-telemetry-viewer/viewer.py --record session.jsonl

# 离线回放（只读）
python Tools/ulre-telemetry-viewer/viewer.py --replay session.jsonl

# 只取一次快照
python Tools/ulre-telemetry-viewer/viewer.py --once --limit 100
```

依赖 Python 3 标准库，无需第三方包；Windows 下使用 DebugBridge 默认管道
`\\.\pipe\ulre_render_debug`，可用 `--pipe` 指定其他实例。

## 功能

- 日志表：级别 / 类别 / 线程 / 帧号 / 关键字过滤，增量游标，截断与 `dropped_count` 显示
- 线程泳道：按时间排列各线程日志事件，点击错误/告警点按帧过滤
- Profile 曲线：`FrameProfiler::Snapshot` 的 `total_us` 及各 slot 曲线，点击采样点联动帧过滤
- Stat / Health：`FrameProfileCount`、GPU pass 摘要、`RenderHealthLedger` 告警
- 运行时控制：调用 `set_log_filter` 调整 category/outputter 阈值（回放模式只读）
- 录制/导出：JSONL 包含 `meta` / `log` / `frame` 三类记录

## 测试

```powershell
python -m unittest discover -s Tools/ulre-telemetry-viewer -p "test_*.py" -v
```

## 协议依赖

- `get_logs`、`set_log_filter`、`get_telemetry_frame`
- 详见 `doc/logging-telemetry-evolution.md`

## 边界

- 命名管道在非 Windows 平台不可用，但离线回放与数据模型跨平台可用。
- 仅读取；不会修改引擎场景/资源，`set_log_filter` 只改变运行期日志阈值。
