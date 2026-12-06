# ULRE MCP Server 对接文档

本文是 `tools/ulre-mcp-server` 的完整对接指南：架构、引擎侧启用、客户端配置、
验证步骤、全部工具参考、协议细节与故障排查。

功能契约、调试视图支持范围与图像分析语义以
[渲染自省设计文档](debug-analysis-and-view-modes.md) 和
[诊断 Skill](../.ai/skills/SKILL_RENDER_DIAGNOSTICS.md) 为准；
跨机器交接与已知限制见[渲染自省工作交接](render-introspection-handoff.md)。

---

## 1. 架构总览

```mermaid
flowchart LR
    subgraph Client["MCP 客户端（GitHub Copilot / Claude Desktop / Cursor …）"]
        A[AI Agent]
    end
    subgraph MCP["ulre-mcp-server（Python，stdio 子进程）"]
        B[JSON-RPC over stdin/stdout]
        C[本地图像分析器<br/>analyzer / capture_manifest]
    end
    subgraph Engine["ULRE 引擎进程（LoadGeometry 等示例）"]
        D[DebugBridgeServer<br/>命名管道 JSON-RPC]
        E[FrameDebugger / DebugCaptureQueue<br/>GpuQueryProfiler / RenderHealthLedger]
        F[DebugViewState]
        G[ECS DebugViewPass]
    end
    A -- "MCP tools/call" --> B
    B -- "管道 RPC（仅 Windows 本机）" --> D
    B --> C
    D --> E
    D --> F
    G --> F
    G --> E
    E -- ".ulre-captures/*.raw + *.json 清单" --> C
```

三层职责：

| 层 | 位置 | 职责 |
| --- | --- | --- |
| 引擎桥接 | `src/Vulkan/DebugBridgeServer.cpp` | 在引擎进程内开命名管道 `\\.\pipe\ulre_render_debug`，把 RPC 分发到各诊断子系统 |
| MCP Server | `tools/ulre-mcp-server/mcp_server.py` | 以 stdio 子进程运行，向 MCP 客户端暴露工具；引擎类工具透传管道 RPC，图像类工具在本地分析抓帧文件 |
| MCP 客户端 | Copilot 等 | 启动并管理 MCP Server 子进程，把工具交给 AI Agent 调用 |

调试视图的请求和状态保存在 Vulkan 的 `DebugViewState`，管道可在 ECS 世界创建前设置模式。
ECS 的 `DebugViewPass` 负责绘制和更新状态，并在交换链提交或失败时通过帧通知完成抓取；
Vulkan 不直接引用 ECS。

关键事实：

- **MCP Server 本身不需要引擎运行即可启动**；只有引擎类工具在调用时才连接管道。
  图像分析类工具（`analyze_capture` 等）完全离线，只读抓帧产物文件。
- **管道仅支持 Windows 本机**。非 Windows 上引擎类工具返回
  `{"valid": false, "error": "ULRE named pipe is available on Windows only"}`。
- **Python 侧零第三方依赖**（仅标准库 `json/math/struct/pathlib` 等），无需 `pip install`。
- 引擎桥接与 MCP 协议均使用 JSON-RPC 2.0；引擎侧解析/序列化已统一到
  nlohmann::json（经 CMUtil `JsonTool`），文本字段正确转义。

---

## 2. 前提条件

| 项 | 要求 |
| --- | --- |
| 操作系统 | Windows（引擎桥接）；图像分析工具跨平台 |
| Python | 3.8+，建议用绝对路径指定解释器（本机实测 `C:\Python314\python.exe`） |
| 引擎 | 已构建的 ULRE 示例/应用（Debug 或 Release 均可，桥接不依赖 `_DEBUG`） |
| 诊断开关 | `ULRE_DEBUG.toml` 中 `[channels] debugbridge = true` |
| 第三方包 | 无 |

---

## 3. 引擎侧启用

### 3.1 打开诊断通道

编辑仓库根目录 `ULRE_DEBUG.toml`：

```toml
[channels]
debugbridge = true   # 引擎内命名管道诊断桥接服务（显式启用）
```

- 该文件是全工程唯一的 DEBUG 通道门控输入，**只在进程启动时读取一次**，
  运行中修改无效，需重启引擎进程。
- 查找顺序：当前工作目录 → 可执行程序目录 → 由这两处逐级向上（最多 64 级）。
  因此从 `build\out\Windows_64_Debug` 直接运行 exe 也能找到仓库根目录的配置。
- 找不到文件或语法错误 ⇒ 全部通道关闭，桥接不启动，不影响正常渲染。
- 通道清单见 [debug-log-channels.md](debug-log-channels.md)。

### 3.2 桥接启动时机与管道参数

