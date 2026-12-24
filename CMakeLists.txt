cmake_minimum_required(VERSION 3.28)
cmake_policy(VERSION 3.28)

PROJECT(ULRE)

# 禁止 in-source 构建：根目录曾残留 CMakeCache.txt / CMakeFiles/（CMAKE_HOME_DIRECTORY 指向早已失效的
# D:/ULRE），且 in-source 配置会把生成物混进源码树。请配置到独立目录，例如 build/。
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
    message(FATAL_ERROR
        "In-source build is not allowed. Configure into a separate directory, e.g.:\n"
        "    cmake -S . -B build -G \"Visual Studio 18 2026\" -A x64")
endif()

# Tests and gates are quarantined under test/ and gate/ and are disabled by default.
option(ULRE_ENABLE_TESTS_GATES "Build tests and gate targets from test/ and gate/" OFF)
include(CTest)
if(NOT ULRE_ENABLE_TESTS_GATES)
    set(BUILD_TESTING OFF)
endif()
# Always enable the test file generation so reused build trees from a gates-ON
# configuration get their CTestTestfile.cmake refreshed to zero tests.
enable_testing()

set_property(GLOBAL PROPERTY USE_FOLDERS ON)

set(CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/CMCMakeModule)

set(ULRE_3RDPTY_ROOT_PATH ${CMAKE_CURRENT_SOURCE_DIR}/3rdpty)
set(ULRE_GLTF_CONFIG_FILE "${CMAKE_CURRENT_SOURCE_DIR}/GLTFConvert.ini" CACHE FILEPATH
    "GLTFConvert runtime configuration file")

include_directories(${ULRE_3RDPTY_ROOT_PATH}/NvTriStrip)
include_directories(${CMAKE_CURRENT_SOURCE_DIR}/inc)

SET(ROOT_INCLUDE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/inc)
SET(ULRE_RUNTIME_PATH ${CMAKE_CURRENT_SOURCE_DIR})

include(common)
include(math)
include(vulkan)
include(use_cm_module)

# ── Clang AST 代码生成构建期再生成 ─────────────────────────────────────────
# 两个生成器的产物都提交进仓库，只用 MSVC 构建不需要 Clang：
#   AssetGen        → inc/hgl/asset/generated/*.gen.h
#   ShaderConstGen  → ShaderLibrary/contract/*.glsl + ShaderConstantsParity.gen.h
# 注解结构体/枚举、生成器、策略 toml 任一变化时，先重跑再编译消费方，
# 避免生成物与 C++ 真源脱节。
# 缺少 Python 3.11+ 或 clang++ 时自动跳过；-DULRE_ENABLE_CLANG_CODEGEN=OFF 可彻底关闭。
set(ULRE_CODEGEN_REPO_ROOT ${CMAKE_CURRENT_SOURCE_DIR})
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/codegen.cmake)
ulre_codegen_configure()

