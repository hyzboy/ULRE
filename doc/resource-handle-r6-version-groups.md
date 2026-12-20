# R6 版本组登记粒度优化与 Range/Block 证明

状态：**通过（CPU 契约 + 真机 Range/Block）**。本节点完成 `r6-group-contract`、
`r6-group-holds`、`r6-range-block`、`r6-version-groups` 四项证据。

## 1. 可分组资源契约（r6-group-contract）

新增纯 CPU 生产契约 `inc/hgl/vk/ResourceVersionGroup.h`：

- `GetVersionGroupContract(VersionGroupKind)` 数据化固定三类可分组资源的属性：
  `same_lifetime=true`、`members_independently_releasable=false`、
  `members_independently_rebindable=false`、`members_overwritable_while_held=false`，
  并附带各自生产证明锚点。
- `ResourceVersionGroup::Seal` 密封组身份 + 成员身份/角色清单：空组、空成员、
  无效成员、自引用（成员==组）、重复成员、成员数为 0、重复 Seal 一律拒绝；
  密封后清单不可修改/换绑。

| 分组 | 成员/同生共退生产锚点 | 不可独立释放/换绑证明 |
| :-- | :-- | :-- |
| `CullOutput` | `GPUCullSystem::CreateOutputBuffers()` 统一创建全部剔除输出；`GPUCullSystem::Shutdown()` 通过同一 `retire_buffer` 循环整体退休（无逐成员释放 API） | 成员句柄不暴露独立退休入口；载荷绑定为一次性 |
| `ImmutableGeometry` | `DynamicMeshRenderPipeline::Version` 同持 `position_vab/color_vab/ibo/command_buffer/task_buffer`；`CloseVersionUseAdmission` / `ForgetVersionIdentities` / `DestroyVersionResources` 全部成员整体迭代 | 版本对象独占成员，整体关闭/遗忘/销毁；`BufferOwner::BindHandle` / `BindObjectHandle` 拒绝换值重绑 |
| `FrameInstanceMaterialPage` | `InstanceRenderPipeline` 按帧绑定代际持有 `material_rows_slots` 等实例/材质页；R5 `PassRequiresMaterialRows` 只决定是否需要生成/登记材质行 | 页按帧来源整体替换/退休；成员无独立释放/换绑入口 |

## 2. 活动持有阻止成员释放/换绑（r6-group-holds）

生产变更：

- `ResourceUseSet::AddGroupUse(group_key, usage, members[], count, out_lease)`：
  仅组键生成**一个**用途槽与**一条**索引登记；成员身份进入集合内组保护表。
- `ResourceUseSet::ReleaseUse` 在成员仍受活动组保护时返回
  `Rejected / group-held`，不改动成员用途或活跃计数；组释放 / reset / discard
  时保护随槽位清除，成员恢复可释放。
- 组键冲突/参数错误均显式拒绝且不留状态：`group-members-empty`、
  `group-member-self`、`group-member-duplicate`、`group-members-mismatch`、
  `group-key-conflict`、`version-group-not-sealed`。
- 换绑阻止由两层共同证明：组持有期间 `ResourceVersionGroup::CanRebindMember`
  返回 false；生产载荷 `BufferOwner::BindHandle` / `BindObjectHandle` 对异值重绑
  直接拒绝（BO-17/BO-22，`TestBufferHandleLifecycle` 既有覆盖）。

执行测试 `TestResourceVersionGroup`（133 项全部通过）覆盖：

- 契约表三类属性与生产源码锚点可读；
- 密封负例与密封后不可变；
- 独立成员用途 + 活动组持有：成员释放返回 `group-held`、成员/换绑阻止生效、
  重复同清单持有幂等 `Already` 且返回同一租约、异清单/非组持有冲突拒绝；
- 组释放后成员恢复可释放/可换绑；discard 清除组保护；
- 索引查询：持有期间 `Pending`（录制中持有者可见），discard 后 `Empty`。

## 3. Range / Block 独立证明（r6-range-block）

`BufferRangePool` 保持 Range 逻辑身份 + Block 物理身份双登记（见
`src/Vulkan/buffer/BufferRangePool.cpp`），`TestBufferRangePoolGPU`（真机 Release
硬件运行，通过）在既有用例上新增/强化：

- 同 Block 两个 Range 共享同一物理身份、但逻辑 Range 身份不同；
- 非对齐子范围、零长度、越界起点、超长尺寸的 BDA/描述符绑定全部拒绝且不写出地址；
- Range 关闭准入后立即拒绝新 BDA/描述符绑定；
- RangeA 退休并回收后，同 Block 内 RangeB 仍可独立绑定且描述符偏移正确；
- RangeA 释放与 RangeB 复用不重建 Block（`block_creations==1`）；
- 全部子范围关闭且用途收敛后范围表清空；随后 `Shutdown(false)` 在**不依赖
  `proof_all=true`** 的情况下按用途证据成功关闭并销毁底层 Block。

结论：Range 子范围可独立闭入/释放，底层存储仅在全部子范围用途证明收敛后释放；
由于每次绑定同时登记 Range 与 Block 两个身份，该设施不能靠简单合组自动减少槽位，
需按上述独立证明处理。

## 4. 收益数据（r6-version-groups，数据驱动）

`TestResourceVersionGroup` 实测输出（`members=16`，同一 CPU/Release 构建）：

```
[R6-BENEFIT] members=16
  independent{slots=16, entries=16, register_calls=16, retire_query_ops=48}
  grouped    {slots=1,  entries=1,  register_calls=1,  retire_query_ops=3}
  slot_reduction=15
[R6-BENEFIT] timing iterations=512 members=16
  independent_us=1944 grouped_us=385 saved_us=1559
```

- 用途槽：16 → 1（-93.75%）；设备索引项：16 → 1；索引登记调用：16 → 1；
  闭入/查询退休操作：48 → 3。
- CPU 计时（512 轮、16 成员、单进程 Release）1944 µs → 385 µs（约 5.0×），
  仅作量级参考，不作为脆弱断言；所有计数收益有严格断言。

## 5. 复跑命令与结果

```powershell
cmake --build .\build --config Release --target TestResourceVersionGroup TestUseEvidenceCore TestBufferRangePoolGPU TestFrameSubmission TestProductionTokenContract TestCrossResourceFaultInjection TestBufferLifecycleAdmission TestBufferC03Evidence -- /m:4 /nr:false /v:minimal
ctest --test-dir .\build -C Release -R "^(TestResourceVersionGroup|TestUseEvidenceCore|TestFrameSubmission|TestProductionTokenContract|TestCrossResourceFaultInjection|TestBufferLifecycleAdmission|TestBufferC03Evidence|TestBufferRangePoolGPU)$" --timeout 180 --no-tests=error --output-on-failure
```

实际结果：8/8 通过（Release；`TestBufferRangePoolGPU` 真机通过，未跳过）。

## 6. 限制与后续

- `ResourceVersionGroup` / `ResourceUseSet::AddGroupUse` 已作为生产契约提供并有可执行
  证据，但本次未把现有生产调用点（`GPUCullSystem` / `DynamicMeshRenderPipeline` /
  `InstanceRenderPipeline` 的逐成员 `AddUse`）迁移到合组入口；迁移须逐个调用点确认
  消费/覆盖/闭入语义后单独实施，避免把不满足同生共退条件的成员误合组。
- 本次收益数据来自契约层直接测量，不代表已迁移生产路径的帧时间。
- 未运行 R7 全链路验收；未改动 `src/Tools/TexConv` 或 SQL。