`DebugBridgeServer::StartActive()` 在 **Vulkan 设备创建完成后**自动调用
（`src/Vulkan/VKDeviceCreater.cpp`）。即：引擎进程启动且 Vulkan 初始化成功后，
管道才可用；窗口程序需正常进入渲染循环。

| 参数 | 值 | 来源 |
| --- | --- | --- |
| 管道名 | `\\.\pipe\ulre_render_debug` | `inc/hgl/vk/DebugBridgeServer.h` 默认构造参数 |
| 类型 | 双工、消息型（`PIPE_TYPE_MESSAGE`）、 overlapped | `CreateNamedPipeA` |
| 实例数 | **1**（同一时刻只有一个引擎进程能持有该管道名） | 同上 |
| 请求上限 | 1 MiB − 1 字节（超出返回 `-32600 Request too large`） | 引擎和 MCP 侧同限 |
| 响应上限 | MCP 侧累计读取上限 1 MiB | `MAX_PIPE_RESPONSE_BYTES` |
| 读请求超时 | 5 秒（连接后等待请求） | `TransferPipe` |
| MCP 往返时限 | 3 秒 | 连接、写入、读取的完整工具调用超时；超时返回 `ULRE bridge call timeout` |
| 抓帧排队超时 | 30 秒（排队请求过期置 `failed`） | `DebugCaptureQueue` |

MCP 侧连接管道时有 **2 秒重试窗口**（容忍 `ERROR_FILE_NOT_FOUND`/`ERROR_PIPE_BUSY`，
即 winerror 2/231），覆盖引擎刚好在重建管道实例的间隙。

### 3.3 抓帧产物

抓取文件写入**引擎进程当前工作目录**下的 `.ulre-captures/`：

```
.ulre-captures/capture_<时间戳>_<request_id>_<attachment>.raw    # 像素/字节数据
.ulre-captures/capture_<时间戳>_<request_id>_<attachment>.json   # 版本化清单（metadata）
.ulre-captures/group_<微秒时间戳>_<request_id>.json              # 组清单（ulre.capture_group.v1）
```

分析工具一律 **metadata-first**：把 `get_capture_status` 返回的 `metadata_path`
传给 `analyze_capture`/`compare_captures`，格式、row pitch、色彩空间、帧/相机上下文
从清单读取，不要手工猜。该目录是临时产物，**不要提交进仓库**（建议加入 `.gitignore`）。

多附件（MRT）同帧抓取走**捕获组**：一次 `capture_frame({"target_id":N,"attachments":[...]})`
等于一个事务、一个 `request_id`、一个 `frame_id`。组身份是**不含扩展名**的
`group_<微秒时间戳>_<request_id>`，在成员清单 `capture_group_id`、组清单 `capture_group_id`、
`get_capture_status` 结果 `capture_group_id` 三处逐字相等；组清单是唯一发布点（成员清单不自行
声明同帧关系）。旧的 `attachment:"color_depth"` 仍可用，但它是**双附件配对**而非组事务：其
`capture_group_id` 由颜色侧 `.raw` 文件名派生，`get_capture_group` 对它回报 `unknown_group`。
口径详见 §6.6。

---

## 4. 客户端配置

### 4.1 GitHub Copilot 桌面应用（本机已验证）

编辑 `%USERPROFILE%\.copilot\mcp-config.json`（本机为
`C:\Users\hyzbo\.copilot\mcp-config.json`）：

```json
{
  "mcpServers": {
    "ulre-render": {
      "tools": ["*"],
      "type": "local",
      "command": "C:\\Python314\\python.exe",
      "args": [
        "-B",
        "E:\\ULRE\\tools\\ulre-mcp-server\\mcp_server.py"
      ]
    }
  }
}
```

要点：

- `command` 用 **Python 解释器绝对路径**，避免 PATH 中没有 `python` 或命中商店别名。
- `-B` 禁止写 `__pycache__`，保持工具目录干净。
- 脚本路径用绝对路径；Windows 路径大小写不敏感，但请统一使用仓库实际目录名
  `tools\ulre-mcp-server`（小写 `tools`）。
- `tools: ["*"]` 暴露全部工具；也可改为白名单数组按需收敛。
- 修改配置后**重启 Copilot 会话**使 MCP Server 重新加载。
- 本仓库的项目级 `.github/mcp.json` 包含同名 `ulre-render`；支持该文件的客户端
  可能优先采用项目级配置。两处不要保留互相矛盾的配置。
- 在 Copilot 应用中这些工具可能以**延迟加载（deferred）**形式出现：Agent 需要先经
  工具搜索加载定义再调用，属正常行为，不是配置错误。
- 也可在应用内 Customize > Installed（全局）或项目设置 > Repository customizations >
  MCP servers（仓库级）管理该服务器。

