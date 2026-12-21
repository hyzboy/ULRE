# 构建系统与模块结构审计（2026-10）

> 状态：**提案**（尚未实施）
> 范围：CMake 模块化、include 边界、构建工作链、测试与文档组织
> 不涉及：渲染算法、ECS 数据布局、ShaderGen 语义（各有独立文档）

---

## 0. 结论摘要

| # | 问题 | 类型 | 危害等级 | 改动量 |
|---|------|------|---------|--------|
| 1 | 全局 `include_directories`，模块间零隔离 | 设计失误 | 高 | 中 |
| 2 | `add_cm_library` 不声明模块间依赖（fat `${ULRE}` 列表） | 设计失误 | 高 | 中 |
| 3 | 单一扁平输出目录 + 逐 target applocal | 设计失误 | 高 | 小 |
| 4 | 巨型单文件（432KB / 267KB / 128KB） | 设计失误 | 中 | 大 |
| 5 | 零 CI | 工作链 | 高 | 小 |
| 6 | 19 个 submodule，3 个长期脏 | 工作链 | 中 | 小 |
| 7 | 根目录 7 个构建/临时目录 | 工作链 | 低 | 小 |
| 8 | `doc/` 无索引、目录失衡 | 工作链 | 中 | 小 |
| 9 | `add_cm_library` 的 include 参数重复登记 | 冗余 | 低 | 极小 |
| 10 | `add_subdirectory` 顺序有语义但无注释 | 冗余 | 低 | 极小 |
| 11 | 各模块手写文件清单已漂移 | 冗余 | 中 | 小 |

**性价比排序**：3 → 5 → 8 → 2 → 1 → 11 → 6 → 7 → 9 → 10 → 4

---

## 1. 全局 `include_directories`，模块间零隔离

### 现象

`CMCMakeModule/use_cm_module.cmake`：

```cmake
macro(use_cm_module module)
    add_subdirectory(CM${module})
    include(CM${module}/path_config.cmake)
    include_directories(CM${module}/inc)   # ← 每个模块的 inc 都进全局 include 路径
endmacro()
```

根 `CMakeLists.txt:16-17` 同样全局加入：

```cmake
include_directories(${ULRE_3RDPTY_ROOT_PATH}/NvTriStrip)
include_directories(${CMAKE_CURRENT_SOURCE_DIR}/inc)
```

结果：**任何 target 都能 include 任何模块的任何头**，编译器层面没有边界。

### 证据

**证据 A —— 工具直接编译库私有实现**

`src/Tools/ShaderGen/` 下的三个回归工具原本必须写：

```cpp
#include "../../ShaderGen/compile/MaterialShaderEmitter.h"
#include "../../ShaderGen/builder/GenericMaterialBuilder.h"
#include "../../ShaderGen/meshgen/MeshTemplateEmitter.h"
#include "../../ShaderGen/document/DocumentFragmentBuilder.h"
```

`MaterialShaderEmitter.h`、`GenericMaterialBuilder.h`、`MeshTemplateEmitter.h` 都在 `src/ShaderGen/`（**库私有**，不在 `inc/`），却在工具里被直接编译。这等于把 ShaderGen 的内部结构当成了对外 ABI：

- 私有重构会直接编译失败工具
- 工具与库必须使用完全一致的编译宏，否则产生 ODR 风险
- 走 `../../` 跨级回跳，路径依赖当前目录层级

（本轮已改为 `"ShaderGen/..."`，走 `CreateProject` 已有的 `${CMAKE_SOURCE_DIR}/src` 私有 include 路径。**这只是消除了 `../..`，没有消除越界本身**——工具仍在编库私有头。）

**证据 B —— 该设计自己的自白**

`CMCMakeModule/common.cmake`：

> CMCore 的公开头文件（OrderedSet.h 等）直接包含 absl 头文件，而
> `use_cm_module` 会把各模块 inc 目录全局加入所有 target 的 include 路径。
> 因此必须把 absl 的 include 目录也全局暴露，否则链接了 CMCore 但未
> 直接链接 absl 的 target 在编译时会报 C1083。

即：因为 include 是全局的，所以**依赖也必须全局**，否则会出现"头文件可见但它的依赖不可见"的割裂状态。这是全局 include 模型的必然代价。

**证据 C —— 跨模块变量泄漏**

`src/Vulkan/CMakeLists.txt:245` 定义了 `GEOMETRY_VERTEX_DATA_FILES`，而 `src/Scene/CMakeLists.txt` 的 `add_cm_library` 里引用了它。因为 `src/CMakeLists.txt` 的 `add_subdirectory` 顺序是 Vulkan → ShaderGen → SceneGraph，父作用域变量确实泄漏过去，导致 SceneGraph 的源文件列表里混进了 Vulkan 的 `VertexAttrib.cpp` / `VertexDataManager.cpp`。

（本轮已删除该引用。）

### 建议

`add_cm_library` 其实已经写了 `target_include_directories(... PUBLIC ...)`，说明本来就想走 per-target 传播，只是被全局 `include_directories` 架空了。

**试点路径**（不要一次全改）：

1. 选一个叶子模块（`ULRE.InlineGeometry` 或 `ULRE.Work`），删掉它在 `use_cm_module` 中的全局 include 依赖，只靠 `target_link_libraries` 传播
2. 修正因此暴露的缺失依赖声明（这一步会自然产出第 2 条所需的依赖信息）
3. 逐步向外扩到 `ULRE.SceneGraph`、`ULRE.ECS`

风险：`common.cmake` 里 absl 的全局 include 是补丁，试点时会被打破，需要一并改成 absl 的 target 传播。

---

## 2. `add_cm_library` 不声明模块间依赖

### 现象

`CMCMakeModule/cm_modules.cmake`：

```cmake
macro(add_cm_library module_name project_folder include_path)
    set(SOURCE_FILES "${ARGN}")
    if(WIN32)
        add_library(${module_name} STATIC ${SOURCE_FILES})
        target_link_libraries(${module_name} PRIVATE ${HGL_MATH_LIB})
    else()
        add_library(${module_name} SHARED ${SOURCE_FILES})
    endif()
    ...
endmacro()
```

宏**只有 3 个固定参数**（名字、文件夹、include 路径），**没有依赖参数**。所以：

- `ULRE.SceneGraph` 完全不声明它依赖 `ULRE.Vulkan` / `CMCore` / `CMMath`
- `ULRE.ECS` 同理

于是所有消费者只能这样写：

```cmake
target_link_libraries(some_example ${ULRE})
```

`${ULRE}` 是根 `CMakeLists.txt:39-55` 的 15 项"全家桶"，一次链上整个引擎。

### 危害

**"谁需要哪个库"在列表里完全看不出来。** 三个具体后果：

