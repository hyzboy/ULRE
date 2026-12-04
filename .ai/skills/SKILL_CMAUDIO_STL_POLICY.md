# SKILL: CMAudio 编码规范与 STL 豁免边界

> 适用：在 `CMAudio/`（ULRE 音频子系统子模块）内新增或修改任何 C++ 代码。
> 权威详表见 `CMAudio/doc/stl-hgl-boundary.md`，本文是 agent 工作时的快速判定卡。

## 适用场景

```
要在 CMAudio 里用 std::vector / std::string / std::map？   → 看本文第一节
要在 CMAudio 里打印调试输出？                              → 看第三节（禁止，必须走日志宏）
要改 CMAudio 公共头签名？                                  → 看第四节 ABI 红线
遇到 libsamplerate / pffft / lebedev 里的 STL？            → 看第二节豁免清单
```

## 一、必须使用 HGL（无例外）

`CMAudio` **不属于** TexConv 豁免子树，与引擎主体受同等约束。

| 不要用 | 改用 | 头文件 |
|---|---|---|
| `std::vector<T>` | `hgl::ValueArray<T>`（定长可用 `ValueArray<T[N]>`） | `<hgl/type/ValueArray.h>` |
| `std::vector<T*>` 托管 | `hgl::ManagedArray<T>` / `hgl::PtrArray<T>` | `ManagedArray.h` / `PtrArray.h` |
| `std::string` / `std::wstring` | `UTF8String` / `AnsiString` / `OSString` / `WideString` | `<hgl/type/String.h>` |
| `std::map` | `hgl::OrderedMap<K,V>` | `<hgl/type/OrderedMap.h>` |
| `std::unordered_map` | `hgl::UnorderedMap<K,V>` | `<hgl/type/UnorderedMap.h>` |
| `std::set` / `unordered_set` | `hgl::OrderedSet` / `hgl::UnorderedSet` | 同名头 |
| `std::ifstream` / `getline` | `hgl::io::OpenFileInputStream`（RAII 类，整读后切分） | `<hgl/io/FileInputStream.h>` |
| `std::stringstream` | `hgl::io::MemoryOutputStream` | `<hgl/io/MemoryOutputStream.h>` |
| `std::shared_ptr` / `unique_ptr` | `hgl::SharedPtr` / `hgl::AutoDelete` | `<hgl/type/Smart.h>` |
| `std::atomic` | `hgl::atom<T>` | `<hgl/sync/Atomic.h>` |
| `std::mutex` / `shared_mutex` | `hgl::Mutex` / `hgl::RWLock` | `<hgl/sync/Mutex.h>`、`RWLock.h` |
| `std::thread` / `chrono` | `hgl::Thread` / `hgl::GetTimeSec()` / `hgl::Timestamp` | `<hgl/thread/Thread.h>`、`<hgl/time/Time.h>` |
| 手写 FNV1a | `hgl::hash::FNV1aInit` / `FNV1aAppendBytes` / `FNV1aHasher64` | `<hgl/util/hash/FNV1a.h>` |

⚠️ CMCore 中**不存在** `<hgl/type/Map.h>`、`<hgl/type/List.h>`、`<hgl/type/SortedSet.h>`，
不要照通用规范表 include 它们。

## 二、保留项（不要"顺手修"）

| 保留 | 原因 |
|---|---|
| `std::sin/cos/sqrt/pow/exp/log/fabs/ceil/floor/asin/acos/atan` | 纯数学，HGL 无 facade |
| `std::min/max/clamp/fill/copy/swap/sort` | 无状态算法，不涉及容器与生命周期 |
| `std::memcpy/memset/strlen/strcmp/strncmp` | CRT 内存与 C 字符串操作 |
| `std::numeric_limits` | 编译期 traits |
| `std::mt19937` / `uniform_real_distribution` / `random_device` | **HGL 无随机数封装**，CMCore 自身 `SeriesPool.h` 亦用 `<random>` |
| `src/libsamplerate`、`src/pffft` | vendored 纯 C 上游，零 `std::` 违规 |
| `src/Ambisonics/lebedev` 中的 `std::sqrt` | 生成表编译期常量求值（1255 处），仅类型层面已迁 HGL |
| `std::memory_order_*` 枚举值 | 由 `<hgl/sync/Atomic.h>` 透出，原子对象本身是 `hgl::atom<T>` |

## 三、日志：禁止任何控制台输出

`examples/` 与 `src/` 内一律禁止 `std::cout` / `std::cerr` / `std::endl` / `printf` / `fprintf`。

- **`examples/` 各测试程序**：模式 4 —— 文件顶部
  `DEFINE_LOGGER_MODULE(AudioDemo)` + `USE_MODULE_LOGGER(AudioDemo)`，之后用 `FLogInfo/FLogError`。
- **引擎内类方法**：模式 1 —— 类定义里 `OBJECT_LOGGER`，方法内 `LogInfo(...)`。
- **模块级多类共享**：模式 3 —— `DEFINE_LOGGER_MODULE(Audio)` + `EXTERN_LOGGER_MODULE(Audio)` + `MLogInfo(Audio, ...)`。
- **零散自由函数**：模式 2 —— 直接 `GLogInfo(...)`。

🚫 **实时路径限制**：不得在逐帧 / 逐音频块循环内输出日志。原循环内的调试 `cout`
改为循环后聚合输出一次，或直接删除。

## 四、三条 ABI 红线（改容器类型时不得触碰）

1. `src/AudioDecode.h` 的四套插件函数指针接口，`AudioCodecPlugInInterface` 的 `ver = 5`
   —— 字段类型与顺序决定已发布插件 DLL 兼容性。
2. `AudioEvent` 必须是 **48 字节定长 POD**（源码内 `static_assert` 锁布局），
   `AudioEventResult` 16 字节；事件跨命名管道传输，**不能内嵌堆容器**。
3. `CMP.AudioClient` 的纯 C 导出面不得出现任何 C++ 类型。

## 五、回归自查（在 `CMAudio/` 子模块工作树内运行）

```powershell
# 1) 被禁止的头文件（应无输出）
git grep -nE "#include\s*<[[:space:]]*(string|string_view|vector|list|map|unordered_map|set|unordered_set|queue|stack|memory|functional|tuple|array|thread|mutex|shared_mutex|atomic|condition_variable|semaphore|chrono|fstream|sstream|iostream)[[:space:]]*>" -- inc src examples AudioBankTool

# 2) 控制台输出（应无输出）
git grep -n "std::\(cout\|cerr\|endl\)\|std::printf\|std::fprintf" -- inc src examples AudioBankTool

# 3) ABI 哨兵（应保持原值）
git grep -n "ver = 5\|sizeof(AudioEvent)\|sizeof(AudioEventResult)" -- src inc
```

注意：`git grep` 在父仓库 `ULRE` 中**不会进入子模块工作树**，必须 `cd CMAudio` 后再执行。

## 六、构建与验证

```powershell
cmake --build build --config Debug --target CMAudio      # 从 ULRE 根目录
cmake --build build --config Debug                        # 含全部 example 目标（BUILD_EXAMPLES 默认 ON）
```

已存在 `build/CMakeCache.txt`，可直接增量构建；产物在 `build/out/Windows_64_{Debug,Release,RelWithDebInfo}`。
运行走 OpenAL 的测试需要 `OpenAL32.dll` 与 `fmt.dll` 位于可执行文件目录，无设备时用 null 后端。