### 4.2 仓库级配置（Copilot CLI 项目范围）

仓库已提供 `.github/mcp.json`，注册 `ulre-render` 和 `ulre-policy-guard`。
从仓库根目录启动客户端，使相对路径指向对应入口；`python` 和 `node` 需在
PATH 中可用。Policy Guard 还需先按 [安装指南](../.ai/mcp/SETUP.md)安装依赖并构建。

Copilot CLI 需要信任工作区才加载项目配置；更靠近工作目录的配置以及同目录的
`.mcp.json` 可覆盖共享配置。GitHub 网页端 coding agent 使用其独立的仓库 MCP
设置，不应假定自动读取该文件；云端环境没有本机引擎命名管道，引擎类工具不可用。

### 4.3 其它 MCP 客户端（Claude Desktop / Cursor / VS Code 等）

通用 stdio 形式（Claude Desktop `claude_desktop_config.json`、Cursor `mcp.json`）：

```json
{
  "mcpServers": {
    "ulre-render": {
      "command": "C:\\Python314\\python.exe",
      "args": ["-B", "E:\\ULRE\\tools\\ulre-mcp-server\\mcp_server.py"]
    }
  }
}
```

VS Code 的 `.vscode/mcp.json` 使用 `servers` 键与 `type: "stdio"`：

```json
{
  "servers": {
    "ulre-render": {
      "type": "stdio",
      "command": "C:\\Python314\\python.exe",
      "args": ["-B", "E:\\ULRE\\tools\\ulre-mcp-server\\mcp_server.py"]
    }
  }
}
```

各客户端配置键名略有差异，以客户端自身文档为准；服务器本体是同一个
stdio 进程，无网络端口、无鉴权配置。

---

## 5. 验证步骤

### 5.1 离线自检（不需要引擎）

```powershell
# 分析器自检（合成 8x8 图像，覆盖亮度/法线/表面/深度/反投影/帧差）
python -B E:\ULRE\tools\ulre-mcp-server\selftest.py

# 全部 Python 单元测试（需要引擎/夹具的集成用例会跳过，跳过不等于通过）
python -B -m unittest discover -s E:\ULRE\tools\ulre-mcp-server -p "test_*.py"
```

### 5.2 MCP 协议握手（不需要引擎）

向服务器 stdin 写入一行 JSON-RPC 即可验证协议层：

```powershell
'{"jsonrpc":"2.0","id":1,"method":"initialize","params":{}}' |
    C:\Python314\python.exe -B E:\ULRE\tools\ulre-mcp-server\mcp_server.py
```

预期输出（单行）：

```json
{"jsonrpc": "2.0", "id": 1, "result": {"protocolVersion": "2024-11-05", "capabilities": {"tools": {}}, "serverInfo": {"name": "ulre-mcp-server", "version": "1.0.0"}}}
```

`tools/list` 同法可列出全部 39 个工具定义（含批次 E 新增的 `get_capture_group`、
`analyze_capture_group`）。

### 5.3 引擎端到端（需要引擎运行）

1. 确认 `ULRE_DEBUG.toml` 的 `debugbridge = true`，启动引擎示例，例如：

   ```powershell
   Start-Process E:\ULRE\build\out\Windows_64_Debug\LoadGeometry.exe -WorkingDirectory E:\ULRE
   ```

2. 在 Copilot 中让 Agent 依次调用（以下为工具名与参数对象，不是原始管道报文）：

   | 步骤 | 调用 | 预期 |
   | --- | --- | --- |
   | 1 | `list_capture_targets({})` | `valid:true`，含 `kind:"swapchain"` 的 `target_id` |
   | 2 | `get_pass_metrics({})` | `valid:true`，`frame_id` 递增，`passes` 含 `gpu_time_ms` |
   | 3 | `inspect_render_pipeline({})` | 含 `schema_version/world_id/frame_serial/coverage/funnel/entity_trace` |
   | 4 | `audit_cache_invariants({})` | `PASS`、`FAIL` 或 `UNKNOWN`；缺数据、快路径回放不能假定 PASS |
   | 5 | `capture_frame({"target_id":1,"attachment":"color"})` | 返回 `request_id`，`state:"queued"` |
   | 6 | `get_capture_status({"request_id":<id>})` | 轮询至 `succeeded`，得到 `width/height/bytes/dump_path/metadata_path` |
   | 7 | `analyze_capture({"metadata_path":<清单路径>,"operation":"luminance"})` | 离线亮度统计 |
   | 8 | `release_capture({"request_id":<id>})` | `valid:true`，释放状态槽（文件保留） |
   | 9 | `set_debug_view({"mode":"world_position"})` | 目标在下一渲染帧注册，`list_capture_targets` 轮询取新 `target_id` |
   | 10 | `capture_frame({"target_id":<id>,"attachments":["color","color1","depth"]})` | 一个 `request_id`，`state:"queued"`（组事务） |
   | 11 | `get_capture_status({"request_id":<id>})` | 终态后给出 `capture_group_id` 与逐成员 `captures[]` |
   | 12 | `get_capture_group({"request_id":<id>})` | 组清单：成员 `attachment/kind/vk_format/byte_count/manifest_path` |
   | 13 | `analyze_capture_group({"metadata_path":<组清单路径>})` | 逐成员分析 + 同帧/同尺寸/同组身份交叉校验 |

   本分支重构后已按此序列实测通过（含 Windows 路径反斜杠在 JSON 中的正确转义）。