1. **改一处依赖要动所有 consumer。** 想把 `CMAudio` 从默认链接里拿掉？影响全部 353 个可执行目标。
2. **误删风险，且已实际发生。** 本轮清理时把 `${HGL_MATH_LIB}` 判定为"从未定义的死变量"删除——因为它在列表里孤零零地待着，看不出谁需要它。实际它定义在 `CMCMakeModule/math.cmake:22/25/29`（`glm::glm` / `GLM`），且是**消费者获取 glm 头文件的唯一通道**：`add_cm_library` 用 `PRIVATE` 链接它，不向消费者传播；而 `inc/hgl/ecs/render/vulkan/Context.h`、30+ 个 example 都直接 `#include <glm/...>`。已回滚（提交 `e6cda6a25`）并加注释防止再次误删。
   > 本机之所以删了也能编过，只是因为 Vulkan SDK 自带 glm，且 `vulkan.cmake` 全局 `include_directories(SYSTEM ${Vulkan_INCLUDE_DIRS})` 顺带覆盖了它。在"Vulkan SDK 不含 glm"（走 `find_package(glm CONFIG REQUIRED)`）或 Linux 上会直接断链。
3. **缺符号只在最终链接时暴露。** 静态库不校验符号完整性，错误延迟到 exe 链接阶段，定位成本高。

`${RENDER_LIBRARY}`（`vulkan.cmake:12`，UNIX 分支为 `xcb`）同理：`ULRE.Vulkan` 在非 Windows 上是 SHARED 且自己不链 xcb，消费者的 xcb 只能来自这份列表。

### 建议

给宏加依赖参数，或干脆在各模块 `CMakeLists.txt` 里显式 `target_link_libraries`：

```cmake
# 方案 A：扩展现有宏
add_cm_library(ULRE.SceneGraph "ULRE" ${SG_INCLUDE_PATH}
    DEPENDS ULRE.Vulkan ULRE.ShaderGen CMMath CMCore
    ${SG_SOURCE} ...)

# 方案 B：保持宏不变，各模块自己声明
add_cm_library(ULRE.SceneGraph "ULRE" ${SG_INCLUDE_PATH} ${SG_SOURCE} ...)
target_link_libraries(ULRE.SceneGraph PUBLIC ULRE.Vulkan ULRE.ShaderGen CMMath CMCore)
```

同时把 `HGL_MATH_LIB` 的链接从 `PRIVATE` 改为 `PUBLIC`（glm 是 header-only INTERFACE target，PRIVATE 对静态库消费者毫无意义）。

注意：`cm_modules.cmake` 位于 **CMCMakeModule 子模块**内，改动需要子模块提交 + gitlink 更新，会影响共用该模块的其他项目。

### 更正（2026-10，阶段 3 实测）：模块依赖是强连通分量，上面的方案 A/B 不可行

按 include 实测六个 ULRE 自有模块的相互引用（统计 `#include <hgl/xxx/...>` 的出现次数）：

| 模块 | 扫描文件数 | →`hgl/vk/` | →`hgl/mtl/` | →`hgl/scene/` | →`hgl/ecs/` | →`hgl/framework/` |
|---|---|---|---|---|---|---|
| `ULRE.Vulkan` | 137 | – | 10 | 26 | 3 | 0 |
| `ULRE.ShaderGen` | 92 | 4 | – | 17 | 0 | 0 |
| `ULRE.SceneGraph` | 139 | 154 | 22 | – | 34 | 1 |
| `ULRE.ECS` | 171 | 107 | 20 | 143 | – | 0 |
| `ULRE.InlineGeometry` | 47 | 7 | 0 | 22 | 0 | 0 |
| `ULRE.Work` | 6 | 8 | 0 | 11 | 12 | – |

（`hgl/scene/` 同时包含 `ULRE.SceneGraph` 的头和 `ULRE.InlineGeometry` 的 `hgl/scene/geo/`。）

结论：`{ULRE.Vulkan, ULRE.ShaderGen, ULRE.SceneGraph, ULRE.ECS}` 四者**两两互相引用**，构成一个强连通分量，不存在可声明的有向依赖图：

- `ULRE.Vulkan → ULRE.SceneGraph`：`src/Vulkan/VKSwapchainRenderTarget.cpp:7` 的 `#include<hgl/scene/vulkan/GraphicsContext.h>`
- `ULRE.Vulkan → ULRE.ECS`：`src/Vulkan/VKRenderTarget.cpp:3` 的 `#include<hgl/ecs/render/vulkan/Context.h>`
- `ULRE.SceneGraph → ULRE.Vulkan`：154 处
- `ULRE.ECS → ULRE.Vulkan`：107 处

所以 §2 的「方案 A/B：给每个模块显式声明依赖」**在当前架构下无法落地**——同时写 `target_link_libraries(ULRE.Vulkan PUBLIC ULRE.SceneGraph)` 和反向那条会直接构成循环。这不是构建系统能修的问题，必须先做架构级解环（把 `hgl/scene/` 里 Vulkan 需要的类型下沉，或把 Vulkan 中引用 ECS/graph 的那几个文件上移）。

**`${ULRE}` 平铺列表因此不是「懒」，而是循环模块图的正确表达。** 本轮范围内只做等价收敛：

> **更新（2026-11-26，`refactor/module-layering`）：上述强连通结论已失效，不要再据此拒绝声明模块边。**
>
> 本轮按 include 逐文件复测并解环，结果见文末《2026-11 模块分层复核》。核心变化：
>
> - `ULRE.Vulkan` 不再 include `hgl/scene/`、`hgl/ecs/`（`VKSwapchainRenderTarget.cpp` 的
>   `GraphicsContext.h` 与 `VKRenderTarget.cpp` 的 `Context.h` 两处已在更早的分支改造中移除；
>   本轮又清掉了 `VK.h`/`VKDevice.h`/`VKCommandBuffer.h`/`VKRenderTarget.h` 上残留的
>   `ViewportInfo`(已下沉契约层)、`BitmapData`/`Font`/`Primitive`/`ShaderBufferSources` 依赖）。
> - `ULRE.SceneGraph` 早已不 include `hgl/ecs/`（本分支之前的 WorldAssembly 抽取完成）。
> - `ULRE.ECS` 按「include 闭包是否含图形头」拆成 `ULRE.ECS.Core`（零图形依赖）与
>   `ULRE.ECS.Render`，`ULRE.ECS` 保留为 umbrella。
> - `ULRE.SceneGraph → ULRE.Vulkan → ULRE.GraphicsContracts` 与
>   `ULRE.ECS.Render → ULRE.ECS.Core` 已是**可声明**的有向边，且已在各自 CMake 中声明。
>
> 也就是说：现在写 `target_link_libraries(ULRE.Vulkan PUBLIC ULRE.GraphicsContracts)`
> 与 `target_link_libraries(ULRE.SceneGraph PUBLIC ULRE.Vulkan)` 不再构成循环。

