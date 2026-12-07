# 资源生命周期指标与协议字段冻结（会话前置 B0.4）

状态：**定稿**（2026-12-06）。本文件冻结 `resource.get_metrics` / `resource.audit_handles`
的生命周期字段集，供 `rh8-lifecycle-metrics`、`rh8-snapshots`、`rh9-schema`、
`rh9-metrics`、`rh9-audit` 共用。实现前不得再改字段名与语义。
安全计数的注销口径已按后续修复修订，见 §2.3；字段名和健康判据不变。

## 1. 现状

`ResourceTelemetryLedger::Row`（`inc/hgl/core/ResourceTelemetryLedger.h`）已有：

```
kind, live, peak, capacity, total_acquired, total_released,
stale_resolve, generation_wrap, rejected, estimated_bytes
```

`ResourceTelemetryJson`（`src/Vulkan/ResourceTelemetryJson.cpp`）把它序列化为
`resource.get_metrics` 的 `rows[]`，另有 `valid/healthy/total_live/total_stale_resolve/total_generation_wrap`。

问题：这套字段只能回答「有多少活着」，回答不了「为什么没回收」。本次改造的核心
（借用、推迟释放、关闭准入）全部发生在这张表之外，因此 `live` 归零也可能意味着
「全部载荷卡在推迟表里」。`rh8-lifecycle-metrics` 要补的正是这部分。

## 2. 冻结字段

### 2.1 `Row` 新增字段（全部为**累计单调**计数器，除标注外）

| 字段 | 类型 | 来源（`ResourceControlStore::Stats`） | 语义 |
|---|---|---|---|
| `borrowed_slots` | uint32 | `borrowed_count` | **瞬时**：当前持有借用的槽位数 |
| `borrow_acquired` | uint64 | `borrow_acquired` | 累计成功借用次数 |
| `borrow_released` | uint64 | `borrow_released` | 累计归还次数 |
| `borrow_rejected` | uint64 | `borrow_rejected` | 累计借用失败（含下列两类） |
| `borrow_rejected_stale` | uint64 | `borrow_rejected_stale` | 身份不匹配导致 |
| `borrow_rejected_closing` | uint64 | `borrow_rejected_closing` | 域关闭导致 |
| `blocked_release` | uint64 | `blocked_release_count` | 释放因借用被推迟的次数 |
| `deferred_released` | uint64 | `deferred_released` | 推迟载荷真正被收割的次数 |
| `pending_releases` | uint32 | `pending_released.GetCount()` + `reserved_count` 中的推迟项 | **瞬时**：推迟表里尚未收割的载荷数 |
| `unleased_peek` | uint64 | `unleased_peek_count` | 无租约裸指针窥探次数（逃逸可归因） |
| `reserved_slots` | uint32 | `reserved_count` | **瞬时**：已预留未提交的登记槽 |
| `registration_rejected` | uint64 | `registration_rejected` | 登记预留/提交被否决次数 |

已有字段语义不变，仅补两条**口径约束**：

- `rejected` 继续表示 `reject_count`（内部操作被拒，含容量/内存），**不**并入
  `borrow_rejected` / `registration_rejected`；三者互不重叠。
- `live` 仍是「槽位 alive 数」，**不含**推迟表中的载荷；两者之和才是「未被回收的对象数」。

### 2.2 顶层新增字段

| 字段 | 类型 | 语义 |
|---|---|---|
| `total_pending_releases` | uint64 | 所有 kind 的 `pending_releases` 之和 |
| `total_borrowed_slots` | uint64 | 所有 kind 的 `borrowed_slots` 之和 |
| `breach_close` | uint64 | 进程级违约关闭累计（按槽表类型汇总 `BreachCloseCount()`） |
| `publisher_rejected` | uint64 | 账本发布者表满被拒次数（`publish_rejected`，不静默丢数） |

### 2.3 聚合与峰值规则

- 同一 `ResourceKind` 多发布者：**计数类字段求和**（现有 `Rebuild` 已如此），
  **瞬时字段求和**（`borrowed_slots` / `pending_releases` / `reserved_slots` 亦然）。
