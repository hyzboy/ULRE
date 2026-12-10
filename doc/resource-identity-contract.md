# 资源身份契约（Vulkan 用途账本）

本文记录 `hgl/vk/ResourceIdentity.h` 落地后的**现行**契约。历史分析与交接记录见
`doc/resource-identity-unification-handoff.md`（不改写）。

## 1. 唯一身份类型

资源身份是 `hgl::ResourceRef`（128 位）：

- 高位字：注册域（进程内唯一，永不复用；设备/上下文重建得到新域）；
- 低位字：8 位 kind + 24 位槽位索引 + 32 位槽位代际。

强类型来源：`ResourceHandle<Tag>::Make(domain, {index, generation})`，
再经 `MakeResourceIdentity()` / `ResourceRef::Of()` 转为账本身份。
**不得**由两个整数随手拼出身份，也**不得**用截断或哈希把 128 位压回旧键。

## 2. 分层判定（不可混用）

| 判定 | 含义 | 谁能用 |
|---|---|---|
| `IsValid()` | 域非零 | 仅「像某个域里的东西」 |
| `IsStructureValid()` / `IsUsableResourceIdentity()` | 域非零 + kind 已定义 + 代际非零 | 账本准入下限 |
| 存活 / 可借用 / 准入开放 | 注册表与生命周期机制 | 只由注册表回答 |
| 销毁权 | 管理侧 | 业务层不得直接或间接销毁 |

结构有效**不等于**资源还活着，更不等于可以销毁它。

## 3. 生产者：身份必须在首次用途前建立

| 资源 | 身份来源 | 建立点 | 未登记时 |
|---|---|---|---|
| buffer | `BufferObjectHandle`（`BufferObjectTag` 域） | `BufferOwner` 构造（`BufferObjectRegistry`） | 无效句柄 ⇒ 账本拒绝 |
| 纹理 / 附件 | `TextureObjectHandle`（`TextureObjectTag` 域） | `TextureManager::Add`（唯一创建入口） | 空身份 ⇒ 账本拒绝 |
| 同步规划 buffer | 生产者给的 `authority_identity`；规划身份 `Identity` 仅用于 barrier/trace | `SyncResourceRegistry::Register*` + `BindIdentityDomain` | `authority_identity` 为空 ⇒ 覆盖游标未知 |
| 资产 / 托管访问句柄 | `TextureAssetTag` / `BufferTag` 槽表 | 资产表 / `CommitBufferRegistration` | 与上面是**不同职责**，不得互相冒充 |

**buffer 身份收敛的现状（按来源区分，不得一概而论）**：

- 经 `DeviceBuffer` 的声明（`UseBufferGroup` / `DeclareShadowBuffer` /
  `DeclareShadowBufferRead`）会把 `BufferOwner` 的本体身份沿声明传进
  `SyncResourceRegistry`，写入 `SyncResourceDesc::authority_identity`；覆盖游标
  （`GetBufferUseIdentity`）只返回这一份身份，因此同一 buffer 在用途账本与调度器
  覆盖口径里是**同一个** 128 位身份。
- 只持有原生 `VkBuffer` 的声明（例如 `IndirectMeshTaskBuffer` 这类非
  `DeviceBuffer` 资源）无法取得本体身份：`authority_identity` 保持空，游标返回
  未知，调用方记为「覆盖未知」。**保留屏障行为不变**，只是不计入建议性覆盖。
  此时**不得**用同步规划身份（`desc.identity`）顶替。
- 同步规划身份 `desc.identity`（`SyncResourceTag` 域）仍用于 barrier/trace 的
  规划语义，与账本本体身份并存但**不是同一权威**。

`TextureAsset` 句柄回答「材质引用了哪份资产」，可跨附件重建保留；
`TextureObjectHandle` 回答「这块图像分配是谁」，随重建换代。二者粒度与寿命不同。

