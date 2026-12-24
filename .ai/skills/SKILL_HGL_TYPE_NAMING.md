# HGL 类型与容器命名规范

本规范约束 `CMCoreType/inc/hgl/type` 与 `CMCore/inc/hgl/type` 下的容器、对象池、分配器与生命周期管理模板，
并为新代码给出统一命名约定。旧的不清晰命名已在本轮重构中删除（不保留 deprecated 别名），
新代码必须遵守本规范。

---

## 0. 核心原则：消除歧义

一个 API 名称必须能单独回答三个问题，读者无需查看声明或调用方上下文：

1. **按什么选择**（selector）——`ByKey` / `ByValue` / `ByID` / `ByPosition`。
2. **位置属于哪个域**（position domain）——见第 3 节。
3. **返回什么、失败如何表现**（result & failure）——见第 4 节。

因此**禁止**出现裸的 `Get` / `Find` / `Delete` / `Release` / `Acquire` 这类
既不说明选择依据、也不说明位置域的歧义名。`operator[]` 与 `begin/end` 保留为便利接口，
但显式命名 API 才是规范接口。

---

## 1. 三条命名带

| 类别 | 风格 | 示例 |
|---|---|---|
| STL 兼容成员 | 小写 | `begin()` `end()` `size()` `empty()` `data()` `push_back()` |
| 容器业务 API | PascalCase | `GetCount()` `GetData()` `Add()` `Delete()` `Insert()` `Move()` |
| 自由函数/工具 | snake_case | `mem_copy()` `construct_at_copy()` `destroy_range()` |

判断依据是"是否与标准库同名"：与 STL 同名者保持小写，便于与标准算法/范围 for 互操作；
容器自有的业务语义 API 使用 PascalCase；底层内存工具函数使用 snake_case。

### 保留的短名（receiver 已足够明确）

`Clear` `ClearAndDeallocate` `Reserve` `Swap` `Add` `Update` `begin/end` `size/empty`
——这些名称在具体容器上不会产生第二种解释。

---

## 2. 选择器（Selector）

| 后缀 | 含义 | 示例 |
|---|---|---|
| `ByKey` | 以映射键选择 | `TryAcquireValueByKey` `ReleaseValueByKey` `ReleaseReferenceByKey` |
| `ByValue` | 以元素值选择 | `FindPositionByValue` `ContainsValue` `DeleteElementsByValue` `FindIteratorByValue` `FindIDByValue` |
| `ByValuePointer` | 以元素裸指针选择 | `GetRefCountByValuePointer` `ReleaseReferenceByValuePointer` |
| `ByID` | 以稳定身份选择 | `GetStringPointerByID` `WriteValueByID` `IsIDActive` `GetObjectRefByID` |
| `ByArrayPos` / `AtPosition` | 以逻辑下标选择 | `GetStringAtPosition` `DeleteElementAtPosition` `InsertElementAtPosition` `SwapElementPositions` |

规则：

- **同一容器内若存在两种以上选择方式，每个都必须在名称里写明**，不得靠重载区分。
- 返回容器**内部指针**时名称必须含 `Pointer`；返回快照/副本时用 `Snapshot`。
- 批量版本用复数：`WriteValuesByIDArray`、`GetValuePointersByIDArray`、`DeleteElementsByValue`。

---

## 3. 位置域（Position domain）

三个域互不等价，**禁止用其中一个域的词去命名另一个域**：

| 域 | 术语 | 含义 | 稳定性 |
|---|---|---|---|
| 逻辑位置 | `Position` / `ArrayPos` | 容器当前的元素顺序下标 | 插入/删除后失效 |
| 物理槽位 | `StorageSlot` | 可被复用的底层存储位置 | 复用后内容改变 |
| 稳定身份 | `ID` | 跨操作不变的身份标识 | 在对象存活期内稳定 |

举例：`IndexedList` 的逻辑位置与物理存储槽位必须分别命名；
`MonotonicIDList` 的 ID 与存储位置必须分别命名。

---

## 4. 结果形态与失败契约

| 形态 | 命名 | 失败表现 |
|---|---|---|
| 布尔 + 输出参数 | `Try...` | 返回 `false`，输出参数不写入 |
| 指针/引用 | 名称含 `Pointer` / `Ref` | 返回 `nullptr` |
| 位置 | 名称含 `Position` | 返回 `-1` |
| 迭代器 | 名称含 `Iterator` | 返回 `end()` |
| 计数 | 名称含 `Count` | 返回 `0` |