- 根 `CMakeLists.txt` 新增 `ULRE_Engine` INTERFACE 目标 + `ULRE::Engine` 别名，`INTERFACE` 链接 `${ULRE}`；
- 16 处消费点（`example/CMakeLists.txt` 的 `CreateProject` 宏 1 处 + `src/ecs` 的 14 个 test/probe target）由 `${ULRE}` 改为 `ULRE::Engine`；
- 判据：A 层基线不变（`build-baseline.ps1` PASS）；实测 `ComputeAsteroidBelt.vcxproj` 仍链上全部 13 个库，且链接行不出现裸 `ULRE::Engine`。

`ULRE::Engine` 的真正价值在阶段 5：`export(ULREConfig)` 需要一个对外稳定的名字，而不是一个必须展开的变量。

---

## 3. 单一扁平输出目录 + 逐 target applocal

### 现象

`CMCMakeModule/output_path.cmake` 把**所有** target 的所有产物指向同一个目录：

```cmake
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${OUTPUT_DIRECTORY})
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${OUTPUT_DIRECTORY})
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${OUTPUT_DIRECTORY})
# 再对 Debug/Release/MinSizeRel/RelWithDebInfo 各设一遍
```

实测 `build/out/Windows_64_Debug/` 内容：

| 项 | 数量 |
|---|---|
| 可执行文件 | **353** |
| DLL | **38** |
| 总文件 | **832** |

全部平铺在同一个目录里。

同时 vcpkg 的 applocal 是**逐可执行目标的后置构建步骤**，形如：

```
E:\vcpkg\vcpkg.exe z-applocal --target-binary=.../XXX.exe \
    --installed-bin-dir=E:/vcpkg/installed/x64-windows/debug/bin
```

353 个 exe ⇒ 353 个后置步骤，**并发往同一个目录拷贝同一批 38 个 DLL**。

### 证据（可复现）

同一份代码，只改并行度：

| 构建方式 | 结果 |
|---|---|
| `msbuild ULRE.slnx /p:Configuration=Debug /m`（第 1 次） | `ShaderResourceSchemaRegressionGate` 报 `MSB3073 exit 32` |
| `/m`（第 2 次） | `BitsArrayTest`、`UnorderedSetBasicOperations`、`LogOutputWaysExample` 报 `MSB3073 exit 32` |
| `/m`（第 3 次） | 同上三个 CMCore 示例 |
| `/m:1`（串行） | **零命中** |

三次并行构建命中三组**不同**目标，串行构建零命中 ⇒ 确定是并发写同一目录的竞态，而非某个 target 本身有问题。

单独重建失败目标（`msbuild .../ShaderResourceSchemaRegressionGate.vcxproj`）也直接成功，进一步排除代码问题。

### 更正（2026-10-18，并行构建实测）：`/m:1` 已非必要

上面「三次并行命中三组不同目标 ⇒ 竞态」的方向是对的，但**处置结论已过期**：

- 现版 vcpkg（`E:\vcpkg`，走 `z-applocal` 而非 legacy `applocal.ps1`）下，354 个 exe 用 `/m:8` **全部重链**，rc=0、零错误、零 `MSB3073`（35.3s）；30 个 exe `/m:4` 同样 rc=0（12.8s）。
- 竞态仍然**真实存在**，但降级为**低频偶发**，命中目标不固定（2026-10-18 两次观测均落在 `CMP.Audio.Timidity`）。
- 从构建日志里捞到的唯一非 `MSB3073` 行是：`The process cannot access the file because it is being used by another process.` ⇒ 根因确认是**扁平输出目录下并行构建的瞬时文件占用**，不是某个 target 自身有问题。
- `z-applocal` 是幂等的：产物已最新时 0 文件被改写；16 个目标并行调用（已最新状态）全部 rc=0。
- 官方的 `X_VCPKG_APPLOCAL_DEPS_SERIALIZED` **在本仓无效**：`vcpkg.cmake` L625-627 只给 `add_executable` 加 `USES_TERMINAL`，`add_library` 分支（L684-690）完全没加，`add_custom_command` 也没传 `${EXTRA_OPTIONS}`；且 VS 生成器下 `USES_TERMINAL` 未必能跨工程串行化。

**现行处置**：保留 `/m:8`，由 `scripts/ci/build-baseline.ps1` 的**自愈重放**兜底 —— 仅当日志出现 `MSB3073.*exited with code 32` 时，提取对应 `z-applocal` 命令串行重放（退避重试 3 次 × 500ms），修复成功的条数不再计入 B 层错误。实测已当场复现并修复 1/1。

⇒ 本节「危害」仍成立（CI 上表现为随机红灯），但「建议」里的方案 A/B（关 applocal / 走 PATH）**不必再做**：收益已被自愈机制覆盖，而改成一次性部署会牵动 353 个目标的构建图。方案 C（分子目录）仍然只在阶段 4 里作为组织性改善保留，性能理由已消失。

### 危害

- 在 CI 上表现为**随机红灯**，极易被误判成"测试不稳定"或"flaky test"，进而掩盖真实回归
- 本地 `/m` 构建需要重跑才能通过，浪费排查时间
- 353 个 exe 平铺也让"哪个产物属于哪个模块"完全不可读

### 建议

**方案 A（推荐，改动最小）**：关闭 applocal，构建末尾一次性部署。

```cmake
set(VCPKG_APPLOCAL_DEPS OFF)
add_custom_target(deploy_vcpkg_deps ALL
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/debug/bin"
            "${OUTPUT_DIRECTORY_DEBUG}"
    COMMENT "一次性部署 vcpkg 运行期依赖")
```

**方案 B**：完全不拷贝，调试器环境变量加 PATH。

```cmake
set_target_properties(x PROPERTIES VS_DEBUGGER_ENVIRONMENT
    "PATH=${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/debug/bin;%PATH%")
```

**方案 C（治本，改动大）**：按模块分子目录输出（`out/Debug/ULRE/`、`out/Debug/examples/`），但这会牵动所有依赖相对路径的脚本，不建议现在做。

---

## 4. 巨型单文件

### 现状

| 文件 | 大小 | 说明 |
|---|---|---|
| `src/ecs/tests/TestCSMIncrementalPass.cpp` | 432 KB | 51 个 case 挤在一个 TU |
| `src/Tools/ShaderGen/ShaderResourceSchemaRegressionGate.cpp` | 267 KB | 7 个 regression group 全在一个 TU |
| `src/ecs/systems/render/collect/RenderPrimitiveCollectSystem.cpp` | 128 KB | — |
| `inc/hgl/ecs/render/vulkan/Context.h` | 70 KB | 被大量 TU 包含 |
| `inc/hgl/ecs/support/transform/TransformDataStorage.h` | 42 KB | — |
| `inc/hgl/vk/VertexAttribDataAccess.h` | 41 KB | — |