3. 引擎侧 C++ 回归（构建后）：

   ```powershell
   ctest --test-dir E:\ULRE\build -C Debug -R "DebugBridge|FrameDebugger|DebugView" --output-on-failure
   ```

---

## 6. 工具参考（`tools/list` 当前共 39 个）

下表列出各分类的常用工具；`tools/list` 是权威清单（含 cull diagnostic 等扩展项）。

所有工具返回 `content[0].text` 为 JSON 字符串；当结果 `valid == false` 时
MCP 层标记 `isError: true`。参数表中 **粗体** 为必填。

### 6.1 引擎状态类（透传管道 RPC）

| 工具 | 参数 | 说明 |
| --- | --- | --- |
| `get_render_health` | 无 | 渲染健康账本。**空告警不代表场景健康**（生产告警生产者尚未补齐，见交接文档） |
| `get_pass_metrics` | 无 | 最近一帧 GPU 时间戳：`frame_id`、`gpu_total_time_ms`、`passes[]`（名称粗分 swapchain/offscreen，每帧最多 32 个 pass） |
| `get_camera_matrices` | 无 | 最近相机快照：`vp`/`inverse_vp`/`inverse_view`/`inverse_projection`（16 元素列主序数组）、`znear`/`zfar`、`use_reversed_z`（**数值 0/1，不是布尔**）。是最新快照，不一定是某次抓帧的相机 |
| `inspect_camera_viewport` | 无 | 当前返回 `valid:false`/`camera_viewport_contract_not_sampled`；尚无完整相机/viewport 生产者覆盖 |
| `inspect_render_pipeline` | 可选 `world_id`、`frame_serial` | 最近或指定的主场景 primitive 快照；包含 `schema_version`、world/frame、snapshot sequence/age、每阶段 coverage、漏斗单位定义、cache、drops 和实体样本。历史环保留 8 个快照；GPU 未采样进帧快照时 `gpu_draw_count:null` |
| `trace_entity_render_state` | **name**（实体名或整数字符串 ID）；可选 `world_id`、`frame_serial` | 仅查询选定帧中最多 64 条实体观测；返回 collect/pending/batch 阶段、EntityID generation 与 frame。可能状态包括 `Filtered`、`CollectCandidate`、`Collected`、`Batched`、`BatchFiltered`、`Ambiguous`、`Unknown`；未采样不是已渲染 |
| `audit_cache_invariants` | 可选 `world_id`、`frame_serial` | **MCP 侧逐规则计算**并给出 evidence：cache/pending、拓扑版本、steady 门控、完整 collect funnel。各规则和总体状态为 `PASS/FAIL/UNKNOWN`；快路径、过期快照、缺字段或非法类型不能 PASS |
| `dump_render_target` | name（可选；保留兼容） | 已弃用；返回 `deprecated_dump_api` 和迁移指引，使用 `list_capture_targets` + `capture_frame` |
| `dump_buffer` | name（可选；保留兼容） | 已弃用；返回 `deprecated_dump_api` 和迁移指引，使用 `list_capture_buffers` + `capture_buffer` |

### 6.2 调试视图类

| 工具 | 参数 | 说明 |
| --- | --- | --- |
| `set_debug_view` | **mode**：`off`/`world_normal`/`shading_normal`/`base_color`/`surface`/`emissive`/`uv0`/`world_position`/`meshlet` | 请求独立离屏属性视图。`meshlet` 按 Meshlet descriptor row 对 256 色调色板着色，模型须由 `GLTFConvert --meshlet` 离线烘焙；`world_normal` 是插值顶点法线；`shading_normal` 含法线贴图/TBN；`world_position` 为按需 RGBA32F。不支持 dither/混合/自定义材质路径，失败显式报错 |
| `get_debug_view` | 无 | 轮询直到 `mode` 等于请求值且 `target_id` 非零；`error` 表示 pass 未成功。进程级状态只反映最近处理的世界 |

