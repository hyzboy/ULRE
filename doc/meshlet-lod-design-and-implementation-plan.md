# 层级 Cluster / Meshlet LOD 离线构建、渲染方案与实施计划

- **状态**：设计与实施计划，供另一会话实施；不是功能完成报告。
- **核心目标**：一个 Geometry 的不同区域在同一帧使用不同精度，近处细、远处粗。
- **构建原则**：Meshlet、分组、简化、层级、误差和加速结构全部由 GLTFConvert 离线生成。运行时只读资产、选择、剔除、压紧和绘制。
- **资产策略**：从 0 到 1，采用统一新格式，所有测试和生产资产重新离线转换；不设计历史格式读取、字段映射或版本回退。
- **方案定位**：层级 cluster 分组/DAG 的局部自适应 LOD；不再采用整个 Geometry 选唯一一级的方案，也不再按 Geometry+LOD 预分桶。

## 1. 需求与范围

### 1.1 必须实现

1. 超大 Geometry 可同时显示近端细 Meshlet、远端粗 Meshlet，中间区域依误差逐步过渡。
2. 多实例共享同一份 Geometry cluster 层级，但根据各自变换和视图产生不同选择集合。
3. 同一模型实例仍只有必要的根实体和 Transform；模型 Part 和 Meshlet 层级是资源数据，不创建 ECS Meshlet 子树。
4. 每个可绘制表面区域选择一个有效表示：不得同时画替代关系中的细、粗版本，也不得漏掉两者。
5. 混合精度必须控制边界裂缝、T-junction、重复覆盖和简化引起的材质/法线/UV 问题。
6. GLTFConvert 支持可选层级深度、局部简化比例、误差约束和三角形目标；CLI、GUI、核心接口的语义相同。
7. 主帧深度、Early/Late、最终颜色和普通 DebugView 使用同一帧的局部 LOD 选择结果。
8. 每个队列、输出列表和间接命令都有容量与溢出处理，不靠静默截断维持画面。

### 1.2 初版边界

- 支持静态三角形 Geometry；strip/fan 在转换中归一为三角形。其他拓扑不进入 cluster LOD。
- 蒙皮、Morph 和运行时变形不在初版范围，不能声称静态 bounds/误差对它们有效。
- 初版所有 cluster 数据常驻 GPU；暂不做虚拟几何、按页流送、 GPU 简化或跨帧渐变。
- 默认不开放任意 sloppy/permissive 简化，不为提高压缩率牺牲边界正确性。
- 已有整模型代理是单独机制，不作为局部 LOD 的载体，也不将代理级号当作 cluster 深度。
- 功能关闭或要求最高精度时，绘制同一新资产中的原始叶 Meshlet 集，而不是读取另一套历史格式。
- 程序化几何继续使用 Direct 路径；无 Meshlet 不在运行时补建。设备/材质不能使用 mesh shader 时，使用新资产的原始索引 Direct 绘制，初版不支持 Direct 局部 LOD。

## 2. 当前实现基础与参考

| 文件/模块 | 当前基础与需要改造的部分 |
|---|---|
| `src/Tools/GLTFConvert/gltf/convert/CreateGeometry.cpp` | 已有单组 Meshlet 构建；需要离线 cluster 分组、简化、重新切分和层级输出。 |
| `src/Tools/GLTFConvert/meshoptimizer/demo/clusterlod.h` | 已包含分组 DAG、误差 bounds、选择条件及按深度构建空间 BVH 的参考实现；尚不意味着已接入工具或渲染器。 |
| `src/Tools/GLTFConvert/pure/Meshlet.h`、`export/ExportGeometry.cpp` | 需要定义和导出统一 cluster 资产，不保留仅用于历史读取的段。 |
| `src/SceneGraph/geo/GeometryLoader.cpp`、`VKGeometry.cpp` | 需要严格校验并上传共享层级、组和 cluster 池。 |
| `inc/hgl/graph/ssbo/ModelTemplateRows.h` | Part 引用 Geometry；原单范围字段不再能表达自适应选择，应更新消费契约。 |
| `ShaderLibrary/module/descriptor/ecs/entity_gpu_cull.glsl` | 目前生成 Part 实例范围和按桶间接命令；改为生成候选实例、局部选择及压紧结果。 |
| `ShaderLibrary/topology/meshlet.task`、`meshlet_64.mesh` | 当前工作项描述连续范围；改为消费压紧的“实例+单个 Meshlet”列表。 |
| `src/SceneGraph/geo/GeometryCreater.cpp` | 存在运行时 Meshlet 构建入口；必须迁移，生产运行时不再依赖构建器。 |

