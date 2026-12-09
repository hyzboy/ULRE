# 阶段 B 复核与进入阶段 C 的验证矩阵

本文记录阶段 B 各组件**实际执行过**的验证、覆盖边界与仍然存在的缺口。它不是「B 已全部完成」的声明：
标为**组件级**的条目只证明共享组件与门禁行为；标为**生产接线**的条目必须由对应的阶段 C 迁移任务接通真实调用方后另行验收。

采集环境：Windows Debug，构建目录 `build`，分支 `feat/example-managed-lifecycle`。
执行命令：`ctest --test-dir build -C Debug -L resource_handle -j 4`（56 项全部通过），以及下表逐项 `-V` 复核实际断言数。

## 1. 组件级结论

| 组件 | 关键不变式 | 门禁与实测 | 边界 |
|---|---|---|---|
| `ResourceDependencyGraph` | 依赖登记与退休准入共用同一串行化边界；准入关闭后不再登记成功 | `TestResourceDependencyGraph` 241 项；P22 用真实线程在受理关闭后继续抖动，违规为 0 且 `rejected_closing > 0` | 结构级；不证明任何具体资源已登记真实依赖 |
| `ResourceUnloadAdmission` | 依赖判定按身份级快照（条数+指纹）；证据丢失不得当成无依赖 | `TestUnloadAdmission` 118 项 | 同上 |
| `ResourceRetireBook` | 受理保存记录并关闭图准入；终态须权威确认身份失效才清账；孤儿准入可按证明回收 | `TestResourceRetireBook` 119 项（含容量失败、登记提交复检、强制摘边、失效复核、簿先死） | 泵动由管理器调度，组件不自带线程或帧钩子 || `ResourceHolderRegistry` | 最后一份归还保留待交接身份；关闭只关准入不作废在世份额；`Forget` 需权威证明 | `TestResourceHolderRights` 103 项 | 尚无生产管理器使用份额；统一泵动入口见 `ResourceRetirementDrain`（36 项） |
| `ResourceUseEvidence` | 跨队列证据全部完成才放行；Pending/Unknown/跨代际保留 | `TestResourceUseEvidence` 60 项（含无帧收敛组合） | `FrameSubmission`/`ResourceUseSet` 才是命令单元权威，资源级记录待逐类接入 |
| `StagingHandoffLedger` | IO 未确认不可回收；GPU 在飞不可取消；编号严格递增且不复用 | `TestStagingHandoffContract` 80 项，含真实 `LoadedFileManager::SubmitDirect` 成功、容量失败、写入期取消与迟到终态 | GPU 完成仍用测试预言机；真实上传链未接 |
| `ResourceResidency` | CPU/GPU 正交；上传固定所选输入与版本；GPU 写入后镜像过期 | `TestResourceResidency` 119 项 | 纯契约，不读取真实字节或提交完成 |
| `ResourceLifecycleSnapshot` | 字段掩码 + 数据源覆盖度；未观测不得读成 0 | `TestResourceLifecycleSnapshot` 36 项 | 覆盖度如实为 `Sampled`/`Absent` 时不得当作完整 |
| 字体缓存（真实生产组件） | 受理即关闭新命中；借用归还即收割；切换源自动收割；关闭后可重建身份域 | `TestFontSourceRetirement` 53 项 + `TestFontSourceOwnership` 59 项，均为真实进程级缓存与真实字体 | 延迟载荷尚未列为快照行（覆盖度降为 Sampled）；关闭阻塞仅普查聚合体引用与借用 |

## 2. 已修复的复核缺陷

以下缺陷在复核中先以「旧行为下会失败」的门禁复现，再修复：

1. staging 重复取消：未确认的取消不得让 staging 提前进入可回收。
2. staging 编号复用：账本压缩终态后复用编号会让迟到回调命中新请求。
3. 驻留版本：上传过程中输入变化或后来出现的镜像被误当作已上传输入。
4. 证据删除：`ResourceUseEvidence` 的移除/清空需要完成证明，禁止复制。
5. 最后权益归还：待交接身份保留责任，析构与关闭清账都不丢责任。
6. 退休终态：执行器报告成功或失效后仍须权威确认身份失效，核实期间不重复执行。
7. 准入关闭：受理后新依赖与新租约必须被拒；强制摘边、图关闭等证据丢失路径不得当成「无依赖」。
8. 孤儿准入：簿先于请求消亡时，身份失效后可回收其准入关闭，同槽新代际恢复正常。
9. 持有表关闭：`Clear` 只关新份额准入，不作废仍在使用的份额。
10. 持有表清账：`Forget` 需要权威证明身份失效，世身份不得被清掉。
11. 字体门禁：先关闭缓存再新建身份会让后续用例静默跳过；现按真实顺序执行，缺字体时返回 77 由 CTest 记为 SKIP。
12. 字体借用：切换源或归还借用后立即收割推迟载荷，不依赖后续帧。
13. 字体缓存重建：`CloseFontSourceCache` 之后必须能重新建立身份域，否则进程内重建上下文后字体永久不可用。

## 3. 仍未接通的缺口（不得宣称完成）

| 缺口 | 影响 | 归属任务 |
|---|---|---|
| 无生产管理器使用 `ResourceHolderRegistry` 份额 | 最后权益→图准入的完整事务尚无真实调用方；`ResourceRetirementDrain::Pump` 已提供统一编排（交接→泵动→回收，`TestResourceRetirementDrain` 36 项） | C02 收尾、C11 起逐类 |
| `ResourceUseEvidence` 未由 `FrameSubmission`/`ResourceUseSet` 逐资源喂入 | 资源级用途证据仍只有组件级证明 | C03 收尾、C11 起逐类 |
| staging GPU 完成仍是测试预言机 | 真实上传链未证明 staging 可回收 | C01 收尾、C20 |
| 驻留状态未接到真实 Buffer/Texture 载荷 | 无损卸载/恢复只有契约级证明 | C04 收尾、C12 |
| 字体延迟载荷未列入快照行 | 快照覆盖度为 `Sampled` | C05 收尾、C50 |
| 依赖图的证据丢失记录无可恢复协议（仅容量压力下回收已失效项） | 在世身份丢失证据后保守拒绝该身份退休 | C02 收尾 |

## 4. 结论

阶段 B 的**共享组件与失败门禁**已经可信：上述 12 项门禁在 Windows Debug 下全部执行并通过，且关键不变式都有能区分旧/新行为的用例。
但「真实 IO/GPU 证据」与「每类资源的生产接线」没有完成，因此：

- 不宣布 B 通过生产验收，也不宣布阶段 C 的迁移已具备完整基础；
- 阶段 C 仍按计划从各项迁移任务（C11 起）逐类接通并独立验收；
- 任何「模拟预言机通过」都不得写成真实 GPU 完成证明。
