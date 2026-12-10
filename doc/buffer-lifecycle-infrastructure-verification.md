# Buffer 生命周期基建验收记录（2026-12-11）

分支：`fix/buffer-lifecycle-infra`（自 `2b97ed87f` 起）。合并目标 `main`，
本阶段不自动推送。

本文只记录**实际执行过**的验证与未覆盖项；未运行的用例不表示为通过。

## 1. 提交清单

| 提交 | 内容 |
|---|---|
| `b65a3a4e3` | 基线与契约复核：份额归还现状、`orphan_pending` 竞争、过时关闭语义 |
| `7444e9439` | 线程收尾确定性同步、子进程探针引号/可执行路径/失败分支 |
| `6621a5b70` | 门禁脚本保留诊断、唯一日志、分层状态 |
| `0aeed36f7` | 份额红灯：256 份越界析构与原环容量、钩子失败重试 |
| `387e75b00` | 份额交接邮箱：发行时预留、析构不分配、注册表析构封口 |
| `1b5e6a38f` | 索引红灯：访问租约、非正超时、关闭总预算、查询在飞 |
| `b8f27debb` | `ResourceUseIndexAccess` 与单一总预算关闭 |
| `7c7d90959` | 重绑定屏障锁内读取；解绑/同指针/在飞重绑定用例 |
| `f7bb0da16` | 设备关闭先排空索引；命令缓冲与 BufferManager 租约化 |
| `1baff16a4` | 登记失败 fail-closed、原子回滚、无永久 `unproven` |
| `47e6ae162` | 登记拒绝闩：dispatch/draw 不再发出、阴影 pass 放弃绘制 |
| `9bb7efe9d` | 早期闭入检查命中同样阻断后续命令 |
| `9fc14754b` | 设备级门覆盖「读指针 → 进入索引」窗口（G1 用例） |
| `7cc515427` | BO-40 源码门禁：索引只能经访问租约取用 |
| `100abe5d4` | 契约、Book 注释与 §13 交付口径 |

## 2. 已执行验证

构建：Visual Studio 18 2026 / x64 / Debug，`/m:1`。

### 2.1 快速层

```powershell
pwsh -NoProfile -File scripts/ci/check-thread-contract.ps1
```

结果：

```text
[FAST       ] PASS        ctest -L fast
[INTEGRATION] SKIPPED     未指定 -WithIntegration
[DIAGNOSTIC ] UNSUPPORTED 无 clang/clang-cl：无 TSan；MSVC 仅提供 ASan，本仓库未配置
[ThreadContract] 选中层全部通过
exit=0
```

### 2.2 受影响集成层

```powershell
pwsh -NoProfile -File scripts/ci/check-thread-contract.ps1 -WithIntegration
```

结果：

```text
[FAST       ] PASS        ctest -L fast
[INTEGRATION] PASS        TestBufferC03Evidence
[INTEGRATION] PASS        TestBufferLifecycleAdmission
[INTEGRATION] PASS        TestBufferLifecycleRepair
[INTEGRATION] PASS        TestBufferHandleLifecycle
[DIAGNOSTIC ] UNSUPPORTED 无 clang/clang-cl
[ThreadContract] 选中层全部通过
exit=0
```

### 2.3 相邻回归（ctest）

```powershell
ctest --test-dir build -C Debug -R "^(TestResourceHolderRights|TestUseEvidenceCore|TestThreadTeardown|TestBufferC03Evidence|TestBufferLifecycleAdmission|TestBufferLifecycleRepair|TestBufferHandleLifecycle|TestBufferCloseGate|TestResourceRetireBook|TestResourceRetirementDrain|TestManagedResource|TestResourceBorrow)$" --output-on-failure
```

结果：`100% tests passed out of 12`（13.87 s）。

> 上述门禁在最终代码提交 `9fc14754b` 之后重新执行过一次，结果一致。

关键用例计数：

