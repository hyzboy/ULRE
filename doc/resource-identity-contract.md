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
| 同步规划 buffer | `SyncResourceTag` 身份（每注册表实例一个域） | `SyncResourceRegistry::Register*` + `BindIdentityDomain` | `desc.identity` 为空 ⇒ 游标失败 |
| 资产 / 托管访问句柄 | `TextureAssetTag` / `BufferTag` 槽表 | 资产表 / `CommitBufferRegistration` | 与上面是**不同职责**，不得互相冒充 |

**已知未收敛点（必须记录，不得当作已完成）**：`FramePassScheduler` 只持有原生
`VkBuffer` 数值，拿不到 `BufferOwner` 的对象身份，因此同步规划的身份
（`SyncResourceTag`）与用途账本的对象身份（`BufferObjectTag`）对同一 buffer 仍是
两个身份。两者当前只影响**建议性覆盖记账**（交换链 tx 的 advisory 合并），
不决定该 buffer 是否可销毁（销毁走凭据退休簿的真实提交 token）。真正的收敛需要
把生产者身份沿 `UseBufferGroup` 传进同步登记；在此之前不得声称「同一 buffer 只有
一个身份」。

`TextureAsset` 句柄回答「材质引用了哪份资产」，可跨附件重建保留；
`TextureObjectHandle` 回答「这块图像分配是谁」，随重建换代。二者粒度与寿命不同。

`BufferTag` 托管句柄回答「怎么安全借用/释放这份分配」，`BufferObjectHandle`
回答「这份分配是谁」；设备工厂直接创建的 staging/回读缓冲同样有本体身份。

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