Niagara 的整网格 LOD 可以参考误差投影、Meshlet 解码和剔除方式，但不能满足局部混合精度。`clusterlod.h` 更接近此需求：它使用 group 的简化误差判断替代关系，不是对每个 Meshlet 独立挑一个版本。

该文件是 meshoptimizer 的参考代码，正式采用前必须核对当前子模块版本、算法假设、参数、接口和许可证要求；优先复用其构建能力而非重新手写简化器。其 `clodBuildHierarchy` 输出是**按 DAG 深度分开的 BVH 森林**，不是一个可直接递归取代全部子节点的单根 LOD 树。

## 3. 基本概念与正确性不变量

### 3.1 数据对象

- **Geometry**：资产身份、顶点属性、原始三角形和整体 bounds。
- **Cluster / Meshlet**：可直接绘制的三角形集合，遵循 64 顶点、124 三角形等 ULRE 当前 shader 契约。
- **Group**：若干相邻 cluster 的简化单元，保存“该组被更粗表示替代时”的共同误差和区域 bounds。
- **Refined group**：某个粗 cluster 由哪个细组简化产生；原始 cluster 没有 refined group。
- **DAG depth**：离线构建深度，只是诊断和构建上限，不是整个 Geometry 的运行时级号。
- **选择集合 / cut**：某实例当前视图下采用的全部细粗 cluster。它可以横跨多个深度。
- **空间 BVH**：加速查找可能需要绘制的组；与表达细粗替代关系的 DAG 分开存储。

### 3.2 为什么不能按 Meshlet 独立距离选级

一组细 Meshlet 简化后可能重新切成多个粗 Meshlet，数量和边界均变化。两者通常不是一对一父子，简单“每个 Meshlet 选最近一级”无法保证覆盖完整。

必须按**组的共同替代条件**接受或拒绝其细表示，同时让由该组产生的粗 cluster 使用相同判定。此处“替代”指相同表面区域的不同近似，不要求简化前后的顶点/三角形完全相同。

### 3.3 必须维持的不变量

1. 原始叶 cluster 对源三角形恰好一次覆盖，保留绕序和材质归属。
2. 一个 group 的细集合和其生成的粗集合之间有明确关系；所有关系 ID、成员区间、边界和误差可校验。
3. 每个实例/视图对同一 group 计算一次相同的误差判定，细粗两侧不可使用不一致的包围体或阈值。
4. 组级 cut 不重复、不缺失；随后才允许按可见性剔除其 cluster。不要把“不可见”与“被粗表示替代”混为一谈。
5. 终止简化的区域必须仍可被选中，不能因没有更粗节点而消失。
6. 同一 Geometry 的多个实例使用共享 DAG，但选择、可见性、变换和历史独立。

## 4. 总体数据流与所有权

```text
GLTF/GLB primitive
  -> 校验静态三角形、属性与边界
  -> 原始叶 Meshlet
  -> 邻接分组 -> 锁定组外边界 -> 组内简化 -> 重新切分粗 Meshlet
  -> 反复分组/简化 -> group DAG + 累计误差 + 停止标记
  -> 可选空间 BVH 森林
  -> 统一 Geometry MiniPack
  -> Loader 完整校验 -> 设备级共享 cluster/group/descriptor 数据
  -> ECS 候选 Part 实例
  -> GPU group 判定 -> 混合深度 cut -> 压紧 selected meshlets
  -> 分输出流进行可见性剔除 -> 压紧 visible meshlets
  -> 生成间接命令 -> Mesh shader
```

设备/Geometry 拥有只读资产池；世界拥有实例、变换、相机、帧槽和选择结果。选择项不复制顶点或 Meshlet，只引用全局资源行和实例行。

