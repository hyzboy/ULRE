# FontSource 公共类型契约（会话前置 B0.3）

状态：**定稿**（2026-12-06）。本文件只做决策，不含实现改动；实现归 `rh4-text-font`。

## 1. 问题

字体侧有两层对象，生命周期完全不同：

| 对象 | 身份 | 现状 | 数量级 |
|---|---|---|---|
| `FontDataSource` | 有代际身份（`FontSourceSlotMap`，`ResourceKind::Font`） | 缓存以 `Font` 为键存句柄；可借用；关闭时拒绝删仍在用的 | 每种 (字体,字号) 一个 |
| `FontSource` | 无身份 | 聚合体：一个 default 数据源 + 按 `UnicodeBlock` 映射的多个数据源；只持裸 `FontDataSource*`，用 `RefAcquire/RefRelease` 登记引用 | 每个使用点一个 |

`FontSource` 是全仓 **47 处 / 12 文件 / 6 个 example** 直接使用的公共类型，且：
- `CreateFontSource()` / `CreateCJKFontSource()` 返回 `new FontSource(...)` 的裸指针；
- **全仓没有任何 `delete FontSource`**（已用 `delete\s+\w*font|SAFE_CLEAR\(\w*font` 搜索确认）；
- `TextComponent::font_source` 明确标着 `// Not owned`。

因此今天的实际状态是：聚合体永久泄漏，它替数据源“登记引用”的机制（`RefAcquire`）
反而成了缓存唯一的存活判据 —— 一旦有人开始 `delete FontSource`，这个判据就从
“防御”变成“唯一防线”，而它不参与槽表借用计数，跨域重建/关闭仍会出错。

## 2. 决策

### D1 数据源是资源，聚合体不是

`FontDataSource` 继续作为槽表资源（已有 `FontSourceSlotMap` + `FontSourceBorrow`）。
`FontSource` **不**加入槽表：它是「若干数据源的组合视图」，没有稳定命名键，
再造一层身份只会让 `TextComponent` 也变成两级句柄而不增加安全性。

### D2 聚合体持有句柄 + 一个缓存借用

`FontSource` 内部改为：

```
ValueArray<FontHandle>        source_handles;   // 唯一数据源集合（default + 各 UnicodeBlock 去重）
uint32                        active_index;     // 当前借用对应 source_handles 的下标
FontSourceBorrow              active_borrow;    // 仅一个，按需切换
```

为什么不是「`ValueArray<FontSourceBorrow>`」：`ResourceBorrow` 可移动不可拷贝，
而 `ValueArray<T>` 要求 `T` 可平凡拷贝（`static_assert(is_trivially_copyable_v<T>)`），
放不进去；改用 `ManagedArray` 又只能存指针，收益不抵复杂度。

为什么不是「每次取字符就借用一次」：`GetFontDataSource(ch)` 在排版与网格构建的
逐字符路径上调用。一次借用是 shared_ptr 引用计数 + 槽表查找 + 借用计数增减，
按每帧数千字符算会进入毫秒级。上面的「缓存借用」把成本压到**每次数据源切换一次**：
典型文本只用 1~2 个数据源，切换次数与字符数无关。

切换规则：`GetFontDataSource(ch)` 解析出目标下标后，若 `active_index` 相同直接复用
`active_borrow`；不同则重新 `BorrowFontSource(handle)` 并更新下标。借用失败
（句柄已失效）⇒ 返回 `nullptr`，由调用方走既有的“缺字形”路径，**不**回退到裸指针。

### D3 存活期语义：聚合体活着 ⇒ 数据源不可回收

因为聚合体在其整个生命周期内持有 `active_borrow`，且 `source_handles` 里的每个
数据源在使用时都会被借用，所以：

- `CloseFontSourceCache()` 在存在聚合体时返回 `BlockedByUses`（借用槽数 > 0）；
- `ReleaseFontSource(handle)` 拒绝仍被借用的数据源；
- 这与 `268e1ec05` 加入的 `RefCount()` 防御层**同时成立**，但安全判定改由借用保证：
  `RefAcquire/RefRelease/RefCount` 降级为**诊断计数**，不再承担正确性。

