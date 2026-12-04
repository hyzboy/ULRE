# 原 13 个提交的复核记录（rh0-reaudit）

复核范围：`54af7e5613364e4959c1243428e932863599403e..65e8f4a4f3b0ec4f8ff436eae7762990beaf736b`。

结论：**13 个提交均有真实代码或文档产出，但没有一项达到原计划 §4.2 的完整验收。**
历史提交保留、不回滚；`done` 状态在 SQL 中已重开。下表区分「已确认满足」、
「部分满足」、「未满足」三类，并给出反例与承接任务。表中结论来自源码与测试
代码审查；**未做运行时复现**，除非明确标注「已复现」。

复核方式：逐提交读取 diff，回到当前源码核对实际语义，再与其原验收条目对照。
不采信提交信息与旧交接文档的完成声明。

## 1. 总表

| 原任务 | 提交 | 原验收要点 | 结论 | 关键证据 |
| :--- | :--- | :--- | :--- | :--- |
| rh0-inventory | `d076e1e7a` | 资源→拥有者→所有持有点→全部释放入口→使用队列→测试的矩阵 | 部分 | 矩阵有「文件/字段/分类/拥有者/问题」五列，覆盖组件、批处理、支撑层、资产、图模块、GPU 行池；但**没有逐资源的释放入口列、使用队列列和测试列**，Level/环境/字体/Buffer 只在正文散见 |
| rh0-baseline | `9540aff46` | 显式重建后有界执行，记录 flags/SKIP/失败原文/命令 | 部分 | `doc/resource-handle-baseline.md` 只有 `ctest` 命令与结果，**没有任何 `cmake --build` 或时间戳**；不能证明运行的是当前源码构建产物 |
| rh0-reconcile | `2b5f78d58` | 更正旧完成声明、64 位契约与机制/生产证据边界 | 满足（文档层） | 已在 `doc/resource-handle-migration-plan.md` 顶部作废旧 64 位契约与「全部完成」结论，补充缺陷条目；历史提交记录保留 |
| rh1-domain | `21067a612` | 同类型两表/不同 context/world/地址重用均有不同 domain；0/耗尽拒绝；失败不消耗身份；域不复制 | 部分 | 域 ID 低 32 位序数 + 高 32 位实例序号，同表/不同表可区分；`ResourceDomainInfo` 只有 `id/kind/state/device_generation`，**无 context/world 身份**；固定 4096 条墓碑终生不回收 |
| rh1-handle128 | `fdd9b8439` | 128 位布局；删除旧 64 位入口与手写 hash；size/端序/kind/越界/全零/跨域测试 | 部分 | 布局与 16 字节断言成立，手写 hash 已换 HGL FNV1a；但 `IsValid()` 只排除 `Invalid/Count`，**未知 kind 值仍通过**，且不拒绝 `generation==0`；三参 `Make` 与旧签名参数个数相同、语义改变，属于静默语义变更而非「新旧接口不混用」 |
| rh1-device-resolve | `c4df7783e` | 完整 uint64 代际；高位不同/同设备多 context/CPU-only/旧设备句柄均拒绝；解析不先访问已死 owner | 未满足 | `ResolveSlot` 只查域 `IsAlive`，**完全不比较设备代际**；`TestDeviceGenerationIsFull64` 只读回数值，从未验证「高位不同即拒绝」；解析入口是槽表成员函数，仍然通过可能已析构的对象指针进入 |
| rh1-slot-exhaustion | `0354790f9` | 降低阈值触发耗尽；封存不回绕；扩容不悬空控制块；Release/InvalidateAll/重复清理对账；容器失败保持原状态 | 部分 | 阈值缩小与封存可测；但槽数组是 `ValueArray<Slot>`，扩容会搬迁全部槽位，**没有独立稳定控制块**；`free_indices.Add`、`pending_released.Add` 返回值未处理，容器失败时会丢空闲槽或丢载荷；无容器分配失败注入 |
| rh1-codec-hash | `5e3f44518` | 128 位全参与 hash/比较；32 位 hex 往返；拒绝错误长度/非法字符/旧 64 位/数值 JSON；不可当持久 URI | 满足 | `Encode/Decode` 固定 32 字符小写 hex，高字在前；拒绝 16 字符、非法字符、kind 失配；H2/H5/H7 覆盖往返、跨类型与 URI 形状 |
| rh1-domain-close | `8f44c3514` | owner 销毁后旧 handle 可安全判失效；同址不串用；**仍有借用时关闭 Blocked**；无借用时控制状态收敛 | 未满足 | `CloseDomain()` 直接 `InvalidateAll()` + `BeginClose` + `MarkClosed`，**没有借用检查，也不返回 Blocked**；`TestOwnerDestructionClosesDomain` 实际调用仍存活的 `map.CloseDomain()`，并未销毁 owner，见 `TestResourceDomainResolve.cpp:107-125` |
| rh2-borrow | `35b9b17d1` | 正常/失效/Closing 借用；跨逻辑失效保活；移动/析构恰好一次；禁止长期裸 Resolve 逃逸；失败附原因 | 未满足 | `ResourceBorrow` 保存裸 `Map*`（`ResourceBorrow.h:37`），析构经 `map->ReturnBorrow()`（`:103`）归还，表先销毁即 UAF；`Resolve/Get` 仍公开返回长期裸指针；借用失败只有 `nullptr`，无原因；测试未覆盖 Closing 与 owner 先销毁 |
| rh2-dependencies | `6bcf568e7` | 多父共享/解绑/重复边/跨域跨设备拒绝/环拒绝；父依赖存在时卸载 Blocked 且身份不变，解除后可重试 | 未满足 | `DependentExists` 只查 `GetResourceDomainRegistry().IsAlive(ref.high)`（`ResourceDependencyGraph.h:329-331`），**不验证具体槽位/代际存活**，任意伪造句柄只要域活即可入图；无跨设备/world 策略；**未接任何卸载准入**；`edges.Add` 失败未处理 |
| rh2-retire-transaction | `d8c64f423` | 预留失败/依赖阻塞时 handle 仍有效；受理后恰好转移所有权；NoUses 无需 token；幂等、统计无半次更新、取消策略明确 | 未满足 | 顺序改为先 `Enqueue` 后 `Release`，但 `Release` 遇借用时返回 `nullptr`（`GenerationalSlotMap.h:452`）而环在 `ResourceRetirementRing.h:132` 判 `!= payload` 失败：**已入队、已失效、却报告 false**；同时队列可因 GPU Complete 销毁 CPU 仍有借用的载荷；无依赖检查、无 NoUses 分支、无取消；`TestQueueRejectionKeepsHandle` 实际再次用无效 token，未测真正的队列拒收（`TestRetirementTransaction.cpp:158-172`） |
| rh2-retirement-pump | `65e8f4a4f` | 混合来源逐个销毁、回调再入队/递归 Pump/Drain 可预测；无迭代失效；未知保留；关闭转交不丢所有权；不串账 | 部分 | 已加 `owner_filter`、`pumping` 重入标记与 `Drain` guard；但来源键是 `this` 裸地址，环析构后同址重建会串账；`Pump` 在空表时不检查重入就提前返回；回调抛异常时 `pumping` 不复位；无关闭转交语义验证 |

