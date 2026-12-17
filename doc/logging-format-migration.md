# Logging C++20 `std::format` 迁移指南

## 迁移范围

- 引擎 `src/` 与 `inc/` 的日志调用已迁移到 `*F` + `std::format`（预拼接字符串、动态格式转发 helper 除外）。
- `src/ecs/tests` 与 `src/Tools`（含 `TexConv`）是独立测试/工具，不参与最终游戏产品，**不要求兼容本日志系统**，可继续使用旧接口或自有 STL 日志；旧 `%`/`LogPrintf` 路径因此保留为兼容层。

## 双轨状态

`CMCore` 日志系统现在同时提供两套前端：

- **旧 printf 路径**：`GLogInfo(u8"...%d", n)` / `MLogInfo(...)` / `FLogInfo(...)` / `LogInfo(...)`，暂存以支持全仓渐进迁移。
- **新 `std::format` 路径**：宏名增加 `F` 后缀，例如 `GLogInfoF("...", n)`、`MLogWarningF(Module, "...", n)`、`FLogErrorF("...", n)`、`LogInfoF("...", n)`。

两套路径共享同一份结构化 `LogMessage` 元数据、Sink 与 `RingBufferLogger`，不会产生不同的路由。

## `u8"..."` 字面量边界

- 在 MSVC `/utf-8`（以及定义 `__cpp_char8_t` 的平台）下，`u8"..."` 的类型是 `char8_t`，不能直接传给 `std::format_string<char,...>`。
- 新 `*F` 宏统一使用普通 UTF-8 字面量：`GLogInfoF("frame={} pass={}", frame, pass)`。
- 旧宏可继续使用 `u8"..."`，由 legacy `LogPrintf` 路径处理；迁移时同时把 `u8"..."` 改为 `"..."` 并将占位符改为 `{}`。
- 动态格式串（格式串来自变量）保留旧路径或显式调用 `LogString`/`EmitRaw`，不要绕过 `std::format_string` 的编译期检查。

## 占位符映射

| printf | std::format |
|---|---|
| `%d` / `%i` / `%u` | `{}` |
| `%x` / `%X` | `{:x}` / `{:X}` |
| `%f` | `{}` 或 `{:.2f}` |
| `%s` | `{}` |
| `%%` | `%`（字面百分号无需转义；字面花括号需写成 `{{` / `}}`） |
| `%p` | `{:p}`（或先转换到整数类型） |

宽度、对齐与精度应改写为格式说明，例如 `%08x` → `{:08x}`、`%.3f` → `{:.3f}`。

## 迁移检查

新增脚本：

```powershell
pwsh -File scripts/ci/check-log-format-migration.ps1
pwsh -File scripts/ci/check-log-format-migration.ps1 -Path src/Vulkan -List
```

默认只输出统计与定位，不阻断未迁移批次；目录任务验收时可使用 `-FailOnLegacy` 要求目标范围旧式日志清零。
