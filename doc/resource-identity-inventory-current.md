# 统一资源身份与退休接线盘点

本文件记录 `c03-identity-inventory` 的静态盘点结果，用于界定后续
`c03-key-mapping` / `c03-real-use` / `c03-evidence-drain` 的真实缺口。
结论来自当前源码与既有测试，不是新的运行时证明。

## 1. 身份生产

| 资源 | 身份 | 建立点 | 失效点 |
|---|---|---|---|
| buffer 本体 | `BufferObjectHandle`（`BufferObjectTag`） | `BufferOwner` 构造 → `RegisterBufferObjectIdentity`（`src\Vulkan\buffer\BufferObjectRegistry.cpp:88`） | `~BufferOwner` → `ReleaseBufferObjectIdentity`（`src\Vulkan\buffer\BufferOwner.cpp:8`） |
| buffer 交付门 | 同上 | `VulkanDevice::AdmitBufferPayload`（`inc\hgl\vk\VKDevice.h:282`），工厂统一经此出厂 | 无身份即销毁并返回空 |
| 纹理本体 | `TextureObjectHandle`（`TextureObjectTag`） | `TextureManager::RegisterTextureIdentity`（`src\SceneGraph\module\TextureManager.cpp:199`），发布前登记 | `ReleaseTextureIdentity`（`:253`）、管理器关闭 `CloseDomain`（`:140`） |
| 同步规划 | `SyncResourceTag` + `authority_identity` | `SyncResourceRegistry::Register*`（`src\Vulkan\SyncResourceRegistry.cpp:62`） | `ReleaseIdentityDomain`（由 `FramePassScheduler` 析构调用，`src\ecs\support\render\FramePassScheduler.cpp:69`） |

两个本体表都绑定 `AuthorityMode::IdentityOnly`：只发身份，不向活目录登记解析
后端。因此 `ResolveLiveResource<BufferObjectTag/TextureObjectTag>` 恒为空，这是
契约而非缺陷；需要载荷时必须走生产者自己的借用/持有者路径。

`SyncResourceDesc::identity`（规划身份）与 `authority_identity`（生产者本体身份）
**不是同一个值**；`FramePassScheduler` 只把后者发布给覆盖游标
（`src\ecs\support\render\FramePassScheduler.cpp:468`）。仅声明原生 `VkBuffer` 时
`authority_identity` 为空，覆盖游标返回未知，屏障行为不变。

## 2. 身份消费（用途账本）

统一类型是 `graph::ResourceIdentity = hgl::ResourceRef`，准入由
`ValidateResourceIdentity`（`inc\hgl\vk\ResourceIdentity.h`）判定：
空域 / 未定义 kind / 代际 0 一律拒绝，且先校验后改状态。

| 生产路径 | 登记入口 | 身份来源 |
|---|---|---|
| buffer 拷贝上传 | `GpuUploadQueue::DispatchBufferToBuffer`（`src\SceneGraph\module\GpuUploadQueue.cpp:1357`） | `BufferOwner` 本体身份 |
| compute / 间接绘制 | `CullComputeUse.cpp:22`、`PipelineMaterialRenderer.cpp:53` | `BufferOwner` 本体身份 |
| 阴影附件 | `ShadowPassUse.cpp:24` | `TextureObjectHandle`，未登记为空 |
| 离屏 RT 附件 | `VKRenderTargetData.cpp:468/489` | 同上 |
| 交换链附件 | `VKSwapchainRenderTarget.cpp:388/407/473` | 同上 |
| 交换链建议性 buffer | `WorldRenderRunner.cpp:1204` → `MergeAdvisoryBufferLeases` | 同步描述里的 `authority_identity` |

`FrameSubmission`（帧事务）与 `ResourceUseSet`（命令单元）都改用 128 位身份，
`SameResourceIdentity` 是唯一比较口径。旧 `graph::ResourceKey` 已从生产代码移除；
源码守卫在 `src\ecs\tests\TestResourceIdentityUnification.cpp:312`。

## 3. 退休与完成证据

| 路径 | 收敛权威 | 说明 |
|---|---|---|
| 离屏 RT / 交换链 | `FrameSubmission::PrepareSubmit/CommitSubmitted` + `BeginRetire/QueryRetireGate/ConfirmPayloadReleased` | 关闭期还会在证明后 `ConfirmUseReset`（`VKRenderTargetData.cpp:607`） |
| buffer 上传 / compute | `ResourceUseSet::PrepareSubmit/Commit/ReportCompletion` | 上传任务在 `ReportBufferTaskCompletion` 中按真实 token 结算（`GpuUploadQueue.cpp:1574`） |
| 测试/未来多命令合并 | `UseSetSubmitGroup`（`src\Vulkan\VKResourceUseSet.cpp:1743`） | 生产提交点使用情况需按路径核对 |

按契约文档 `doc\resource-identity-contract.md`，`ResourceUseSet::BindTransaction`
与 `ResourceUseEvidence` 当前**不是**生产权威，也不得同时作为第二权威。

## 4. 已核实的缺口

1. **账本不持有载荷，也不查询载荷存活。** `VKResourceUseSet` 与
   `VKFrameSubmission` 中没有任何 `IsAlive` / `ResolveLiveResource` 调用；
   它们只保存 128 位身份与提交证据。因此在途用途能否阻止 `BufferOwner` /
   `Texture` 被销毁，完全取决于生产者是否等到完成回调。
   - `~BufferOwner` 无条件释放身份；`ReleaseSlotGuaranteed` 只对槽表**借用**
     推迟，而用途账本不创建槽表借用。
   - `TextureManager::ReleaseTextureIdentity` 同理。
   这意味着「身份唯一」已经解决，但「在途用途 → 物理销毁许可」在 buffer /
   texture 本体路径上尚未被系统证明。`c03-key-mapping` 必须先给出结论：是补充
   可验证的销毁门，还是明确并测试「生产者等完成回调」的所有权契约。
2. **命令单元用途与帧事务是两条独立收敛路径。** 上传/compute 不隶属于渲染帧，
   因此不能用 `BindUseTransaction` 补齐；需要分别证明各自的关闭收敛。
3. **仅原生 `VkBuffer` 的声明保持覆盖未知。** 这类资源有屏障但无建议性覆盖，
   不能伪造身份；是否迁移取决于其生产者能否取得本体句柄。
4. **`IdentityOnly` 域不可反查。** 任何依赖活目录来断言「资源仍活着」的审计
   对本体句柄都会得到不可解析，应按此契约解释，而不是当作泄漏或失效。

## 5. 后续任务边界

- `c03-key-mapping`：定义本体身份与 `BufferTag`/`TextureAssetTag` 托管句柄的
  关联方式（明确是生产者查询还是借用路径），并解决第 4.1 条的在途销毁门或
  所有权契约；不重建旧键、不要求不同粒度句柄数值相等。
- `c03-real-use`：选择一条真实路径贯通录制、提交、放弃、完成与关闭，
  证明第 4.1 条结论在该路径上成立。
- `c03-evidence-drain`：汇总多队列与无帧关闭，禁止用整队列取消代替逐资源收敛。