```cpp
// 布尔 + 输出
if (!to_res.TryAcquireValueByKey(cp, to)) { ... }   // 失败时 to 不变
// 位置
const int pos = names.FindPositionByValue(OS_TEXT("Bad"));   // 找不到返回 -1
// 指针
V *obj = mgr.FindObjectPointerByKey(key);   // 找不到返回 nullptr
```

`Try...` 只用于**可能失败且不抛异常**的接口；必定成功的访问不需要 `Try` 前缀。

---

## 5. 所有权与生命周期动词

| 动词 | 语义 |
|---|---|
| `Add...` / `Create...` | 容器接管所有权（新增） |
| `Adopt...` | 接管外部缓冲区的所有权 |
| `Acquire...` | 从池/注册表**取出**并交给调用方，池不再持有 |
| `Release...` | 把对象**归还**给池/注册表 |
| `Borrow...` | 借用，不转移所有权（如 `BorrowWeakPtrByID`） |
| `Detach...` | 断开所有权并交出裸指针，调用方负责 `delete` |
| `Delete...` | 销毁并从容器移除 |
| `...KeepingValues` | 释放 ID 但保留数据（`ReleaseAllActiveIDsKeepingValues`） |

显式「全量」形式：`DeleteAllObjects` `DeleteAllZeroRefCountObjects` `ReleaseAllActiveIDs`
`ClearAllIDs` `ClearAllAndDeallocate` `ReleaseAllBlockRanges`。

---

## 6. 分配器 vs 分配结果

`Allocator`（分配器对象）与 `Allocation`（一次分配的结果句柄）必须在名称上区分：

| 旧名 | 新名 | 说明 |
|---|---|---|
| `Init` | `Initialize` | 与构造函数语义区分 |
| `Acquire` | `AcquireRange` | 明确取得的是一段连续区间 |
| `Release` | `ReleaseRange` | 同上 |
| `GetStats` | `GetAllocatorStats` | 明确是分配器整体统计，不是单次分配 |
| `IsAllocated` | `IsRangeAllocated` | 明确判定对象是区间 |
| `Reset` | `ResetAllocator` | 明确复位的是分配器状态 |

块/序列池同理：`AcquireBlockRange` / `ReleaseBlockRangeAtStart` / `AcquireBlockStart` /
`ReleaseBlockStart` / `IsBlockStartInFreeList` / `IsOwnedBlockStart`；
`AcquireSeriesToken` / `ReleaseSeriesToken` / `IsSeriesTokenInFreeList` / `GetActiveSeriesCount`。

---

## 7. 已被移除的歧义旧名（禁止重新引入）

| 曾用名 | 现行名 | 原因 |
|---|---|---|
| `Get(key,out)` / `Get(index,out)` | `TryAcquireValueByKey` / 按位置形式 | 重载无法表达选择依据 |
| `Find(value)` | `FindPositionByValue` / `FindIteratorByValue` | 返回类型不同却同名 |
| `Delete(value)`（集合/列表） | `DeleteElementsByValue` / `DeleteElementByValue` | 与按位置删除混淆 |
| `Acquire()` / `Release()`（对象池） | `AcquireObject` / `ReleaseObject` | 与 ID、块、序列的 acquire 混淆 |
| `GetID`（ConstStringSet） | `FindIDByValue` | 名字暗示分配，实际是查找 |
| `SetData()`（PtrArray） | `AdoptRawBuffer()` | 原语义是接管堆内存所有权 |
| `Unlink*()`（ManagedArray） | `DetachAt()` / `DetachRange()` / `DetachByValue()` / `DetachAll()` | `Unlink` 易联想到链表 |
| `Free()`（容器） | `ClearAndDeallocate()` | 易误解为 `free(this)`，且分不清是否连带释放容量 |
| `Exchange(a,b)` | `Swap(a,b)` | 易与 `std::atomic::exchange` 混淆 |
| `Zero()`（PtrArray） | `ResetAll()` | 原语义是给已有元素赋 `T()` |
| `RepeatAdd(v,n)` | `AppendCopies(v,n)` | 明确"追加 n 个相同副本" |
| `Change(k,v)`（Map 系列） | `Update(k,v)` | 明确"仅当 key 存在时更新" |
| `AddAndGet`（ConstStringSet） | `AddAndGetStringView` | 明确返回的是视图而非拷贝 |
| `Queue::GetArray()` | 已删除 | 双缓冲队列只暴露写段，极易被当成整条队列 |

---

## 8. 容器尺寸与容量

