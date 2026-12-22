# Asset.Runtime 共享读盘协议（A04）

## 边界与所有权

- `AssetRequestBroker` 保存请求身份、变体、活跃订阅、代际、任务状态和已复制的结果字节。身份与变体使用完整 `AnsiString`，不再截断。
- `AssetReadService` 是每个 `GraphicsContext` 的 `LoadedFileManager` 对应的 CPU 读盘所有者。世界只持有订阅；任务、底层文件请求和共享结果由服务持有。解析、GPU 创建和发布不属于本包。
- `ModelStreamingSystem` 不再直接向 `LoadedFileManager` 提交模型包，也不再将回调对象挂在请求上。它取得本世界订阅的结果，把字节交给自己的 `ModelStreamingRequest` 后立即归还订阅；主线程解析与建模保持原样。

## 状态规则

| 操作 | 规则 |
|---|---|
| 订阅 | 完整身份与变体相同且已有活跃订阅时加入同一任务，状态为 Pending、Running、Ready 或 Failed 均可观察。没有活跃订阅的任务已回收，不复用。 |
| 完成 | 只接受当前代际且处于 Running 的完成。成功结果复制一份存入任务；零长度由模型读盘适配器视为失败。重复完成与迟到完成被拒绝。 |
| 失败后再订阅 | 加入已失败的同一任务并观察失败，不隐式重试。 |
| 显式重试 | 仅失败任务可重试，推进代际并清除旧结果。下一次 `DispatchPending` 只提交一次；旧代完成不能生效。 |
| 取消 | 只删除该订阅并减少消费者数。最后一个消费者离开时回收任务；若仍在 Pending/Running，返回任务和代际供执行器取消底层请求。已就绪或已失败任务的最后订阅取消只回收条目。 |
| 关闭 | `AssetReadService::Shutdown` 停止新订阅，按订阅撤销任务并请求取消底层请求。`GraphicsContext` 在停止 `LoadedFileManager` 前调用它，在管理器排空回调后才销毁服务。服务不得早于仍可能回调的管理器销毁。 |

## 当前接入范围与后续

- 同一 `GraphicsContext` 上的模型流送系统共享一份 `AssetReadService`。当前 `ModelAssetRegistry` 仍由 `GraphicsContext` 持有，因此同一设备上共享模型资产、不同设备隔离；不同世界的独立可见实例和按图元增量发布仍由 A05/A06/R04 完成。
- 包格式版本以变体传入；当前模型读取使用 `mdl4`。内容哈希／版本字段若后续进入资产身份，必须作为独立键维度传入，不混入设备驻留域。
- 失败模型仍沿用 `ModelAsset` 的终态行为；业务显式重试和部分失败聚合留待 A05，不由本包改变。

## 验证

- `TestAssetRequestBroker`：>383 字节键完整匹配、变体隔离、运行中迟到订阅、失败后订阅不重试、显式重试与旧代迟到、结果共享、最后订阅回收、提交失败。
- `TestAssetReadService`：真实 `LoadedFileManager` 与临时文件；同键双订阅只提交一份任务、变体独立、字节一致、单独取消不影响另一订阅、取消未派发读取后可重新读取、关闭后拒绝新订阅。
- `TestModelStreamingSystem`、`TestModelStreamingRefs`、`TestModelAutoInstantiate`、`TestModelAsset`、`TestModelAssetOwnership` 与 `module_boundary_check` 回归通过；其中前五项为无设备判据，真实 GPU 建模画面尚未在本包重新验证。
