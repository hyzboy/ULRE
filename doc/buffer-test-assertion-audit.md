# Buffer 生命周期测试断言变更审计（2026-12-12）

审计基线：`96a070fde..afc28d605`（`fix/buffer-lifecycle-infra`）。
目的：确认另一会话修复后 389/389 全绿**不是**通过放宽或删除门禁得到的。

结论先行：**未发现以删除断言换取通过的情况**；被删除的 57 条断言中，绝大多数是
「源码字符串契约」被替换成更严格的行为用例，其余是新契约（独立关闭必须 `Blocked`）
的等价重写。发现 1 处实际弱化，见第 4 节。

## 1. 总量

| 指标 | 数值 |
|---|---:|
| 测试目录内新增 `Check(` | 1359 |
| 测试目录内删除 `Check(` | 57 |
| 测试文件改动 | 42 个，+11685 / -230 |

断言数量净增加约 24 倍，不存在“删测试凑绿”的整体迹象。

## 2. 删除断言的分类

### 2.1 源码字符串契约 → 行为用例（替换，属于增强）

| 文件 | 被删内容 | 替换 |
|---|---|---|
| `TestBufferHandleLifecycle.cpp` | `SegmentContains(bm_src, ... "IsQuiesceProven()" ...)`、`CountOccurrences(bm_src, "if (HasLiveBufferShares(handle))") == 6`、`strstr(gdb_hdr, "ibo_handle == other.ibo_handle")` 等 | BO-38 改为在真实注册表上发行/归还份额；比较规则改为 `CompareIBO` 统一键的行为断言 |
| `TestProductionRetireWiring.cpp` | 多个 `SegmentContains(buffer_src, "BufferSlotMap::ReleaseResult BufferManager::ReleaseIBO(" ...)` | 改由 `TestBufferLifecycleRepair` / `TestBufferC03Evidence` 的准入、拒绝与收敛行为覆盖 |
| `TestProductionTokenContract.cpp` | `ContainsToken(buffer_hdr, "uint32 PumpIBORetirement(...)")` | 由租约/访问器行为用例替代 |

源码字符串断言本身不能证明行为，替换方向正确。

### 2.2 契约变更后的等价重写（更严格）

| 文件 | 变更 |
|---|---|
| `TestMultiWorldCloseGPU.cpp` | MW-2/MW-3 由「独立关闭达终态」改为「设备准入开放时独立关闭必须 `Blocked`」，并**新增**「阻塞必须带原因」「阻塞不得标记已关闭」「阻塞路径零销毁」「阻塞后设备贡献者表不变」「阻塞后另一队列仍可提交并证明完成」等断言 |
| `TestGeometryRetireGPU.cpp` | 删除 `Check(close_terminal(), ...)`，改为分别断言独立关闭 `Blocked`、跟踪对象数与贡献者数不变、随后设备所有者关闭达终态 |
| `TestTextureRetireGPU.cpp` | `Check(graphics->IsClosed(), ...)` 改为带空指针防护的等价断言 |

这些是 9.x 批次「共享设备下独立关闭必须 Blocked」契约的落地，新增断言多于删除。

### 2.3 字体退休语义对齐

`TestFontSourceRetirement.cpp` 删除的 3 条断言原本要求「受理后身份立即失效」。
该预期与 `6503fcee7` 起的份额语义冲突（仍有在世份额时不得整体退休），
因此改为「身份保持 + 请求保留在待退休簿 + 份额归还后失效」，
并在归还后调用 `PumpFontSourceRetirement`。

判定：属于契约对齐，不是放宽。但其中「归还后手动泵动」掩盖了生产侧缺少自动推进的问题，
该缺陷已由 `c5c2b6dea`（红灯）与 `d9852d574`（修复 + 聚合体析构自动推进）补上，
建议后续把该用例的手动泵动删除，改为断言自动收敛。

### 2.4 机械修正

- `TestCSMIncrementalPass.cpp`：从 `RenderCollectSystem.cpp` 拆出 `collect 组` 两段
  needle，原因是落表语句随 `81abf69c4` 移到 `RenderCollect_Program.cpp`。
  校验器会合并读取组内源码，断言强度不变。
- `TestReadbackTrackedGPU.cpp`、`TestResourceRetirementDrain.cpp`：随设备化退休账本与
  线程收尾接口改名同步。

## 3. 未被删除但需关注

`TestBufferHandleLifecycle.cpp` 中仍保留少量 `strstr` / 出现次数断言（BO-38/BО-39/BO-40）。
BO-40（索引只能经访问租约取用）是**防再发**门禁，源码级检查在此处是合适的；
BO-38 的份额接线处已由行为用例覆盖，字符串断言仅作补充，不构成主要证据。

## 4. 发现的实际弱化（需要后续任务）

`7ee15b0e6` 在六个 GPU 关闭夹具中加入设备所有者关闭序列时，全部以
`(void)` 丢弃了 `DeviceCloseReport`：

```cpp
DeviceCloseReport step;
(void)p.device->PrepareCloseGate(DeviceClosePolicy::Default());
(void)p.device->CloseStopAdmissions(step);
(void)p.device->CloseResolveRecorded(step);
(void)p.device->CloseDrainSubmitted(DeviceClosePolicy::Default(), step);
(void)p.device->CloseQuiesce(step);
```

夹具随后只断言 `GraphicsContext::IsClosed()` 与跟踪对象数，**不校验每个关闭阶段是否真的成功**。
如果 `CloseDrainSubmitted` 失败而后续 `CloseQuiesce` 仍返回可接受状态，夹具仍会转绿。
这不是把已通过的用例改成通过，而是新写夹具的证据强度不足。

处置：新增任务 `c00-close-step-status-assert`，要求六个夹具断言各阶段状态
（允许的失败阶段需显式列出并给出原因），并在真机上复跑。

## 5. 复现命令

```powershell
git --no-pager diff 96a070fde..HEAD -- src/ecs/tests | Select-String -Pattern '^\+\s*Check\('
git --no-pager diff 96a070fde..HEAD -- src/ecs/tests | Select-String -Pattern '^-\s*Check\('
git --no-pager show --format= --unified=4 7ee15b0e6
git --no-pager show --format= --unified=4 70d77d97e
```
