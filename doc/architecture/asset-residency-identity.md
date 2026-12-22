# 资产驻留域与内容身份

- `GraphicsContext` 的资产驻留域由 `AllocateAssetDeviceDomain()` 发放单调、永不复用的进程域 ID，不再把 `this` 地址转为域号；同址重建上下文不会继承旧驻留槽。
- `AssetResidencyBoard` 订阅键区分设备域、资源种类、完整 identity、variant、**format_version** 与 content_version；任一维度不同都不会共享槽位。
- 上传代次 `upload_generation` 按槽单调递增；旧代 `CompleteUpload` 被拒绝，取消中的上传保留 `Retiring` 直至完成证据确认。
- 槽 ID/订阅 ID 永不复用，取消最后一个订阅并释放槽后新的订阅仍获得新 ID。

回归证据：`TestAssetResidencyBoard` 覆盖格式/版本/设备/种类/variant 隔离、非法格式拒绝、旧上传代次拒绝、完成证据退休及设备域单调分配。