- `GetCount()` / `GetAllocCount()` 为历史 API，返回 `int`，保留不变。
- `size()` / `empty()` 为 STL 风格别名，`size()` 返回 `size_t`。
- 字节数一律使用 `size_t`：`GetTotalBytes()`、`GetAllocBytes()`。
  禁止在内部把 `size * sizeof(T)` 强转成 `int`。

```cpp
ValueArray<int> a;
const size_t n = a.size();            // 推荐
const int    c = a.GetCount();        // 兼容旧代码
const size_t b = a.GetTotalBytes();   // 字节数
```

---

## 9. 按位置删除语义

| API | 语义 | 复杂度 | 是否保序 |
|---|---|---|---|
| `Delete(index[,num])` | 删除并前移后续元素 | O(n) | 是 |
| `DeleteSwap(index)` | 用尾元素填补被删位置 | O(1) | 否 |
| `Remove(value)` | 按值查找后删除 | O(n) | 是 |
| `RemoveByValue(value)` | Map 系列按 value 反查后删除 | O(n) | — |

需要保序用 `Delete`，需要高性能用 `DeleteSwap`。
历史上的 `DeleteShift` 与 `DeleteByValue` 已删除，不要再引入。

---

## 10. const 正确性

- **禁止** `const` 成员函数通过 `const_cast` 返回可写指针。
  提供 `const` / 非 `const` 两组重载：`T *GetData()` 与 `const T *GetData() const`。
- 值参数用 `const T &`，不仅是 `T &`；删除类接口用 `const T *`。
- 不再书写 `const int GetCount() const` 这类"返回值 const"（对标量无意义）。

---

## 11. 所有权

| 容器 | 元素要求 | 所有权 |
|---|---|---|
| `ValueArray<T>` | `is_trivially_copyable_v<T>` | 值语义 |
| `ValueArray<T[N]>` | 元素平凡可拷贝 | 值语义（对齐存储） |
| `PtrArray<T>` | `!is_trivially_copyable_v<T>` | 值语义，显式构造/析构 |
| `ManagedArray<T>` | 非平凡类型 | **拥有** `T*`，析构 `delete` |

`ManagedArray` 禁止拷贝（浅拷贝会双重释放），只提供移动语义；需要复制内容请在调用点显式创建对象。
`PtrArray::AdoptRawBuffer()` 只接受 `allocate_raw_memory<T>()` 分配的内存。
`ManagedArray::DetachAt()` 断开所有权并返回裸指针，调用方负责 `delete`。

---

## 12. 不可变性与失效规则

- `UndorderedMap`/`OrderedMap` 系列：插入、删除、rehash 都会使指针/引用/迭代器失效。
- `ValueArray`/`PtrArray`：插入、删除、扩容都会移动元素，之前取得的指针失效。
- `Queue`：`GetWriteArray()` 暴露写段，直接写入会绕过入队语义；只读请用 `GetUnreadSnapshot()`。
- `ActiveIDManager` / `ActiveDataManager`：`ClearAllIDs` / `ClearAllAndDeallocate` 会作废所有已发放的 ID。

---

## 13. 字节级内存操作

- `mem_zero` / `mem_compare` / `mem_compare_ordering` 仅接受 trivially copyable 类型；
  确需绕过时显式使用 `mem_zero_unsafe` / `mem_compare_unsafe` 并注释原因。
- 含 padding 或指针的类型优先使用 `operator==` / `<=>`，不要用字节比较。
- 业务代码不得直接调用 `memcmp` / `std::memcmp`；统一经 `<hgl/type/MemoryUtil.h>` 的 `mem_compare*` 包装。

---

## 14. 关键模板现行 API 速查

### `StringList`
`Add` · `FindPositionByValue` · `FindPositionByValueIgnoreCase` · `ContainsValue` ·
`ContainsValueIgnoreCase` · `GetStringAtPosition` · `InsertElementAtPosition` ·
`DeleteElementAtPosition` · `DeleteElementsByValue` · `SwapElementPositions` · `Clear`

### `UnorderedSet`
`Add` · `FindIteratorByValue` · `ContainsValue` · `DeleteElementByValue` ·
`DeleteElementsByValue` · `Clear` · `ClearAndDeallocate` · `Enum` · `Union` ·
`Intersect` · `Difference`

### `ConstStringSet`
`Add` · `AddAndGetStringView` · `AddRange` · `FindIDByValue` · `ContainsValue` ·
`GetStringPointerByID` · `GetStringViewByID` · `Clear` · `Reserve`