静态 Geometry 可以在不同世界共享，只读资产表不允许写入相机或实例状态。销毁/热重载须等待引用的 GPU 帧结束再释放资源；选择列表必须包含可验证的资源/实例身份，不能引用已复用的池行。

## 5. GLTFConvert 可配置构建

### 5.1 建议参数

以下语法均为拟议接口，尚未实现。参数默认不构建粗层，显式启用层级 LOD；即使不生成粗层，也输出同一新格式的合法叶集合。

| 参数 | 语义 |
|---|---|
| `--cluster-lod` | 开启层级构建，与 `--no-meshlet` 冲突时显式失败。 |
| `--lod-max-depth=N` | 最多 N 次细到粗构建；0 表示仅叶 Meshlet。深度不是全模型必须存在的 N 个完整级别，不同区域可提前停止。 |
| `--lod-reduction=R` | 每次 group 简化目标为当前组的 R 倍三角形，`0<R<1`；建议初始值 0.5，经样本校准后定默认。 |
| `--lod-error=E` | 最大累计局部空间误差，正有限数；是质量约束，不是屏幕像素数。初版启用粗层时必须显式提供，避免未验证的无限上限。 |
| `--lod-group-size=G` | 邻接分组的目标 cluster 数；不是严格最大值，应同时限制构建器允许的实际组上界。建议以参考实现默认值起步。 |
| `--lod-target-triangles=T` | 可选，每个 Geometry 的**最粗完整表示**目标总三角形数；不是每个局部组都简化到 T，也不是运行时混合 cut 的固定预算。 |
| `--lod-min-triangles=M` | 局部组继续简化的下限；不能把小组全部删掉。 |
| `--lod-strict-target` | 请求的整体三角形目标无法满足时让转换失败；未开启时明确报告实际结果和限制原因。 |

`--lod-target-triangles` 是停止/预算目标，`--lod-error`、边界和属性保护是硬约束；不能为满足 T 自动放弃这些保护。目标须通过实际**最粗有效 cut**的三角形总数计算，而非简单相加所有最大深度 cluster。

若提供按深度比例序列，语义只能是“第 d 次简化的组内比例”，不能沿用旧文档中相对整个 LOD 0 的逐级目标列表。初版优先单一 reduction，避免无必要的参数组合。

```powershell
# 拟议命令，不代表当前 CLI 支持
GLTFConvert --meshlet --cluster-lod --lod-max-depth=6 --lod-reduction=0.5 --lod-error=0.02 model.glb out
GLTFConvert --meshlet --cluster-lod --lod-max-depth=8 --lod-reduction=0.6 --lod-error=0.01 --lod-target-triangles=10000 --lod-strict-target model.glb out
```

### 5.2 CLI、GUI、核心接口

1. 核心层统一校验有限值、范围、互斥、整数溢出和不支持的输入，不让 CLI/GUI 各写一套判断。
2. GUI 展示层级开启、最大深度、比例、局部误差、分组目标和可选总三角形目标；清楚标明“深度上限”而不是“实际 N 级”。
3. 日志/报告记录每个 Geometry：源三角形、叶 Meshlet、实际深度范围、各深度 cluster/group 数、停止组数和原因、最大误差、最粗 cut 数量、资产字节数和目标达成情况。
4. 相同输入和参数应生成确定的组顺序、ID 与报告，便于复现和缓存。并行算法若影响顺序，应规范稳定编号。
5. 新接口直接定义明确的参数结构与调用契约，并同步更新 CLI/GUI；不因历史工具接口增加兼容层。结构大小/版本仍可用于验证当前调用契约，不用于读取旧布局。
6. `config_file` 当前有 TexConv 用途，不将其静默解释为 LOD 参数；若增加构建配置文件，明确格式、优先级和缺失值处理。
7. 不支持的资产或未达到目标须报告；有效但无法进一步简化的区域可正常终止，损坏输入不能用“仅叶集合”掩盖。

## 6. 离线层级算法与接缝

### 6.1 构建步骤