### 危害

- 单个 432KB TU：改一个字符重编整个文件，增量编译收益归零
- 无法并行编译（一个文件一个 cl.exe 进程）
- MSVC 对超大 TU 的优化会退化（寄存器分配、内联决策）
- 头文件（`Context.h` 70KB）的代价会乘以所有包含它的 TU

### 建议

`TestCSMIncrementalPass` 的 51 个 case 天然可按 case 拆分：保留一个 `main` 做调度，case 分布到 `case_*.cpp`。`ShaderResourceSchemaRegressionGate` 的 7 个 group（glsl / interface / descriptor / cache / materialization / pipeline）也天然可切分。

这项收益明确但工作量最大，建议放到最后。

---

## 5. 零 CI

### 现状

`.github/workflows/` **目录存在但是空的**。

已有资产其实相当充足：

| 项 | 数量 |
|---|---|
| ctest 用例 | 84 |
| shadergen 契约测试 | 13（`ctest -L shadergen`） |
| 构建期校验 | `descriptor_macros_verify`（`ALL` target）、`VerifyVertexLoaderConsistency` |
| 独立契约测试 | `TestCSMIncrementalPass`（51 项）、`TestRenderStrategyTable`（6 项） |

但全部靠人手跑。结果是既有红灯长期挂着无人处理：

- `TexImage.lib` `LNK1104` ×4（`unit_df` / `unit_encoders` / `unit_image` / `TexConvCore`）
- vcpkg `z-applocal` 的并发竞态（见第 3 条）

### 建议（最小闭环）

一个 Windows job 即可：

```yaml
- cmake --build build --config Debug
- ctest --test-dir build -C Debug -L "shadergen;baseline" --output-on-failure
```

先把能绿的固化住，再逐步把 `TexImage.lib` 这类既有红灯转成已知豁免（`set_tests_properties(... DISABLED)` 或 `WILL_FAIL`）而不是沉默。

注意：如果第 3 条不先修，CI 会引入随机红灯，所以**顺序上应先修 3 再上 5**。

---

## 6. submodule 与仓库卫生

### 现状

`.gitmodules` 声明 **19** 个 submodule，实际 gitlink **17** 个（差异来自嵌套 submodule）。其中 **3 个长期处于 dirty 状态**：

| submodule | 脏内容 |
|---|---|
| `res` | `ABeautifulGame.ModelAsset/`、`image/Environments/field.hdr`、`sky_34_2k.zip`、`sky_34_cubemap_2k.7z`、`image/gradient/`、`image/num/`、`image/pbr/` 下多个目录 |
| `CMScript` | `CMScript.sln`、`src/WasmVM/wasm-micro-runtime/` |
| `src/Tools/GLTFConvert` | 嵌套 submodule `meshoptimizer` 未初始化 |

### 危害

`git status` 永远不干净。直接后果：**真正的误入库文件会淹没在噪音里**。

实证：本轮清理要处理的 `comp.spv`（18KB 临时编译输出）、`DartConfiguration.tcl`（CTest 生成）、`bin/PipelineCompiler.exe`（896KB 预编译件），都需要单独 `git ls-files` 逐个确认才能判定——正是因为第一眼看到的"脏"全是 submodule 噪音。

### 建议

1. `res` 是纯资产库（贴图/HDR/模型），不应该走 submodule + 无 LFS 的方式。要么接 Git LFS，要么拆成独立资产仓库按需拉取
2. 本地降噪：`git config status.submoduleSummary false`
3. `.gitmodules` 里补上缺失的嵌套 `meshoptimizer`，或从 `GLTFConvert` 里移除该引用

---

## 7. 根目录构建/临时目录堆积

### 现状

| 目录 | 文件数 | gitignore |
|---|---|---|
| `build/` | 构建目录 | ✅ |
| `out/` | 8 | ✅（与 `build/out` 重复的第二套输出路径） |
| `Cache/` | 309 | ✅ |
| `tmp/` | 98 | ✅ |
| `CMakeFiles/` | 45 | ✅ |
| `Tools/` | 210 | ✅（来源不明） |
| `plans/` | 0（空目录） | ❌ 但 git 不跟踪空目录 |

### 危害

不污染仓库，但污染**任何递归扫描**。

实证：本轮审计时用脚本扫全仓 `CMakeLists.txt` / `*.cmake` 查找未定义变量，被根 `CMakeFiles/` 下的生成脚本（`CMakeCXXCompiler.cmake`、`CTestScript.cmake`）干扰，报出 3 个假的"未定义变量"：`extension`、`lang`、`notes_files`。

同样地，`CMAudio/Plug-Ins/Audio.FluidSynth/FluidLite` 下有**无限嵌套的符号链接**（`example/FluidLite/example/FluidLite/example/...`），任何 `Get-ChildItem -Recurse` 扫到都会卡死或抛 `The name of the file cannot be resolved by the system`。这类问题都源于"构建产物与源码混在同一个树里"。

### 建议

统一到 `build/`；给审计脚本固化排除清单（或写成 `scripts/audit/` 下的工具，把排除规则沉淀下来而不是每次手写）。

### 已执行（2026-10-18）

根级残留已全部删除，**合计 196.44 MB**，全部为 git-ignored；删除后基线复跑 PASS（A/B 层错误 0/0，ctest 25/25）：

| 路径 | 规模 | 性质 |
|---|---|---|
| `Tools/` | 210 文件 113.97 MB | TexConv 的 ImageMagick DLL 手工部署副本（30 个 `CORE_RL_*.dll` + `modules/`/`platforms/`）。`build/out/Windows_64_{Debug,Release}` 各自已有同一批 30 个 DLL ⇒ 纯冗余 |
| `tmp/` | 98 文件 79.80 MB | 历史调试产物（`deadan`/`renderdoc`/`*_probe*.log`/`*_crash_fix.log`） |
| `Cache/` | 309 文件 1.55 MB | 已废弃的离线 cook 线留下的 shader 编译缓存（16 位 hex 目录名 + `compiler.log`/`resolved.toml`/`entry/*.glsl`） |
| `out/` | 8 文件 0.39 MB | VS Code CMake 工具的失败配置残留（目录名就是预设描述串 `Configure preset using toolchain file`） |
| `CMakeFiles/` | 45 文件 0.37 MB | in-source 配置残留 |
| `CMakeCache.txt` | 16 KB | in-source 配置残留，`CMAKE_HOME_DIRECTORY=D:/ULRE` 早已失效 |
| `_nrvotest.obj` / `stack.log` / `values.log` / `ULRE.kdev4` | 339 KB / 3.3 KB / 10.3 KB / 76 B | 编译与调试残留、KDevelop 工程文件 |
| `plans/` / `.kdev4/` | 空目录 | 无内容 |

