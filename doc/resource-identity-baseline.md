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

## 回读关闭问题的专项追查（后续证据，不覆盖上述历史基线）

### 具体原因

问题不在 fence 名称，也不是身份冲突，而是内部残局的状态归属与关闭阶段互相等待：

1. 三个回读入口创建命令并 `Begin/End`，用途集合进入 `Recorded`，计入
   `UseSetAuditRecorded()`。这些 copy 使用原生 buffer/image，当前没有登记用途槽。
2. `VKQueue.cpp:709` 会跳过「零用途且未关闭」的集合。因此它们不进入
   `UseSetSubmitGroup`，也不会在 `Failed/Unknown` 时收到组的 `MarkUnknown`。
   非空集合已有此保护，不能推断所有失败命令都停在 `Recorded`。
3. 不可判定提交没有有效 token，回读把命令和 staging 移交
   `ReadbackRetirement.h`。常规收割不能证明该 token 完成，条目持续保活，
   命令不会析构，`Recorded` 计数也不会自动消失。
4. `VKDevice.cpp::CloseSampleResidual` 采样该进程级计数；
   `VKDeviceClose.cpp:363` 的静默点前闸门将其作为外部占用阻塞。
   但这些内部残局的兜底清理在 `CloseDestroyDependents`，位于
   `Quiesce` 之后。于是设备被自己的内部命令挡在 `DrainSubmitted`，
   永远不能通过正常关闭路径到达清理点。

各类 fence/command pool 的残留是正式关闭未执行到拆除阶段的后果，不能据此
分别指认上传队列或纹理管理器为泄漏根因。将清理移到同样位于闸门后的
`CloseCloseDomains` 也不能解除此循环。

### 对上一轮修复的纠偏

`0f6961b06` 在批量纹理和 buffer 入口对所有非成功结果调用
`RequestUseDiscard/ConfirmUseDiscard`，52 项旧检查虽通过，但有两处不足：

- `!IsSubmitted()` 不等于 `IsDeterministicNotSubmitted()`。
  `Failed/Unknown` 可能已经发出，不能把它们确认为未提交丢弃；两个返回值也未检查。
  当前非空集合会先冻结并拒绝这些调用，不能声称已复现了真实登记用途被提前释放。
- 同步单纹理 `ReadbackTexture` 是独立实现，该提交完全没有覆盖它。

修复 `fab3c7574` 保持三态区分：确定未提交由命令所有者的现有析构路径回收；
不可判定则显式 `MarkSubmitUnknown`，将集合转为 `Quarantined` 后整体退休。
隔离只退出外部派发窗，不确认丢弃、不释放用途、不伪造完成 token。
三处接线为 `VKBufferReadback.cpp:104`、
`VKTextureReadback.cpp:281,512`。没有修改关闭闸门或提前清空退休队列。

### 专门用例与红绿证据

复用 `TestReadbackTrackedGPU` 的设备和既有生产上传，不新建演示程序：
`TestReadbackFailureStates` 覆盖 batch、buffer、单纹理三个入口，
每个分别注入 `ReserveOOM`、`SubmitDriverFail`、`SubmitUnknown`，共九轮。

| 证据 | 断言 |
|---|---|
| 故障确实触发 | 每轮命中恰好一次，函数失败，不发布成功提交或有效读回内容 |
| 确定未提交 | cmd/staging 立即回收，追踪对象数及退休数回到本轮基线 |
| 不可判定 | 实际 Vk 对象仍存活，cmd/staging/queue 保持归属，token 无效；集合冻结且拒绝丢弃 |
| 派发窗归属 | 每轮 recording/recorded 相对调用前不增加，内部残局不能伪装成外部录制占用 |
| 保守收割 | 连续两次收割仍保留全部未知条目，后续成功提交不得替未知提交结算 |
| 故障恢复 | 三个入口清障后均读回正确字节 |
| 正式关闭 | 六组未知残局清空，设备 Close 终态、追踪对象归零、验证层零错误 |

实际执行：

- `bde1ca7ed` 两入口测试在 `0f6961b06` 上 **103 通过 / 10 失败**。
  失败来自重复检查条目的隔离状态，并非十个独立缺陷；此时 Close 仍成功，
  证明只看旧的关闭终态会漏检。
- 控制实验只撤除两入口隔离迁移、保留新断言，复现 **97 / 16**；
  正式 Close 报 `Blocked/DrainSubmitted`、`recorded=4`。
  这是工作区受控撤除实验，不冒充某历史 SHA 的完整回滚；实验改动已恢复。
- `7a27cb2e9` 加入同步纹理后，在另外两入口已局部修复而同步入口未修的状态下
  **167 / 7**，再次复现 `Blocked/DrainSubmitted`、`recorded=2`。
- 修复全部入口后重新构建：`TestReadbackTrackedGPU` **177/177**；
  `TestFrameSubmission` **1264/1264**；无环境跳过，CTest 退出码 0。

复现命令（仓库根目录，Debug；GPU 用例已注册串行执行和 300 秒进程超时）：

```powershell
cmake --build build --config Debug --target TestReadbackTrackedGPU TestFrameSubmission -- -m
ctest --test-dir build -C Debug -R "^(TestReadbackTrackedGPU|TestFrameSubmission)$" --output-on-failure --timeout 300
```

### 证据边界

故障注入在真实驱动调用之前短路，只模拟对调用者不可判定的结果；本次没有制造
真实 GPU 挂起、设备丢失或部分入队。不能据此声称已经证明所有真实驱动失败场景。
关闭后仍有命令析构的 `reason=frozen` 引擎诊断：隔离状态未被伪装成 token 完成，
对象是在设备静默后清理；“验证层零错误”不等于“引擎日志零错误”。

本次不改变退休表进程级共享、容量满时直接删除、按设备隔离缺失的既有实现，
也没有证明原生 copy 的源资源所有权与用途账本已完整接线；这些仍是范围边界，
不能将本次回读回归通过作为 C03 或整个生命周期重构完成的证据。
