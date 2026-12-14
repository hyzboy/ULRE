# ULRE 命名空间与目录布局

> 本文说明引擎核心代码（`inc/`、`src/`）的命名空间归属与目录对应关系。
> 生成物（`*.gen.h`）与反射元数据（`HGL_PROPERTY`）不参与命名空间自动改写。

## 1. 顶级命名空间

| 命名空间 | 目录 | 说明 |
|---|---|---|
| `hgl::vk` | `inc/hgl/vk/`、`src/Vulkan/` | Vulkan 后端实现与资源封装。 |
| `hgl::graph` | `inc/hgl/graph/contracts/`、`inc/hgl/common/`、`CMMath/inc/hgl/graph/` | 后端无关的图形契约（管线枚举、描述符/顶点语义、相机、视口等）；不包含 Vulkan 实现细节。 |
| `hgl::scene` | `inc/hgl/scene/`、`src/Scene/` | 场景图、资源注册表、渲染上下文、场景模块。 |
| `hgl::mtl` | `inc/hgl/mtl/`、`src/MtlData/`、`src/MtlShaderBuild/` | 材质域、配方解析、材质数据块与 Shader 构建。 |
| `hgl::ecs` | `inc/hgl/ecs/`、`src/ecs/` | ECS 核心、系统、帧流水与调试支撑。 |
| `hgl::world` | `inc/hgl/world/`、`src/WorldAssembly/` | 世界组装、Gizmo 与世界级装配。 |
| `hgl::app` | `inc/hgl/app/`、`src/App/Work/` | 应用框架：`AppFramework`、`WorkManager`、`WorkObject`、`RunFramework`、退出请求入口。 |
| `hgl::asset` | `inc/hgl/asset/` | 资产元数据与反序列化接口（资产生成物位于 `generated/`）。 |
| `hgl::gui` | `inc/hgl/gui/`、`src/GUI/` | 轻量 GUI/主题组件。 |
| `hgl::shader` | `inc/hgl/shader/` | Shader 常量与契约。 |
| `hgl` / `hgl::core` | `inc/hgl/core/`、`inc/hgl/type/`、`inc/hgl/io/` 等 | 核心基础设施、资源域/句柄基础类型与通用工具。 |

## 2. 依赖方向与显式限定

- 上层通过显式限定引用下层类型：如 `scene::` / `mtl::` / `world::` / `app::` 引用 `vk::`、`graph::`、`scene::`、`mtl::` 成员。
- 库头文件不向其它域注入 `using namespace`；各域只通过自身依赖聚合头引入编译所需契约：
  - `inc/hgl/mtl/MtlIncludes.h`
  - `inc/hgl/scene/SceneIncludes.h`
  - `inc/hgl/world/WorldIncludes.h`
  - `inc/hgl/app/AppIncludes.h`
  - `inc/hgl/vk/VkContractAliases.h`：仅保留 Vulkan 后端使用的显式单符号契约别名。
- 示例与测试作为消费端可以使用显式 `using namespace` 简化调用；生产头文件不提供跨域命名空间再导出。

## 3. 生成物与元数据

- `*.gen.h`（AssetGen / BufferGen / DomainSlotGen / ShaderConstGen 输出）只通过生成器更新，不手工修改。
- `HGL_PROPERTY(...)` 参数是编辑器/序列化/文档元数据，命名空间迁移不改写其文本。
- 修改结构体或契约后运行对应生成器 `--check` / `--write` 保持生成物与真源一致。