为防复发，根 `CMakeLists.txt` 已加 in-source 构建守卫：

```cmake
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
    message(FATAL_ERROR "In-source build is not allowed. ...")
endif()
```

**仍未处理的符号链接**：`CMAudio/Plug-Ins/Audio.FluidSynth/FluidLite/example/FluidLite` 是指向 `..` 的符号链接，在 FluidLite 子模块内**被 git 跟踪**（`git ls-files --error-unmatch` 成功、`git status` 干净）⇒ 属上游仓库内容，按约束不在 submodule 内动手。当前 `FluidLite/CMakeLists.txt` 无 `add_subdirectory(example)`，构建不触发；但任何从仓库根发起的 `Get-ChildItem -Recurse` / `file(GLOB_RECURSE)` 扫到都会无限递归，**必须显式排除 `CMAudio` 或限制 `-Depth`**。排查引用时改用 `git grep`（只扫跟踪文件，不跟符号链接）。

---

## 8. `doc/` 无索引、目录失衡

### 现状

| 位置 | 内容 |
|---|---|
| `doc/*.md` | 48 篇 |
| `doc/future/` | 22 篇未实施设计文档 |
| `doc/analysis/ecs-audit-2026-10/` | 6 篇，编号 `01` `02` `03` `06` `07` `08`（**04、05 缺失**） |
| `doc/material/shader-system/` | 空子目录 |
| `doc/material/shadergen/` | 空子目录 |
| `doc/refactor/` | 空 |

**没有 `INDEX.md`，没有任何状态标注。**

编号断档（04、05 缺失）本身就是无索引的直接后果：没人能说清这两篇是被合并了、改名了，还是从未写。

### 危害（已实际发生）

本轮清理差点把 `doc/ambient-provider-types-inventory.md` 当垃圾删掉。它其实是在提交 `93331545f`（"DynamicAmbient 工作收尾"）里入库的、用户明确要求的交付物——但**没有任何索引指向它**，从文件名和目录位置也看不出它和当前主线的关系。最后靠 `git log -- <file>` 才发现。

同样的问题存在于 `doc/future/` 的 22 篇：无法判断哪些已实施、哪些已废弃、哪些仍有效。

### 建议

1. 建 `doc/INDEX.md`，每篇一行，标注 `状态`（已实施 / 已废弃 / 提案中 / 交付物）+ 一句话摘要
2. 删除 3 个空目录（`doc/material/shader-system`、`doc/material/shadergen`、`doc/refactor`）
3. `future/` 里的文档要么标注实施状态，要么归档到 `doc/archive/`
4. 补上或明确注销 `ecs-audit-2026-10` 的 04、05 号

---

## 9. 其他小冗余

### 9.1 `add_cm_library` 的 include 参数重复登记

```cmake
if(include_path)
    target_include_directories(${module_name} PRIVATE ${include_path})   # ← 被下面完全覆盖
    target_include_directories(${module_name} PUBLIC
        $<BUILD_INTERFACE:${include_path}>
        $<INSTALL_INTERFACE:inc>)
endif()
```

`PUBLIC` 已包含 `PRIVATE` 的全部语义，第一行是纯冗余。

### 9.2 `add_subdirectory` 顺序有语义但无注释

`src/CMakeLists.txt` 全文只有 9 行：

```cmake
add_subdirectory(Vulkan)
add_subdirectory(ShaderGen)
add_subdirectory(SceneGraph)
add_subdirectory(InlineGeometry)
add_subdirectory(Work)
add_subdirectory(ecs)
add_subdirectory(Tools)
#add_subdirectory(GUI)
#add_subdirectory(JoltPhysics/Build)
```

这个顺序**不是随意的**：父作用域变量按顺序泄漏（第 1 条证据 C），target 存在性也按顺序成立。但没有一行注释说明，任何人重排都会引入难查的问题。

（根 `CMakeLists.txt:66-67` 关于 CMQT 顺序的注释是正面例子，应当推广。）

### 9.3 各模块手写文件清单已漂移

每个模块的 `CMakeLists.txt` 都手写 `SET(XXX_FILES ...)` + `SOURCE_GROUP(...)`。已经出现漂移：

| 问题 | 状态 |
|---|---|
| `src/ShaderGen/document/DocumentFragmentBuilder.h` 从未登记 | 本轮已补 |
| `src/GUI` 登记了已不存在的 `Layout.h` | 本轮已删 |
| `src/Scene` 的 `VK_GEOMETRY_FILES` 与 `GEOMETRY_CORE_FILES` 内容完全重复 | 本轮已删 |

建议加配置期校验（列出的文件必须存在），比 `file(GLOB ... CONFIGURE_DEPENDS)` 更可控：

```cmake
foreach(f IN LISTS ALL_LISTED_FILES)
    if(NOT EXISTS ${f})
        message(FATAL_ERROR "CMakeLists 登记了不存在的文件: ${f}")
    endif()
endforeach()
```

### 9.4 仓库根散落 14 个脚本 + 2 个配置（**建议保留现状**）

| 文件 | 大小 | 角色 |
|---|---|---|
| `git_repos_cli.py` | 24 KB | 多远程/多仓 git CLI（`fetch`/`pull`/`push`），被 6 个 `.bat` 调用 |
| `format_code_files.py` | 13.5 KB | 代码格式化驱动 |
| `cm_remote_normalize.py` | 19.9 KB | CM* 子模块 remote 归一化 |
| `force_submodule_remote.py` | 9.5 KB | 子模块 remote 强制设置 |
| `fetch.bat` / `fetch_from_{github,hyzgame}.bat` / `pull_from_{github,hyzgame}.bat` / `push_to_{github,hyzgame}.bat` | 各 30~50 B | 两行包装器 |
| `format_code.bat` / `edit_last_commit_msg.bat` / `configure_no_blake3_asm.bat` / `configure_no_blake3_asm.ps1` | 20 B ~ 3 KB | 入口包装器 |
| `remotes.ini` / `GLTFConvert.ini` | 92 B / 95 B | 配置（后者由根 `CMakeLists.txt` 的 `ULRE_GLTF_CONFIG_FILE` 消费） |

**结论：不要搬进 `scripts/`。** 这不是残留，是活跃的日常工具链，而且它们内建了「我住在仓库根」的假设：

