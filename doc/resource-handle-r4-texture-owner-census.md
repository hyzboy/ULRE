# 纹理家族迁移边界普查（rh4-texture-owner）

本文件是 `rh4-texture-owner` 开工前的**只读普查结果与拆分依据**，不改变任何生产行为。
所有数字来自当前 HEAD 的 `git grep` 统计与源码阅读，可在同提交上复现。

## 0. 结论摘要

纹理句柄表已经把「身份」和「登记」做完了，缺的是**消费端借用化**与**生命周期联动**：

| 缺口 | 规模 | 归入子步 |
| :--- | :--- | :--- |
| 消费端跨帧持裸 `TextureAsset*` 并调用返回裸指针的工厂 | 19 个文件 47 处调用点（含 6 个示例 7 处） | T2、T3a–T3d、T5 |
| 引用计数壳体与「表独占销毁」的契约未写清 | `TextureAsset` 为 `RefObject` 派生，全仓无一处 `RefInc`/`SharedPtr` | T1 |
| 异步上传在途任务与句柄释放无联动 | `upload_queue` 与句柄表各自独立 | T4 |
| 过期测试引用不存在的示例路径 | `TestTextureArraySpec` | T5 |

因此**不能**把 `rh4-texture-owner` 当作单步完成；按 T1 → T2 → T3a–T3d → T4 → T5 分步验证。

## 1. 已具备的能力（可直接复用，不重做）

| 能力 | 位置 | 说明 |
| :--- | :--- | :--- |
| 代际身份表 | `inc/hgl/graph/module/TextureAssetTable.h` 的 `GenerationalSlotMap<TextureAssetTag,TextureAsset>` | 表销毁即 `CloseDomain()`，旧句柄确定性解析失败 |
| 唯一入表点 | `src/SceneGraph/module/TextureAssetTable.cpp` 的 `RegisterAsset` | 两阶段登记：容量预留 → 身份预留 → 提交；失败即不入表，所有权退回调用方 |
| 释放顺序 | 同文件 `ReleaseAll` | 先逐个 `Release()` 再统一 `delete`，保证 `OnUnloadPayload` 在纹理仍有效时运行 |
| 句柄解析与反查 | `ResolveAsset` / `HandleOf` / `GetHandleStats` | 失效、跨表、设备换代一律 `nullptr` |
| 准入与退休闸门 | `src/SceneGraph/module/TextureManager.cpp` 的 `AdmissionsAllowed` / `RetireAllowed` | 委托 `GraphicsContext`；未放行时 `Release()` 整体保留并计入残留（O1） |
| 已有的句柄化消费样例 | `inc/hgl/ecs/components/Sprite2DComponent.h` | 组件只存 `TextureHandle`，不存裸指针 |
| 已有验收样例 | `src/ecs/tests/TestTextureHandleLifecycle.cpp` | 24 处句柄用例（设置/清空/URI 互斥/失效解析） |

对照已验收的 `rh4-geometry-owner`：几何侧用 `GeometryAssetRegistry` 混入 `AssetAdmissionGate`，
并带 `retiring` 记录表；纹理侧闸门经 `GraphicsContext` 转发、没有独立退休表。
**语义等价、接线不同**，纹理迁移不需要照抄几何的退休表结构，只需要补齐消费端借用。

## 2. 缺口与风险

### 2.1 引用计数壳体是死字段，但契约没写

`TextureAsset : hgl::MetaObject : hgl::RefObject`，`MetaObject` 默认策略为
`KeepMetaUnloadPayload`（引用归零只卸载荷，**壳体由外部销毁**）。
全仓检索结果：没有任何 `RefInc` / `RefDec` / `SharedPtr<TextureAsset>` 使用，
唯一销毁点是 `TextureAssetTable` 的 `delete`。

风险：读者会以为「持有 `TextureAsset*` 时引用计数保活」，而实际是表随时可 `delete`。
必须在头文件契约里明确**表独占壳体、禁止 AddRef、禁止 delete**；否则后续消费端可能加一次
`RefInc` 就制造 use-after-free。

### 2.2 跨帧裸指针消费（迁移主体）

返回裸 `TextureAsset*` 的入口共 6 个（`CreateTextureAsset`、`WrapTextureAsset`、
`GetOrCreateRenderTargetAsset`、`GetOrCreateTextureArrayAsset`、`FindRenderTargetAsset`、
`ResolveTextureAsset`），另有 `GetTextureAssets` 直接暴露拥有容器。

长期字段与跨帧使用点（生产端）：