`DebugBridgeServer` 通过 `ParseDebugViewMode` 动态解析模式；提供 `set_debug_view` 的 MCP wrapper
也必须将 `meshlet` 纳入其 mode 枚举，避免桥接协议已支持而工具参数校验拒绝该值。

调试视图开启期间每帧复用附件前等待设备空闲：**适合查 BUG，不适合性能基准**。
用完 `set_debug_view({"mode":"off"})` 关闭。

### 6.3 抓帧与缓冲类

| 工具 | 参数 | 说明 |
| --- | --- | --- |
| `list_capture_targets` | 无 | 列出交换链/普通离屏/调试视图目标及可抓取附件。普通离屏需资源所有者 opt-in，否则 `availability:"unavailable"` |
| `capture_frame` | **target_id**（≥1）、单附件 **attachment**：`color`/`depth`/`color_depth`；**或多附件 attachments**：1…9 项、去重、`color[0-7]?`/`depth` | 排队抓取，返回 `request_id`。`attachments` 与 `attachment` 互斥（同时给出→`ambiguous_attachment_selector`）。`attachments` 走**捕获组**事务：一次请求 = 一个 request_id/frame_id/一个组清单，见 §6.6。`color_depth` 保证两附件同帧。排队 30 秒过期 |
| `get_capture_group` | **request_id**（≥1） | 按 request_id 取组清单：`capture_group_id`、`frame_id`、成员 `attachment/kind/index/status/dump_path/metadata_path/vk_format/byte_count` 与 `manifest_path`。请求存在但非组 → `unknown_group` |
| `get_capture_status` | **request_id**（≥1） | 查询状态：`queued`/`succeeded`/`failed`/`cancelled`；成功时含 `width/height/format/bytes/row_pitch/pixel_size/dump_path/metadata_path`；`color_depth` 结果在 `captures` 中给出成对清单；组请求额外给出 `capture_group_id` 与逐成员 `captures[]` |
| `cancel_capture` | **request_id** | 取消排队请求；进行中的读回不可取消 |
| `release_capture` | **request_id** | 释放终态状态槽；**不删除文件** |
| `list_capture_buffers` | 无 | 列出显式登记的 GPU storage buffer 及读回能力。当前生产 SSBO 仅 `GPUCullSystem.DrawCount` |
| `capture_buffer` | **resource_id**（≥1）、**offset**（≥0）、**size**（4…4194304） | 有界、对齐的 buffer 区间读回。结果 `frame_id` 是 DrawCount dispatch 序号；同时返回 `source_world_id/source_frame_serial`，可关联发起该 dispatch 的世界主帧；它仍不是实际 draw/invocation 统计 |

### 6.4 图像分析类（本地离线，读清单或 raw 文件）

| 工具 | 参数 | 说明 |
| --- | --- | --- |
| `analyze_capture_group` | **metadata_path**（组清单 `group_*.json` 或成员清单）、可选 `color_space_override`：`linear`/`srgb` | **组首选入口**。逐成员分析并交叉校验：尺寸/帧/world 一致、`capture_group_id` 一致、成员序号唯一、至少一个 color + 一个 depth；深度统计与 color/depth 交叉校验只在同组成员间进行 |
| `analyze_capture` | **metadata_path**、**operation**：`luminance`/`depth`/`world_position`/`world_position_rt`/`position_crosscheck`/`normals`/`surface`；可选 `color_space_override`、`reversed_z_override`、`sample_step`（默认 16）、`allow_unverified_depth_producers`（默认 false）、`mask_metadata_path`、`depth_metadata_path` | **首选入口**。格式/色彩空间/相机上下文来自清单；`position_crosscheck` 需成对深度清单；无掩码反投影需显式 opt-in |
| `compare_captures` | **metadata_path_a**、**metadata_path_b**；可选 `threshold`、`heatmap_dir`、`color_space_override`、`allow_unverified_context`、`allow_pixel_only_unverified`（默认 false） | 默认或严格模式仍需兼容 viewport/相机上下文。普通离屏无 viewport/相机时可显式启用像素模式；结果标记场景、设备、相机、viewport 均未验证，不是基线判定 |
| `analyze_shadow_semantics` | **metadata_path**；可选 `is_shadow_map_depth`（默认 false） | 区分 shadow-map 投射物覆盖与屏幕受影；后者目前 unavailable |
| `analyze_luminance` | **path**、**width**、**height**、**color_space**；可选 `pixel_format`（默认 rgba8）、`row_pitch`、`mask_alpha` | 旧式 raw 接口：亮度/曝光/死像素/NaN |
| `analyze_normals` | **path**、**width**、**height**；可选 `pixel_format`、`row_pitch`、`mask_alpha` | 旧式 raw 接口：法线长度误差/零法线/Z 分布 |
| `analyze_surface` | **path**、**width**、**height**；可选同上 | 旧式 raw 接口：roughness/metallic/AO 分布 |
| `analyze_depth` | **path**、**width**、**height**；可选 `reversed_z`、`clear_depth`、`row_pitch`、`pixel_format`（`r32f`/`d16_unorm`/`d24_unorm_32`） | 深度分布与无效深度像素；按显式格式解码 |
| `reconstruct_world_pos` | **path**、**width**、**height**、**inverse_vp**（16 元素）；可选 `sample_step`、`row_pitch`、`clear_depth`、`reversed_z`、`viewport`、`pixel_format` | 旧式 raw 深度反投影；**绝不隐式使用最新相机**，需手工提供匹配的 inverse VP |
| `compare_frames` | **path_a**、**path_b**、**width**、**height**；可选 `pixel_format`、`threshold`、`row_pitch_a/b`、`mask_alpha`、`peak_value` | 旧式 raw 帧差；优先用 `compare_captures` |