1. 保留原始索引和共享顶点属性；按现有转换规则归一三角形，校验位置、索引、绕序和属性。
2. 构建叶 Meshlet 和邻接。组内 cluster 同材质/同 Geometry，不跨不兼容材质边界简化。
3. 依据邻接优先、空间局部性辅助的规则分组。只按空间距离合组可能连接互不相邻的薄片，应验证分组行为。
4. 汇集一个 group 的三角形，识别组外边界、开放边界、UV seam、硬边和需要锁定的顶点/边。
5. 对组进行 attribute-aware 简化，再将简化结果重新切成粗 Meshlet；写入其 refined group 引用。
6. 将生成的粗 cluster 继续分组并构建下一层，直到深度/误差/三角形目标或无法有效简化。
7. 明确标记停滞组和 terminal group，保证它们的有效表示不会在 runtime cut 中丢失。
8. 保存 DAG 关系和组级累计误差，再生成独立的空间 BVH。先验证完整 group/cluster 选择正确，再增加 BVH 加速。

推荐复用 `clusterlod.h` 的组关系和选择契约。其内部可能提供比率、属性权重、fallback 等配置，应显式设置本项目需要的值，不照搬未核对的默认值。离线代码采用仓库允许的库和规范，遵循第三方许可证，不将参考代码改造成运行时构建器。

### 6.2 共享顶点和边界保护

- 初版采用保持原顶点引用的简化，避免修改共享位置/属性；不使用会就地改变公共顶点的更新型简化 API。
- 细粗边界必须在拓扑上保持一致，不能只保证边界顶点坐标相同：边的分段不匹配仍会产生 T-junction。
- 简化 group 的外边界应锁定其连接和分段；下一层 regroup 后，原来的内部边界可在新组内重新简化，外部接缝仍受保护。
- 同一源表面的可替代组必须保持一致边界。独立 primitive 之间需要共享边界识别或保持各自边界，不因重复位置就跨 UV/材质 seam 焊接。
- 每个 group 的细粗结果需检查边界边链、开放边数量及对应位置；实际 GPU 混合 cut 必须做接缝验收。
- 不能用裙边、深度偏移或随机抖动掩盖算法裂缝；若采用这些方法应另立明确设计，初版不使用。

### 6.3 误差与 bounds

逐层简化从当前细组产生粗集合，误差相对已经近似的输入，因此不能直接使用本次 `result_error` 作为相对原始表面的全部误差。

- 按选用构建器的契约存储**累计组误差**及其覆盖区域。若采用“前层上界+本次上界”等保守合并，必须确认输入误差的单位和可组合性；算法近似指标不得宣称严格几何上界。
- group 的替代误差是 cut 判定真源；cluster 自身的 bounds 主要用于可见性剔除。`clodCluster.bounds.error` 不保证沿 DAG 单调，不可直接代替 group 的选择误差。
- 同一个 group 的细粗判定必须引用同一个 error sphere。空间 BVH 节点的误差 bounds 需包住后代可能的需求，而不是简单取任意 cluster 的半径和误差。
- terminal 的“不可继续替代”用显式 flags 表达。若参考实现以 `FLT_MAX` 作 terminal 标记，导出时转换为标志，避免当作普通浮点误差传播。
- 叶 Meshlet 原始误差为零；实际误差必须有限非负，bounds 有效；NaN/Inf 不作为停滞标记。
- 各 coarse Meshlet 重新计算自己的球、AABB/锥体；粗剔除 Geometry/Part bounds 覆盖所有有效表示。

## 7. 统一资产格式

### 7.1 建议条目

新 Geometry MiniPack 可使用以下统一结构；所有深度存于同一组 cluster 数组，不额外保存一份历史 Meshlet 数据。

```text
GeometryHeader / vertices / attributes / indices   # 原始 Geometry 数据
cluster_header                                  # 格式、大小、计数、flags
cluster_meshlets                                 # 所有可绘制 cluster 描述符
cluster_vertices                                # 共享顶点映射
cluster_triangles                               # 局部三角形
cluster_bounds                                  # 每个 cluster 的可见性 bounds
cluster_groups                                  # 组深度、误差 sphere、terminal 标志
cluster_members                                 # 每组 cluster ID 列表
cluster_links                                   # 每 cluster 的 owner/refined 关系，或并入描述符
cluster_leaf_ids                                # 原始表面的叶 Meshlet 集
cluster_bvh_nodes / cluster_bvh_roots            # 可选加速结构及森林根
```