| 位置 | 形态 |
| :--- | :--- |
| `inc/hgl/mtl/MaterialRecipe.h` | 3 处 `TextureAsset *asset` 字段/参数 |
| `inc/hgl/ecs/support/material/MaterialAuthoringSideTable.h` | 2 处 `asset` 字段与入口 |
| `src/SceneGraph/asset/MaterialRecipeRegistry.cpp` | 1 处取用后长期保存 |
| `src/ecs/components/MaterialData.cpp` | 2 处包装/回填 |
| `src/ecs/systems/render/collect/RenderCollect_Materialize.cpp` | 1 处装配期绑定 |
| `src/ecs/support/hierarchy2d/Sprite2DSyncSystem.cpp` | 2 处创建/解析 |
| `inc/hgl/ecs/systems/render/streaming/TextureStreamingSystem.h` | `FindAssetByRequest` 返回裸指针 |
| `src/ecs/support/pipeline/RenderResource.cpp` | 以裸指针构造资源 id |
| `src/WorldAssembly/asset/LevelLoader.cpp` | 1 处装配 |

示例端 6 个文件 7 处：`AsyncTextureUpload`、`TextureArrayStreaming`、
`PBRMeshTextureArrayGrid`、`RenderToTextureColorDepth`、`GPUModelMultiMaterial`、
`_Obsolete/WallsFromPolyline`（后者属废旧目录，迁移时删除引用即可，不追加维护）。

### 2.3 异步上传在途与释放无联动

`TextureAsset` 有完整状态机（`MetaOnly` / `Loading` / `Resident` / `LoadFailed`，
`MarkAsyncRequested` / `ClearAsyncRequest` / `FailAsyncLoad` / `CommitAsyncTexture`）；
`TextureManager` 侧有 `CreateTexture2DAsync`、`upload_queue`、`CancelUpload`、`WaitUpload`、
`UpdateUploadQueue`。两者之间**没有生命周期绑定**：句柄表 `ReleaseAll()` 不会通知上传队列，
仍在途的任务完成后会回调已释放的对象。

必须在 T4 给出判据：要么在 `ReleaseAll()` 前取消/等待在途任务，要么让任务持句柄且借用失败时丢弃结果。
两者都要求「先失败后通过」的用例，不能只靠代码阅读。

### 2.4 RenderTarget 重建与内容就绪

`BindRenderTarget` / `UnbindRenderTarget` / `MarkRenderTargetContentReady`（表）与
`BindRenderTargetTexture` / `UnbindRenderTargetTexture` / `MarkContentReady`（句柄）成对存在。
风险与 2.2 同类但触发更频繁：RT 重建会解绑旧纹理，缓存过 `Texture*` 的消费方会读到已销毁对象。

### 2.5 过期测试

`TestTextureArraySpec` 读取 `example/Material/PBRSpheres.cpp`，该路径在 git 历史中从未存在
（`example/Material/` 下实际是 `PBRMeshTextureArrayGrid.cpp` 等）。从仓库根直跑同样失败，
与工作目录无关，属测试自身过期引用，归属本节点修正。

## 3. 拆分与验收判据

| 子步 | 内容 | 独立验收 |
| :--- | :--- | :--- |
| T1 | 表侧契约收口：写明壳独占/禁止 AddRef/禁止 delete；为「在途上传任务的句柄」建立拒绝释放或延迟释放的门禁；不加新 API | 用例：`ReleaseAll` 时存在在途任务 ⇒ 任务不得回调已释放对象；事件后旧句柄解析失败 |
| T2 | 6 个生产入口改为返回 `TextureHandle`；内部装配期临时指针不外泄；`GetTextureAssets` 改为只读句柄视图 | 双配置构建；`TestTextureHandleLifecycle` 扩充；调用点编译期收敛（无裸指针返回） || T3a | 材质家族借用化：`MaterialRecipe`、`MaterialAuthoringSideTable`、`MaterialRecipeRegistry`、`MaterialData`、`RenderCollect_Materialize` | 配方装配与多材质示例回归；借用在表关闭后失败而非崩溃 |
| T3b | 精灵家族：`Sprite2DSyncSystem` 解析改借用（组件已存句柄） | `TestTextureHandleLifecycle` + 精灵同步回归 |
| T3c | 流式家族：`TextureStreamingSystem::FindAssetByRequest` 返回句柄，驱动序列改借用 | 异步上传示例 + 状态机回归 |
| T3d | 关卡装配：`LevelLoader` 改借用 | 关卡加载回归 |
| T4 | 异步上传与取消：任务持句柄并用借用判活；取消/失败路径与代际对齐 | 先失败后通过的竞态用例；GPU 上传回归（有界 `--timeout` + device） |
| T5 | 6 处示例改句柄；修正 `TestTextureArraySpec` 的失效路径引用；汇总证据 | 全量 ctest 定向回归；证据门禁 PASS |

**不宣称范围**：本节点不做真实 GPU 热卸载与物理回收（属 `rh6-*` / `rh7-*`），
也不把 `Texture*` 本身句柄化（`Texture` 是设备对象，不是注册表条目）。