- `peak` 保持「跨发布者、跨时间的最大 simultaneous live」，仍由 `live` 驱动；
  **不**引入 `peak_borrowed`（会与 `peak` 语义混淆，且当前没有消费者）。
- 发布者注销（`Unpublish`）前重读槽表并归档 `stale_resolve` 和 `generation_wrap`；
  这两项在账本 `Reset` 前保留，按控制存储身份去重。同一槽表重新发布不会重复计数，
  同址重建的新表则独立计数。只保留最后一次注销时可观察到的事件。
- 其他计数和瞬时字段在发布者注销后不再参与聚合；`peak` 仍保留为历史事实。
  `Reset` 清除账本历史；仍存活的槽表以后重新发布时，其自身累计统计会再次上报。
- `pending_releases` 依赖新增的 `ResourceControlStore` 只读查询（见 §3），
  不得通过遍历 `TakePendingReleased` 实现（那会消费掉载荷）。
- 属主没注销就销毁槽表（析构顺序倒置）时，`Unpublish` **不再**解引用该槽表地址，
  而是保留最后一次有效重读得到的事件数并归档：宁可少一次刷新，不可越界访问。
  注销仍应发生在属主析构函数体内、成员销毁之前（见 `ResourceTelemetryLedger.h` 头部契约）。
- 线程边界：写侧（`Publish` / `Unpublish` / `RefreshAll`）只在拥有该槽表的线程执行；
  读侧（`GetSnapshot` 等）可从 `DebugBridge` 服务线程调用，一次快照的逐行与顶层合计
  取自同一次加锁，因此响应内部自洽。

## 3. 需要的底层只读入口

`ResourceControlStore` 增加（只读、不消费）：

```cpp
uint32 PendingReleaseCount() const noexcept;   // pending_released.GetCount()
```

`GenerationalSlotMap` 同名转发。理由：现有 `TakePendingReleased` 是**消费式**接口，
指标采集不能调用它，否则快照会破坏回收链。

## 4. `healthy` 判据（冻结）

现有 `healthy = !HasStaleResolve()`。冻结为：

```
healthy = (total_stale_resolve == 0)
        && (breach_close == 0)
        && (publisher_rejected == 0)
```

理由：`breach_close`（带着借用/在途任务析构）与 `publisher_rejected`（账本丢数）
都是「有事实被掩盖」的信号，不应在健康视图里显示为绿。`borrowed_slots > 0` 与
`pending_releases > 0` 是**正常中间态**，不参与判据，只在明细里显示。

## 5. `resource.audit_handles` 的输出

现有输出为 `suspects[]`（`kind/stale_resolve/generation_wrap/live`）。冻结为每条
suspect 追加：

```
"borrowed_slots", "pending_releases", "blocked_release", "deferred_released"
```

判据顺序（冻结）：`stale_resolve > 0` → `breach` 相关 → `borrowed_slots > 0 且 live == 0`
（全被借走，说明消费者可能长期持有）→ `pending_releases > 0`（回收链未推进）。
`limitation` 字段保持原文（实体级审计仍需 world 访问），不得删。

## 6. 接线要求

`Publish(owner, slots, sizeof(Payload))` 已按发布者键登记。冻结：

- 新增字段由 `Publish` 在内部从 `slots.GetStats()` 读取，**发布者不需要额外参数**
  （避免每个调用点改签名）。
- 发布时机不变（创建/释放/关闭后各刷一次）。**新增**：借用归还后不发布
  （每帧逐次发布代价过高），由帧边界 `DrainDeferredResources()` 统一发布一次
  「受影响 kind」的行 —— `rh8-lifecycle-metrics` 可先只做读取端，发布时机优化归 `rh8-snapshots`。

## 7. 不做

- 不引入 per-resource（实体级）指标：`audit_handles` 已有 `limitation` 声明，
  实体级审计需要 world 访问，属 `rh8-dangling-audit`。
- 不改 `peak` 语义，不新增峰值型字段。
- 不把 `pending_releases` 实现成「解析时估算」：必须来自控制存储的真实计数。
