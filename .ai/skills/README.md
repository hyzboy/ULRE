# ULRE AI 参考文档

本目录包含 20 个专题文档和 [SKILL_INDEX.md](SKILL_INDEX.md) 导航索引。
[manifest.json](manifest.json) 列出全部 `SKILL_*.md`、主题及相关学习路径。

这些文件是项目自定义的 Markdown 参考资料，不是客户端原生的 `SKILL.md`
技能包。不要假定 `@skills`、`manifest.json` 或工作区设置会让客户端自动发现
或调用它们。可直接打开文件，或在 AI 对话中明确指定文件路径。

## 查找资料

- HGL 类型、命名、所有权和日志：
  [HGL 类型参考](SKILL_HGL_TYPES_REFERENCE.md)、
  [类型命名](SKILL_HGL_TYPE_NAMING.md)、
  [日志参考](SKILL_LOGGING_REFERENCE.md)。
- 添加渲染组件和理解系统执行顺序：
  [添加组件](SKILL_ADD_NEW_RENDER_COMPONENT.md)、
  [系统分组](SKILL_SYSTEM_GROUPING_AND_ENABLEMENT.md)、
  [执行阶段](SKILL_EXECUTION_PHASE_ORDERING.md)、
  [PhaseGraph](SKILL_PHASEGRAPH_USAGE.md)。
- 渲染诊断：[渲染诊断](SKILL_RENDER_DIAGNOSTICS.md)。

其他专题请查看 [索引](SKILL_INDEX.md) 或 [清单](manifest.json)。
在 VS Code 打开 `ULRE.code-workspace` 后，也可使用其中的任务打开索引或速查文档。

## MCP 服务

项目的两套 MCP 服务及各客户端的接入方式见
[Policy Guard 配置](../mcp/SETUP.md)和
[渲染诊断对接文档](../../doc/ulre-mcp-server-integration.md)。
