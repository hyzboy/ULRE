# Scene.Vulkan 窄读包与设备域视图

`SceneAssetReadAccess` 是 `GraphicsContext` 现有读包/设备域对象的非拥有窄视图，只声明 `LoadedFileManager*`、`AssetReadService*`、设备域 ID 与 `AssetResidencyBoard*`，不依赖 ECS，也不创建第二套 IO 所有者或服务。`GraphicsContext` 原有的 `GetLoadedFileManager`、`GetAssetReadService`、`GetAssetDeviceDomain`、`GetAssetResidencyBoard` 单方面转发到该视图，旧调用点保持兼容；新消费者可直接取用窄视图。

回归证据：`TestSceneVulkanContextConsumer` 仅链接 `ULRE.Scene.Vulkan`，验证窄视图与旧入口均可独立取用；模块边界检查通过。