文件版本、magic、字节序、元素宽度、字段偏移、ID 哨兵和对齐必须在实施第一阶段固定。文件与 GPU ABI 可以不同，但转换必须明确；不能直接按 C++ 编译器 padding 写文件。

### 7.2 建议语义

| 对象 | 必要信息 |
|---|---|
| Geometry cluster header | cluster/group/member/leaf/root 数、最大深度、格式标志。 |
| Cluster | Meshlet 解码范围、bounds 引用、owner group、refined group 或无引用哨兵、局部资产 cluster ID。 |
| Group | 成员起点/数量、depth、替代 error sphere、terminal 标志。 |
| Leaf 集 | 可重复验证的原始细表示，禁用 LOD 时使用。 |
| BVH node | 保守 bounds/error、children 范围或 group ID、类型 flags。 |

字段应尽量通过现有 descriptor 的资源格式机制接入，不未经设计挤占 DGF/其他 decoder 标志。GPU 侧新增独立 metadata 表是允许的，不强求原描述符 16 字节容纳全部层级信息。

### 7.3 校验与发布

1. 当前版本条目完整；未知格式、错尺寸、缺字段直接拒绝，不走任何历史读取路径。
2. 所有加法/乘法/区间、索引、ID、成员关系、深度和 DAG 无环性校验后才发布。
3. cluster 的顶点数/三角形数满足 shader 上限，局部三角形索引有效，顶点映射指向本 Geometry。
4. group 成员及 owner/refined 关系符合构建器契约；叶集对源三角形完整覆盖，terminal 区域仍有有效 cut。
5. 空 Geometry、孤立组、无法简化区域均有明确合法/非法定义；不能靠零 ID 猜测。
6. 所有池分配和上传全成功后发布 Geometry 资源；失败回滚、报告路径及原因。
7. 文件 offset 转全局池 offset 时只重定位一次，使用 64 位中间运算防溢出。
8. 所有使用此功能的资产重新转换；加载器对不符合当前契约的资产明确提示重新转换。

## 8. GPU 局部选择

### 8.1 屏幕误差

对每个 Part 实例和每个 group 的 error sphere，使用 `root_L2W × part.local_matrix` 变换：

```text
s = mat3(part_L2W) 的范数上界
e_world = group_error_local * s
r_world = group_radius_local * s
d = max(distance(group_center_world, camera_position) - r_world, near_distance)
pixel_error ≈ e_world * abs(projection[1][1]) * viewport_height / (2*d)
```

正交相机去掉距离分母。保持 Vulkan RH/ZO/Z-up、正高度 viewport 的投影约定；m11 取绝对值。含剪切时选 Frobenius 范数等有证明的缩放上界，不能把最大轴长误称为严格上界。

相机在 error sphere 内或 sphere 穿越近裁剪面时，保守判为需要细化；判断是**针对局部 group**，不能因相机进入整个巨大 Geometry 就把全模型强制成最细。

目标建议 1 像素，可通过当前渲染配置调整；这是投影误差估计，不能承诺所有视角和材质严格满足像素偏差。无效矩阵、相机或 bounds 明确报错并阻止不可靠选择；正常的近裁剪面情况不是错误。

### 8.2 cut 判定

先计算每个实例/group 的 `needs_finer`，terminal group 恒为 true。采用参考 group 契约时，cluster 被选择的条件为：

```text
needs_finer[owner_group]
    && (refined_group 不存在 || !needs_finer[refined_group])
```

含义是：当前组不能再被更粗表示替代，同时该 cluster 所替代的更细组已经允许使用粗表示；原始叶没有 refined group。

**该公式以 group 构建契约为前提**：必须验证误差与覆盖关系使其形成有效 cut。不能对任意自建 DAG 填两个 ID 后就认为上述公式天然无裂缝、无重复。

初版先实现全组/cluster 扫描的 CPU oracle 与 GPU 参考选择。此路径清晰但最坏工作量为实例数乘资产层级规模；它是正确性基准，不应作为超大模型的最终性能承诺。

### 8.3 加速选择

参考实现的 per-depth BVH 森林可以跳过整段不需要的 group；叶节点仍执行上述 cluster 判定。BVH 遍历不改变 cut 定义；被跳过子树必须由保守 bounds/error 证明可跳过。