### D4 所有权显式化：返回 RAII 租约

```
using FontSourceLease = AutoDelete<FontSource>;   // hgl/type/Smart.h

FontSourceLease CreateFontSource(const os_char *fontname, uint32_t size);
FontSourceLease CreateCJKFontSource(const os_char *latin, const os_char *cjk, uint32_t size);
```

- **删除**返回裸 `FontSource*` 的签名，不保留兼容重载（不造双轨所有权）。
- 迁移范围：`example/` 下 **8 个文件共 10 处**（`2D/Hierarchy2DShowcase`、`2D/Sprite2DShowcase`、
  `Text/DrawMultiLineText`、`Text/MultiFontSource`(3)、`Text/SDFTextEffects`、`Text/TextDraw`、
  `Text/TextRectLayout`、`Text/TextVertical`），加 `src/ecs/tests/TestTextRectLayout.cpp`；
  `TextDrawMonoBitmap.cpp` 直接 `new FontSource(ds)` 需改为租约；
  `FontDataSourceManage.cpp` 内部两个构造函数同步改造。
- `TextComponent::font_source` 保持**不拥有**的 `graph::FontSource*`，但契约写明：
  **组件的存活期必须落在所有者（`TextRenderPipeline` 的 resources / 场景资源）之内**；
  所有者持 `FontSourceLease`，组件只引用。

### D5 `ProfOverlaySystem` 的 MonoBitmap 路径单独处理

`ProfOverlaySystem` 用的是 `MonoBitmapFontSource` + `MonoBitmapFont`（`data_source`），
不走 `FontSource` 缓存。本契约不覆盖它；`rh4-text-font` 只需保证
`CreateFontSource(const os_char*, size)` 的签名变化不波及该路径（它当前直接 `new FontSource(ds)`，
需要改为 `FontSourceLease` 或按它自己的所有权规则处理）。

## 3. 实现步骤（供 `rh4-text-font` 执行）

1. **聚合体内部改造**（不改公共签名）：`FontSource` 改存 `source_handles` +
   `active_borrow`；构造从 `FontHandle` 取；`Add/AddCJK/Remove/SetSDFEnabled`
   同步维护句柄集合与借用；析构只放租约，不再 `RefRelease` 裸指针。
2. **所有权签名切换**：`CreateFontSource` / `CreateCJKFontSource` 返回
   `FontSourceLease`；同步改 8 个 example（10 处）、`TestTextRectLayout`、
   `TextDrawMonoBitmap` 与 `FontDataSourceManage.cpp` 内部两处构造。
3. **契约写明**：`TextComponent` 头部注释与 `SetFontSource` 文档声明“不拥有 + 所有者须更长寿”。
4. **测试**（新增或扩展 `TestFontSourceOwnership`）：
   - 构造聚合体后 `CloseFontSourceCache()` 返回 `BlockedByUses`；
   - 销毁聚合体后同一调用返回 `Closed`，且数据源被销毁（`RefCount` 归零 + `GetFontSourceCount` 归零）；
   - `Add`/`Remove` 对称：重复 `Add` 同一数据源不重复借用，`Remove` 后该数据源不再被本聚合体借用；
   - 源切换：连续取两个不同 UnicodeBlock 的字符，借用只在切换时发生（用一个可计数的假数据源验证借用次数）。
5. **验收**：Debug / Release / build-bridge 三配置；`TestFontSourceOwnership`、
   `TestTextRectLayout`、文本渲染相关测试全绿。

## 4. 明确不做

- 不给 `FontSource` 造第二层代际身份（D1）。
- 不保留 `FontSource*` 裸指针返回的兼容重载（D4）。
- 不用 `RefCount()` 作为唯一安全判据（D3）。
- 不改 `MonoBitmapFont` 路径的所有权模型（D5），除非它因签名变化必须跟着改。