# C++20 modules：全仓当前零使用（`export module` / `import` 各 0 处），而 compiler.cmake
# 无条件开启了模块扫描 —— 每个 target 多一遍 "Scanning sources for module dependencies..."，
# 并把 /interface /ifcOutput 撒进全局 CMAKE_CXX_FLAGS。这里在根处默认关掉，避免纯开销。
# 将来真要上 modules：cmake -DULRE_ENABLE_CXX_MODULES=ON
option(ULRE_ENABLE_CXX_MODULES "Enable C++20 modules scanning and /interface /ifcOutput flags" OFF)
if(NOT ULRE_ENABLE_CXX_MODULES)
    set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
    string(REPLACE " /interface /ifcOutput ${CMAKE_CXX_MODULE_OUTPUT_DIRECTORY}" ""
        CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
    # 顺带清掉 /scanSourceForModuleDependencies 之类残留在全局 flags 里的模块开关，
    # 它们会让每个 TU 多一遍扫描而没有任何产出。
    string(REGEX REPLACE "/scanSourceForModuleDependencies[^ ]*" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
endif()

# ── MAL 编译并行（仅 MSVC）─────────────────────────────────────────────────────
# 编译单元之间彼此独立（无 unity build），单 TU 内部串行是纯粹的等待。`/MP` 让 cl.exe
# 在**单个工程**内并行编译多个 TU，对 `ULRE.ECS.Render.Vulkan` 这类上百个 .cpp 的库是直接的墙钟收益。
# 与 VS 的「多处理器编译」选项等价；`-DULRE_ENABLE_MSVC_MP=OFF` 可关闭（用于定位
# 那些依赖固定编译顺序的怪问题）。
option(ULRE_ENABLE_MSVC_MP "MSVC 下为每个工程启用 /MP 多处理器编译" ON)
if(MSVC AND ULRE_ENABLE_MSVC_MP)
    add_compile_options(/MP)
endif()

# Qt 支持（CMQT 模块）
# CMQT 链接 Qt6 的 Core/Gui/Widgets/Svg/Xml，Qt6 由 vcpkg 提供（find_package 自动处理）。
# 使用前请确保 vcpkg 已安装完整 Qt6：vcpkg install qt6-base qtsvg（x64-windows）
option(ULRE_ENABLE_QT "Build the CMQT (Qt6) module" OFF)

set(CM_QT_MAJOR_VERSION 6)
set(QT_MIN_VERSION "6.5")

if(ULRE_ENABLE_QT)
    set(ULRE_QT_MODULE CMQT)
endif()

# ── 发行形态：是否把材质程序构建与阶段编译接入开发引擎 ─────────────────────────────
# ULRE_ENABLE_SHADER_PROGRAM_BUILD 保留为既有配置名。ON（默认）构建 src/MtlShaderBuild、
# 回归工具和示例；OFF 则只保留读取预烘焙 SPV 的运行时。
# C++ 侧同名宏登记在 inc/hgl/common/RenderOptions.h §2b，值域只有 0/1，判断写 `#if`。
option(ULRE_ENABLE_SHADER_PROGRAM_BUILD "Build and link material program compilation support" ON)

if(NOT ULRE_ENABLE_SHADER_PROGRAM_BUILD)
    # 全工程统一下发 0（不按配置区分），避免同一头在不同 TU 看到不同值。
    add_compile_definitions(ULRE_ENABLE_SHADER_PROGRAM_BUILD=0)
endif()

# ── TexConv 纹理转换工具 ───────────────────────────────────────────────────────
# TexConv 是独立的发布型工具（自身除 image/ 外的代码零 hgl 依赖），它额外需要
# ImageMagick(Magick++) 与 AMD Compressonator 两套第三方 SDK。ON 时随主树构建；
# OFF 时整棵 src/Tools/TexConv 不参与配置 —— 引擎的开发/发行构建都不需要它。
# 需要独占配置时也可以在 src/Tools/TexConv 下直接 cmake（见该目录 CMakeLists 注释）。
option(ULRE_ENABLE_TEXCONV "Build src/Tools/TexConv (needs ImageMagick + Compressonator)" ON)

# Windows 默认使用原生 GDI 位图字体；开启后改用 FreeType（需要可用的 Freetype CMake 包，例如 vcpkg install freetype）。
option(ULRE_WIN32_FREETYPE "Use FreeType instead of Win32 GDI for bitmap fonts on Windows" OFF)

# ── Optional diagnostics ──────────────────────────────────────────────────────
# These switches remove diagnostic implementations/instrumentation from the
# engine build, not just their runtime entry points. Defaults preserve the
# development configuration; release builds can explicitly set any to OFF.
# ULRE_ENABLE_DEBUG_VIEW is independent of ULRE_ENABLE_DEBUG_BRIDGE: the
# on-screen DebugView (Alt+1/Alt+2, all view modes) works without the Bridge;
# with VIEW=OFF the Bridge's debug-view RPCs report "debug_view_disabled".
option(ULRE_ENABLE_DEBUG_BRIDGE "Build DebugBridge, GPU snapshots, and render diagnostics" ON)
option(ULRE_ENABLE_PROFILING "Build CPU/GPU profiling and the Prof overlay" ON)
option(ULRE_ENABLE_DEBUG_VIEW "Build the DebugView offscreen debug rendering feature (all view modes)" ON)
option(ULRE_ENABLE_JOLT "Build optional Jolt physics module and physics-dependent targets" ON)
option(ULRE_REQUIRE_JOLT "Fail configuration unless Jolt physics is enabled and resolvable" OFF)

if(ULRE_ENABLE_JOLT)
    set(ULRE_PHYSICS_TARGET ULRE.World.Physics)
else()
    set(ULRE_PHYSICS_TARGET "")
endif()

function(ulre_require_jolt consumer)
    if(NOT ULRE_ENABLE_JOLT)
        message(FATAL_ERROR
            "Target '${consumer}' explicitly requires Jolt physics, but ULRE_ENABLE_JOLT=OFF. "
            "Enable physics with -DULRE_ENABLE_JOLT=ON or remove the physical dependency.")
    endif()
    if(NOT TARGET ULRE.World.Physics)
        message(FATAL_ERROR
            "Target '${consumer}' requires ULRE.World.Physics, but the Jolt package could not be resolved.")
    endif()
endfunction()

if(ULRE_ENABLE_DEBUG_BRIDGE)
    add_compile_definitions(ULRE_ENABLE_DEBUG_BRIDGE=1)
    set(ULRE_DEBUG_BRIDGE_TARGET ULRE.Render.DebugBridge)
else()
    add_compile_definitions(ULRE_ENABLE_DEBUG_BRIDGE=0)
    set(ULRE_DEBUG_BRIDGE_TARGET "")
endif()

if(ULRE_ENABLE_PROFILING)
    add_compile_definitions(ULRE_ENABLE_PROFILING=1)
else()
    add_compile_definitions(ULRE_ENABLE_PROFILING=0)
endif()

if(ULRE_ENABLE_DEBUG_VIEW)
    add_compile_definitions(ULRE_ENABLE_DEBUG_VIEW=1)
else()
    add_compile_definitions(ULRE_ENABLE_DEBUG_VIEW=0)
endif()

# ULRE_RUNTIME：运行时真正需要的一切，**不含** ULRE.ShaderProgramBuild。
SET(ULRE_RUNTIME
            CMCoreType
            CMHash
            CMMath
            CMCore
            CMAssetsManage
            CMUtil
            CM2D
            CMAudio
            ${ULRE_QT_MODULE}
#            CMGUI
            ULRE.Debug
            ULRE.Render.Contracts
            ULRE.Work
            ULRE.ECS.Core
            ULRE.World.Core
            ${ULRE_PHYSICS_TARGET}
            ULRE.ECS.Render
            ULRE.Render.CullDiagnostics
            ULRE.ECS.Render.Vulkan
            ULRE.Render.Vulkan
            ${ULRE_DEBUG_BRIDGE_TARGET}
            ULRE.ShaderRuntimeContract
            ULRE.ShaderMaterialData
            ULRE.ShaderCompiler
            ULRE.Scene.Core
            ULRE.Asset.Data
            ULRE.Scene.Vulkan
            ULRE.WorldAssembly
            ULRE.InlineGeometry
            # HGL_MATH_LIB(glm::glm) 与 RENDER_LIBRARY(xcb, 仅 UNIX) 看似"与 ULRE 无关"，
            # 实为消费者获取 glm 头文件 / xcb 链接的唯一途径：add_cm_library 以 PRIVATE
            # 链接它们，不会传播给消费者。删掉会在"Vulkan SDK 不含 glm"或 Linux 上断链。
            ${HGL_MATH_LIB}
            ${RENDER_LIBRARY}
            ${Vulkan_LIBRARIES}
)

# ULRE_PROGRAM_BUILD：材质程序组装/阶段编译侧，只在 ULRE_ENABLE_SHADER_PROGRAM_BUILD=ON 时存在。
#
# 普通静态链接即可：开发形态的构建后端接线由 AppFramework 显式调用
# render::mtl::Install/UninstallDomainShaderBuildBackend()（src/App/Work/AppFramework.cpp），
# 链接器凭这条引用自然拉入 DomainShaderBuildBackend 等 TU。
# 历史上这里用 WHOLE_ARCHIVE 整库链接，是为了保住一个无对外符号的静态注册对象 TU
# （compile/ShaderBuildBackendLifecycle.cpp，经编译器生命周期钩子回调装后端）——
# 该钩子层已删除，整库链接不再必要。
# 发行形态（ULRE_ENABLE_SHADER_PROGRAM_BUILD=OFF）没有这个目标：那时由
# EnsureShaderProgramManifestBackend() 装 manifest 后端读预烘焙缓存，行为不变。
IF(ULRE_ENABLE_SHADER_PROGRAM_BUILD)
    SET(ULRE_PROGRAM_BUILD "ULRE.ShaderProgramBuild")
ELSE()
    SET(ULRE_PROGRAM_BUILD "")
ENDIF()

SET(ULRE    ${ULRE_RUNTIME}
            ${ULRE_PROGRAM_BUILD}
)

use_cm_module(CoreType)
# CMHash 只依赖 CMCoreType，但必须在 CMCore 之前引入：
# CMCore 的 String.h / 各 hash-set 头文件直接包含 CMHash 的 FNV1a.h / QuickHash.h，
# 而 use_cm_module 通过全局 include_directories 提供这些头文件路径。
use_cm_module(Hash)
ulre_codegen_bind(CMHash)
use_cm_module(Math)
use_cm_module(Core)
use_cm_module(Util)
use_cm_module(Audio)
use_cm_module(2D)
#use_cm_module(GUI)
# CMAssetsManage 子模块的 CMakeLists 无条件 add_subdirectory(test)；默认屏蔽阶段
# 只引入其库实现（src/），不把子模块自测目标带入默认构建；开启测试/门禁时恢复原入口。
if(ULRE_ENABLE_TESTS_GATES)
    use_cm_module(AssetsManage)
else()
    include(CMAssetsManage/path_config.cmake)
    CMAssetsManageSetup(${CMAKE_CURRENT_SOURCE_DIR}/CMAssetsManage)
    add_subdirectory(CMAssetsManage/src)
    include_directories(CMAssetsManage/inc)
endif()
use_cm_module(Script)

# CMQT 依赖 CMCore 的头（hgl/platform/Window.h 等），须在其他 CM 模块之后引入
# （此时 CMCore/inc 已全局 include、CMCore target 已存在，CMQT 才能编译/链接 CMCore）
if(ULRE_ENABLE_QT)
    use_cm_module(QT)
endif()

# ── ULRE::Engine / ULRE::Runtime：把上面的平铺链接列表收敛成具名聚合目标（CMake 阶段 3）──
# 消费方只写 `target_link_libraries(<t> PRIVATE ULRE::Engine)`，不必再展开 ${ULRE}。
#
# **ULRE::Runtime 是发行版的唯一入口**：与 ULRE::Engine 完全相同，只是**永不含**
# ULRE.ShaderProgramBuild。开发机上的工具/示例仍可继续用 ULRE::Engine。
#
# 这里只做「等价聚合」：模块之间的依赖由各自的 CMakeLists 声明（Vulkan → GraphicsContracts、
# Scene → Render.Contracts/Render.Vulkan、ECS.Render → ECS.Core/Scene.Core/Scene.Assets、WorldAssembly → 组合层），
# 聚合目标不再承担「把缺失的模块边平铺补齐」的职责。
# WorldAssembly 是高层组合目标，单向依赖 ECS、Scene 与 Render 各目标，不反向参与它们。
add_library(ULRE_Runtime INTERFACE)
target_link_libraries(ULRE_Runtime INTERFACE ${ULRE_RUNTIME})
add_library(ULRE::Runtime ALIAS ULRE_Runtime)

add_library(ULRE_Engine INTERFACE)
target_link_libraries(ULRE_Engine INTERFACE ${ULRE})
add_library(ULRE::Engine ALIAS ULRE_Engine)

# nlohmann_json 的导入目标须在主树之前于根作用域创建（CONFIG 导入目标默认目录作用域，
# CMUtil 子目录内 find_package 创建的目标对 src/ 兄弟目录不可见）。
# Debug Bridge（ULRE.Render.Vulkan）与 TestDebugBridgeLifecycle 经 CMUtil JsonTool 使用它，
# 具体链接声明见下方 toml11 块之后的「显式认领」段。
if(ULRE_ENABLE_DEBUG_BRIDGE)
    find_package(nlohmann_json CONFIG REQUIRED)
endif()

add_subdirectory(src)

if(ULRE_REQUIRE_JOLT)
    ulre_require_jolt("ULRE_REQUIRE_JOLT")
endif()

# ── toml11：主仓仍有 4 个 TU 自己读写 toml（TOML 文本层，不经 `CMAssetsManage`）──
#
# `CMAssetsManage` 已把 TOML 后端下沉成实现细节：`TomlCodec.cpp` 独占 `<toml.hpp>`，
# 公共头只暴露「文本 ⇄ 值树」，所以它对 toml11 的链接声明是 PRIVATE。下面这几个目标
# **自己就在用** toml11，必须显式认领这条依赖 —— 不能再靠 CMAssetsManage 的 PUBLIC
# 传播「蹭」到头文件路径：
#   · ULRE.Debug             ULRE_DEBUG.toml 的加载与解析（DebugChannel.cpp）
#   · ULRE.ShaderMaterialData 采样器预设（SamplerPreset.cpp）
#   · ULRE.Scene.Vulkan      渲染目标资产（RenderTargetAsset.cpp）
#   · ULRE.Scene.Core        inc/hgl/scene/generated/BufferToml.gen.h
# 这三个目标都无条件构建，因此统一在 add_subdirectory(src) 之后集中声明。
find_package(toml11 CONFIG REQUIRED)

target_link_libraries(ULRE.Debug              PRIVATE toml11::toml11)
target_link_libraries(ULRE.ShaderMaterialData PRIVATE toml11::toml11)
target_link_libraries(ULRE.Scene.Core         PRIVATE toml11::toml11)
target_link_libraries(ULRE.Scene.Vulkan       PRIVATE toml11::toml11)
# meshoptimizer 由 Scene 目标链接引擎 CRT 版本的 ULRE.MeshOptimizer（见 src/Scene/CMakeLists.txt），
# 不能链接 GLTFConvert 的动态 CRT 版 meshoptimizer。

# ── nlohmann_json：Debug Bridge 协议解析与诊断 JSON 序列化（经 CMUtil JsonTool）──
#
# `CMUtil`（子模块）把 nlohmann 后端下沉成实现细节（JsonTool.cpp 独占 <nlohmann/json.hpp>
# 的解析/序列化实现），其对 nlohmann_json 的链接声明是 PRIVATE。但 JsonTool.h 的接口
# 仍暴露 nlohmann::json 类型，下面这些目标**自己就在用** JsonTool，与上面 toml11 同理，
# 必须显式认领这条依赖，不能靠 CMUtil 的 PRIVATE 链接「蹭」到头文件路径：
#   · ULRE.Render.Vulkan              DebugBridgeProtocol.h / DebugBridgeServer.cpp /
#                              FrameDebugger.cpp（需要 CM_UTIL_SUPPORT_JSON=ON，默认开启）
#   · TestDebugBridgeLifecycle 直接包含 DebugBridgeProtocol.h（见 test/ecs/CMakeLists.txt）
# find_package(nlohmann_json) 已在 add_subdirectory(src) 之前完成（见上方）。
if(ULRE_ENABLE_DEBUG_BRIDGE)
    # FrameDebugger/RenderHealthLedger 仍在 Vulkan 后端内使用 CMUtil JsonTool；
    # ECS 侧桥接已移至 ULRE.Render.DebugBridge，ULRE.Render.Vulkan 不再反向链接 ULRE.ECS.Core。
    target_link_libraries(ULRE.Render.Vulkan PRIVATE
        nlohmann_json::nlohmann_json
        CMUtil)
endif()

# Render/Scene/ECS 目标的依赖与 include 边界检查（配置期执行，另提供手工目标）。
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/module_boundaries.cmake)

# 消费 inc/hgl/asset/generated/*.gen.h 的核心库必须在代码生成之后编译；
# 其它 target（示例、工具、测试）通过链接这些库获得同样的顺序保证。
ulre_codegen_bind(ULRE.Scene.Core ULRE.Asset.Data ULRE.Scene.Vulkan
                  ULRE.ECS.Core ULRE.ECS.Render ULRE.ECS.Render.Vulkan
                  ULRE.Work ULRE.Render.Vulkan ULRE.InlineGeometry
                  ULRE.WorldAssembly
                  ULRE.ShaderMaterialData ULRE.ShaderRuntimeContract)

# example/ 始终参与配置；各示例通过 ulre_example_project 的 CAPABILITIES 声明
# 自身所需能力（例如 SHADER_PROGRAM_BUILD），发行形态只跳过不满足能力的目标。
add_subdirectory(example)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/example_dependency_checks.cmake)

if(ULRE_ENABLE_TESTS_GATES)
    add_subdirectory(test)
    add_subdirectory(gate)
endif()

# Qt + ULRE 集成示例（依赖 ULRE 主树 target 与 ${ULRE} 链接列表，
# 故须在 add_subdirectory(src)/example 之后引入；源码位于 CMQT/examples）
if(ULRE_ENABLE_QT AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/CMQT/examples/QtULREExample/CMakeLists.txt)
    add_subdirectory(CMQT/examples/QtULREExample)
endif()
