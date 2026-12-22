# 设备无关呈现事实（R30）

`inc/hgl/ecs/render/PresentationFacts.h`（`ULRE.ECS.Render`）定义只按值持有的呈现事实：

- `GeometryIdentityFacts`：区分未绑定、注册表强类型句柄（`PrimitiveHandle`/`GeometryHandle`）与内联来源；内联只记录调用方发行的稳定 token，不保存裸指针、注册表借用或份额。
- `MaterialIdentityFacts`：记录配方来源（资产默认/作者覆盖/无）、配方句柄与稳定哈希、授权代及材质数据行类型/缓冲/行号，不包含 GPU 地址或绑定对象。
- `VariantFacts` / `TopologyFacts`：变体序号、`PrimitiveVariantPurpose`、LOD 与 `PrimitiveType` 拓扑。
- `PresentationFacts`：按实体组合以上事实及可见性，区分几何/材质来源存在性与 `IsRenderable()`；无材质来源仍可由上层走既有回退策略，不在这里决定。
- `PresentationSortKey`：纯字段字典序（Pass→变体/用途/LOD/拓扑→几何身份→材质身份/行→实体 ID），供后续无设备候选用稳定排序；不依赖指针、遍历顺序、注册表或设备。

`TestPresentationFacts` 只链接 `ULRE.ECS.Render`，在无设备内核世界创建实体，覆盖已绑定/缺失/内联/无效注册句柄、无材质与可见性，以及不同插入顺序得到相同排序结果。夹具源码为 `src/ecs/tests/TestPresentationFacts.cpp`，带 Vulkan 头守卫。该包只建立事实与最小消费，不迁移组件/注册表或替换生产收集路径（留给 R31–R34）。