## 4. 对下游的影响

`rh4-material-textures`、`rh4-sprite-texture`、`rh4-target-owner`、`rh4-text-font`、
`rh6-upload` 的硬前置仍是整个 `rh4-texture-owner` 节点。T1–T5 只是执行拆分，
**不改变**任务图的依赖边；在 T5 通过前不得声称该节点完成。

## 5. T2 执行后对本清单的修正

只修口径，不改依赖边；改动的权威描述以本节为准。

- **活跃示例并入 T2，不再属于 T5**。根 `CMakeLists.txt:269-271` 在
  `ULRE_ENABLE_SHADER_PROGRAM_BUILD`（发行形态才关闭）下 `add_subdirectory(example)`，
  入口签名一变，`example/Texture/AsyncTextureUpload.cpp`、
  `example/Texture/TextureArrayStreaming.cpp`、
  `example/Instancing/GPUModelMultiMaterial.cpp` 就编译不过 —— 若把示例留在 T5，
  T2 无法通过构建。T5 剩下的示例侧工作只有 `TestTextureArraySpec` 失效路径修正与证据汇总。
- **`_Obsolete` 目录有意不改**：`example/Geometry/CMakeLists.txt:3-6` 把
  `ExtrudedPolygonTest` / `WallsFromPolyline` / `WallsFromPolyline_Texture` 的
  `CreateProject` 注释掉了，`example/ApiValidation/CMakeLists.txt:5-8` 只留退役说明，
  所以 `WallsFromPolyline.cpp:166` 的 `WrapTextureAsset` 裸指针用法不生成 target、
  不参与编译，不作为解耦漏点计入，也不要「顺手」改。
- **表侧新增的不止 6 个入口**：`TextureAssetTable` 的 5 个公开工厂
  （`CreateFromFilename` `GetOrCreateTextureArray` `FindRenderTarget`
  `GetOrCreateRenderTarget` `WrapTexture`）与 `RegisterAsset` 同步改为句柄；
  管理器侧新增 `GetTextureAssetHandles` / `GetTextureAssetCount` 取代
  `GetTextureAssets`（后者唯一活跃消费者是 `MaterialRecipeRegistry` 与
  `TextureStreamingSystem`，均已迁移）。
- **`TextureHandle` 属于 `hgl` 而非 `hgl::graph`**：别名定义在
  `inc/hgl/core/ResourceHandle.h:360`（`namespace hgl`）。跨命名空间必须写
  `hgl::TextureHandle`；写成 `hgl::graph::TextureHandle` 或 `graph::TextureHandle`
  会触发 C2039。§2 里的「6 入口」口径不受影响。
- **T3c 的补充判据**：`TextureStreamingSystem` 现在靠
  `GetTextureAssetHandles` 全表快照 + 逐条解析来定位在途资产
  （`FindAssetByRequest`、`CountPendingAsync`、`AcquireOneFrame` 三处）。
  解析本身是 O(1)，但快照是 O(n) 且每帧执行。T3c 应在表侧提供按
  `request_id` 反查与在途计数，替换这三处全表扫描。
- **红绿节奏改为「先测试后实现」**：签名变更类改动若让生产代码先落在工作树，
  测试目录会直接编译失败，拿不到任何用例级证据。T2 因此先提交纯检查的红色用例
  （读源码文本断言签名，不引用新签名），转绿后再补 `static_assert` 永久钉死。
  与 §24.4 记下的 T1 教训（`Copy-Item` 保留时间戳导致「假红/假绿」）一致。


## 6. T3a 执行后对本清单的修正

- **§3 表中 T3a「材质家族借用化」已落地**，落地面与判据见
  `doc/resource-handle-r4-correction.md` §26：`RecipeTextureBinding` 与
  `MaterialTextureAuthoringResource` 只存 `TextureHandle`，指针一律现场借用。
- **`MaterialRecipe::AddTexture` 多一个 `borrowed_asset` 参数**：资源身份只能由资产推出，
  该指针显式标注为装配期临时借用、**不落库**。`mtl` 因此不需要包含 `TextureManager.h`
  （否则会把图形运行时拉进只读配方层，AssetGen 也受牵连）。
- **就绪度查询需要管理器**：`MaterialRecipeAsset::AreTexturesResident` /
  `GetPendingTextureCount` 与自由函数 `EvaluateRequiredTextureReadiness` 均改为接收
  `const TextureManager *`；`nullptr` 时所有句柄都无法解析，按「没有来源」处理。
- **跨表句柄是 fail-closed 的正例**：`TestMaterialTextureFallback` 新增一条用例，
  用另一份管理器签发的句柄在本表解析 ⇒ `nullptr` ⇒ 不参与门禁。
  这与 T2 的 `TextureHandle` 只在签发实例内有效的结论一致。