`BufferTag` 托管句柄回答「怎么安全借用/释放这份分配」，`BufferObjectHandle`
回答「这份分配是谁」；设备工厂直接创建的 staging/回读缓冲同样有本体身份。

## 3.1 本体注册表的并发、发布与释放

- **并发**：`BufferObjectRegistry` 是进程级设施，登记与释放都在同一把互斥锁内完成
  域初始化、槽位登记与释放（`IdentityOnly` 域，不向活目录暴露解析后端，因此没有
  跨线程槽位读）。`TextureManager` 的本体槽表归管理器所有，遵守渲染线程单写契约。
- **发布**：`TextureManager::Add` 先登记身份，成功后才写入集合 / ID 映射 / 设备
  台账；登记失败返回负值，创建入口不发布纹理并交回 GPU 资源所有权。buffer 工厂
  统一经 `VulkanDevice::AdmitBufferPayload` 出厂：无本体身份的载荷被销毁并返回
  `nullptr`，不会交付给调用方。
- **释放**：身份释放走 `ReleaseSlotGuaranteed`（不分配内存）。空闲表收不下时封存
  槽位，而不是把身份回滚成存活 —— 避免「载荷已销毁、身份仍 Alive」的悬空槽位；
  仍有借用时返回 `DeferredUses`，调用方必须保留载荷。失败与推迟都计入
  `BufferObjectRegistryStats`。
- **域生命周期**：`FramePassScheduler` 析构时先撤销 trace 绑定，再
  `SyncResourceRegistry::ReleaseIdentityDomain()` 关闭其同步身份域；域名录条目
  因此可回收，反复创建/销毁调度器不会耗尽 4096 条目录项。

## 4. 账本纪律

- `FrameSubmission`（帧事务）与 `ResourceUseSet`（命令单元）保持各自状态机；
  统一键不等于合并状态机。
- 比较一律走 `SameResourceIdentity`（完整 128 位）。
- 拒绝发生在**任何状态改动之前**：
  - `identity-empty`（无域）
  - `identity-kind-undefined`
  - `identity-generation-zero`
- 主身份与全部依赖项都做同一校验；被拒请求不占用途槽、不占引用槽。
- `FrameDiag::identity` 只是诊断标量（低位字），不是身份，任何比较都不得用它。

## 5. 生产闭环证据

身份只是前提；能否回收由完成证据决定。当前生产闭环由两条既有机制承担：

| 路径 | 证据来源 | 收敛判据 |
|---|---|---|
| 命令单元（上传 / compute / 间接绘制） | `DeviceQueue::SubmitDetailed` → `UseSetSubmitGroup::Commit(token)` 绑定真实 token | `ResourceUseSet` 的每条提交都被证明完成后才释放用途 |
| 渲染目标帧事务 | `FrameSubmission::PrepareSubmit/CommitSubmitted(token)` + 依赖项逐条证明 | `QueryRetireGate` 要求全部依赖完成；`AddConsumer` 记录多队列消费者 |

因此以下两个设施**当前生产不使用**，且不得被当成第二权威：

- `ResourceUseSet::BindTransaction`（`BindUseTransaction`）：把用途租约镜像进帧事务。
  当前上传/compute 命令缓冲是独立的提交车道，不隶属于某个渲染帧事务，绑定没有语义
  基础；一旦启用必须与事务同锁域，禁止两侧各自宣称成功。
- `ResourceUseEvidence`：跨队列证据汇合器。当前多队列收敛由 `FrameSubmission` 的
  依赖表承担，二者不可同时作为权威。

## 6. 已验证的边界

- 两个独立 `SyncResourceRegistry` 的同号描述不再互相冒充（回归：
  `TestResourceIdentityUnification`）。
- 只差域的两条身份可在同一事务各自取得写引用（旧双字段键会误判独占冲突）。
- 未登记纹理的用途被 `identity-empty` 拒绝，不退回进程计数器。
- 同槽复用换代际，旧身份不命中新占用者。