## 2. 跨任务缺陷

1. **前置被越过**：`rh2-retire-transaction`、`rh2-retirement-pump` 标记 done 时，
   `rh2-registry-commit`、`rh2-release-context` 仍为 pending。依赖只是记录，没有
   成为执行门禁，这是完成判定失真的直接原因。
2. **验收被弱化**：两处「同名不同实」的测试（owner 销毁、队列拒收）都以更弱的
   场景通过，掩盖了目标语义未实现。测试条数与「100% passed」不能作为完成证据。
3. **机制叠加未做组合验证**：借用、退休、关闭分别在单测中通过，但三者的交叉
   状态机从未被测试，导致 `Borrow + Retire` 的所有权冲突留在主干上。
4. **失败路径普遍未处理**：`free_indices.Add`、`pending_released.Add`、`edges.Add`
   等容器的返回值被忽略，与「失败不丢所有权」的验收直接冲突。
5. **构建与验证分离**：R0-2 要求显式重建，实际只跑既有 `ctest`；此后多次在修改
   公共头后未重建全部消费者，增量构建 exit 0 不能证明测试代码用的是新头。

## 3. 处置

- 13 项全部重开，由 `rh0-reaudit` 承接本记录；原任务的 SQL 描述与旧 done 状态保存在
  `resourcehandle_plan_revisions`（`pre-safety-gate-revision`）。
- 具体缺口分别由以下任务承接：`rh1-result-contract`、`rh1-control-store`、
  `rh1-authority-access`、`rh1-device-resolve`、`rh2-borrow`、`rh2-single-owner`、
  `rh2-dependencies`、`rh2-retire-reserve`、`rh2-retire-transaction`、
  `rh2-interaction-tests`、`rh2-core-gate`。
- 修复顺序按修订后的 plan.md；在 `rh2-core-gate` 通过前不进入生产资源试点。

## 4. 推送状态

- 分支 `feat/resource-handle-infrastructure`，本复核提交之前 HEAD 为
  `65e8f4a4f3b0ec4f8ff436eae7762990beaf736b`。
- 未推送任何远端。用户要求全部步骤完成后统一推送 `github`、`hyzgame`；
  当前不满足条件，且不为部分完成提前推送。