- `format_code_files.py:334` 是 `root_dir = os.path.dirname(os.path.abspath(__file__))` —— 搬到 `scripts/` 后它会把 `scripts/` 当成仓库根，**只格式化自己**。
- `git_repos_cli.py` 用 `os.path.join(root_path, "remotes.ini")` 定位配置，`root_path` 同源。

⇒ 搬迁是一次带破坏风险的重构，不属于清理。若将来要收敛，正确做法是先让两个脚本改成「显式接收仓库根参数 / 向上查找 `.git`」，再搬。

---

## 附：可复现的验证命令

**首选：一条命令跑 A 层基线**（阶段 2~5 每次改动的回归判据）：

```powershell
pwsh scripts/ci/build-baseline.ps1              # 全量 Debug 串行构建 + A 层测试
pwsh scripts/ci/build-baseline.ps1 -SkipBuild   # 只跑测试（用已有产物）
```

退出码：`0` = A 层绿；`1` = A 层构建错误或测试失败；`2` = configure 失败；`3` = 前置 Release TexImage 失败。
报告落在 `build/baseline-logs/summary-<cfg>-<stamp>.md`。

> ⚠️ **不要用 `msbuild ULRE.slnx /p:Configuration=Debug` 判断构建健康度。**
> Visual Studio 常驻的 MSBuild worker node（`devenv` 打开时自动存活）会与命令行构建
> 抢同一批 `.lib` / `.dll`，产出大片**假的** `LNK1104`（`CMCore.lib`、`CMMath.lib`、
> `CMP.AudioClient.lib` …），而对应文件其实都在。必须 `/nodeReuse:false`。
> 本文早期版本据此误判出「上游 B 层断点」，实际全部是并发假象 —— 见下一节。

手工排查时：

```powershell
# 输出目录规模
(Get-ChildItem build\out\Windows_64_Debug -Filter *.exe -File).Count   # 353
(Get-ChildItem build\out\Windows_64_Debug -Filter *.dll -File).Count   # 38

# 单配置、单目标、独立节点（避开并发假错误）
cmake --build build --config Debug --target <name> -- /m:1 /nodeReuse:false /nologo

# 测试基线
ctest --test-dir build -C Debug -L "ecs|csm|shadergen"          # 25/25
& build\out\Windows_64_Debug\TestCSMIncrementalPass.exe   # 51/51（须在仓库根运行）
& build\out\Windows_64_Debug\TestRenderStrategyTable.exe  # 6/6

# 全局 include 的实际暴露面
Select-String -Path CMCMakeModule\use_cm_module.cmake -Pattern 'include_directories'

# 宏无依赖参数
Select-String -Path CMCMakeModule\cm_modules.cmake -Pattern 'macro\(add_cm_library'
```

**规模口径**：`add_test` 在 `if/elseif/elseif/elseif/else` 五个配置分支下重复登记，
`ctest -N` 会给出 915 —— 那是重复计数。真实用例数 **183**，其中 ULRE 自有（标签
`ecs|csm|shadergen`）**25** 个。`.vcxproj` 总数 **738**。

---

## 附：阶段 1 实施记录（2026-10）

| # | 位置 | 改动 |
|---|---|---|
| 1 | `CMakeLists.txt` | 新增 `option(ULRE_ENABLE_CXX_MODULES ... OFF)`；关 `CMAKE_CXX_SCAN_FOR_MODULES`；剥掉 `/interface /ifcOutput` |
| 2 | `example/CMakeLists.txt` | 上提唯一一份 `macro(CreateProject)`；去掉恒空的 `${VULKAN_APP_FRAMEWORK}`；`FOLDER` 由相对路径推出；`VS_DPI_AWARE` 统一 |
| 3 | `example/*/CMakeLists.txt` × 14 | 删各自 `CreateProject` 宏拷贝 |
| 4 | `src/Tools/ShaderGen/CMakeLists.txt` | `macro(CreateProject)` → `macro(SetupToolTarget)`，7 处调用点同步（原名是同名异义，不建 target） |
| 5 | `src/Tools/ShaderCompiler/` | 整目录删除（`main.cpp` 仅 3 字节 BOM；CMakeLists 括号不平衡；从未被 `add_subdirectory`） |
| 6 | `src/CMakeLists.txt` | 删死引用 `#add_subdirectory(JoltPhysics/Build)` |
| 7 | `src/Tools/ModelConvert/CMakeLists.txt` | 整份 CMake 逻辑注释停用（`hgl/math/Math.h` 已删、`assimp`/`IrrXML`/`zlibstatic` target 不存在），源码存档保留 |
| 8 | `scripts/ci/build-baseline.ps1` | **新增**：A 层基线（configure → 前置 Release TexImage → 全量构建 → 错误分层 → ctest），带明确退出码 |

### TexImage 跨配置链接：根因与处置

ImageMagick 上游只提供 `/MT` 版 import lib，`TexImage` 一旦按 Debug 编译必然撞
`RuntimeLibrary` / `_ITERATOR_DEBUG_LEVEL` 不匹配 —— 所以它**恒按 Release 构建**，
Debug 宿主（`TexConvCore`）只能链 `out/..._Release/TexImage.lib` 的**字面路径**。
干净树里这个文件不存在 ⇒ Debug 全量构建必然 `LNK1104`，这是 `EXIT=1` 的唯一真实来源。

处置：
- `scripts/ci/build-baseline.ps1` 的 `[2/5]` 步骤在 Debug 构建前自动补做
  `cmake --build build --config Release --target TexImage`，产出后**重新 configure**
  （`EXISTS()` 是 configure 期求值），Debug 链接项才会生效；
- 删掉 `texconv_link_teximage()` 里的 `add_dependencies(${TARGET_NAME} TexImage)`：
  它会在 Debug 下编出一个**没人链接**的 Debug 版 TexImage（`/MTd` 混 IM 的 `/MT`，
  随时可能 `LNK2038`），纯浪费。非 Debug 配置由 `target_link_libraries` 里的 target
  引用自动建立构建依赖，本就不需要这行。

### 更正：不存在「上游 B 层构建断点」

本文早期版本记录过「`CMP.AudioClient` 在 Debug 下从未编译」——**该结论是错的**。
加 `/nodeReuse:false` 后，738 个工程的 Debug 全量构建 **零错误**，
`CMP.AudioClient.dll`（4.2 MB）、`CMAudio.lib`（31 MB）均正常产出。

