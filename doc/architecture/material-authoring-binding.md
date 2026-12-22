# 材质授权声明与执行绑定

材质授权数据按世界内职责分三层，不再把 GPU 绑定塞进授权记录：

- **声明层**：`MaterialDataResourceDeclaration`（`ECS.Render`，无设备/注册表依赖）只表达内容行三元组与有效性；`MaterialData` 保存配方覆盖、具名纹理选择、授权代数及该声明。
- **运行时层**：`MaterialRuntimeTable` 保存共享行/每实例 slot；`MaterialRuntimePipelineTable` 按实体、Pass、Shading Group 缓存管线。授权变更 `TouchAuthored()`/`BumpAuthoredGeneration()` 只清该实体的管线缓存并记账拓扑修订，不删除其他实体缓存。
- **执行绑定层**：`MaterialBindingAdapter` 归 `WorldRenderData` 所有，把声明解析为具体的 `GlobalSSBOBinding`；实体销毁和世界清理时归还，`MaterialData` 只通过 getter 读取。独立编译的声明头可由仅链接 `ULRE.ECS.Render` 的夹具使用。

材质拓扑不再只存在于单图元模板键：`BatchTemplateGroupKey` 加入 `PrimitiveType`，批次分组不再合并不同拓扑的组；`SinglePrimitiveTemplateKey` 与程序选择请求事实继续携带并比较 `PrimitiveType`。

回归证据：`TestMaterialBindingBoundary` 覆盖声明与绑定分离、非法声明拒绝、覆盖/清空/实体销毁、仅清除相关实体管线缓存，以及分组键/模板键/程序请求事实的拓扑区分；`TestPresentationFacts` 在无设备、仅 `ECS.Render` 夹具中独立使用声明头；`TestPassCandidateExtraction`、`TestMultiMaterialModelTemplate` 保持通过。