### `ActiveIDManager`
`CreateNewIDs` · `CreateActiveIDs` · `CreateIdleIDs` · `GetIdleIDs` ·
`GetIdleIDsOrCreateNewIDs` · `GetOneIdleID` · `ReleaseIDs` · `ReleaseAllActiveIDs` ·
`IsIDActive` · `IsIDIdle` · `IsIDCreated` · `HasIdleID` · `GetActiveIDSnapshot` ·
`GetIdleIDSnapshot` · `GetActiveIDSetRef` · `GetRemainingIDCapacity` ·
`IsNearIDCapacity` · `ClearIdle` · `ClearAllIDs` · `ClearAllAndDeallocate`

### `ActiveDataManager`
`CreateActiveIDs` · `CreateIdleIDs` · `GetIdleIDs` · `GetIdleIDsOrCreateNewIDs` ·
`ReleaseIDs` · `ReleaseAllActiveIDs` · `ReleaseAllActiveIDsKeepingValues` ·
`WriteValueByID` · `WriteValuesByIDArray` · `WriteValuePointersByIDArray` ·
`GetValuePointersByIDArray` · `IsIDActive` · `ClearAllAndDeallocate`

### `ActiveMemoryBlockManager`
`SetUnitSizeBytes` · `WriteUnitByID` · `WriteUnitPointersByIDArray` ·
`WritePackedUnitsByIDArray` · `GetUnitPointersByIDArray` · `CreateActiveIDs` ·
`CreateIdleIDs` · `GetIdleIDs` · `GetIdleIDsOrCreateNewIDs` · `ReleaseIDs` ·
`ReleaseAllActiveIDs` · `IsIDActive` · `IsIDIdle` · `IsIDCreated`

### `ActiveObjectManager`
`GetObjectRefByID` · `GetObjectRefByIDOrCreateNew` · `IsIDActive` · `IsIDIdle` ·
`DeleteAllActiveObjects` · `DeleteAllIdleObjects` · `GetActiveObjectCount` ·
`GetIdleObjectCount` · `GetTotalObjectCount`

### `ObjectManager.h` 族
`AddObjectByKey` · `AddObjectWithAutoID` · `FindObjectPointerByKey` ·
`AcquireObjectPointerByKey` · `TryGetKeyAndRefCountByValuePointer` ·
`GetRefCountByKey` · `GetRefCountByValuePointer` · `ReleaseReferenceByKey` ·
`ReleaseReferenceByValuePointer` · `BorrowWeakPtrByID` · `AcquireSharedPtrByID` ·
`RemoveByID` · `RemoveBySharedPtr` · `RemoveByRawPointer` · `DeleteAllObjects` ·
`DeleteAllZeroRefCountObjects` · `GetObjectCount`

### 对象池
- `PointerObjectPool`：`Init` · `AddIdleObject` · `AcquireObject` · `ReleaseObject` · `GetIdleCount`
- `FixedValuePool`：`Init(max_count)` · `AcquireObject` · `ReleaseObject` · `GetRawData` · `GetSeries`
- `RefObjectPool`：`TryAcquireValueByKey` · `AddActiveValueByKey` · `ReleaseValueByKey` ·
  `ContainsActiveKey` · `ContainsIdleKey` · `ContainsKey` · `GetRefCount` ·
  `GetActiveCount` · `GetIdleCount`
- `SeriesPool`：`Init` · `InitRandomSeries` · `AcquireSeriesToken` · `ReleaseSeriesToken` ·
  `IsSeriesTokenInFreeList` · `GetActiveSeriesCount` · `AreAllSeriesReleased` ·
  `GetFreeCount` · `GetMaxCount` · `GetUseCount` · `GetRawData`

### 分配器与内存块
- `RangeAllocator`：`Initialize` · `ResetAllocator` · `AcquireRange` · `ReleaseRange` ·
  `IsRangeAllocated` · `GetAllocatorStats` · `IsInitialized` · `GetCapacity` ·
  `GetAlignment` · `GetHighWaterMark`
- `BlockPool`：`Init` · `TryAcquireBlockAllocation` · `AcquireBlockRange` ·
  `ReleaseBlockRangeAtStart` · `GetBlockSize` · `GetMaxCount` · `GetFreeCount`
- `TypedBlockAllocator`：`InitFromBlockPool` · `AcquireBlockStart` · `ReleaseBlockStart` ·
  `ReleaseAllBlockRanges` · `DetachFromBlockPool` · `IsOwnedBlockStart` ·
  `IsBlockStartInFreeList` · `GetSlotBlockCount` · `GetBatchSlotCount` ·
  `GetFreeSlotCount` · `GetBatchRangeCount`