| 用例 | 结果 |
|---|---|
| `TestResourceHolderRights` | 433 项全部通过（含 H10/H11） |
| `TestUseEvidenceCore` | 118 项全部通过（含 I1–I6、U3/U5/A6/A7） |
| `TestThreadTeardown` | 通过（T2 同步点、T7 启动失败、T8 父超时） |
| `TestBufferC03Evidence` | 2351 项全部通过（C8/C9 fail-closed，G1 设备门） |
| `TestBufferLifecycleAdmission` | 381 项全部通过 |
| `TestBufferLifecycleRepair` | 84 项全部通过 |
| `TestBufferHandleLifecycle` | 884 项全部通过（BO-35 fail-closed、BO-40 租约门禁） |
| `TestBufferCloseGate` | 28 项全部通过 |
| `TestResourceRetireBook` | 137 项全部通过 |
| `TestResourceRetirementDrain` | 221 项全部通过 |
| `TestManagedResource` | 353 项全部通过 |
| `TestResourceBorrow` | 405 项全部通过 |

## 3. 验收矩阵对照

| 领域 | 证据 |
|---|---|
| 份额：跨线程析构、超容量、移动、最后/非最后、钩子失败 | `TestResourceHolderRights` H3/H8/H9/H10/H11 |
| 份额并发：发布/收割/关闭、注册表析构 | H8/H9/H10 + `SealForDestruction` 发布封口 |
| 索引：取权未查询、在飞查询、关闭中新入口、超时/重试、非正超时 | `TestUseEvidenceCore` I1–I4；`TestBufferC03Evidence` G1（设备门） |
| 重绑定：A→B→A、解绑、同指针、在飞查询 | I5/I6；R1 保留 |
| 登记：容量、分配失败、依赖闭包、早期检查后闭入 | U3/U5/A6/A7；C8/C9 |
| 线程收尾：自然完成、请求停止、部分启动失败、硬终止子进程 | `TestThreadTeardown` T1–T8 |
| 门禁：零测试、构建失败、测试失败、跳过/不支持 | `check-thread-contract.ps1`（本地执行；未接入远端 CI） |
| 防再发：索引不得绕过租约 | BO-40（源码级） |

## 4. 未覆盖 / 不在本阶段

- **非 Linux POSIX**：`TestThreadTeardown` 的自身可执行路径仅实现 Linux/macOS；
  其它 POSIX 平台如实跳过，未验证。
- **线程 ID 复用**：守卫仍按线程 ID 判定；新线程可能继承旧 ID。已知限制，
  本阶段未消除。
- **`CMCore` `pthread_t` 位拷贝**：未在非 Windows 平台验证；列为未验证。
- **真实 CI 接线**：`check-thread-contract.ps1` 只在本地执行；未确认仓库远端
  CI 会调用它，因此不宣称 CI 已启用。
- **`TestFontSourceRetirement` 7 项失败（预存在，非本阶段引入）**：
  `6503fcee7` 在 `ReleaseFontSource` 增加 `FontSourceRetirementBlockedByShares`
  （消费者份额计入阻塞），但 `TestFontSourceRetirement` 未同步更新；该测试在
  本阶段开始前即与该实现冲突。本阶段未修改字体生命周期（超出基建边界），
  不复述为通过。
- **回读退休队列与来源保活、线条、VDM 子区间、文本缓冲、整体 GPU 验收**：
  仍未完成；本阶段结论不能替代。
- **回读满队提前释放**：仍开放。

## 5. 上层调用前提

1. 命令单元 `Begin` 时必须能取得设备用途索引租约；设备关闭后 `Begin` 返回
   false（fail-closed），不得强行录制。
2. 设备关闭（`CloseVkObjects`）要求所有命令缓冲先释放租约；未排空时返回
   `blocked` 并保留索引/tracker/设备，调用方可幂等重试。
3. 用途登记被闭入或索引失败时，命令单元会拒绝后续 dispatch/draw；调用方不得
   忽略 `FrameDiag`。
4. 跨线程析构份额走预留交接邮箱；拥有者线程必须在下一次 `Acquire/Release/
   Count/泵动` 入口收割，注册表析构前不得仍有未归还份额（否则按泄漏边界记录）。
