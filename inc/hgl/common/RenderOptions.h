/**
 * RenderOptions.h —— **ULRE 编译期开关总台账**（2026-10-13 起）
 *
 * 本项目一切「编译期开关 / 容量常量」集中在此声明与定默认值：要找某个开关、想知道它默认
 * 关还是开、想知道**怎么打开它** ⇒ 只看本文件，不用全仓翻。
 * CMake 侧只允许**覆盖**（`-D<名字>=...` / 对应 option）；别处不得再 `#define` 这些名字。
 *
 * 三条规矩：
 *  1) **所有开关永远有定义，值域只有 0/1** ⇒ 判断一律写 `#if XXX`。
 *     **禁 `#ifdef XXX` / `#if defined(XXX)`**——值为 0 时 `defined()` 依然为真。
 *     实测泄漏：`DefaultSystems.cpp` 曾写 `defined(ULRE_ECS_DEBUG_API)`，把 `LineStatsSystem`
 *     在 Release 里也注册了（生产没做到零开销）。
 *  2) **打开方式写在每条的注释里**（CMake option / `-D` 名 / 目标名）。
 *  3) 只读判断建议用同名 `kXxx`/`constexpr` 走 `if constexpr`（两侧都编译 ⇒ 不会 rot）；
 *     只有「整段不该存在」（如打印、对拍块）才用 `#if`。
 *
 * 平台宏不在本台账：`HGL_OS` / `HGL_OS_Windows` / `HGL_OS_Linux` / `HGL_OS_Android` 由
 * CMCoreType 子仓提供。
 *
 * ══════════════════════════════════════════════════════════════════════════════
 * §1 帧槽 / 资源容量常量（**值不许改**：动它会改 GPU 行布局与 ring 深度）
 * ══════════════════════════════════════════════════════════════════════════════
 */
#pragma once

// 全局帧槽槽带空间已废弃。
// RenderTarget 只管理自身私有的在途提交帧；世界数据与视图/pass 数据使用显式版本或上下文，
// 不再由 RT 实例映射到全引擎共享的帧槽编号。

/* ══════════════════════════════════════════════════════════════════════════════
 * §1b 实体/剔除容量（**单源真值**：一处改，整簇随动）
 *
 * 历史上这是一组散落的 `4096` 字面量（"三道 4096 硬墙"）：
 *   · `EntityGPUTable::kCapacity`                     —— 实体行上限
 *   · `GPUCullSystem::kMaxVisibleEntities`            —— 可见实体/竞技场每 pass 行上限
 *   · `scene::kModelExpansionBucketBaseRowsPerPass`   —— 桶组基址表每 pass 行上限
 *   · `TransformDataStorage::kDefaultMaxStaticRows` / `kDefaultMaxDynamicRows` —— 变换行预算
 *   · `TransformAssignmentBuffer::kModelExpansionRowsPerSlot` —— 展开段 = 4 × 每 pass 容量
 *     （MainEarly 当前 / 前帧 / MainLate 当前 / Shadow 当前矩阵段）
 *   · `CPUCullReferenceSystem::kMaxVisible`           —— CPU 对拍台架同口径
 * 改一处会被其余处的 `static_assert` 漂移拦住（C2338）或静默不对齐 ⇒ 2026-10 起
 * 全部由本宏派生。**要扩容只改这里**（或 `cmake -DULRE_MAX_VISIBLE_ENTITIES=...` 覆盖）。
 *
 * ⚠ 容量是线性付费：标签表（2×N×4B×帧槽）、gather 三表、展开段（2N 行/帧槽×64B）、
 *   实体行表（N×128B）等全部随 N 缩放。40960 ≈ 数十 MB 常驻；移动端慎用大值。
 * ⚠ pass 数（`kArenaPasses` = 2）**不**收归本宏：GLSL `ULRE_ARENA_PASSES` 与 C++ 侧
 *   由文本对拍门 `B.batch-info-struct-parity` 与 `ShaderConstantsParity.gen.h` 钉住，
 *   两侧必须保留字面量，别名会让门提取失败。
 * ⚠ GLSL 侧没有本值的字面量（`pc.max_visible_count` 是 push constant 运行时下发）
 *   ⇒ 改容量不需要动任何 shader。
 * ══════════════════════════════════════════════════════════════════════════════
 */