`pixel_format` 枚举：`rgba8`/`bgra8`/`rgb8`/`a2bgr10`/`rgb10a2`/`a2r10g10b10`/`r32f`（仅亮度）/`rgba32f`。
分析器限制：单图 64 MiB、2,097,152 像素；连通区域分析上限 262,144 像素。

### 6.5 工具 → 引擎 RPC 映射

MCP 工具名默认原样作为管道 `method` 透传，两个例外：

| MCP 工具 | 管道 method | 备注 |
| --- | --- | --- |
| `trace_entity_render_state` | `trace_entity_pipeline` | 引擎侧两名等价 |
| `audit_cache_invariants` | `inspect_render_pipeline` | 不变量判定在 MCP 侧计算 |

组工具中 `get_capture_group` 原样透传管道 method；`analyze_capture_group` 是 **MCP 本地**
工具（只读组清单/成员清单，不走管道）。

引擎桥接另外接受 `get_pipeline_inspection`、`set_offscreen_debug_view`、
`get_offscreen_debug_view`、`list_capture_buffers` 等别名/方法，但 MCP 未全部暴露；
直接走管道调试时可用（见 §7）。

### 6.6 捕获组（同帧多附件 / MRT）口径

一次组请求 = 一个事务：一个 `request_id`、一个 `frame_id`、一个组清单。

```json
{"target_id":13,"attachments":["color","color1","depth"]}
```

- **成员上限 9**，MCP 侧与引擎侧一致；超出返回 `too_many_attachments`。
- **单成员读回上限 256 MiB**（`kMaxCaptureBytes`，按 `row_pitch × height` 判定），超出返回
  `capture_size_limit`；组事务不放宽该上限，多成员时请按附件分批抓取。
- **附件选择器**：`color[0-7]?`/`depth`；`attachments` 与 `attachment` 互斥
  （同时出现 → `ambiguous_attachment_selector`；单选择器下无法识别的值 → `unsupported_attachment`）。
- **能力真值按目标逐附件声明**：`debug_view` 目标由 `DebugViewPass::CreateTarget` 声明实际存在的
  附件（例如只有 `world_position` 模式有 `color1`）；`swapchain` 目标刻意不做逐附件声明，
  因此对交换链发组请求得到 `attachment_capability_undeclared`，而不是过宽的 `color1` 假承诺。
- **参数校验顺序**（引擎 `RequestGroup`）：`invalid_timeout` → `invalid_attachment_list` →
  `empty_group` → `too_many_attachments` → `unknown_target` → `attachment_capability_undeclared` →
  `attachment_out_of_range` → `duplicate_attachment` → `capture_size_limit`。
- **生命周期**：`queued` → 帧内发布 → 抓取 → 组清单发布。任一成员失败则整组 `failed`
  （all-or-nothing），已落盘文件保留可诊断；`cancel_capture` 只在发布前生效，发布后返回
  `request_not_queued_or_unknown`，此时事务已是终态，仍须 `release_capture` 释放状态槽。
- **身份一致性**：`capture_group_id`（不含扩展名）在成员清单、组清单、
  `get_capture_status` 结果三处逐字相等；组清单是唯一发布点。
- **与旧 `color_depth` 的关系**：`color_depth` 是双附件配对，不是组事务，不参与组索引，
  `get_capture_group` 对它回报 `unknown_group`；两条路径产物字节级等价（可交叉对比）。
- **调试视图目标的时序**：`set_debug_view` 之后目标在**下一个渲染帧**才注册，且重注册会递增
  `target_id`；单次 `list_capture_targets` 快照可能读到 `unknown_target`，应轮询而非假定即时存在。
- **端到端回归**：`tools/ulre-mcp-server/gpu_capture_acceptance.py`（需真实 GPU，离线
  `test_gpu_acceptance_report.py` 校验其报告/矩阵口径）；实测证据见
  `doc/resource-sync-mrt-workspace-baseline-2026-12.md` §7。