## 7. T3b 执行记录：精灵路径核对（功能已随 T3a 落地）

- `Sprite2DComponent` 本来只存 `texture_uri` / `texture_handle`（无裸指针字段），
  `Sprite2DSyncSystem` 的下发入口随 T3a 改为直接落 `TextureHandle`，资产解析只用于
  「确认句柄仍可借用」的 fail-closed 判断，不再把指针写进材质记录。
  因此 T3b **没有额外的功能改动**，不制造空提交；本步只订正组件头里仍描述
  「`texture` / `texture_asset` 字段」的过期注释（这两个字段已不存在）。
- 仍未做（属 `rh4-sprite-texture` 主节点，不在 T3b 范围）：异步未就绪时不提前完成
  `synced_generation`、失败/卸载后清旧绑定并允许重试。当前 `Sprite2DSyncSystem`
  在下发前就把 `synced_generation` 前移到 `texture_generation`，句柄无效时不会重试，
  这是主节点要修的判据。
## 8. T3c 执行记录：请求号反查与在途计数（census §5 的补充判据已闭合）

- census §5 列的「`FindAssetByRequest` / `CountPendingAsync` / `AcquireOneFrame` 三处全表快照」
  已按原判据处理：
  - 反查：表侧新增 `request_id → 句柄` 索引，`FindHandleByRequest()` 是 O(1) 哈希 + 回表核验；
  - 在途计数：`GetAsyncRequestCount()` 只遍历在途条目（O(在途数)），不再整表；
  - `AcquireOneFrame`：**保留单趟遍历**（它必须发现 `MetaOnly` 待办），但改用
    `GetTextureAssetHandlesView()` 只读视图，去掉每帧一次快照容器分配。
- 索引允许陈旧：完成/失败由 `TextureAsset` 自己置位（上传任务持有壳体，归 T4 改句柄），
  因此反查与计数一律回表核验，陈旧条目只占位、不误命中、不误计数。
- 详见 `doc/resource-handle-r4-correction.md` §27。
## 9. T3d 执行记录：关卡装配核对（功能已随 T3a 落地）

- `src/WorldAssembly/asset/LevelLoader.cpp` 的纹理装配已改为「句柄落库 + 装配期临时借用」：
  `CreateTextureAsset()` 拿句柄，`ResolveTextureAsset()` 只用于给 `AddTexture` 推导
  `resource_id` / `auto_mipmaps`，`LevelMaterialRuntime::recipe.textures[].texture` 存的是句柄。
- 全目录检索 `TextureAsset` 只剩这一处借用（`LevelLoader.cpp:305`），没有任何跨帧裸指针字段。
  因此 T3d **没有额外的功能改动**，不制造空提交。
- 仍未做（属 `rh4-level-refs` 主节点）：`LevelAssetRegistry` / `LevelInstance` 的模型与图元
  观察边句柄化、失败/销毁/异步回填后的悬空判据。超出 T3d 范围。
## 10. T4 执行记录：异步上传任务只持 task_id

- 上传任务的 `user_data` 不再放 `TextureAsset*`，改为只放 `TextureManager*`；回填目标按
  `task->task_id` 回表取**句柄**再解析（`TextureAssetTable` 新增 `upload_handles` 索引，
  `TakeUploadHandle` 取走即注销）。
- `ReleaseAll` 清空上传索引 + `InvalidateAll` 之后，关机时补发的 `on_complete` 解析失败，
  回调改为**销毁** `task->target_texture` 并记 warning：既不 UAF，也不泄漏真实 GPU 纹理。
- 索引写入失败 ⇒ 资产 `ClearAsyncRequest()` 退回 `MetaOnly` 重排，不会永久停在 `Loading`。
- census §2.3 要求的「上传在途与句柄释放联动」已闭环；§3 表里 T4 的判据全部有对应用例或
  真机证据（见 `doc/resource-handle-r4-correction.md` §28）。
## 11. T5 执行记录：收口

- 活跃调用者清查：引擎与 ECS 侧已无跨帧裸 `TextureAsset*` 字段；`_Obsolete` 下的
  `WallsFromPolyline` 不生成 target，按 census §5 结论不修改。
- 过期契约：`TestTextureArraySpec` / `TestPbrGridDataBlock` 的示例路径由已删除的
  `example/Material/PBRSpheres.cpp` 改为当前所有者
  `example/Material/PBRMeshTextureArrayGrid.cpp`，判据文本与强度不变，两条用例转通过。
- 至此 T1–T5 全部完成（T1 表侧契约、T2 生产入口、T3a–T3d 消费端借用、T4 上传联动、
  T5 收口），`rh4-texture-owner` 可按证据门禁置 done。