GPU 使用有界队列或固定栈遍历，明确最大深度、队列容量、每节点工作量及 continuation。多根森林全部进入候选，不只处理最粗层根。防重复 enqueue，不把空间 BVH 当作细粗父子关系。

优化结果必须与全扫描 oracle 等价。先实现后者再加 BVH，避免同时调试构建、选择与遍历三个问题。

## 9. 压紧列表、绘制与容量

### 9.1 两层输出

1. `PartInstance`：一次可见候选 Part 的实体 generation、Geometry、Part 身份、变换/材质/自定义数据引用。
2. `SelectedCluster`：该帧该视图选中的 cluster 与 PartInstance 引用，可跨多个 depth。
3. `VisibleCluster`：从选中集合经过对应 pass 的可见性测试得到的压紧输出。

逻辑选择与可见性列表分开，防止 HZB 改变细粗替代关系。已被实体/Part 粗剔除的实例无需生成选择，但其保守 bounds 必须覆盖所有表示。

原 `MeshletWorkItem` 的“实例+连续范围”契约不适合可变、非连续的混合深度集合。定义新的单-cluster 工作项，至少包含 `instance_row`、全局 `descriptor_row`、Geometry/Part 的稳定身份引用；depth/refined 信息可从共享 metadata 读取，不复制几何。

### 9.2 批次和间接命令

- 不再使用 `(Geometry, LOD)` 分桶。保留按 pass、材质管线、Shading Group、拓扑/decoder 兼容性的批组织，在批内压紧单-cluster 项。
- 每个 mesh workgroup 绘制列表中的一个 Meshlet，通过工作项获取 Geometry 顶点、变换和材质。一个批可以有多个 Geometry 和不同实例，但 shader 必须逐项使用正确资源，不能继续假设 `gl_DrawID` 唯一决定几何。
- 初版优先 **compute 选择/剔除/压紧 + 直接 Mesh dispatch**，Mesh shader 读 visible 列表；复用现有解码与写出逻辑，移除这条路径对原 Task 连续范围 payload 的依赖。
- 原 Task 的 frustum/cone/HZB 与诊断能力需迁移/抽取到 compute 消费链，不可因改派发而删除已有剔除能力。以后是否保留 Task 作列表消费优化，可另测，不作为首版必要双路径。
- compute finalize 单写者根据压紧计数生成命令，mesh shader 对尾组和空列表显式判界；不能让多个实例覆盖同一个 `groupCountX`。
- Vulkan dispatch 数量必须满足设备各维度和总工作组限制；超限用有界分段命令和显式列表 base，验证空批、尾段、间接 count 上限。
- 原 draw root 的每批常量与新的逐项数据职责要重新界定，材质实例索引、地址、阴影状态不能串用。Direct 批走其原有契约，不混入新列表命令。

### 9.3 分配与溢出

精确计数+前缀和或有界原子 append 均可，但容量必须覆盖实际最大 cut 和可见输出。不能按“平均每实例只选几个 Meshlet”估算。

初版可使用保守上界 `候选实例数 × 该 Geometry 所有 cluster 数`，但会较大；更紧的上界须离线/CPU 验证。叶数量不是未经证明的任意 cut 最大数量。

逐帧 selection queue、group 判定位、selected/visible 列表、计数和间接命令均有容量、overflow 和完成状态。发生溢出时，不提交该批截断结果：报告并使用明确可验证的失败策略；是否重新分配重跑在实际执行流程中设计，不能留半幅正常图。

所有缓冲属于世界/帧槽/视图或输出流，多个世界和在途帧不可复用可写区域。

## 10. 深度、HZB、阴影与调试

### 10.1 一帧一次选择

在各主视图阶段开始前确定当前帧 cut，冻结 Geometry 资源、选择参数和相关变换快照。EarlyDepth、LateDepth、最终颜色和普通 DebugView 引用同一 cut，不能分别重新选出不同三角形。

两阶段剔除可以改变 Early/Late 的可见性结果，但不可重新简化或变更 cut。Early 已绘制项、Late 待测试项、最终颜色项的集合和去重必须成体系设计；MainLate 不能丢掉已判定但 Early 未画的候选。

