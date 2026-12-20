# R6-F 版本组登记准入与候选资格矩阵

状态：**旧未认证合组入口已封堵；复合资源版本试点尚未放行**。本文件记录
`r6-group-contract`、`r6-group-holds`、`r6-range-block`、`r6-version-groups`
与 F0/F1/F2 修订后的边界；旧「合组已可用于生产」的结论不再成立。

## 1. 已确认的安全边界

- `ResourceVersionGroup::Seal` 只校验本地清单（非空、无重复、无自引用），
  不能证明所有权、全局唯一或成员独占。
- `ResourceUseSet::AddGroupUse` 与 `ResourceVersionGroup::Hold` 已改为在任何
  槽位/事务/索引副作用之前返回 `Rejected / version-group-unauthenticated`，
  并清空输出租约。Seal 成功、同一集合、无索引、成员无索引均不是豁免。
- 普通 `AddUse` 仍逐项登记、逐项闭入与查询；Range/Block 保持双身份双登记。
- 运行时失败禁止从复合模式降级为逐项模式；模式只能在版本发布前确定。

## 2. 候选资格矩阵（f2-matrix）

「一起销毁」不等于「同生共退」：前者只说明 Close/Shutdown 会遍历同一批资源，
后者还要求成员在发布后不可独立释放、重绑、覆写或换绑所有者，且非托管内存
没有逃逸到其他所有者。

| 候选 | 是否一起销毁 | 是否满足同生共退 | 关键 blocker / 边界 | 结论 |
| :-- | :-- | :-- | :-- | :-- |
| `DynamicMeshRenderPipeline::Version` | 是：五成员由版本共同 Close/Forget/Destroy | **待证明（f2-ownership）** | 版本含 `position_vab/color_vab/ibo/command_buffer/task_buffer`；共享 `draw_count_buffer_` 与行号不得并入。需证明 BufferOwner 独占、上传完成、无裸地址/业务层独立管理权逃逸、`*slot = version` 不发生浅复制双回收、回池换代不发旧凭据 | 唯一试点候选，未通过证明不得接入 |
| `GPUCullSystem` 输出（`CullOutput`） | 是：`Shutdown()` 统一 `retire_buffer` 循环 | 否（按阶段/帧槽复用） | 输出按 Early/Late、主/阴影、历史与帧槽划分；同一物理/逻辑输出在帧槽间复用，版本边界不是单一线性寿命。R5 又使空结果按代际发布、meshlet 链按需跳过 | 不迁移；仅评估 |
| `InstanceRenderPipeline` 材质/实例页（`FrameInstanceMaterialPage`） | 是：批次重建/关闭遍历释放 | 否（按需页与帧槽） | `material_rows_slots` 按 pass kind 按需生成并复用；存在 `WriteDeviceBuffer` 按需写入、批次纹理份额与帧槽重绑定；R5 `PassRequiresMaterialRows` 只决定是否生成 | 不迁移；仅评估 |
| `BufferRangePool` Range/Block | 底层 Block 最后销毁 | 否（Range 可独立退休） | 同一 Block 可被多个 Range 复用；RangeA 释放后 RangeB 仍可独立绑定，Block 必须等全部 Range 收敛后才销毁；每次绑定同时登记 Range 与 Block 两个身份 | 保持双身份双登记，不可合组 |

## 3. Range / Block 独立证明（保留）

`BufferRangePool` 保持 Range 逻辑身份 + Block 物理身份双登记（见
`src/Vulkan/buffer/BufferRangePool.cpp`），`TestBufferRangePoolGPU` 覆盖：

- 同 Block 两个 Range 共享同一物理身份、但逻辑 Range 身份不同；
- 非对齐子范围、零长度、越界起点、超长尺寸的 BDA/描述符绑定全部拒绝且不写出地址；
- Range 关闭准入后立即拒绝新 BDA/描述符绑定；
- RangeA 退休并回收后，同 Block 内 RangeB 仍可独立绑定且描述符偏移正确；
- RangeA 释放与 RangeB 复用不重建 Block（`block_creations==1`）；
- 全部子范围关闭且用途收敛后范围表清空；随后 `Shutdown(false)` 在**不依赖
  `proof_all=true`** 的情况下按用途证据成功关闭并销毁底层 Block。

## 4. F0/F1 反例与回归

F0 在当前旧入口上实测并记录了以下问题：

- 成员已声明完整覆盖、仅由组持有：`Query(成员)` 为 `Empty`，真实
  `BufferManager` 静默泵动销毁成员 A（`TestBufferC03Evidence` F0 断言失败）；
- 同组键不同成员清单可在两个集合分别登记成功；成员已有完整覆盖或独立用途时
  仍可建立组持有；组持有阻止成员独立释放但身份查询看不到组；
- 同事务不同 holder 下，组键 G 写与成员 A 读双向均未被判冲突
  （`TestFrameSubmission` F0 断言失败）。

F1 后的回归固定为：

- `TestResourceVersionGroup`：未认证 `Hold`/`AddGroupUse` 在无索引、有索引/事务、
  参数不完整时均拒绝，租约/槽位/组保护/索引/事务引用零残留；普通 `AddUse`、
  闭入拒绝、独立释放、覆盖回收与普通 secondary 合并保持原语义；
- `TestBufferC03Evidence`：旧组拒绝后，普通缓冲按既有证据规则退休且恰好销毁一次；
- `TestFrameSubmission`：未认证合组拒绝且普通同键 Read∩Read/读写拒绝对照不变。

旧的「16 成员合组收益」断言已移除：入口被拒后不存在可计入的生产收益，
100% 安全性来自未开放该路径，而不是性能门槛。

## 5. 后续准入条件

只有 F2 所有权证明、F3 管理侧真实版本身份与权限、F4 生命周期核心、F5 状态/
故障/并发验证全部通过，才允许在 F6 为 DynamicMesh 接入唯一受控试点。试点需在
发布前选定模式，Proof 不足时保持逐项默认并记录阻塞，不得放宽标准。