---

## 7. 协议细节

### 7.1 MCP 层（客户端 ↔ Python 服务器）

- 传输：stdio，**逐行** JSON-RPC 2.0（每请求/响应一行，`\n` 结尾）。
- `initialize` 返回 `protocolVersion: "2024-11-05"`、`serverInfo: ulre-mcp-server 1.0.0`。
- 支持方法：`initialize`、`notifications/initialized`（无响应）、`tools/list`、
  `tools/call`、`ping`；其余返回 `-32601 Method not found`。
- `tools/call` 结果：`content[0].text` 为结果 JSON 字符串；`valid:false` ⇒ `isError:true`。
  未知工具名返回 `isError:true` 的文本错误。

### 7.2 管道层（Python 服务器 ↔ 引擎）

请求信封（MCP 侧固定 `id:1`）：

```json
{"jsonrpc":"2.0","id":1,"method":"capture_frame","params":{"target_id":1,"attachment":"color"}}
{"jsonrpc":"2.0","id":1,"method":"capture_frame","params":{"target_id":13,"attachments":["color","color1","depth"]}}
```

引擎响应：

```json
{"jsonrpc":"2.0","id":1,"result":{"valid":true,"request_id":1,"state":"queued", "...":"..."}}
```

- 引擎校验：`jsonrpc=="2.0"`、`method` 必填纯字符串、`id` 必填（字符串/数字/null）、
  `params` 必须是对象、无符号整数字段拒绝负数/浮点、容器深度 ≤32、拒绝重复键与内嵌 NUL。
- 错误码分两类：**信封级**用 JSON-RPC error（`-32600` 非法请求/超大请求、`-32601` 未知方法），
  MCP 侧包装为 `{"valid":false,"error":"ULRE bridge RPC error","detail":{...}}`；
  **工具级**用 `result.valid=false` + `error` 字符串（如 `missing_target_id`、`unknown_target`、
  `unsupported_attachment`、`attachment_capability_undeclared`）。
- **参数校验（信封解析）报 `-32600`，参数缺失报工具级 error**。因此 `{"method":"cancel_capture"}`
  → `missing_request_id`，而 `{"request_id":"abc"}` → `-32600`。
- **错误响应同样回显请求 `id`**：信封 `id` 只要类型合法就先被记录，之后即使参数校验失败，
  error 响应仍带 `"id":N`。MCP 客户端关联响应时**必须接受 error 情形下的 id**，
  否则合法 RPC error 会被误判为 `Invalid ULRE bridge response ID`。
- 引擎**不接受** `timeout` 参数（未知参数被忽略）；排队过期固定 30 秒，MCP→引擎的
  管道调用超时为 3 秒（`PIPE_CALL_TIMEOUT_SECONDS`）。
- 响应键按字母序序列化（nlohmann 默认行为）；客户端应按 JSON 解析，不要依赖键序。
- 手工管道调试可用任意能打开 `\\.\pipe\ulre_render_debug` 的客户端；
  一次连接处理一个请求，随后服务端断开重建实例。

### 7.3 相机/深度契约（分析工具依赖）

Vulkan RH、世界 Z-up、NDC 深度 ZO `[0,1]`；默认正高度 viewport 下 `m00>0`、`m11<0`。
矩阵列主序。反投影公式与掩码规则见诊断 Skill；**不要混入 OpenGL 深度约定**。

---

## 8. 故障排查