### 10.2 历史

历史身份至少区分世界/视图、实体 generation、Part、Geometry 资源 generation 和 cluster ID。不同深度不是相同 cluster；不能把原 Part visible 位直接当作新 cluster 已可见。

初版 cut 变化或资源 generation 变化时，使受影响实例的 cluster 历史失效，按未确定可见性进行保守验证；不存在历史不等于不可见。跨帧迟滞暂不做，先验证阈值附近切换画面和双阶段正确性。

### 10.3 阴影

首版阴影使用原始叶集合或既有显式模型阴影代理，不把主相机 mixed cut 直接用于所有级联。必须接通该策略的实际 Mesh/Direct 消费链、帧槽和实例列表。

后续若实现阴影局部 LOD，按光源/级联投影独立选 cut，并设计接缝和投影误差；不擅自扩大初版范围。

### 10.4 DebugView

- GeometryID 在同 Geometry 的所有深度保持一致。
- MeshletID 对选中的 descriptor 着色，颜色随 cut 改变是预期。
- 建议增加 cluster depth / group 判定的诊断输出，用于证明同 Geometry 的近细远粗，而不是只看帧率。
- `CullIdentity` bypass 固定原始叶集并绕过原有空间剔除/LOD；说明这不是正常 mixed cut 图，身份解码包含必要 generation。
- 诊断开关关闭不影响新渲染功能，输出错误也不能伪装成功。

## 11. 运行时构建清理与资源发布

移除 `GeometryCreater::Create()` 自动 Meshlet 构建及生产运行时不再需要的 meshoptimizer 链接。依赖该路径的示例改为新格式离线资产或明确走 Direct；不得留下加载缺数据时自动切分的隐藏路径。

Geometry、Part、shader 构建请求、SSBO 地址、WorkItem、BufferGen 与 C++/GLSL 布局统一更新；旧单范围字段/生成镜像不为兼容而保留。资产发布和行池回收使用现有 GPU 在途生命周期机制，不同步地释放新 DAG 或 descriptor。

当前 GLTFConvert 是独立子模块，实施需分别管理工具与主仓库变更及资产重转换，不覆盖用户未提交内容。文件 ABI 规格在双方保持一致，遵循 HGL 与日志规范。

## 12. 分阶段实施计划

### A. 固化构建契约与参数

1. 读取并核对当前 `clusterlod.h`、meshoptimizer API 和许可证；确认组关系、停止语义及 BVH 森林结构。
2. 定义新资产 schema、GPU 表和工作项、ID/generation、参数单位与目标统计方法。
3. 同步 CLI/GUI/核心接口和校验，删除文档/实现中整 Geometry 唯一级别的假设。

**验收**：参数语义一致；零深度合法；误差和三角形目标冲突能定位；工具不提供历史格式回退。

### B. 离线 DAG 与 CPU oracle

1. 构建叶 Meshlet、邻接组、受保护边界、简化粗 cluster 和累计误差。
2. 实现统一导出、读取与完整校验；生成小型可手工检查的 DAG。
3. CPU 全扫描选择 oracle 验证 cut，包含 terminal/停滞组、不同局部深度。

**验收**：叶集重建源表面；同 Geometry 的不同区域选不同深度；细粗替代无重复/缺失；混合边界正确；坏文件拒绝。

### C. GPU 共享表与参考选择

1. 上传共享 group/cluster 表，更新地址及 BufferGen 布局对拍。
2. 生成 PartInstance，GPU 全扫描判定并压紧 selected 集。
3. 与 CPU oracle 按稳定 ID 比较集合，避免用不稳定 append 顺序判失败。

**验收**：多个实例选择不同 cut，资产不复制；终止区域保留；近裁剪面仅影响相交局部区域；溢出可观察。

### D. 单-cluster 渲染链

1. 迁移可见性剔除到 compute 列表链，生成 visible 集和有界间接命令。
2. Mesh shader 逐项读取资源/实例/材质，删除该路径对连续范围及 Geometry+LOD 桶的依赖。
3. 接通阴影叶集合、DebugView、程序化 Direct 及运行时构建清理。

**验收**：同一巨型 Geometry 画面近细远粗，材质/变换正确；空列表与尾段安全；生产运行时无简化/切分入口。