那批错误的成因：`build\CMAudio\src\CMP.AudioClient.dir\Debug\` 下的 `.tlog` 目录
被并发构建进程清空/重写，`CL.command.1.tlog` 缺失导致 MSBuild 判定「无编译输出」，
于是跳过编译、直接进入链接，链接时找不到 `.lib`。同时 `devenv` 常驻的 20 个 MSBuild
node 也在跑同一批工程。⇒ 全部是**并发假象**，不是上游缺陷。


---

## 附：本轮已实施的相关清理

提交 `c8eb23ce6`（清理：误入库产物、死代码、CMake 冗余与路径逃逸）：

- 删 3 个死源文件（`ChainLink.cpp`、`DistanceField2D.cpp`、`DistanceField3D.cpp`）
- 删 12 个零引用公共头
- 删误入库的 `comp.spv`、`DartConfiguration.tcl`、`bin/PipelineCompiler.exe`，`.gitignore` 加防复发
- SceneGraph：删重复的 `VK_GEOMETRY_FILES`、清 8 个空/泄漏变量
- ShaderGen：补登记 `DocumentFragmentBuilder.h`
- `src/Tools/ShaderGen` 三处 `../../ShaderGen/...` 改为 `ShaderGen/...`
- 删空目录 `src/Scene/env`、`ShaderLibrary/mtl`、`ShaderLibrary/2d`

提交 `e6cda6a25`（修正）：恢复 `${HGL_MATH_LIB}` / `${RENDER_LIBRARY}` 并注明其为隐式传递依赖（见第 2 条的误删记录）。

**均未涉及本文第 1~9 条的根因。**

---

## 附：阶段 2 实施记录（2026-10）——只有 `src/ecs` 适合改目录扫描

阶段 2 的目标是「手工源文件清单 → `file(GLOB_RECURSE ... CONFIGURE_DEPENDS)`」，判据是 A 层基线不变。
但逐个模块看过之后，**只有 `src/ecs` 的清单是纯目录枚举**，其余模块的清单承担了额外语义，改成扫描是净损失：

| 模块 | 原行数 | 处置 | 理由 |
|---|---|---|---|
| `src/ecs` | 472 | ✅ 改为 `GLOB_RECURSE` + `source_group(TREE)`，249 行〔2026-11-02 再改为 `ECS_GROUP_DIRS` 显式登记 + 非递归 glob，见文末补记〕 | 22 份清单基本是 2 文件级的桩，分组名里的执行阶段序号另有唯一台帐 `.ai/skills/SKILL_EXECUTION_PHASE_ORDERING.md` |
| `src/Vulkan` | 311 | ❌ 不改 | 清单按 Vulkan 对象域分组（`Core`/`Device\Instance`/`Device\PhysicalDevice`/`Buffer`/`Pipeline`/…），是架构地图而非目录镜像；且 `VK_DEVICE_PLATFORM_FILES` 是 Win32/Android/iOS/Mac/Wayland/XCB **六选一**的互斥源，裸扫描会把六份平台后端全捞进来 |
| `src/Scene` | 280 | ❌ 不改 | 分组名带数字分层前缀（`1.Core`/`4.Rendering`/`8.Font`/`9.Vulkan`），编码了架构层次；`FONT_PLATFORM_FILES` 同样是 Win32/FreeType 互斥 |
| `src/ShaderGen` | 174 | ❌ 不改 | 分组是逻辑域（`Document`/`Template`/`Compile`/`GLSL Module`/`Contract`/`MeshGen`/`Builder`），与磁盘目录并非一一对应 |
| `src/Tools/ShaderGen` | 201 | ❌ 不改 | 除库本身外还有 `descriptor_macros_verify` 自定义目标与 5 个 regression 测试 target，扫描容易把 tests 捞进库 |

`src/ecs` 的等价性验证方法（可作为后续同类改动的模板）：

1. 改之前从旧清单生成的 `build/src/ecs/ULRE.ECS.vcxproj` 抽 `ClCompile`/`ClInclude` 的 `Include` 属性；
2. 归一化（`\`→`/`、剥掉 `E:/ULRE/` 与 `^\.\./`）后与磁盘 `Get-ChildItem -Recurse` 结果 `Compare-Object`；
3. 判据：**.cpp 集合必须完全一致**（编译产物不变），.h 差异只允许「磁盘有、工程没有」（扫描修正的是 IDE 可见性）。

实测：67 个 `.cpp` 完全一致；`.h` 由 80 增至 90，新增的 10 个正是被代码 `#include` 却从未进清单的头
（`CameraControlMode.h`、`LinesComponent.h`、`TextComponent.h`、`EntityGPU.h`、`BoundingVolumeCull.h`、`ComponentTypeTable.h`、`MaterialAuthoringSideTable.h`、`MaterialRuntimePipelineTable.h`、`RenderPassSlot.h`、`RenderResource.h`）。

连带改动一处契约测试：`src/ecs/tests/TestCSMIncrementalPass.cpp` 的 T6b「新头必须进构建注册」原本 grep `CMakeLists.txt` 里的头文件名，GLOB 之后该**判据**失效但**契约意图**（新写的头/源必须真的进构建）仍有效，故把判据升级为断言含 `file(GLOB_RECURSE ECS_HEADERS CONFIGURE_DEPENDS`，而不是删测试。

> 生成器时序提醒：`CONFIGURE_DEPENDS` 下**删除**源文件时，CMake 会正确从 `.vcxproj` 移除，但同一次构建仍可能报 `C1083: Cannot open source file`（MSBuild 在重新生成前已加载旧工程）。重跑一次即绿，不要误判为配置错误。

### 补记（2026-11-02）：`src/ecs` 从 `source_group(TREE)` 改为目录台帐

阶段 2 的 `source_group(TREE <dir> PREFIX ECS)` 让分组完全跟随磁盘目录，代价是**分组名只能是目录名**，且 `ECS` 与 `ECS\include` 两棵树把同名 `.h` / `.cpp` 拆开。2026-11-02 的处置：

1. **物理目录先分类**：`support/` 根目录清空，按职能拆 `cull` / `transform` / `storage` / `material` / `pipeline`（`line` / `primitive` / `text` 原地不动）；`core/` 拆出 `entity/` 与 `render/`；`systems/render/` 按 `ExecutionPhase` 拆 `frame` / `collect` / `buffer` / `light_shadow` / `streaming`。`inc/hgl/ecs` 与 `src/ecs` 完全镜像。
2. **分组改由 `ECS_GROUP_DIRS` 显式登记**（`目录:IDE 组名` 一行一条），glob 从 `GLOB_RECURSE` 改为 **非递归 `GLOB`** —— 每条只管辖本层目录，子目录必须自己登记。
3. **兜底判据**：未登记的目录不会静默漏编译 —— 全量递归 `ECS_SOURCES` / `ECS_HEADERS` 仍负责构建，未进任何分组的文件落到 `ECS\Ungrouped` 并在配置期 `message(WARNING)` 点名。
4. **测试目标收口**：新增 `add_ecs_test(name src [EXTRA_SOURCES ...] [LIBS ...])`，统一链接 `ULRE::Engine`、调试工作目录、`FOLDER "ULRE/Tests/ECS"`；35 个测试目标由逐条 4 行样板降为一行。

