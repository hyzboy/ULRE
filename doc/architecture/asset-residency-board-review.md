# AssetResidencyBoard 接线复审与决策记录（L08）

## 结论摘要

`AssetResidencyBoard` 当前是**未接线的重复状态/测试原型**：生产代码中除 `GraphicsContext::Close()` 无条件 `Clear()` 外没有任何写入或消费调用，也没有跨域身份订阅者。实际资源生命周期和关闭权威分别在 `GeometryAssetRegistry`/`GeometryManager`、`TextureManager`、`MaterialRecipeRegistry`/`MaterialDataBlockRegistry` 及各自的份额、上传队列与凭据退休路径中。建议按“降级或移除”方向收口；本记录只提交证据与方案，不在本包删除代码或建立新的接线，方向变更待确认。

## 生产调用核查（根仓库源码）

| API / 入口 | 生产调用 | 测试或仅声明调用 | 说明 |
|---|---|---|---|
| `AssetResidencyBoard::Subscribe` / `Cancel` | 无 | `src/AssetRuntime/tests/TestAssetResidencyBoard.cpp` | 没有任何管理器或流送系统订阅资产身份。 |
| `BeginUpload` / `CompleteUpload` / `ConfirmRetirement` | 无 | 同上 | 上传完成与退休确认未接入几何/纹理/材质上传或退休凭据。 |
| `GetSlot` / `GetSubscriptionSlot` / `GetSlotCount` / `GetSubscriptionCount` / `GetRetiringCount` | 无 | 同上 | 没有运行时诊断/关闭报告消费者读取槽位状态。 |
| `AssetResidencyBoard::Clear` | `src/Scene/vulkan/GraphicsContext.cpp` 的 `Close()`（约 1431 行） | 无 | 关闭时直接清空 slots/subscriptions；不参与裁决、保留或证据生成。 |
| `GraphicsContext::GetAssetResidencyBoard` | 无 | `src/WorldAssembly/tests/GraphicsContextConsumer.cpp`（仅取成员函数地址） | 不是实际状态消费者。 |
| `GetDeviceCloseAccess().residency` | 无 | `GraphicsContextConsumer.cpp`（仅取 `GetDeviceCloseAccess` 地址） | `SceneDeviceCloseAccess` 中只有指针赋值，没有运行时读取。 |
| `GetAssetReadAccess().residency` | 无 | 仅结构体组装/转发 | 与 `files`/`reads` 不同，没有任何读包消费者取用该槽位。 |
| `AllocateAssetDeviceDomain()` / `GetAssetDeviceDomain()` | 仅 `GraphicsContext::Initialize()` 分配域号（约 648 行） | `GraphicsContextConsumer.cpp` 取 getter 地址 | 域号没有被任何资源管理器作为驻留键使用；域隔离目前只存在于板自身的单元测试协议。 |

复核命令以全仓库 `AssetResidencyBoard`、`GetAssetResidencyBoard`、`GetAssetReadAccess`、`GetDeviceCloseAccess`、`Subscribe`/`BeginUpload`/`CompleteUpload`/`ConfirmRetirement` 搜索为准；结果除上述位置外没有生产消费者。

## 各域实际权威与所有权

- **几何**：`GeometryAssetRegistry` 持有 `GeometryAsset` 状态（Ready/Resident、`BeginRetire`/退休等），`GeometryManager` 与 `BufferManager` 提供 GPU 几何与缓冲；关闭走 `geometry_asset_registry_.Clear()`、`primitive_asset_registry_` 退休检查与凭据退休簿。板不持有几何句柄，也没有份额/借用计数。
- **纹理**：`TextureManager` 拥有 `TextureAsset`/纹理句柄、上传队列与退休；关闭走 `CloseUploadQueueForShutdown`、`RetireTextureAssetOnQuiesce` 等带凭据的路径。板没有纹理句柄，也不接收上传代次。
- **材质**：`MaterialRecipeRegistry` 与 `MaterialDataBlockRegistry` 以消费者份额和 `Clear()` fail-closed 结果为权威，材质异步车道先 `Shutdown(Drain)` 再泵入表；运行期管线/着色器程序还有独立借用与退休账（见 `MaterialRuntimePipelineTable` 与 `ShaderProgramManager`）。板没有配方/数据块句柄或份额通知。
- **设备域**：`GraphicsContext::GetAssetDeviceDomain()` 分配的单调域号未被上述管理器消费；实际跨上下文隔离依赖各管理器自己的句柄/借用/退休身份，关闭由 `GraphicsContext` 及各贡献者协议仲裁。

## `GraphicsContext::Close` 的清空语义

`asset_residency_board_.Clear()` 在关闭流程前段被调用（位于 `asset_read_service_->Shutdown()` 之后、`loaded_file_manager_->Stop()` 与材质车道/配方/几何/纹理收尾之前）。`AssetResidencyBoard::Clear()` 仅 `subscriptions.Clear(); slots.Clear();`：

- 不检查未完成上传、不返回阻塞原因、不保留任何槽位、不产生残留计数；
- 清空时真实几何/纹理/材质/异步读取仍未全部收尾，之后这些域可能继续阻塞关闭或被保活，但板已为空；
- 因此它不能作为关闭诊断或“零驻留”证据；反向删掉该调用也不会影响任何管理器行为。

## 决策建议

**推荐方案（降级或移除，需确认后另包实施）**

1. 从 `GraphicsContext` 移除 `asset_residency_board_` 成员、`GetAssetResidencyBoard()`、`GetAssetReadAccess().residency`、`SceneDeviceCloseAccess.residency` 及 `Close()` 中的无条件 `Clear()` 调用；若确认没有其他消费者，同时清理 `AllocateAssetDeviceDomain()`；同步更新 `GraphicsContextConsumer` 和访问结构文档。
2. 若仍希望保留协议示例用于单元测试，可将 `AssetResidencyBoard` 降级为测试局部的纯数据结构（不进入公开场景上下文/关闭访问）；或直接移除 `AssetResidencyBoard.h/.cpp` 与 `TestAssetResidencyBoard`，由真实管理器测试覆盖身份/代次/退休规则。
3. 不在本轮把它接到第二套生命周期上，也不新增跨域身份总线。

**若未来确实需要跨域身份订阅，最小真实消费者必须同时给出**

- 一个明确的生产调用者（例如几何/纹理/材质管理器在取得身份、上传开始、完成、退休确认时更新账本）；
- 该消费者的持有方式与关闭顺序证明（谁拥有槽位、谁必须确认退休、`GraphicsContext::Close` 中板的清空时点如何与真实资源权威对齐）；
- 现有管理器账本无法提供、必须由跨域订阅补足的查询或证据。当前没有这样的消费者，故不满足保留或接线条件。

## 本轮验证

- `TestAssetResidencyBoard` 运行通过（退出 0，输出 `Asset residency board: PASS`），但仅证明板自身协议，不证明生产接线。
- `TestSceneVulkanContextConsumer` 编译/运行通过（退出 0），仅证明访问头可编译，不证明有运行时消费。
- 以上为静态调用核查与既有定向测试，不改变资源生命周期；全量 CTest/构建矩阵未在本包重跑。
