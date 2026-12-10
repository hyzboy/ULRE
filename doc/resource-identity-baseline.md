# 身份合并后的基线复核

本文件记录 `c00-post-identity-baseline` 的执行证据，不是完成验收报告。
复核对象是身份合并、加固合并及后续修正之后的当前 HEAD。

## 环境

| 项目 | 值 |
|---|---|
| 分支 | `feat/example-managed-lifecycle` |
| HEAD | `0b65a22bb` |
| 构建目录 | `build` |
| 生成器 / 配置 | Visual Studio 18 2026 / Debug / x64 |
| 运行目录 | 仓库根目录 |

## 结果

| 目标 | 结果 | 说明 |
|---|---|---|
| `TestResourceIdentityUnification` | 41 项全部通过（退出码 0） | 128 位身份准入、跨域隔离与宿主源码断言通过 |
| `TestGPUModelComponents` | 编译失败，未运行 | `MaterialRuntimePipelineTable::Set` 调用参数漂移，见下 |
| `TestReadbackTrackedGPU` | 50 项通过、2 项失败（退出码 1） | 失败注入后设备关闭未到终态，见下 |

### `TestGPUModelComponents`

`src\ecs\tests\TestGPUModelComponents.cpp:450`、`:451` 仍按旧形状调用：

```cpp
pipelines.Set(first_id, nullptr, nullptr, config);
```

现行 `inc\hgl\ecs\support\material\MaterialRuntimePipelineTable.h` 的 `Set` 需要
`(id, pass, manager, pipeline, config, shading_group, program)`，因此编译报
`C2660`。该测试文件未被身份合并改动；这是既有测试与接口漂移，不是身份回归。
处理任务：`c00-model-components-test-drift`。修复必须以现行接口语义为准，
不能为了编译通过而删除覆盖。

### `TestReadbackTrackedGPU`

失败断言：

- `真机设备必须经正式 Close 到达终态`
- `设备 Close 后追踪对象数必须为 0（读回链不得残留存活 Vk 对象）`

泄漏项集中在 `ReadbackQueue:Fence`、`GpuUpload*:Fence`、`TextureManager:Fence`
与 `Transfer Command Pool`。测试自身的失败注入路径（`kSubmissionFaultSubmitDriverFail`）
已被命中，其余读回内容断言通过。因此这不是身份键冲突，也不能由身份测试通过
掩盖：关闭收敛仍缺少可信证据。处理任务：`c01-readback-close-leak`，需要先确认
泄漏的责任归属（读回队列、上传队列、纹理管理器或命令池拆除顺序），再修复。

## 未证明的内容

- 本次只构建并运行了上述三个目标，不是全量构建或全量回归。
- 身份统一不代表录制用途、多队列完成证据与资源退休已经闭环；相关缺口仍由
  `c03-identity-inventory` 及其后续任务追踪。
- C02 权益交接、图寿命与无帧重试的原验收仍按计划重开，不因本基线通过而放行。