- `MemoryAllocator`：`AllocateMemory` · `FreeMemory` · `WriteBytesAtOffset` ·
  `GetRequestedSize` · `GetAllocatedSize` · `GetAllocationUnitSize` ·
  `SetAllocationUnitSize` · `GetMemoryPointer` · `GetMemoryPointerAtByteOffset` ·
  `ClearRequestedSize`
- `MemoryBlock`：`FreeMemory` · `WriteBytesAtOffset` · `WriteBytesFromBlockAtOffset` ·
  `GetRequestedSize` · `GetAllocatedSize` · `GetMemoryPointer` ·
  `GetMemoryPointerAtByteOffset` · `ClearRequestedSize`
- `AccumMemoryManager`：`GetTotalAllocatedBytes` · `GetBlockCount` · `ReleaseAllBlocks`

---

## 15. 其它模板命名更正与边界（校验后结论）

以下是对 `type` 目录下非容器模板做二次校验后的更正，后续改造必须以此为准：

- **字符串搜索位置域**：`String::FindChars` 是按字面序列搜索**子串**，不是任意字符集合；`FindChar(pos, ch)` 返回相对 `pos` 的偏移；`FindString(str, start)` 返回相对字符串开头的全局位置。名称必须区分这三种语义，不得把 `FindChars` 改名为 `FindPositionOfAnyChar`。
- **`Smart.h` 边界**：`CMCore/inc/hgl/type/Smart.h` 的 `get` / `use_count` / `lock` 与 STL 智能指针接口对应，按第 1 节三档规则保留小写，不纳入 PascalCase 化；`Discard` 在 `AutoDelete` / `AutoDeleteArray` / `AutoDeleteObjectArray` / `AutoFree` 中语义各不相同，须逐类审查而非统一替换。
- **副作用与失败契约**：`Gradient::Get(T&,const P&)` 空表时不写输出；`BitsArray::FlipBitAt(int)` 会推进游标到指定位并返回翻转后的位值（不是操作是否成功）；`VersionData::GetNewestVersionData(T&,uint32 had_version)` 在 `had_version == cur_version` 时直接返回当前版本、不写输出参数。重命名前先决定是否修改这些契约，禁止以 `Try...` 掩盖 void/无输出行为。
- **语义已核实**：`ArrayItemProcessCallback::Equal` 实为赋值/拷贝回调；`ArrayRearrangeHelper::AddField(int64 count)` 是元素数量、`Rearrange(new_array,old_array,index)` 的 `index` 是 field range 排列顺序；`BitsArray::MapData` 是非拥有外部映射；`SplitString::isSeparator` 返回连续分隔符长度；`Size2::Width/Height/Area` 仅属风格一致性。
- **排除项**：`Str.*` 底层 C 风格工具、`AlignUtil.h` / `BitOperations.h` / `CompareUtil.h` / `MemoryAlloc.h` / `MemoryUtil.h` / `ObjectUtil.h` / `EnumUtil.h` / `TypeLimits.h` / `CharType.h` / `StrChar.h` / `TypeInfo.h` / `Inherit.h`、`KeyValue.h` / `Pair.h` / `Extent.h` / `_Object.h` / `ArrayWriter.h` / `StdString.h` 不纳入本轮严格 PascalCase 改名。
- **影响面度量**：直接 include `String.h` 的文件数为 343、直接 include `Smart.h` 的文件数为 144；影响估算按直接 include 计数，不得按文件名子串计数。
- **所有权语义定稿（N15）**：`AutoDelete` / `AutoFree` 的 `Discard()` 表示放弃删除责任但不销毁对象；`Detach()` 表示放弃所有权并返回裸指针；`AutoDeleteArray` / `AutoDeleteObjectArray` 的 `DeleteAll()` 删除全部托管对象并清空，`ReleaseOwnership()` 仅清空指针存储而不删除对象。
- **缺陷修复与 STL 策略（N16–N18）**：`RectScope2::operator-(const N&)` 对坐标做减法；`StdByteBuffer.h` 改用 `ValueArray<uint8_t>` 与非拥有 `ByteStringView`，不得再引入 `<string>` / `<vector>`；`ArrayItemProcess.h` 使用 `mem_compare` / `mem_compare_unsafe`，不得直接调用 `memcmp`。

## 16. String / StringView 迁移示例与返回值契约

