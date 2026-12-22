# 多世界模型读包共享

- `ModelStreamingSystem` 首个世界进入 `Unloaded` 时创建共享读任务；资产已处于 `Loading` 时，后续世界通过 `EnsureStream` 加入同一身份/变体的在途任务，只增加自己的订阅份额，不推进请求代次或重施写状态。
- 世界退出只撤销自己的订阅；`AssetReadService` 在仍有订阅时保留任务和底层读盘，最后一个订阅离开才取消并回收。
- `AssetReadService::GetStats()` 提供真实的底层提交/完成/失败/取消计数，供双世界观测；请求调度策略与 broker 语义不变。

回归证据：`TestModelStreamingSystem` 的 `TestTwoProductionWorldsShareRead` 用同一 `LoadedFileManager` 和两个生产 `ModelStreamingSystem` 覆盖共享单次读包、首个世界退订后另一世界继续、最后退订取消及任务回收；`TestAssetReadService` 与 `TestModelStreamingRefs` 保持通过。