/// 实体/实例规模上限（三道墙的唯一真源，口径含义见上方台账注释）。
#ifndef ULRE_MAX_VISIBLE_ENTITIES
#define ULRE_MAX_VISIBLE_ENTITIES 40960
#endif

/* ══════════════════════════════════════════════════════════════════════════════
 * §2 校验面开关（对拍器 / 诊断打印）
 *
 * 默认规则一律是 **AUTO：Debug 开、Release 关**（按 `NDEBUG` 判定；MSVC Release 定义 NDEBUG）。
 * 覆盖方式：`-D<名字>=ON`／`=OFF`（CMake 侧见 `src/ecs/CMakeLists.txt`）。
 * 只有**对拍与诊断**可以挂在这里；功能分支不许用这些开关门住。
 * ⚠ 宏开着只表示「允许付校验的钱」：Release 下 `assert()` 仍会被 NDEBUG 抹掉 ⇒
 *   判据一律用 `GLogError` + 计数/退出码，不要用 `assert`。
 * ══════════════════════════════════════════════════════════════════════════════
 */

/**
 * ECS 调试 / 校验面：对拍器（掩码↔行号、实体行表↔组件行）、越界守卫、
 * `CreateEntity`/`DestroyEntity`/`Clear` 的诊断打印。
 *
 * 打开：`cmake -DULRE_ECS_DEBUG_API=ON`（Release 下也开，用于"带校验跑一次验收"）。
 * 默认（不在 CMake 里显式开）= 本文件按配置决定：Debug 开、Release 关。
 *
 * **口径已确认（2026-10-14，用户拍）**：保留上述 AUTO 语义（option 只表示「全配置强制打开」，
 * 不再下发 `=0`，否则压过 Debug 默认）。⇒ **验收集合必须含一条 `-DULRE_ECS_DEBUG_API=ON`**
 *   （Release 下强制开）的构建 + 门/契约针/台架跑，否则这部分对拍代码 Release 侧长期不编译会 rot。
 *   配方与脚本：`scripts/ci/verify_debug_api_release.ps1`（账本 §7②）。
 */
#ifndef ULRE_ECS_DEBUG_API
    #ifdef NDEBUG
        #define ULRE_ECS_DEBUG_API 0
    #else
        #define ULRE_ECS_DEBUG_API 1
    #endif
#endif

/**
 * CPU 剔除参考台架（每 60 帧 GPU 读回对拍；读回会 stall ⇒ 生产管线不付这笔钱）。
 *
 * 打开：`cmake -DULRE_ENABLE_CPU_CULL_PARITY_TEST=ON`（`src/ecs/CMakeLists.txt:4`）。
 */
#ifndef ULRE_ENABLE_CPU_CULL_PARITY_TEST
#define ULRE_ENABLE_CPU_CULL_PARITY_TEST 0
#endif

/**
 * 渲染策略判定表 vs 参考实现的**每帧对拍**（A7a 反向守卫：不一致即 `GLogError`）。
 *
 * 打开：`-DULRE_STRATEGY_PARITY_ENABLED=ON`；`TestRenderStrategyTable` 目标强制 =1。
 * 默认 AUTO（Debug 开 / Release 关 —— Release 下整装置编成空 inline）。
 */
#ifndef ULRE_STRATEGY_PARITY_ENABLED
    #ifdef NDEBUG
        #define ULRE_STRATEGY_PARITY_ENABLED 0
    #else
        #define ULRE_STRATEGY_PARITY_ENABLED 1
    #endif
#endif

/**
 * `TransformSystem` 诊断打印（脏变换 / 静态运行时写入等逐帧追踪）。
 *
 * 打开：`-DHGL_TRANSFORM_DEBUG_LOGGING=1`；默认关（逐帧打印代价大）。
 */
#ifndef HGL_TRANSFORM_DEBUG_LOGGING
#define HGL_TRANSFORM_DEBUG_LOGGING 0
#endif

/**
 * Vulkan：DescriptorPool 兼容回退（**给 RenderDoc 用**）。
 * RenderDoc 不支持 Descriptor Buffer ⇒ 在 RenderDoc 下启动程序需要回退到传统 DescriptorPool。
 * 未来/正式版可关掉它，只保留纯 Descriptor Buffer 路径。
 *
 * 打开/关闭：`-DHGL_VK_DESCRIPTOR_POOL_FALLBACK=0` 关（默认 1 = 开，保持历史行为）。
 * 原定义点 `inc/hgl/common/RenderOptions.h` 已于 2026-10-13 收归本台帐；站点（7 档共 **22 处** `#ifdef`：`VKBindlessTextureManager.h/.cpp`、`VKDevice.h`、
 * `VKDeviceAttribute.h/.cpp`、`VKDeviceCreater.h/.cpp`）已改成 `#if`，且各自显式 include 本台帐。
 */