### E. 帧一致性与 BVH 加速

1. 冻结当前帧 cut，接通 Early/Late、深度/颜色和历史失效。
2. 引入 per-depth BVH 森林/有界遍历，输出与全扫描 oracle 等价。
3. 验证队列、根列表、分段派发、multi-world 和资源 generation。

**验收**：HZB 开/关无漏画；cut 切换无陈旧历史误杀；加速只减工作量不改选择结果。

### F. 资产重转换与端到端验收

1. 重转换用到的示例/测试资产，不保留双格式载入器。
2. 更新工具、资产、渲染、诊断文档，记录参数和实际构建报告。
3. 测量构建耗时、资源占用、选择/剔除耗时、选中/可见三角形和图像质量。

**验收**：下节必测用例通过；不以源码匹配、CPU oracle 或编译通过替代真实 GPU 画面验证。

## 13. 必测用例与通过条件

| 范围 | 必测内容 |
|---|---|
| 参数 | 深度 0/上限/越界、无效比例/误差、严格目标未达、Meshlet 开关冲突，GUI/CLI/API 等价。 |
| 构建 | 小网格、巨型网格、断开区域、薄片、不能继续简化的组、非均匀终止深度、原始叶完整重建。 |
| DAG/cut | 可手工枚举的多对多替代；terminal、共享 refined 关系、所有极端阈值；无重复、无未表示区域。 |
| 边界 | UV seam、硬边、材质接缝、开放边和相邻区域混合深度；边链/T-junction 检查及斜视角 GPU 截图。 |
| 文件 | 缺段、未知格式、无环/引用错误、截断、偏移溢出、非法 local index、NaN/Inf、无效 bounds 均明确失败。 |
| 局部选择 | 单个超大 Geometry 的近远两端同时细粗；相机进入模型整体 bounds 不使远端强制最细；透视/正交、FOV、分辨率、剪切/负缩放。 |
| 多实例 | 同 Geometry 两实例不同 cut，多 Part、多材质、多世界；共享资源行不随实例数增加。 |
| 加速 | BVH 全根、多个深度森林、队列满、深度上限；选择集合与全扫描 oracle 等价。 |
| 绘制 | 非连续 descriptors、多个 Geometry、空批、尾组、设备 dispatch 限制及分段；材质/变换/实例身份一致。 |
| 帧与历史 | cut 改变、HZB Early/Late、深度与颜色、实体复用、资源热重载；无重复补绘和陈旧遮挡。 |
| 功能开关 | 禁用 LOD 绘制叶集；CullIdentity 输出叶身份；阴影策略明确；无 mesh shader 的 Direct 使用原始索引。 |
| 离线-only | 运行时无构建调用/依赖；程序化几何不触发 Meshlet 构建；所有使用层级的资产来自 GLTFConvert。 |

GPU 图像验收至少保存近/中/远局部、接缝放大图、depth 可视化和叶集基准；统计每个区域的实际 selected/visible cluster 数。误差阈值是近似质量目标，报告中必须说明材质/轮廓误差，而非只给三角形减少比例。

所有 GPU 示例/探针预设有限帧数、超时、自退出条件；超时检查并终止对应进程。超过较长阶段的实施应记录阶段起止、命令、结果与阻塞，禁止无输出重复等待。

## 14. 主要风险与取舍

1. **组边界正确性优先于三角形目标**：边界保护导致部分组无法简化属于正常结果，不可强行破坏接缝。
2. **DAG 不是普通树**：必须遵循组共同判定，不使用简单逐 Meshlet 距离替换。
3. **累计误差是近似指标**：需核对构建器合并方式、属性权重和投影，不宣称严格视觉上界。
4. **列表内存随实例数增长**：只读层级共享不消除每实例选择/可见项，显存预算和最坏情况要计算。
5. **超大模型必须有加速选择**：全扫描先做基准，BVH 等价验证后才用于性能目标。
6. **compute+mesh 改造真实管线**：要迁移 Task 的剔除与诊断、材质/实例寻址和同步，不是只加一个 LOD shader。
7. **统一新格式和重转换**：不保留旧资产读取和旧单范围兼容字段；版本只用于验证当前 schema。
