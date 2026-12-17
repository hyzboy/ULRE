# SKILL: CMCore 完整参考手册

> **何时使用本文档**：当你需要多线程、时间、字符编码、队列/栈/LRU缓存、内存管理、智能指针等功能时，查阅本文档找到正确的 HGL API。**严禁使用 STL 的 `<thread>`, `<mutex>`, `<atomic>`, `<chrono>`, `<queue>`, `<stack>`**。

---

## 目录

1. [线程/并发（Threading）](#1-线程并发threading)
2. [时间（Time）](#2-时间time)
3. [字符编码（Charset / Endian / UTF）](#3-字符编码charset--endian--utf)
4. [集合类型扩展（CMCore Collections）](#4-集合类型扩展cmcore-collections)
5. [内存管理（Memory Management）](#5-内存管理memory-management)
6. [智能指针（Smart Pointers）](#6-智能指针smart-pointers)
7. [对象基类（Object）](#7-对象基类object)
8. [文件系统扩展（Filesystem Extensions）](#8-文件系统扩展filesystem-extensions)
9. [IO 扩展（IO Extensions）](#9-io-扩展io-extensions)
10. [STL → HGL 线程/时间替换速查表](#10-stl--hgl-线程时间替换速查表)

---

## 1. 线程/并发（Threading）

并发相关头文件按职责分层：`hgl/sync/` 放锁、信号量、条件变量和原子类型；`hgl/concurrency/` 放跨线程通信队列及缓冲区；`hgl/thread/` 放线程生命周期和工作池；`hgl/event/` 定义可执行动作，`hgl/async/` 提供异步事件消费器。旧路径与旧名称不再提供兼容转发，请新代码直接使用以下新路径与符号。

### 1.1 原子类型 `Atomic.h` → 替代 `<atomic>`

```cpp
#include <hgl/sync/Atomic.h>

// CN: atom<T> 是 HGL 原子类型入口；原子性只保护该变量，不会自动保护相关复合数据。
// EN: atom<T> is the HGL atomic type; atomicity protects this variable only, not related compound data.
hgl::atom<int>   counter{0};
hgl::atom_bool   flag{false};
hgl::atom_int    index{0};
hgl::atom_int32  ref_cnt{1};
hgl::atom_uint64 timestamp{0};

// CN: 原子读写；若多个原子变量之间存在依赖关系，需另外分析并选择合适的内存序。
// EN: Atomic operations; analyze dependencies across variables and select the appropriate memory order.
counter.fetch_add(1);
bool prev = flag.exchange(true);
int val = index.load();
index.store(42);
```

可用别名：`atom_bool`, `atom_char`, `atom_uchar`, `atom_int`, `atom_uint`, `atom_int32`, `atom_uint32`, `atom_int64`, `atom_uint64`, `atom_float`

---

### 1.2 线程类 `Thread.h` → 替代 `std::thread`

```cpp
#include <hgl/thread/Thread.h>
#include <hgl/time/Time.h>

// CN: 继承 Thread 并重写 Execute。
// EN: Derive from Thread and override Execute.
class MyThread : public hgl::Thread
{
    OBJECT_LOGGER
public:
    bool Execute() override
    {
        // CN: 返回 true 表示允许下一轮；请求停止后应尽快从工作循环返回。
        // EN: Return true to permit another iteration; exit promptly after stop is requested.
        LogInfo(u8"线程帧执行");
        hgl::SleepSecond(0.01);
        return true;
    }
};

// CN: 创建方负责线程对象的生命周期，不能在线程运行时销毁。
// EN: The creator owns the thread object's lifetime and must not destroy it while running.
MyThread thread;
thread.Start();              // CN: 启动线程。 EN: Start the thread.
// ...
thread.StopAndJoin();        // CN: 请求协作式停止并等待结束、回收平台句柄。 EN: Request cooperative stop, wait for exit, and reclaim the platform handle.

// CN: 管理器只借用线程指针，不拥有或销毁线程对象。
// EN: The manager borrows thread pointers and does not own or delete the objects.
MyThread first;
MyThread second;
hgl::MultiThreadManage<MyThread> mgr;
mgr.Add(&first);
mgr.Add(&second);
mgr.Start();        // CN: 启动所有线程。 EN: Start all threads.
mgr.Close();        // CN: 请求停止并 Join，然后清空指针集合。 EN: Request stop, join all threads, then clear the pointer set.
```

---

### 1.3 互斥锁 `Mutex.h` → 替代 `std::mutex` / `std::lock_guard`

```cpp
#include <hgl/sync/Mutex.h>

hgl::Mutex mutex;

// CN: 手动加锁和解锁。 EN: Lock and unlock manually.
mutex.Lock();
// ... 访问共享数据 ...
mutex.Unlock();

// CN: 非阻塞尝试加锁。 EN: Try to acquire the lock without blocking.
if (mutex.TryLock()) {
    // ... 
    mutex.Unlock();
}

// CN: 使用 RAII 自动释放锁。 EN: Use RAII to release the lock automatically.
{
    hgl::MutexLock lock(&mutex);  // CN: 构造时自动 Lock。 EN: Locks during construction.
    // ... 访问共享数据 ...
}   // CN: 析构时自动 Unlock。 EN: Unlocks during destruction.

// 带数据的线程安全对象
hgl::MutexObject<MyData> safe_obj;
safe_obj.Lock();
safe_obj->DoSomething();    // CN: operator-> 本身不加锁；调用方必须显式持锁。 EN: operator-> does not lock; the caller must hold the mutex explicitly.
safe_obj.Unlock();
```

---

### 1.4 读写锁 `RWLock.h` → 替代 `std::shared_mutex`

```cpp
#include <hgl/sync/RWLock.h>

hgl::RWLock rw;

// CN: 读锁允许多个读线程同时持有。 EN: Multiple reader threads may hold a read lock concurrently.
rw.ReadLock();
// ... 只读访问 ...
rw.ReadUnlock();

// CN: 写锁提供独占访问。 EN: A write lock provides exclusive access.
rw.WriteLock();
// ... 修改数据 ...
rw.WriteUnlock();

// CN: 使用 RAII 管理读锁。 EN: Manage the read lock with RAII.
{
    hgl::ReadLockGuard read_guard(rw);   // CN: 构造时获取 ReadLock。 EN: Acquires the read lock on construction.
    // ...
}   // CN: 析构时 ReadUnlock。 EN: Releases the read lock on destruction.

// CN: 使用 RAII 管理写锁。 EN: Manage the write lock with RAII.
{
    hgl::WriteLockGuard write_guard(rw); // CN: 构造时获取 WriteLock。 EN: Acquires the write lock on construction.
    // ...
}   // CN: 析构时 WriteUnlock。 EN: Releases the write lock on destruction.
```

---

### 1.5 信号量 `Semaphore.h`

```cpp
#include <hgl/sync/Semaphore.h>

hgl::Semaphore sem(10);  // CN: 最大许可数为 10，初始可用许可数为 0。 EN: Maximum count is 10; initially there are no permits.

// CN: 生产者发布许可。 EN: Producer posts a permit.
sem.Post(1);                // CN: 发布 1 个许可。 EN: Post one permit.

// CN: 消费者获取许可。 EN: Consumer acquires permits.
sem.Acquire();              // CN: 阻塞等待一个许可。 EN: Block until one permit is available.
sem.Acquire(5.0);           // CN: 最多等待 5 秒。 EN: Wait up to five seconds.
bool ok = sem.TryAcquire(); // CN: 非阻塞尝试。 EN: Try without blocking.
```

---

### 1.6 条件变量 `CondVar.h`

```cpp
#include <hgl/sync/CondVar.h>

hgl::Mutex mutex;
hgl::CondVar cond;

// CN: 等待线程：条件状态由同一把互斥锁保护，并在 while 循环中重复检查谓词，
//     因为通知可能早到，也可能发生虚假唤醒。
// EN: Waiter: protect the predicate with the same mutex and recheck it in a while loop,
//      because notifications may arrive early and wakeups may be spurious.
mutex.Lock();
while (!ready)
    cond.Wait(&mutex);      // CN: 等待时释放 mutex，返回前重新持有。 EN: Releases the mutex while waiting and reacquires it before returning.
mutex.Unlock();

// CN: 通知线程在持锁时更新谓词并发送通知。
// EN: Notifier updates the predicate and signals while holding the mutex.
mutex.Lock();
ready = true;                // CN: 更新受 mutex 保护的谓词。 EN: Update the mutex-protected predicate.
cond.Signal();               // CN: 唤醒一个等待线程。 EN: Wake one waiter.
mutex.Unlock();
// CN: 若需唤醒所有等待者，可在同一临界区将 Signal 换为 Broadcast。
// EN: To wake all waiters, replace Signal with Broadcast in the same critical section.
```

---

### 1.7 并发队列与批处理邮箱

`SpscQueue` 是有界单生产者/单消费者队列；`DuplexQueue` 将两个 SPSC 队列组合成请求/响应通道。`SwapMailbox` 面向多生产者、单消费者的批量交付，`TaskQueue` 提供带关闭/排空语义的多生产者、多消费者任务队列。

```cpp
#include <hgl/concurrency/SpscQueue.h>
#include <hgl/concurrency/SwapMailbox.h>
#include <hgl/concurrency/TaskQueue.h>

hgl::SpscQueue<uint32> samples(1024);
samples.Push(42);
uint32 sample;
if (samples.Pop(sample)) { /* CN: 已成功取出一个值，可在此处理。 EN: A value was popped successfully and can now be processed. */ }

hgl::SwapMailbox<uint32> mailbox;
mailbox.Post(7);
if (mailbox.TrySwap()) {
    hgl::ValueArray<uint32> &batch = mailbox.GetReceive();
    // CN: 批次处理完毕后必须释放接收缓冲区，不要跨释放保存其引用。
    // EN: Release the receive buffer after processing; do not retain its reference past release.
    mailbox.ReleaseReceive();
}

hgl::TaskQueue<uint32> tasks;
tasks.Submit(9);
tasks.Close(); // CN: 拒绝新提交；消费者仍可处理已接受任务。 EN: Reject new submissions; consumers can drain accepted tasks.
```

`SpscQueue<T>` 要求 T 可平凡复制，且严格只有一个生产者和一个消费者；队列满时 Push 返回 false，不覆盖旧值。`SwapMailbox<T>` 的接收批次在调用 `ReleaseReceive()` 前持续占用接收缓冲区；`Close()` 会拒绝新投递并唤醒等待者，但保留已接受数据供消费者排空。`TaskQueue<T>` 关闭后同样可以排空已有任务；`CloseAndCancel()` 取出的未处理任务由调用方负责处置。

---

### 1.8 异步事件分发

```cpp
#include <hgl/async/AsyncEvent.h>

hgl::AsyncEventQueue queue;
hgl::AsyncEventThread worker(&queue);
worker.Start(); // CN: 由唯一消费者线程批量处理事件。 EN: Start the single consumer thread that processes event batches.

// CN: 队列只借用事件指针；对象须活到 Execute 返回，且由调用方销毁。
// EN: The queue borrows the event pointer; the caller owns it and keeps it alive until Execute returns.
hgl::EventAction *event = /* caller-owned action */;
hgl::PostAsyncEvent(&queue, event);
worker.StopAndJoin(); // CN: 关闭邮箱并排空已接受批次后结束。 EN: Close the mailbox, drain accepted batches, and join.
```

### 1.9 环形缓冲 `RingBuffer.h`

```cpp
#include <hgl/concurrency/RingBuffer.h>

hgl::RingBuffer<uint8> ring(4096);      // CN: 固定 4096 个 uint8 槽位。 EN: Fixed capacity of 4096 uint8 slots.

// CN: Safe* 是便捷的一次性加锁访问；分段读写须配对 Safe*Start 与 Safe*End。
// EN: Safe* provides single-call locked access; pair segmented operations with Safe*Start and Safe*End.
ring.SafeWrite(data, size);

ring.SafeRead(buf, size);
int avail = ring.SafeGetReadSize();
```

`RingBuffer` 的基础 Start/Read/End 接口不自动加锁；多个线程共享时使用 Safe* 接口。分段访问只有在 Start 返回正值后才持有锁，必须配对 End。安全 TryStart 返回负值表示锁忙、零表示无可用数据或空间，这两种情况下都不可再调用 End。`RingInputStream` 与 `RingOutputStream` 不拥有底层缓冲区。

---

## 2. 时间（Time）

### 2.1 基础时间函数 `Time.h`

```cpp
#include <hgl/time/Time.h>

// 系统时间（Unix 纪元起）
uint64 ms  = hgl::GetTimeMs();          // 毫秒
uint64 us  = hgl::GetTimeUs();          // 微秒
double sec = hgl::GetTimeSec();         // 秒（高精度浮点）
double local = hgl::GetLocalTimeSec();  // 本地时间（含时区）

// 程序运行时间
uint64 up_ms  = hgl::GetUptimeMs();
uint64 up_us  = hgl::GetUptimeUs();
double up_sec = hgl::GetUptimeSec();

// 休眠
hgl::SleepSecond(0.1);                 // 休眠 100 毫秒

// Unix 时间戳
uint64 unix_sec = hgl::GetUnixTimestampSec();
uint64 unix_ms  = hgl::GetUnixTimestampMs();
uint64 unix_us  = hgl::GetUnixTimestampUs();

// 计时示例
double start = hgl::GetUptimeSec();
// ... 执行操作 ...
double elapsed = hgl::GetUptimeSec() - start;
```

---

### 2.2 时间戳类 `Timestamp.h`

```cpp
#include <hgl/time/Timestamp.h>

// 创建时间戳
hgl::Timestamp now = hgl::Timestamp::Now();
hgl::Timestamp t = hgl::Timestamp::FromUnixSeconds(1700000000ULL);
hgl::Timestamp t2 = hgl::Timestamp::FromUnixMilliseconds(1700000000000ULL);

// 格式转换
uint64 unix_sec = now.ToUnixSeconds();
uint64 unix_ms  = now.ToUnixMilliseconds();
uint64 win_ts   = now.ToWindows();          // Windows FILETIME
uint64 uuid7    = now.ToUUIDv7();           // UUIDv7 时间戳

// 时间运算
hgl::Timestamp tomorrow = now.AddDays(1);
hgl::Timestamp later    = now.AddHours(2).AddMinutes(30);
hgl::Timestamp earlier  = now.SubSeconds(3600);

// 原地修改
now.AddDaysInplace(7);

// 时间差（返回整数）
int64 diff_sec  = now.DiffSeconds(t);
int64 diff_days = now.DiffDays(t);

// 比较
bool newer = (now > t);
bool same  = (now == t2);

// 算术运算符（加减秒数）
hgl::Timestamp next = now + 60;     // 加 60 秒
int64 delta = now - t;              // 秒数差
```

---

### 2.3 时间结构 `DateTime.h`

```cpp
#include <hgl/time/DateTime.h>

// 当天时间
hgl::TimeOfDay tod;         // 默认构造，读取当前时间
int h = tod.GetHour();
int m = tod.GetMinute();
int s = tod.GetSecond();
int day_sec = tod.GetDaySeconds(); // 今天过了多少秒

// 完整日期时间（DateTime 继承自 TimeOfDay）
hgl::DateTime dt;           // 读取当前日期时间
int year  = dt.GetYear();
int month = dt.GetMonth();
int day   = dt.GetDay();
```

---

## 3. 字符编码（Charset / Endian / UTF）

### 3.1 字节序工具 `Endian.h`

```cpp
#include <hgl/Endian.h>

// 字节序交换（任意类型）
uint16 v16 = hgl::endian::EndianSwap(value16);
uint32 v32 = hgl::endian::EndianSwap(value32);
uint64 v64 = hgl::endian::EndianSwap(value64);

// 平台统一转换（将数据转换为大/小端存储）
hgl::endian::ToBigEndian(&data, count);         // 原地转换为大端
hgl::endian::ToLittleEndian(&data, count);      // 原地转换为小端
hgl::endian::ToBigEndian(dst, src, count);      // 带类型转换的目标拷贝

// BOM 检测
const void *file_data = ...;
hgl::endian::ByteOrderMask bom = hgl::endian::CheckBOM(file_data);
if (bom == hgl::endian::ByteOrderMask::UTF8)   { /* UTF-8 with BOM */ }
if (bom == hgl::endian::ByteOrderMask::UTF16LE){ /* UTF-16 LE */ }
```

---

### 3.2 字符集转换 `Charset.h`

```cpp
#include <hgl/Charset.h>

// 内置字符集
hgl::CharSet cs = hgl::UTF8CharSet;
hgl::CharSet cs2 = hgl::UTF16LECharSet;

// 转换到 UTF-16
u16char *u16_buf = nullptr;
int len = hgl::to_utf16(hgl::UTF8CharSet, &u16_buf, (const void *)u8_data, byte_size);
// 用完后 delete[] u16_buf

// 转换到 UTF-8
u8char *u8_buf = nullptr;
int len2 = hgl::to_utf8(hgl::UTF16LECharSet, &u8_buf, utf16_data, char_count);
// 用完后 delete[] u8_buf

// BOM → CharSet
hgl::endian::BOMFileHeader bom_hdr = ...;
hgl::CharSet detected;
hgl::BOM2CharSet(&detected, &bom_hdr);
```

---

### 3.3 UTF-8 ↔ UTF-16 转换 `utf.h`

```cpp
#include <hgl/utf.h>

// U8String → U16String
hgl::U8String u8s = U8_TEXT("你好世界");
hgl::U16String u16s = hgl::to_u16(u8s);

// U16String → U8String
hgl::U8String back = hgl::to_u8(u16s);

// 跨平台路径转换
hgl::OSString os_path = hgl::ToOSString(u8_text);    // UTF-8 → OSString（Win: UTF-16；非Win: 原样）
hgl::U8String u8_path = hgl::ToU8String(os_path);    // OSString → UTF-8

// 原始字符指针转换
u16char *u16_ptr = hgl::u8_to_u16(u8_ptr);           // 返回 new[] 分配的缓冲，需 delete[]
u8char  *u8_ptr2 = hgl::u16_to_u8(u16_ptr);          // 返回 new[] 分配的缓冲，需 delete[]
```

---

## 4. 集合类型扩展（CMCore Collections）

### 4.1 队列 `Queue.h` → 替代 `std::queue`

> 仅支持 trivially copyable 类型；非平凡类型请用 `Queue<T*>`

```cpp
#include <hgl/type/Queue.h>

hgl::Queue<int> q;

// 入队
q.Push(1);
q.Push(2);
q.Push(3);

int buf[] = {4, 5, 6};
q.Push(buf, 3);             // 批量入队

// 出队
int val;
bool ok = q.Pop(val);       // 取出并前进

// 只读（不前进）
bool has = q.Peek(val);

int count = q.GetCount();
bool empty = (q.GetCount() == 0);

q.Clear();                  // 清空（保留内存）
q.Free();                   // 清空并释放内存
```

---

### 4.2 栈 `Stack.h` → 替代 `std::stack`

> 仅支持 trivially copyable 类型；非平凡类型请用 `Stack<T*>`

```cpp
#include <hgl/type/Stack.h>

hgl::Stack<int> s;

// 压栈/弹栈
s.Push(10);
s.Push(20);

int top;
s.Pop(top);                 // 弹出（移除并返回）
int &peek = s.Peek();       // 查看栈顶（不移除）

int count = s.GetCount();
bool empty = s.IsEmpty();
const int *data = s.GetData();
```

---

### 4.3 LRU 缓存 `LRUCache.h`

```cpp
#include <hgl/type/LRUCache.h>

// 继承 LRUCache，重写 Create/Clear
class TexCache : public hgl::LRUCache<OSString, Texture*>
{
protected:
    bool Create(const OSString &key, Texture *&val) override
    {
        val = LoadTexture(key);
        return val != nullptr;
    }
    void Clear(const OSString &key, Texture *&val) override
    {
        delete val;
        val = nullptr;
    }
public:
    TexCache(int capacity) : LRUCache(capacity) {}
};

TexCache cache(64);  // 最多缓存 64 个纹理

Texture *t = nullptr;
cache.Get(OS_TEXT("rock.png"), t);      // 如果不存在则自动 Create
cache.Find(OS_TEXT("rock.png"), t);     // 如果不存在则不创建，返回 false

int used = cache.GetCount();
int free = cache.GetFreeCount();
```

---

### 4.4 平铺有序映射 `FlatOrderedMap.h`

适用于静态/半静态数据、需要序列化的场景（K、V 均须 trivially copyable）：

```cpp
#include <hgl/type/FlatOrderedMap.h>

hgl::FlatOrderedMap<int, float> fmap;

// 增删查
fmap.Add(3, 3.14f);
fmap.Add(1, 1.0f);       // 自动有序排列

float *v = fmap.Find(1);  // 找不到返回 nullptr
fmap.Delete(3);

int count = fmap.GetCount();

// 直接访问底层连续数组（序列化友好）
const int   *keys   = fmap.GetKeys();
const float *values = fmap.GetValues();
```

---

### 4.5 平铺有序集合 `FlatOrderedSet.h`

适用于需要连续内存且元素偶尔修改的场景：

```cpp
#include <hgl/type/FlatOrderedSet.h>

hgl::FlatOrderedSet<int> fset;

fset.Add(5);
fset.Add(2);
fset.Add(8);
// 自动有序: 2, 5, 8

bool has = fset.Find(5);    // 二分查找，O(log n)
fset.Delete(2);

int count = fset.GetCount();
const int *data = fset.GetData();   // 连续数组指针（可直接序列化）
```

---

### 4.6 有序映射 `OrderedMap.h`（基于 absl::btree_map）

适用于频繁插入删除且需有序遍历的场景：

```cpp
#include <hgl/type/OrderedMap.h>

hgl::OrderedMap<AnsiString, int> omap;

omap.Add("b", 2);
omap.Add("a", 1);       // 自动按 key 排序

int *v = omap.Find("a");    // 找不到返回 nullptr
omap.Delete("b");

// 有序遍历
for (auto &pair : omap) { /* pair.key, pair.value */ }

// 前缀查找
auto range = omap.FindRange("prefix");  // lower/upper bound
```

---

### 4.7 有序集合 `OrderedSet.h`（基于 absl::btree_set）

```cpp
#include <hgl/type/OrderedSet.h>

hgl::OrderedSet<int> oset;

oset.Add(3);
oset.Add(1);    // 自动有序: 1, 3

bool has = oset.Find(3);
oset.Delete(1);
int count = oset.GetCount();

for (auto v : oset) { /* 有序遍历 */ }
```

---

### 4.8 字符串视图 `StringView.h`

非拥有型只读字符串视图（不分配内存）：

```cpp
#include <hgl/type/StringView.h>

hgl::AnsiStringView view("hello", 5);  // 不拷贝数据
const char *ptr = view.data();
int len = (int)view.size();

// 从 AnsiString 构造
AnsiString s = "world";
hgl::AnsiStringView sv(s.c_str(), s.GetLength());
```

---

## 5. 内存管理（Memory Management）

### 5.1 内存块 `MemoryBlock.h`

```cpp
#include <hgl/type/MemoryBlock.h>

hgl::MemoryBlock mb;

mb.Reserve(4096);                       // 预留 4096 字节
void *ptr = mb.Get();                   // 获取数据指针
void *ptr2 = mb.Get(128);              // 从偏移 128 开始

mb.Write(0, src_data, 64);             // 向偏移 0 写入 64 字节
mb.Move(128, 0, 64);                   // 块内移动
mb.Clear();                            // 清零内容（保留分配）
mb.Free();                             // 释放内存
uint64 size = mb.GetSize();
```

---

### 5.2 通用连续区间分配器 `RangeAllocator.h`

适用于字节、元素、块号等连续逻辑区间管理（GPU 缓冲区子分配、BlockPool、几何顶点池等共用）：

```cpp
#include <hgl/type/RangeAllocator.h>

hgl::RangeAllocator alloc;
alloc.Init(1024, 16);                           // 容量 1024 逻辑单位，起点按 16 对齐

hgl::RangeAllocation allocation;
if (alloc.Acquire(8, allocation)) {
    uint64 start = allocation.GetOffset();      // 起始逻辑单位
    uint64 count = allocation.GetSize();        // 申请长度
    bool active  = alloc.IsAllocated(allocation);

    alloc.Release(allocation);                  // 自动合并相邻空闲段；旧句柄不可再次释放
}
```

- `RangeAllocation` 携带分配器身份与代际；同址复用、`Reset`/`Init` 后旧句柄不会被误认作新分配。
- `(offset,size)` 重载仅保留给无身份需求的历史调用方；需要防 ABA 的场景使用句柄重载。
- 分配器不解释单位，不持有 GPU 资源，也不判断 GPU 是否完成；延迟退休由上层完成证据协调。
- `BlockPool` / `TypedBlockAllocator` 在其上提供 `uint32` 块号和固定容量类型化对象分配。

---

## 6. 智能指针（Smart Pointers）

### 6.1 `Smart.h` — SharedPtr / WeakPtr

```cpp
#include <hgl/type/Smart.h>

// SharedPtr（强引用）
hgl::SharedPtr<MyObject> sp(new MyObject());
sp->DoSomething();

// 拷贝（增加引用计数）
hgl::SharedPtr<MyObject> sp2 = sp;

// WeakPtr（弱引用，不阻止析构）
hgl::WeakPtr<MyObject> wp = sp.GetWeak();

// 从 WeakPtr 提升为 SharedPtr
hgl::SharedPtr<MyObject> locked = wp.Lock();
if (locked) {
    locked->DoSomething();
}

// AutoDelete（离开作用域后自动 delete）
hgl::AutoDelete<MyObject> ad(new MyObject());
ad->DoSomething();

// AutoDeleteArray（delete[]）
hgl::AutoDeleteArray<uint8> buf(new uint8[1024]);
buf[0] = 0xFF;
```

---

## 7. 对象基类（Object）

### 7.1 `Object.h` — 对象基类（身份 + 生命周期 + 日志）

```cpp
#include<hgl/object/Object.h>

class MyResource : public hgl::Object
{
public:

    HGL_OBJECT(MyResource,hgl::Object)          // 必须写在 public: 区段内

protected:

    bool OnInit() override                      // 纯虚：派生类必须实现
    {
        LogInfo(u8"申请资源");
        return(true);
    }

    void OnRelease() override                   // 纯虚：派生类必须实现
    {
        LogInfo(u8"释放资源");
    }
};

MyResource res;
res.SetInstanceName(OS_TEXT("main-texture"));   // 人类可读名，不承担唯一标识
res.Init();                                     // 失败返回false

res.GetObjectId();          // 进程内唯一ID（构造时分配）
res.GetTypeId();            // 类型ID（由类型名FNV1a计算）
res.GetTypeName();          // 类型名
res.IsA<hgl::Object>();     // 类型链判定
res.Cast<MyResource>();     // 类型不匹配返回nullptr
res.IsInitialized();

res.Release();              // 幂等
```

要点：
- `Init()`/`Release()` 是非虚模板方法，负责状态机与生命周期事件；派生类只实现 `OnInit()`/`OnRelease()`。
- `Init()` 幂等（已初始化返回 true）；`Release()` 幂等；析构时若仍处于 `Initialized`/`InitFailed` 状态会输出 `LogError` 违规告警。
- 内置 `protected logger::ObjectLogger Log`，`Init()` 成功后自动 `BindObjectIdentity()`；因此派生类**不要**再用 `OBJECT_LOGGER` 宏（会重名）。
- `HGL_OBJECT_WITH_LEVEL(类名,父类名,默认级别)` 可指定该类型日志类别的默认级别。
- 可选覆盖 `OnLifecycleEvent(ObjectLifecycleEvent)` 接生命周期事件（供诊断工具/对象查看器）。
- 仍禁止拷贝/移动（`NO_COPY` + `NO_MOVE`）。

### 7.2 `RefObject.h` — 引用计数对象与 `RefPtr<T>`

```cpp
#include<hgl/object/RefObject.h>

class SharedBuffer : public hgl::RefObject
{
public:

    HGL_OBJECT(SharedBuffer,hgl::RefObject)

protected:

    bool OnInit() override { return(true); }
    void OnRelease() override {}
};

// AutoDestroy（默认）：引用归零会 Release() 并 delete 自身
hgl::RefPtr<SharedBuffer> buf(new SharedBuffer());
buf->RefInc();          // +1
buf->RefDec();          // -1；归零时按策略销毁

buf->GetRefCount();
buf->SetRefZeroPolicy(hgl::RefZeroPolicy::KeepMetaUnloadPayload);

// RefPtr 语义
hgl::RefPtr<SharedBuffer> a(new SharedBuffer());
hgl::RefPtr<SharedBuffer> b=a;      // 拷贝：RefInc
a.Reset();                          // RefDec
SharedBuffer *raw=a.Detach();       // 交出所有权，不 RefDec
```

策略：`RefZeroPolicy::AutoDestroy`（引用归零 → `Release()` + `delete this`）、`RefZeroPolicy::KeepMetaUnloadPayload`（引用归零 → 只 `Release()`，对象壳保留）。

> `AutoDestroy` 下**不得在栈上创建对象**，必须由 `RefPtr<>` 持有。

### 7.3 `MetaObject.h` — meta 与负载分离的对象

> **归属已迁移**：`MetaObject` 现由公共库 **CMAssetsManage** 提供
> （`CMAssetsManage/inc/hgl/object/MetaObject.h` + `src/MetaObject.cpp`）。
> 头文件路径保持 `hgl/object/`，`#include` 写法不变；CMCore 只保留
> `Object` / `RefObject` / `ObjectIdentity` / `TickObject`。
> 之所以搬走：只有带可卸载载荷的资产（`GeometryAsset` / `TextureAsset` / `LoadedFile`）需要它，
> CMCore 不应为了一个资产层基类反向依赖资产语义。

```cpp
#include<hgl/object/MetaObject.h>

class TextureAsset : public hgl::MetaObject
{
public:

    HGL_OBJECT(TextureAsset,hgl::MetaObject)

protected:

    bool OnLoadPayload() override      // 纯虚：按 GetMeta() 加载资源
    {
        return(!GetMeta().source_path.IsEmpty());
    }

    void OnUnloadPayload() override    // 释放运行时资源，meta 保留
    {
    }

    bool OnInitMeta() override { return(true); }   // 可选
    void OnReleaseMeta() override {}               // 可选
};

hgl::RefPtr<TextureAsset> tex(new TextureAsset());

tex->GetMeta().source_path=OS_TEXT("res/tex/a.png");   // 先填 meta
tex->Init();                     // meta 层初始化
tex->LoadPayload();              // MetaOnly → Resident
tex->UnloadPayload();            // Resident → MetaOnly（meta 仍在）
tex->IsPayloadResident();
tex->GetPayloadState();          // PayloadState::MetaOnly / Resident / ...
tex->Release();                  // 卸载负载 + 释放 meta → Disposed
```

两层契约：

| 层 | 钩子 | 触发时机 |
|----|------|---------|
| meta | `OnInitMeta()` / `OnReleaseMeta()` | `Init()` / `Release()` |
| 负载 | `OnLoadPayload()` / `OnUnloadPayload()` | `LoadPayload()` / `UnloadPayload()` |

`MetaObject` 默认策略是 `KeepMetaUnloadPayload`：引用归零只卸载负载，meta 壳保留，可再次 `LoadPayload()` 复用（重载时无需重新解析资源头）。`MetaObject` 把 `OnInit`/`OnRelease` 声明为 `final`，禁止绕过双层契约。

### 7.4 `ObjectIdentity.h` — 对象身份与类型注册

```cpp
#include <hgl/object/ObjectIdentity.h>

// 对象唯一ID（进程内单调递增）
const hgl::ObjectId object_id = hgl::AllocateObjectId();

// 类型ID：由类型名 UTF-8 字节的 FNV1a 计算，跨进程/跨平台稳定
const hgl::ObjectTypeId type_id = hgl::ComputeObjectTypeId(OS_TEXT("MyRenderer"));

// 注册类型（幂等），同时自动注册对应的日志类别
const hgl::ObjectTypeInfo *info = hgl::RegisterObjectType(OS_TEXT("MyRenderer"), nullptr, hgl::LogLevel::Info);
// info->type_id / info->category_id / info->parent_type
// info->IsDerivedFrom(other_type_id)

// 反查
const hgl::ObjectTypeInfo *found = hgl::FindObjectType(type_id);
const uint type_count = hgl::GetObjectTypeCount();
```

约束：
- `type_name` 必须是进程生命周期稳定的字符串常量（注册表只保存指针，不复制）。
- 类型注册表使用静态存储，`ObjectTypeInfo*` 指针在进程内始终有效，容量 1024 种类型。
- 与日志关联见 `.ai/skills/SKILL_LOGGING_REFERENCE.md` 的「对象身份与日志关联」一节（`ObjectLogger::BindObjectIdentity()`）。

完整可运行验证见 `CMAssetsManage/test/MetaObjectTest.cpp`（构建目标与 ctest 名 `MetaObjectTest`；原位于 `CMCore/examples/system/`，后随 MetaObject 下沉到 CMAssetsManage）：用例 1 验证 `Object` 身份与 `Init`/`Release` 幂等，用例 2 验证 `RefObject` 计数归零自动销毁，用例 3 验证 `MetaObject` 卸载资源保留 meta 并可重载。退出码 0 即全部通过。

---

## 8. 文件系统扩展（Filesystem Extensions）

### 8.1 文件枚举 `EnumFile.h`

```cpp
#include <hgl/filesystem/EnumFile.h>

// 继承 EnumFile，重写回调方法
class MyFileEnumerator : public hgl::filesystem::EnumFile
{
    OBJECT_LOGGER
protected:
    void ProcFile(hgl::filesystem::EnumFileConfig *cfg, hgl::filesystem::FileInfo &fi) override
    {
        LogInfo(u8"找到文件: %s", fi.fullname);
    }
    void ProcFolderBegin(hgl::filesystem::EnumFileConfig *parent, hgl::filesystem::EnumFileConfig *cur, hgl::filesystem::FileInfo &fi) override
    {
        LogInfo(u8"进入目录: %s", fi.name);
    }
};

MyFileEnumerator enumerator;
hgl::filesystem::EnumFileConfig cfg(OS_TEXT("/path/to/dir"));
cfg.proc_file   = true;
cfg.proc_folder = true;
cfg.sub_folder  = true;     // 递归子目录
enumerator.Enum(&cfg);
```

---

### 8.2 路径操作 `Filename.h`

```cpp
#include <hgl/filesystem/Filename.h>

// 路径拼接（推荐使用 JoinPath 系列）
OSString full = hgl::filesystem::JoinPathWithFilename(
    OS_TEXT("/base/dir"),
    OS_TEXT("file.txt")
);
// → "/base/dir/file.txt"

// 获取文件名（去掉目录）
OSString name = hgl::filesystem::GetFilename(OS_TEXT("/path/to/file.txt"));
// → "file.txt"

// 获取扩展名
OSString ext = hgl::filesystem::GetExtName(OS_TEXT("file.txt"));
// → "txt"（不含点）

// 获取不含扩展名的文件名（stem）
OSString stem = hgl::filesystem::GetMainFilename(OS_TEXT("file.txt"));
// → "file"

// 获取目录部分
OSString dir = hgl::filesystem::GetFilePath(OS_TEXT("/path/to/file.txt"));
// → "/path/to"

// 替换扩展名
OSString renamed = hgl::filesystem::ChangeExtName(
    OS_TEXT("model.fbx"),
    OS_TEXT("hgl")
);
// → "model.hgl"
```

---

## 9. IO 扩展（IO Extensions）

### 9.1 文本逐行解析 `TextInputStream.h`

```cpp
#include <hgl/io/TextInputStream.h>
#include <hgl/io/FileInputStream.h>

// 实现解析回调
class MyLineParser : public hgl::io::TextInputStream::ParseCallback<char>
{
public:
    bool OnLine(char *text, int len) override
    {
        // 处理一行文本 text（长度 len，不含换行符）
        AnsiString line(text, len);
        GLogInfo(u8"读到行: %s", line.c_str());
        return true;    // 返回 false 则停止解析
    }
};

// 使用
hgl::io::FileInputStream fis;
fis.Open(OS_TEXT("config.txt"));

hgl::io::TextInputStream tis(&fis);

MyLineParser parser;
tis.SetParseCallback<char>(&parser);
int lines = tis.Run();
```

---

### 9.2 文本输出流 `TextOutputStream.h`

```cpp
#include <hgl/io/TextOutputStream.h>
#include <hgl/io/FileOutputStream.h>

// 创建 UTF-8 文本输出流
hgl::io::FileOutputStream *fos = hgl::io::CreateFileOutputStream(OS_TEXT("out.txt"));

hgl::io::UTF8TextOutputStream *tos =
    hgl::io::CreateTextOutputStream<char>(fos);  // fos 的所有权转移给 tos

tos->WriteBOM();                                // 写入 UTF-8 BOM（可选）
tos->WriteLine(U8_TEXT("第一行"));
tos->WriteLine(U8_TEXT("第二行"));

// 写入字符串列表
U8StringList lines;
lines.Add(U8_TEXT("item1"));
lines.Add(U8_TEXT("item2"));
tos->WriteText(lines);                         // 每项写一行

delete tos;  // 析构时自动 delete fos
```

---

### 9.3 加载文本文件快捷函数 `LoadString.h`

```cpp
#include <hgl/io/LoadString.h>

// 加载整个文本文件为 U8String
U8String content;
int chars = hgl::LoadStringFromTextFile(content, OS_TEXT("readme.txt"));
if (chars < 0) { GLogError(u8"加载失败"); }

// 加载为 U16String
U16String wcontent;
hgl::LoadStringFromTextFile(wcontent, OS_TEXT("readme.txt"));
```

---

### 9.4 加载文本文件为行列表 `LoadStringList.h`

```cpp
#include <hgl/io/LoadStringList.h>

U8StringList lines;
int count = hgl::LoadStringListFromTextFile(lines, OS_TEXT("list.txt"));
for (int i = 0; i < count; i++) {
    GLogInfo(u8"行 %d: %s", i, lines[i].c_str());
}
```

---

### 9.5 内存映射文件 `MMapFile.h`

```cpp
#include <hgl/io/MMapFile.h>

// 只读映射（最常用）
hgl::MMapFile::Error err;
hgl::MMapFile *mf = hgl::OpenMMapFileOnlyRead(OS_TEXT("big_file.bin"), &err);
if (!mf) { GLogError(u8"映射失败: %d", (int)err); }

const void *data = mf->data();
size_t size = mf->size();
// 直接访问 data，无需 Read()
delete mf;  // 解除映射

// 创建可写映射（新建文件）
hgl::MMapFile *wmf = hgl::CreateMMapFile(OS_TEXT("new_file.bin"), 1024*1024);
uint8 *wdata = (uint8 *)wmf->data();
wdata[0] = 0xFF;
delete wmf;
```

---

## 10. STL → HGL 线程/时间替换速查表

| 禁止使用 (STL)                        | 必须使用 (HGL)                              | 头文件                              |
|--------------------------------------|---------------------------------------------|-------------------------------------|
| `std::thread`                        | `hgl::Thread`                               | `<hgl/thread/Thread.h>`             |
| `std::mutex`                         | `hgl::Mutex`                          | `<hgl/sync/Mutex.h>`        |
| `std::lock_guard<mutex>`             | `hgl::MutexLock`                      | `<hgl/sync/Mutex.h>`        |
| `std::unique_lock<mutex>`            | `hgl::MutexLock`                      | `<hgl/sync/Mutex.h>`        |
| `std::shared_mutex`                  | `hgl::RWLock`                               | `<hgl/sync/RWLock.h>`             |
| `std::shared_lock`                   | `hgl::ReadLockGuard`                         | `<hgl/sync/RWLock.h>`             |
| `std::unique_lock<shared_mutex>`     | `hgl::WriteLockGuard`                        | `<hgl/sync/RWLock.h>`             |
| `std::atomic<T>`                     | `hgl::atom<T>`                              | `<hgl/sync/Atomic.h>`             |
| `std::atomic<int>`                   | `hgl::atom_int`                             | `<hgl/sync/Atomic.h>`             |
| `std::atomic<bool>`                  | `hgl::atom_bool`                            | `<hgl/sync/Atomic.h>`             |
| `std::counting_semaphore`            | `hgl::Semaphore`                            | `<hgl/sync/Semaphore.h>`          |
| `std::condition_variable`            | `hgl::CondVar`                              | `<hgl/sync/CondVar.h>`            |
| `std::queue<T>`                      | `hgl::Queue<T>`                             | `<hgl/type/Queue.h>`                |
| `std::stack<T>`                      | `hgl::Stack<T>`                             | `<hgl/type/Stack.h>`                |
| `std::chrono::high_resolution_clock` | `hgl::GetUptimeSec()` / `hgl::GetTimeMs()`  | `<hgl/time/Time.h>`                 |
| `std::chrono::system_clock`          | `hgl::GetUnixTimestampSec()`                | `<hgl/time/Time.h>`                 |
| 自定义时间戳类型                       | `hgl::Timestamp`                            | `<hgl/time/Timestamp.h>`            |
| `this_thread::sleep_for`             | `hgl::SleepSecond(seconds)`                 | `<hgl/time/Time.h>`                 |
| `std::map<K,V>`（有序，高频增删）     | `hgl::OrderedMap<K,V>`（B树）               | `<hgl/type/OrderedMap.h>`           |
| `std::set<T>`（有序，高频增删）       | `hgl::OrderedSet<T>`（B树）                 | `<hgl/type/OrderedSet.h>`           |
| `std::map<K,V>`（静态/半静态）        | `hgl::FlatOrderedMap<K,V>`                  | `<hgl/type/FlatOrderedMap.h>`       |
| `std::set<T>`（静态/半静态）          | `hgl::FlatOrderedSet<T>`                    | `<hgl/type/FlatOrderedSet.h>`       |
| `std::string_view`                   | `hgl::AnsiStringView` / `StringView<T>`     | `<hgl/type/StringView.h>`           |