| 旧 API | 新 API | 位置域 / 返回值契约 |
|---|---|---|
| `TrimLeft()` / `TrimRight()` | `GetTrimmedLeft()` / `GetTrimmedRight()` | 修剪空白并返回**副本**；`String` 返回 owning `SelfClass`，`StringView` 返回非拥有视图；不修改原对象 |
| `TrimLeft(int)` / `TrimRight(int)` | `DeleteLeadingCharacters(int)` / `DeleteTrailingCharacters(int)` | 就地删除前/后 n 个字符，返回 `bool` |
| `ClipLeft(int)` / `ClipRight(int)` | `KeepLeadingCharacters(int)` / `KeepTrailingCharacters(int)` | 就地仅保留前/后 n 个字符，返回 `bool` |
| `GetChar` / `SetChar` | `TryGetCharAtPosition` / `TrySetCharAtPosition` | 越界返回 `false`，不写输出参数 |
| `Comp` / `CaseComp` | `Compare` / `CompareCaseInsensitive` | 结果 `<0/0/>0`；带长度参数为有界比较，非固定内容比较 |
| `Comp(pos, ...)` / `CaseComp(pos, ...)` | `CompareFromPosition(pos, ...)` / `CompareCaseInsensitiveFromPosition(pos, ...)` | `pos` 为绝对起始位置 |
| `CompContent` / `CaseCompContent` | `CompareFixedContent` / `CompareFixedContentCaseInsensitive` | 返回 `std::strong_ordering`，仅比较给定长度范围内容 |
| `SubString(int,int)` / `SubString(SelfClass&,int,int)` | `GetSubString` / `TryGetSubString` | 返回子串副本 vs 通过输出参数返回 `bool` |
| `FindChar(ch)` / `FindChar(pos,ch)` | `FindCharOffset` / `FindCharOffsetFromPosition` | 返回相对 `pos` 的偏移；`pos=0` 时即全局偏移 |
| `FindChars(sub)` / `FindChars(pos,sub)` | `FindSubStringPosition` / `FindSubStringOffsetFromPosition` | 字面子串搜索；前者返回全局位置，后者返回相对 `pos` 的偏移 |
| `FindString(str,start)` | `FindSubStringPositionFromPosition` | 返回相对字符串开头的全局位置，非相对 `start` 的偏移 |
| `ToLowerCase()` / `ToUpperCase()` | `String`: 保持原名；`StringView`: `ToLowerCaseString()` / `ToUpperCaseString()` | 显式区分返回 owning 字符串与返回视图 |

### 迁移示例

```cpp
// 旧
if (name.FindString(prefix, start) == start && name.Comp(pos, rhs) == 0) { ... }
name.TrimLeft(2);
char c;
if (name.GetChar(0, c)) { ... }

// 新
if (name.FindSubStringPositionFromPosition(prefix, start) == start && name.CompareFromPosition(pos, rhs) == 0) { ... }
name.DeleteLeadingCharacters(2);
char c;
if (name.TryGetCharAtPosition(0, c)) { ... }
```

### 边界用例（已纳入 `StringTest` / `StringViewTest`）

- `FindSubStringOffsetFromPosition(pos, sub)` 返回相对 `pos` 的偏移；`pos=0` 时与 `FindSubStringPosition` 一致；未找到返回 -1。
- `FindSubStringPositionFromPosition(sub, start)` 返回全局位置，不因 `start` 改变坐标系。
- `GetTrimmedLeft/Right` 返回副本或视图，不修改原对象；`DeleteLeading/TrailingCharacters` 就地修改。
- `TryGetCharAtPosition` / `TrySetCharAtPosition` 越界返回 `false`，不写输出参数。
- `StringView::ToLowerCaseString` / `ToUpperCaseString` 返回 owning 字符串，避免与 `String` 的同名返回契约混淆。

## 17. 新增 API 检查清单

1. 名称是否单独说明了**选择依据**、**位置域**和**结果形态**？
2. 与标准库同名者用小写，否则 PascalCase。
3. 是否存在同名重载承担不同选择依据？若有，必须拆名。
4. 尺寸/字节数用 `size_t`。
5. `const` 正确，不用 `const_cast` 逃逸。
6. 需要保序/不保序时，明确选择 `Delete` 还是 `DeleteSwap`。
7. 涉及所有权时，先明确"拥有 / 借用 / 取出 / 归还"，再选择动词。
8. 可能失败且不抛异常的接口用 `Try...` 前缀。
9. 新增行为必须附带 `CMCore/examples/datatype/collection/` 下的测试。
