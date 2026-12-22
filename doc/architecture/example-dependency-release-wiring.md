# 示例依赖治理：开发与发行后端接线记录

`ULRE.Work` 在自身目标中声明 `ULRE.ShaderCompiler` 为私有依赖；仅在
`TARGET ULRE.ShaderProgramBuild` 存在时链接 `ULRE.ShaderProgramBuild`，仅在
`TARGET ULRE.Render.DebugBridge` 存在时链接 DebugBridge。`AppFramework.cpp` 既有的
`ULRE_ENABLE_SHADER_PROGRAM_BUILD` 和 `ULRE_ENABLE_DEBUG_BRIDGE` 条件编译保持原语义。

验证结果（2026-12-22）：

- ON 配置 `build-example-cleanup` 成功构建 `ULRE.Work`。
- OFF 配置 `build-example-cleanup-off`（`ULRE_ENABLE_SHADER_PROGRAM_BUILD=OFF`）成功构建
  `RuntimeFormProbe`，树内未生成 `ULRE.ShaderProgramBuild` 产物。
- 使用现有开发树中的 `ShaderResourceSchemaRegressionGate` 烘焙
  `build-example-cleanup-fixture`，OFF 树的 `RuntimeFormProbe` 运行通过；
  `verify-release-form.ps1` 报告释放形态验证通过，开发端烘焙与发行端查表链路未回退。
