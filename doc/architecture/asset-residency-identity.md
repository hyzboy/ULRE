# 资产驻留域与内容身份

- `GraphicsContext` 的资产驻留域由 `AllocateAssetDeviceDomain()` 发放单调、永不复用的进程域 ID，不再把 `this` 地址转为域号；同址重建上下文不会继承旧驻留槽。
- `AssetResidencyBoard` 订阅键区分设备域、资源种类、完整 identity、variant、**format_version** 与 content_version；任一维度不同都不会共享槽位。
- 上传代次 `upload_generation` 按槽单调递增；旧代 `CompleteUpload` 被拒绝。账本不再模拟 CPU/GPU 驻留或自行驱逐；最后订阅取消时，未提交槽直接移除，上传中或已驻留槽保留为待确认关联，必须由原管理侧携正确上传代次调用 `ConfirmRetirement` 才释放。
- 槽 ID/订阅 ID 永不复用；重复取消订阅幂等，旧上传代次与未知完成报告都不会写回或释放当前槽。

回归证据：`TestAssetResidencyBoard` 覆盖格式/版本/设备/种类/variant 隔离、非法格式拒绝、重复取消、旧上传代次/错误代次确认拒绝及设备域单调分配。