#ifndef HGL_VK_DESCRIPTOR_POOL_FALLBACK
#define HGL_VK_DESCRIPTOR_POOL_FALLBACK 1
#endif

/* ══════════════════════════════════════════════════════════════════════════════
 * §2b 发行形态开关（不是校验面，是**功能面的物理切割**）
 * ══════════════════════════════════════════════════════════════════════════════
 */

/**
 * 是否把 **Shader 生成器**（GLSL 文本生成 + GLSL→SPIR-V 编译）编进引擎。
 *
 * **发行版是 0**：产品只打包预烘焙的 SPV，运行时不需要生成器，也不需要 glslang。
 * 开发形态是 1：一切按需现编，改 GLSL 立刻生效。
 *
 * 打开/关闭：`cmake -DULRE_ENABLE_SHADER_PROGRAM_BUILD=OFF`（根 `CMakeLists.txt` 的 option；OFF 时
 * 该 option 会 `add_compile_definitions(ULRE_ENABLE_SHADER_PROGRAM_BUILD=0)`，全工程一致，不按配置区分）。
 *
 * 本开关管**三件事**：
 *  1) 链接图：`ULRE::Engine` 里是否含 `ULRE.ShaderProgramBuild`；`ULRE::Runtime` 永不含它。
 *  2) 构建图：`src/MtlShaderBuild`、`src/Tools/ShaderTooling`（回归门）、`example/` 是否参与构建。
 *  3) 运行期：`AppFramework` 是否调用 `scene::InitShaderCompiler()` / `CloseShaderCompiler()`。
 *
 * ⚠ 值为 0 时**运行时仍然会算 ShaderProgramKey**（那是找 SPV 的身份，不是编译）——
 *   「不算键」是另一件事，见 §4 处置记录与 shadergen-decoupling 设计文档。
 */
#ifndef ULRE_ENABLE_SHADER_PROGRAM_BUILD
#define ULRE_ENABLE_SHADER_PROGRAM_BUILD 1
#endif

/* ══════════════════════════════════════════════════════════════════════════════
 * §3 只用 CMake、无 C++ 消费者（备查；别去代码里找它们）
 * ══════════════════════════════════════════════════════════════════════════════
 * · `ULRE_ENABLE_QT`（根 `CMakeLists.txt:30`）—— 是否构建 CMQT/Qt6 模块；只影响构建图。
 * · `ULRE_ENABLE_RELEASE_SHELL` —— **已于 2026-10-13 删除**（只有 CMake 声明与
 *   `target_compile_definitions`、全仓无 C++ 消费者 = 空开关）。
 */

/* ══════════════════════════════════════════════════════════════════════════════
 * §4 处置记录（都已完成，留痕防再踩）
 * ══════════════════════════════════════════════════════════════════════════════
 * · `HGL_VK_DESCRIPTOR_POOL_FALLBACK` —— 已收归 §2（默认 1 = 开）。它是**活开关**，不是死代码：
 *   定义原在 `inc/hgl/common/RenderOptions.h`（默认开），用途见 §2。站点 7 档共 22 处已由 `#ifdef` 改 `#if`（并各自显式 include 台帐）。
 * · `ULRE_ENABLE_LINE_STATS` —— 死名（全仓仅 `DefaultSystems.cpp` 一处 `defined()`、无定义点），
 *   2026-10-13 已从代码删除。那行 `defined(...) || defined(ULRE_ECS_DEBUG_API)` 就是 §2 规矩 1) 的由来。
 * · `AssimpImport`（`src/Tools/ModelConvert/`）—— 旧转换器，与现引擎不完全兼容 ⇒ 2026-10-13
 *   已 `EXCLUDE_FROM_ALL` **屏蔽**（不参与默认构建）；其源码里的 `HGL_OS_Window`（少个 s，正确名
 *   `HGL_OS_Windows`）笔误随之不再编入，按"不处理"处置。
 */