行数：测试目标段由 ~250 行降到 ~40 行（35 个 `add_executable` / `target_link_libraries` / `VS_DEBUGGER_WORKING_DIRECTORY` 四行样板 → 一行 `add_ecs_test()`）。验证：全量 Debug 构建 0 error，`ctest -L ecs` 19/19、`ctest -L csm` 1/1。

> 教训沉淀：`GLOB_RECURSE` + `TREE` 适合「目录已经有语义」的模块；目录还是平的（22 份清单摊在一起）时，先分类目录再谈自动分组，否则 `source_group(TREE)` 只是把 22 份清单换成 1 个巨型组。


---

## 附：被 git 跟踪的陈旧二进制（2026-10-18 审计）

清完根级 ignored 残留后，再审计**被 git 跟踪**的大文件（> 1 MB），前 7 名合计约 37 MB：

| 路径 | 大小 | 判定 |
|---|---|---|
| `doc/screenshot/Gizmo3DMovePick.mp4` | 21.72 MB | 全仓零引用（`doc/screenshot/` 共 8 文件 24 MB，无任何 markdown 链接） |
| `GLSLCompiler.dll`（仓库根） | 4.70 MB | **保留** —— 见下 |
| `screenshot/*.png` × 4 | 10.24 MB | 全仓零引用 |
| `3rdpty/VulkanMemoryAllocator-3.3.0.zip` | 1.11 MB | 仅存压缩包、无解压目录，用途待确认（可能靠手工解压取用） |

引用核查用 `git grep`（只扫跟踪文件，不会踩 `CMAudio` 的符号链接递归）。

### `GLSLCompiler.dll` 为什么不能直接删

它是**被 CWD 解析的运行时插件**，不是死文件。`src/ShaderGen/compile/GLSLCompiler.cpp` 的 `InitShaderCompiler()`：

1. 先按**当前工作目录**拼 `GLSLCompiler.dll` 加载 —— 这一条覆盖「从仓库根运行 example」的场景；
2. 失败才回退到 **exe 所在目录**。

而 `src/Tools/GLSLCompiler` **不在 ULRE 构建图内**（`src/Tools/CMakeLists.txt` 只 add MiniPack / GLTFConvert / ShaderGen / TexConv），它有自己的 `build/` 和 `output_path.cmake`，产物落在 `src/Tools/GLSLCompiler/build/out/Windows_64_Release/GLSLCompiler.dll`；`build/out/` 里**没有** `GLSLCompiler.dll`。

⇒ 根级这份 4.70 MB 二进制目前是「从仓库根跑 example」时**唯一能找到的副本**，删掉会直接让运行时 shader 编译失败。`doc/archive/alpha-test-shadow-masked-caster-fix-chain-2026-09-26.md:198` 也记录了这一点（「GLSLCompiler.dll 等插件在仓库根，从 exe 目录跑会……」）。

**结构性缺陷与建议**（未实施，属构建图改动而非清理）：把 `src/Tools/GLSLCompiler` 纳入 ULRE 构建，并加后置步骤把 DLL 拷到 `$<TARGET_FILE_DIR:...>`，让 exe 目录成为唯一查找点；此后根级副本可删，也不再需要 CWD 兜底。**在此之前不要清理这份二进制。**

### 截图资产

`doc/screenshot/`（24 MB）与根 `screenshot/`（10.24 MB）全仓零引用。它们不是构建残留而是**内容资产**（引擎演示/对比图），删除属内容决策，本轮**保留**。后续二选一：接入 Git LFS；或迁到独立资产仓库 / 发布页。

---

## 2026-11 模块分层复核（`refactor/module-layering`）

### 解环后的声明依赖图

```text
ULRE.GraphicsContracts (header-only)
        |
        v
ULRE.Vulkan  ---> (Vulkan SDK, ULRE.Debug, ULRE.ShaderMaterialData)
        ^
        |
ULRE.SceneGraph ---> (CMAssetsManage, toml11)

ULRE.ECS.Core  ---> (CMCore, CMMath, Jolt)
        ^
        |
ULRE.ECS.Render ---> (ULRE.ECS.Core, ULRE.SceneGraph, ULRE.Vulkan, ULRE.ShaderMaterialData)

ULRE.ECS (INTERFACE umbrella) ---> ULRE.ECS.Core + ULRE.ECS.Render
ULRE.WorldAssembly ---> ULRE.ECS, ULRE.SceneGraph, ULRE.Vulkan   (PUBLIC，公开头暴露这些类型)

ULRE::Engine / ULRE::Runtime (INTERFACE 聚合，保持对外名字不变)
```

### 判定口径

- **契约层**：只放「两层都要、但任一方都不该独占」的后端无关数据/接口
  （`EnvProfileID`、`ShaderBufferDesc`、`ViewportInfo`、GPU 缓冲注解宏）。
  UBO/SSBO 结构仍以 C++ 定义为唯一真源，`buffer_gen.py` 的扫描目录已同步，
  `check-buffer-gen.ps1` 通过。
- **Core**：文件的 include 闭包内不出现 `hgl/scene/`、`hgl/vk/`、`vulkan/`
  （`hgl/graph/CameraInfo.h` 属 CMMath，例外）。清单显式写在 `src/ecs/CMakeLists.txt`，
  未登记者 configure 直接失败。
- **边界闸门**：`TestECSCoreBoundary` 只链接 `ULRE.ECS.Core`，是「Core 无图形依赖」
  的构建期证明；任何回潮都会让它编不过或链不上。

### 仍未完成（下一阶段）

1. `ECSContext` 仍是单体：`inc/hgl/ecs/render/vulkan/Context.h` 直接持有 `VulkanDevice`、
   `IRenderTarget`、`GraphicsContext`、`RenderContext`、相机 GPU 行与环境 Profile。
   `Entity.cpp`/`EntityManager.cpp`/`SystemRegistry.cpp` 仍 include 它，因此
   `EntityManager` 等实现暂时留在 Render，Core 还不是「完整可运行的 ECS 世界」。
   下一步：抽出 `ECSCoreContext`（实体/组件池/系统调度）作为基类，`ECSContext`
   继承它并保留渲染面；`RenderTargetObserver` 改为契约层的 target-id 事件。
2. `SceneGraph` 内部仍可继续细分（资产 / 资源管理 / 设备适配），本阶段未动。
3. `inc/hgl/vk/VKShaderProgram.h` 这类「头在 vk 目录、实现归 SceneGraph」的历史文件
   未迁移，只保证 Vulkan 侧不再 include 它们。