| 症状 | 原因与处理 |
| --- | --- |
| `ULRE bridge unavailable`（detail 含 winerror 2/231） | 引擎未运行；`debugbridge` 未开或启动后改的 toml（需重启）；Vulkan 设备尚未创建；另一引擎进程持有管道（单实例）。MCP 已含 2 秒重试，仍失败按此清单排查 |
| `ULRE named pipe is available on Windows only` | 非 Windows 平台，引擎类工具不可用；图像分析工具仍可用 |
| `ULRE bridge request exceeds the size limit` / `-32600 Request too large` | 请求超过 1 MiB − 1 字节；减小请求参数 |
| `Invalid ULRE bridge response ID` | 多为**引擎侧版本早于 id 回显契约**：老引擎在 `-32600` 时不回显 `id`。确认引擎与 MCP Server 同批更新；否则是管道对端异常/陈旧进程，关闭多余引擎进程后重试 |
| `unknown_target`（刚开过调试视图） | 目标在下一渲染帧才注册且 `target_id` 会变；重试 `list_capture_targets` 取新 id，不要复用旧 id |
| `attachment_capability_undeclared` | 该目标未声明逐附件能力（交换链目标刻意不声明），或附件超出实际存在集合；换 `color`/`depth`，或对 `world_position` 调试视图用 `color1` |
| `ambiguous_attachment_selector` | `attachment` 与 `attachments` 同时给出，二者互斥 |
| `unknown_group` | 该 `request_id` 存在但不是捕获组（例如旧的 `color_depth` 配对）；用 `get_capture_status` 读 `captures` |
| `group_manifest_missing` | 组清单在发布帧之后才可见，或成员文件被清理；重新抓取，勿复用过期 request_id |
| `Incomplete or oversized ULRE bridge response` | 响应超 1 MiB 或中途断开；减少单次请求的数据量（如缩小 `capture_buffer` 的 size） |
| Copilot 中看不到工具 | 检查 `mcp-config.json` 的 JSON 语法与解释器/脚本绝对路径；重启会话；延迟加载工具需 Agent 先搜索加载，属正常 |
| 启动 MCP 报找不到 python | `command` 改解释器绝对路径 |
| `inspect_render_pipeline` 返回 `valid:false` | 引擎还没有完成过收集帧；等待渲染循环跑起来 |
| `get_capture_status` 一直 `queued` 后变 `failed` | 目标未再提交（窗口最小化/暂停渲染）或 30 秒排队过期；恢复渲染后重新 `capture_frame` |
| 抓帧 `bytes:0` | 失败或不可用的抓取，**不是合法黑帧**；读 `error` 字段 |
| 引擎日志 `CreateNamedPipe failed` | 管道名被占用（另一引擎进程）或权限问题 |
| 引擎日志 `[DebugCapture] 捕获注册表已满（Target/Buffer）` | 注册表容量 `kMaxTargets=64`，渲染目标与 `DeviceBuffer` **共用**同一张表（口径见 `doc/resource-sync-mrt-edge-ledger.md` C-06b）。该告警每进程只出现一次并附占用构成；出现即表示之后的注册返回 0，对应目标/缓冲的捕获能力降级。处理：释放不再使用的目标（重建会自然回收槽位）、减少同时挂诊断的缓冲数量；这是容量状态，不是调用方用法错误 |
| 引擎日志 `[FENCE] WaitFenceAt FAILED … timeout_ns=0` | `time_out=0` 是**非阻塞轮询**约定，`VK_TIMEOUT`/`VK_NOT_READY` 表示"尚未完成"，已不再按失败告警（旧版本在 `profui`/`perf` 开启时由查询计时器每帧刷屏）。若仍见到该日志，说明有调用方以 0 超时做真等待，或 `res` 为负值（硬错误），按 `res` 值继续排查 |
| 分析结果 `NOT_COVERED` | 基线工具未覆盖该场景/设备；不是通过，按契约显式 create/update |

---

## 9. 安全与边界

- 管道使用默认安全属性，**本机任何进程均可连接**，无鉴权；不要试图把管道暴露到网络。
- 抓帧文件包含完整 framebuffer 内容，可能含敏感画面；`.ulre-captures/`、
  `.ulre-analysis/` 属临时产物，勿提交仓库。
- Debug View 与抓帧会引入设备等待/读回开销，**不可用于性能基准**；
  性能测量请走 `get_pass_metrics` 的低干扰时间戳。
- `get_render_health` 空账本、`compare_captures` 的 opt-in 比较、
  shadow-map 非清屏比例都有明确语义边界，详见设计文档与 Skill，勿过度解读。

---

## 10. 相关文档与代码入口

| 资料 | 路径 |
| --- | --- |
| 功能契约与调试视图设计 | `doc/debug-analysis-and-view-modes.md` |
| 诊断工作流 Skill | `.ai/skills/SKILL_RENDER_DIAGNOSTICS.md` |
| 交接与已知限制 | `doc/render-introspection-handoff.md` |
| 诊断通道清单 | `doc/debug-log-channels.md` |
| MCP Server 本体 | `tools/ulre-mcp-server/mcp_server.py` |
| 图像分析器 | `tools/ulre-mcp-server/analyzer.py`、`capture_manifest.py` |
| 固定场景回归 CLI | `tools/ulre-mcp-server/render_regression.py`（create/compare/update） |
| 引擎桥接 | `src/Vulkan/DebugBridgeServer.cpp`、`DebugBridgeProtocol.h`、`DebugBridgeJson.h` |
| 抓帧队列 | `src/Vulkan/DebugCaptureQueue.cpp`、`inc/hgl/vk/DebugCaptureQueue.h` |
| 帧调试器 | `src/Vulkan/FrameDebugger.cpp`、`inc/hgl/vk/FrameDebugger.h` |
| C++ 回归测试 | `src/ecs/tests/TestDebugBridgeLifecycle.cpp`、`TestFrameDebugger.cpp`、`TestDebugViewLifecycle.cpp` |
