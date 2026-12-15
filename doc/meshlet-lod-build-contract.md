# Meshlet LOD（Cluster DAG）构建与资产契约

本文档固定 `doc/meshlet-lod-design-and-implementation-plan.md` 阶段 A 要求「在实施第一阶段固定」的内容：
构建器选型与许可、文件 ABI、GPU ABI、参数块、构建器契约与校验规则。
**阶段 B/C/D 的任何实现都必须以此为准；如需变更，先改本文档。**

---

## 1. 构建器：vendor meshoptimizer `clusterlod.h`（A1 结论）

| 项 | 结论 |
|---|---|
| 来源 | `src/Tools/GLTFConvert/meshoptimizer/demo/clusterlod.h` |
| 上游版本 | `v1.3-3-g4c203430`（commit `4c203430ca565cb59a468a91922c76c208169536`） |
| 许可 | MIT，Copyright (c) 2016-2026 Arseny Kapoulkine |
| 引入方式 | **Vendor 复制**到 `src/Tools/GLTFConvert/lod/clusterlod.h`，文件头保留原始 MIT 声明并加注来源 commit |
| 编译方式 | 头文件即实现（`CLUSTERLOD_IMPLEMENTATION` 单次展开），由 `lod/ClusterLodImpl.cpp` 唯一 TU 定义该宏 |

为什么 vendor 而不是直接引用 submodule：
`meshoptimizer` 本身是 GLTFConvert 的**嵌套 submodule**，向其 `demo/` 添加文件需要上游写入权限，
且 `MESHOPT_BUILD_DEMO=OFF`，demo 目录当前根本不参与编译。Vendor 到工具自有目录既保留上游可追溯性，
又不改动第三方仓库。

被否决的候选：`3rdpty/DGF-SDK/external/meshoptimizer/demo/clusterlod.h`
（29514 字节，v1.2.0，**没有** `clodBuildHierarchy` / `clodNode` 层级 API，字段也不完整），不使用。

### 1.1 使用的构建器配置（固定）

以 `clodDefaultConfig(max_triangles)` 为基线，本项目**显式覆盖**以下字段：

| 字段 | 值 | 理由 |
|---|---|---|
| `max_triangles` | 124 | 与现有 `meshopt_buildMeshlets` 上限一致（shader 侧 u8vec3 局部索引 + 124 上限） |
| `max_vertices` | 64 | 同上，保持与现网资产一致 |
| `min_triangles` | `max_triangles/3` = 41 | 默认值 |
| `partition_size` | `--lod-group-size`（默认 32） | 每组聚类的目标 cluster 数 |
| `simplify_ratio` | `--lod-reduction`（默认 0.5） | 每组简化比例 |
| `partition_spatial` | true | 上游默认；空间聚类使误差球更紧 |
| `cluster_spatial` | **false** | 保持与今日非空间 clusterize 相同的容量特征 |
| `cluster_split_factor` | 2.0 | 上游默认 |
| `optimize_clusters` / `optimize_clusters_level` / `optimize_bounds` | true / 1 / true | 上游默认，压缩 index 连续性与 bounds |
| `simplify_fallback_sloppy` | **false** | 设计文档 §1.2.6：sloppy 回退跨属性接缝重连顶点，oct 法线/UV 接缝处产生可见跳变 |
| `simplify_fallback_permissive` | **false** | permissive 已是主路径，无需回退 |
| `simplify_permissive` | **true** | 必须与 `attribute_protect_mask` 成对使用（见下）。关闭后缝合网格无法简化，粗层误差暴涨且层级提前停滞 |
| `attribute_protect_mask` | `(1u << attr_components) - 1u` | 保护**所有**解码属性分量的不连续（UV 接缝、八面体法线接缝、顶点色断口）；`attr_components ≤ 31`（`kMaxComponents`），为位移留安全边界 |
| `attribute_weights` | 每分量 `0.5f` | 与上游 `demo/nanite.cpp` 一致。法线/UV 归一化跳变可达 1~2，若以 1.0 计入会淹没位置误差，使 `lod_error` 不再是几何量纲 |
| `simplify_error_clamped` | true | 保证误差有界 |
| `simplify_error_merge_previous` | 1.0 | 累计上游误差（精炼链单调） |
| `simplify_error_merge_additive` | 0.0 | 不叠加 |
| `simplify_error_factor_sloppy` | 2.0 | 上游默认（本项目已关闭 sloppy 回退，仅作防御） |
| `simplify_error_edge_limit` | 0 | 不限流 |
| `simplify_threshold` | **0.85** | 上游「停滞」判定门限，见下方 **lod_reduction 上限** |
| `simplify_regularize` / `simplify_preserve_folds` / `simplify_dilate_borders` | false | 默认；`dilate_borders` 会就地改写 positions，禁止开启 |
| `vertex_lock`（R2） | 开放边/非流形边端点置 `meshopt_SimplifyVertex_Lock` | vendor 的 `lockBoundary` 只锁「被不同组共享」的顶点，源网格自身的开放边界不在保护范围内，简化时会被缩短，导致细/粗落点不同（斜视角裂缝 / T-junction）。锁在每层都生效（`clusterlod.h:442-443` 把 `vertex_lock` OR 进 `locks`）；报告输出 `locked=<顶点数>` |

约束与已知边界：

- meshoptimizer v1.3 **没有** `meshopt_meshletSimplify`，粗层由「简化 + 重新 clusterize」得到，这正是 `clodBuild` 的内部做法，无需额外 API。
- `clodBuild` **没有深度上限参数**，深度上限由输出回调记录 `over_depth` 后在构建后闭包撤销实现（`--lod-max-depth`，`0` = 仅叶、`auto` = 不限）；代价是**不缩短构建时间**，只裁剪输出。`partition_size` 是**目标**而非硬上限，实际每组 cluster 数可浮动。
- **`lod_reduction` 上限 0.8（实测得出）**：`simplify_threshold = 0.85` 是「简化结果体积 > 合并体积×0.85 → 该组停滞」的判据。
  若 `lod_reduction ≥ 0.85`，每个 depth-0 组刚达到目标就被判停滞，DAG 退化为单层（实测 DamagedHelmet `--lod-reduction=0.9` → `levels=1 dropped=0/0`，静默失去 LOD 意义）；
  反过来放大该门限会让压缩链永不收敛（实测 `reduction=0.9` 时 240s 未结束）。因此参数校验直接拒绝 `r ≥ 0.8`。
- `lod_error` 是**位置+属性合并的局部空间绝对误差**（`meshopt_simplifyWithAttributes` 的 `meshopt_SimplifyErrorAbsolute`，
  内部简化阈值传 `FLT_MAX`，即总能简化到目标数量，误差只是回报值）。其量级只能相对模型尺寸解释，故报告同时输出 `ext=`（局部 AABB 对角线）。
  实测 DamagedHelmet（`ext=3.667`，15452 三角形，2 属性/4 分量）：`reduction=0.5` 时逐层跃变为 `0.5726`（15.6% ext）与 `2.395`（65% ext）。

---

## 2. 构建器语义契约（照抄上游头文件注释，校验依据）

权威来源：`lod/clusterlod.h` 的结构体注释（v1.3 第 140-192 行）与构建循环（第 820-890 行）。以下语义已由实测确认，实现/校验/着色器必须逐条对齐：

- `clodCluster::refined`：**生产该 cluster 的更细（finer）group 的 id**，原始几何（叶）为 `-1`。
  由此 cluster x 的**自身误差** = `x.refined == -1 ? 0 : error(groups[x.refined])`。
- `clodGroup::simplified.error` = **从本组简化出的「更粗」cluster 的累计误差**，即「本组 → 上一层」的跃变代价；
  **不是**本组自身 cluster 的误差。文件字段 `ClusterGroupRecord.error` 原样承接该值（§3.4）。
- `clodCluster::indices`：始终引用**原始顶点缓冲**（所有深度都是几何局部索引），不需要新建顶点池；导出时用 `clodLocalIndices()` 还原 meshlet 局部形式。
- `clodCluster::bounds.error` **不保证沿 DAG 单调**，只能用于可见性剔除，**不得**作为选择误差；写出时并入 bounds 半径做保守放大（§6.13）。
- **terminal（停滞）组 `simplified.error == FLT_MAX`**：上游用它标记「放弃继续合并」，构建结束时剩余的最后单组也被强制为 FLT_MAX。
  本项目**原样写出 FLT_MAX**（不改写为 0），并同步置 `flags bit0 = terminal`；只有 terminal 组允许出现 FLT_MAX（§6.14）。
  这样选择规则在 DAG 顶部不会留下空洞。
- 选择规则（上游头文件原文，等价于 design §8.1/§8.2 的 cut；`threshold = lod_error`）：
  `render(x) ⇔ error(groups[x.owner]) > threshold ∧ (x.refined == -1 ∨ error(groups[x.refined]) <= threshold)`
  即「本层的升级代价超限，且上一层（更细）的升级代价尚未超限」。
- 离线裁剪 = **完整替代闭包（R1.2）**：回调**不做任何按组丢弃**（vendor 会把返回值写进后续 cluster 的
  `refined`，丢弃哨兵会造出 `refined<0` 的"假叶"，使 DAG 同时含细层与假粗层）。改为构建后按关系裁剪：
  记 `M(g)` = 组成员、`R(g)` = `refined == g` 的全部粗 cluster；超预算（`error(g) > lod_error`）或超深度
  （`depth >= lod_depth`）的组整体撤销 `R(g)`；撤销 `R(g)` 后其 owner 组的成员集不再完整，也撤销 `R(owner)`；
  工作队列跑到稳定。**保证：每个组的粗输出要么全部保留、要么全部撤销**（构建器内自证，违反即失败）。
  这是审查反例（粗输出只留 2/5 却仍被引用 ⇒ 缺面）的根因修复。保守闭包可能让邻接区域提前停滞到更细层，
  属允许的质量优先结果，必须记录影响范围。
- 撤销后压紧：删除的 cluster 的顶点/三角形块同步从池中移除并重映射 offset（否则 §6.2 不再成立）；
  cluster/group ID 按原顺序稠密重排；`member_offset/count`、`cluster_first/limit`、`bounds_index`、
  `leaf_ids`、`owner/refined` 全部重写；`terminal` 与 `tri_lowest` 由最终保留集合重算。
- 裁剪后必须成立：离线全量扫描所得 `tri_cut == tri_lowest`（§7 自检字段）。未裁剪（自动阈值）时两者都等于「全部 terminal 组」的三角形数。
- 关闭 LOD 时由 `SynthesizeLeafOnlyDag` 合成：每个 cluster 自成一个 depth-0 **terminal** 组（`error = FLT_MAX`），选择规则恒选中本层 → 与今日单层 Meshlet 行为等价。

由此推出本项目可校验的 DAG 结构不变量（见 §6）。

---

## 3. 文件 ABI（Geometry v5：GPU-Native Standard / AMD DGF 双模式）

### 3.1 通则

1. 全部小端；GPU-Native 段直接按 GPU 行结构逐字段序列化（无 padding 差异），读取端 `ReadRawInto` 整段直达行数组，零逐字段转换/零重排。
2. ID 哨兵：无引用 = `0xFFFFFFFF`；文件内 `refined_group` 叶直接写 `0xFFFFFFFF`。
3. 段名（ASCII，与 `GeometryHeader`/`AttributeMeta`/`BoundingVolumes`/`indices` 并列）：

```text
cluster_header      # 64B 计数/宽度/深度；format_version=3
cluster_metas       # ClusterMetaRow[cluster_count]          16B
cluster_descriptors # MeshletDescriptorRow[cluster_count]    16B
cluster_bounds      # MeshletBoundsRow[cluster_count]        32B
cluster_groups      # ClusterGroupRow[group_count]           48B
cluster_members     # uint32[member_total]                   4B（ClusterMemberRow）
cluster_vertices    # uint32[cluster_vertex_total]           4B（MeshletVertexRow）
cluster_triangles   # Standard 专用：u32[cluster_triangle_total]，打包 a|(b<<8)|(c<<16)
cluster_dgf_blocks  # DGF 专用：DgfBlockRow[cluster_count]，固定 128B/块
```

4. **旧段废止**：`cluster_meshlets`、`cluster_leaf_ids` 及旧 `meshlets`/`meshlet_*` 不再写出也不再读取；叶 cluster 恒位于所有 cluster 表的 `[0, leaf_count)` 前缀。
   Standard 写 `cluster_triangles`、禁止 `cluster_dgf_blocks`；DGF 写 `cluster_dgf_blocks`、禁止 `cluster_triangles`。
5. `GeometryHeader`：`version` 恒为 **5**，`flags` bit0 = 带 `cluster_*` 段。读取端只接受 `version == 5`：
   - `flags bit0 == 1` → 必须存在 `cluster_header`，其 `flags bit0` 声明 DGF 模式；
   - Standard：header + 7 个数据段齐全，字节数精确等于 `count * sizeof(Row)`；
   - DGF：`cluster_dgf_blocks` 必须恰好为 `cluster_count * 128B`，且不允许出现 `cluster_triangles`；
   - `flags bit0 == 0` 不允许出现任何 `cluster_*` 段。
   - 离线导出先运行完整 `lod::ValidateClusterDag`，再做叶子前置稳定重排（同步重映射 `lod_members` 与 `bounds_index`）。

### 3.2 `cluster_header`（64 字节）

| 偏移 | 字段 | 类型 | 含义 |
|---|---|---|---|
| 0 | `magic` | u32 | `0x444F4C43` |
| 4 | `format_version` | u16 | 固定 3 |
| 6 | `flags` | u16 | bit0=DGF 模式；其余保留必须为 0 |
| 8 | `cluster_count` | u32 | |
| 12 | `group_count` | u32 | |
| 16 | `member_total` | u32 | 必须等于 `cluster_count` |
| 20 | `leaf_count` | u32 | 叶前缀长度，`0 < leaf_count <= cluster_count` |
| 24 | `cluster_vertex_total` | u32 | `cluster_vertices` 元素数 |
| 28 | `cluster_triangle_total` | u32 | Standard：`cluster_triangles` 元素数；DGF：全部 DGF 块三角形数之和 |
| 32 | `bvh_node_count` | u32 | v4 暂不支持 BVH，必须为 0 |
| 36 | `bvh_root_count` | u32 | 必须为 0 |
| 40 | `max_depth` | u16 | `max(group.depth)` |
| 42 | `cluster_record_size` | u16 | 必须为 16（descriptor 行宽） |
| 44 | `group_record_size` | u16 | 必须为 48 |
| 46 | `bounds_record_size` | u16 | 必须为 32 |
| 48 | `max_cluster_vertices` | u16 | Standard 64；DGF 模式离线聚簇上限 16（1:1 块约束） |
| 50 | `max_cluster_triangles` | u16 | Standard 124；DGF 读取端允许 ≤64（块头硬上限） |
| 52 | `reserved0` | u32 ×3 | 必须为 0 |

### 3.3 `cluster_metas` / `cluster_descriptors` / `cluster_bounds`

与 GPU 行结构逐字节同布局，见 `inc/hgl/scene/ssbo/ClusterRows.h` 与 `MeshletRows.h`：
- `ClusterMetaRow`：`owner_group`、`refined_group`（叶=`0xFFFFFFFF`）、`depth_flags`（bits0..7 depth、8..15 flags、16..31 保留=0）、`reserved=0`；叶必须严格在 `[0, leaf_count)` 且 `refined_group==0xFFFFFFFF`、leaf flag 一致。
- `MeshletDescriptorRow`：`vertex_offset`/`triangle_offset` 为几何内 0 基局部偏移，`bounds_index == cluster 下标 i`；`packed_counts` 低 8 位顶点数、次 8 位三角形数、bits16..23 格式（0=STANDARD，1=DGF）、bits24..31 标志=0。Standard：1..64 顶点 / 1..124 三角形，`geometry_format=0`；DGF：1..64 顶点 / 1..64 三角形，`geometry_format=1`，`vertex_offset` 指向 `cluster_vertices` 映射表段，`triangle_offset` 恒 0。
- `MeshletBoundsRow`：`center_radius`（半径非负、有限）+ `cone_apex[3]` + `cone_axis_cutoff_packed`（32B）。

LOD 聚簇、位置重映射、包围球和背面锥计算必须使用内存中 POSITION 的实际字节步长（`sizeof(glm::vec3)`），不能假定为磁盘上的 12 字节。旧步长生成的分层资产需重新导出 `.geometry` 和 `.model`；MDL3 不内嵌几何数据，`.model` 只保存外部 `.geometry`、recipe 与 material_data 的显式引用（见 §10）。

### 3.4 `cluster_groups`（48 字节，`ClusterGroupRow`）

| 偏移 | 字段 | 说明 |
|---|---|---|
| 0 | `center_radius` | xyz 误差球中心 + w 半径（有限、非负） |
| 16 | `error_ext` | x=累计跃变误差；terminal 必为 `FLT_MAX`，否则有限非负；y/z/w 保留 0 |
| 32 | `depth` | DAG 层号，0 = 最细层，`0 <= depth <= max_depth` |
| 36 | `member_first` | `cluster_members` 起点，`member_first + member_count <= member_total` |
| 40 | `member_count` | ≥ 1 |
| 44 | `flags` | bit0=terminal，其余保留必须为 0 |

### 3.5 `cluster_members` / `cluster_vertices` / `cluster_triangles`

- `cluster_members`：u32 cluster 下标（离线已重映射到叶子前置后的新 ID），每个必须 `< cluster_count`。
- `cluster_vertices`：u32 几何局部顶点下标，必须 `< GeometryHeader.vertexCount`。Standard 为逐 cluster 局部顶点映射；DGF 为全部 DGF 块解码顶点的全局属性映射表（`vertex_offset` 为块内起点）。
- `cluster_triangles`：4B packed `a | (b<<8) | (c<<16)`；仅 Standard 模式存在；读取端校验每个局部索引 `< 该 cluster descriptor.vertex_count`，叶集三角形总数必须等于 `GeometryHeader.indexCount / 3`。
- `cluster_dgf_blocks`：仅 DGF 模式存在；`DgfBlockRow[cluster_count]`，每行固定 32×u32=128B；行号 = 几何内局部 cluster 下标（`geometry_base.dgf_first + local_cluster`），与 `cluster_descriptors` 一一对应。

### 3.6 校验分层

- **常驻快速安全门（同步/异步共用，O(1)+O(C)）**：版本/头字段/行宽、段精确字节数、meta/descriptor/group/member/vertex/triangle 全部下标与范围边界、有限值、flags/reserved 约束；DGF 模式额外校验：互斥段禁止、descriptor `geometry_format=1` 且 `triangle_offset=0`、每块 `ParseDgfBlockHeader` 头解析合法、块头 `numVerts/numTris` 与 descriptor 一致、全部 DGF 块三角形总数等于 `cluster_triangle_total`。
- **离线门禁**：`GLTFConvert` 写出前完整执行 `ValidateClusterDag`（结构与源几何一致性）；DGF 烘焙强制 1 Cluster = 1 个 128B 块（块头 `MAX_TRIS=64/MAX_VERTS=64`，前向位预算 768bit；离线 DGF 聚簇上限收紧为 16V/16T 以保证不会被 DGFBaker 拆成多块）。烘焙后用 DGFLib 解码顶点与三角形，对比源三角形面积与绕序；若量化造成有效三角形退化或翻转，仅该几何回退 Standard 并记录警告。块拆分、三角形计数变化、索引或顶点表非法等结构错误仍硬失败。
- **显式诊断（默认关闭）**：`VerifyLeafContent` 全量三角形对拍仅在 `ULRE_ENABLE_GEOMETRY_DIAGNOSTIC_VERIFY` 构建下启用；`UploadClusterTables` 回读 `memcmp` 仅在环境变量 `ULRE_GEOMETRY_DIAGNOSTIC` 设置时启用。
- **异步装载**：`LoadGeometryFromStagingAsync` 不再因 `cluster_header` 回退同步；VAB/IBO 走 `GpuUploadQueue` Direct-to-Staging DMA，v5 Cluster 段（含 DGF 128B 块段）在同一准备阶段经上述快速安全门直达 CPU 行镜像并挂到 `Geometry`，由拥有者线程的 `RegisterMeshDrawParams` 事务式分配/写入 `ArenaRangePool` 区间并发布基址行与 `Active`。格式不一致或解析/校验失败仍回退/失败关闭。
- **DGF GPU 侧软解**：`ShaderLibrary/module/meshlet/decode_meshlet_dgf.glsl` 为 `DGFDecompression.hlsl` 的全平台 GLSL 460 软解移植；`meshlet_64.mesh` 按 descriptor `geometry_format` 分派 Standard/DGF。DGF 顶点位置由块内解码得到，属性由 `cluster_vertices` 指向 `MeshletVertexPool` 的 `LoadVertexData()` 读取，拓扑由 `DgfGetTriangle_BitScan_Lane` 解码。硬件 `VK_AMDX_dense_geometry_format` 仅作能力探测/前瞻（`[DGF] extension= feature= usable=`），缺失时不影响任何渲染。

---

## 4. GPU ABI（A3，阶段 B 只定义 + `static_assert`，阶段 C/D 使用）

**文件 ABI ≠ GPU ABI**，转换在加载器内一次性完成（§7.1）；文件里的 `i32 -1` 哨兵转成 GPU 的 `0xFFFFFFFF`。

`inc/hgl/scene/ssbo/ClusterRows.h`：

```cpp
struct ClusterMetaRow   // 16 字节，与 MeshletDescriptorRow 平行索引
{
    uint32_t owner_group;    // 哨兵 0xFFFFFFFF 非法
    uint32_t refined_group;  // 0xFFFFFFFF = 叶，无更细组
    uint32_t depth_flags;    // bits 0..7 depth, 8..15 flags, 16..31 保留(0)
    uint32_t reserved;       // 0
};

struct ClusterGroupRow  // 48 字节
{
    math::Vector4f center_radius; // xyz 中心，w 半径（局部空间）
    math::Vector4f error_ext;     // x = 累计误差，y/z/w 保留(0)
    int32_t  depth;
    uint32_t member_first;
    uint32_t member_count;
    uint32_t flags;               // bit0 = terminal
};
```

`inc/hgl/scene/ssbo/ClusterWorkItem.h`：阶段 D 的“单 cluster”工作项，与既有 32 字节
`MeshletWorkItem`（`{instance_row, part_row, geometry_id, meshlet_first, meshlet_count, material_variant, meshlet_flags, entity_index}`）
分离定义，阶段 D 才替换使用；阶段 B 不改变任何现有上传/绘制路径。

### 4.2a C2：WorkItem / Selected / Visible 冻结 ABI（2026-12-02）

数据流（每 **视图 × 输出流** 各一套独立缓冲，容量/溢出/完成状态齐备）：

```
ClusterWorkItem（实例 × part，指向本 part 的 cluster 段）
  → cut 判定 → ClusterSelectedRow（本视图选中的 cluster，可跨多个 depth）
    → pass 可见性 → ClusterVisibleRow（压紧绘制集）
      → header.stage = Ready 才可提交
```

| 行（`inc/hgl/scene/ssbo/`） | 宽度 | 字段 |
|---|---|---|
| `ClusterWorkItem` | 48B | `instance_row` / `part_row` / `geometry_id` / `cluster_first` / `cluster_count` / `material_variant` / `flags` / `entity_index` / `group_first` / `group_count` / `view_error_scale` / **`descriptor_first`** |
| `ClusterSelectedRow` | 16B | `instance_row` / `part_row` / `cluster_index`（稳定 cluster ID） / `descriptor_row`（**绝对** ClusterDescriptorPool 行） |
| `ClusterVisibleRow` | 16B | 同上四字段（独立命名，阶段 D 可追加 pass 列；偏移一致性由单测钉住） |
| `ClusterSelectionHeader` | 32B | `selected_count` / `visible_count` / `work_item_count` / `overflow_flags` / `stage` / 3×reserved(必须 0) |

* **两个显式 ID**：`cluster_index` 让「谁被选中」可以**按 ID 判等**（不依赖任何追加顺序，§6.18）；
  `descriptor_row` 让绘制侧不再做二次查表。唯一合法映射
  `descriptor_row == work_item.descriptor_first + cluster_index`，由
  `CheckClusterItemMapping` 断言（C3 参考 cut 也会用它）。
* `flags` 当前只定义 `kClusterWorkItemFlagHasLod`（bit0；0 = 叶发布路径，等价旧 `MeshletWorkItem`），
  出现未知位即拒绝（`BuildClusterWorkItem`）。
* 构造与校验：`inc/hgl/scene/geo/ClusterSelectionBuilder.h`
  （`BuildClusterWorkItem` / `CheckClusterItemMapping` / `AppendClusterSelected` /
  `AppendClusterVisible` / `FinalizeClusterSelectionHeader`），全为纯 CPU、无设备依赖。
  三条硬拒：无 DAG、未知 flags 位、cluster/group 区间越出池容量。
* 追加语义：满 ⇒ 置对应 `kClusterOverflow*` 位并**不写入**（绝不部分写）；
  `FinalizeClusterSelectionHeader` 在「有溢出」或「visible_count > selected_count」时
  停在 `VisibleDone` 且**不得**升到 `Ready` ⇒ 溢出批次整批作废，不提交半幅图（plan §9.1）。
* `stage` 单调：`Idle(0) → CutDone(1) → VisibleDone(2) → Ready(3)`；CPU 用它在回读时判断是否收敛。
* 单测：`src/ecs/tests/TestClusterSelectionAbi.cpp`（布局 + WorkItem 六个硬拒 + 映射三个反例 +
  追加/溢出/收敛共 33 项断言）。

### 4.2b C3a：参考 cut（CPU）已完成（2026-12-02）

`inc/hgl/scene/geo/ClusterReferenceCut.h` 实现 contract §4 的**唯一选择规则**，作为 GPU compute cut
（C3b）的对拍基线：

```
selected(x) ⇔ groups[owner_group(x)].error > T ∧ (refined_group(x) == none ∨ groups[refined_group(x)].error <= T)
```

* `IsClusterSelectedAtThreshold`：单条判据（越界 cluster 一律不选）。
* `BuildClusterReferenceCut`：**两遍**——先计数（容量不足即失败、**一行都不写**，全有或全无），
  再按 **cluster ID 升序**落 `ClusterSelectedRow`（`descriptor_row = work_item.descriptor_first + cluster_index`）；
  同时产出 `ClusterCutStats`（选中数 / 三角形数 / 叶与粗层计数 / 最大深度）。
* `VerifyClusterReferenceCut`：自证「每个选中项都满足单条判据 + ID 严格升序无重复 + 映射正确」，
  C3b 的 GPU 结果直接复用这套判据（对拍 = 两侧 ID 集合相等，contract §6.18）。
* 单测 `TestClusterReferenceCut`：合成三级 DAG（组误差 5 / 10 / FLT_MAX）钉住
  「T<5 选叶、5≤T<10 选中间层、T≥10 选最粗层」、`descriptor_row` 映射、容量全有或全无、
  阈值梯度上 `selected_triangles` 单调不增、三条自证反例（乱序 / 映射错 / 判据不满足）。

**仍待做（C3b）**：同样的规则写成 compute shader 并按 §6.18 与本节函数逐 ID 对拍
（相机远/近两点 `far.tri <= near.tri`）。本节的 CPU 侧不参与绘制，不改变任何现有路径。

### 4.2c C3b-1：GPU 对拍口径已就绪（2026-12-02）

`CompareClusterCutSets(gpu_rows, n, reference_rows, m)` 返回 `ClusterCutParityReport`
（`equal` / `missing` / `extra` / `descriptor_mismatch`）：

* **集合口径**：按 `(instance_row, part_row, cluster_index)` 建键，两侧各自排序后线性对拍。
  GPU 侧靠 `atomicAdd` 追加，顺序天然不稳定 ⇒ 用顺序判失败会随机假红（§6.18 明确要求
  「避免用不稳定 append 顺序判失败」）。
* 同一键还会比较 `descriptor_row`（同一 cluster 的池行必须一致），不一致计入
  `descriptor_mismatch` 而不是 missing/extra（便于定位是「选错簇」还是「映射错」）。
* 单测覆盖：同集合逆序判等、少一项记 `missing`、多一项记 `extra`、描述符行不同记
  `descriptor_mismatch`、空集对空集判等。

### 4.2d C3b-2：compute cut 已实机跑通（2026-12-02）

| 件 | 位置 |
|---|---|
| kernel | `ShaderLibrary/module/cluster/cluster_cut.comp`（`local_size_x=64`，push 56B = 6×u64 + 2×u32） |
| 探针 | `inc/hgl/ecs/support/cull/ClusterCutProbe.h` + `src/ecs/support/cull/ClusterCutProbe.cpp` |
| 载体 | `example/Geometry/ClusterCutProbe/ClusterCutProbe.cpp`（`CUTPROBE_GEO` 可覆盖资产） |

**实现要点**（与 §4.2c 清单的差异都基于实测）：
* 探针缓冲是**探针私有**的（`CPUVisible` + BDA，直接 `map` 回读），不进 `WorldAddresses`：
  探针不参与绘制，这样做能把「GPU cut 是否正确」与「世界/帧槽生命周期」两件事解耦；
  工作项用探针本地口径（`cluster_first / group_first / descriptor_first` 全为 0）。
* 一条 invocation 判一个 cluster；追加走 `atomicAdd(selected_count)` 占位，
  `slot >= capacity` 时 `atomicOr(overflow_flags, kClusterOverflowSelected)` 并丢弃。
* 回读后：`CompareClusterCutSets` 对拍 + 溢出即判失败。

**实测（AMD RX 6700 XT / Vulkan 1.4，25161 cluster / 748 group / 深度 12 的 nordic rock 资产）**：

```
[CUTPROBE] thr=0.500   equal=1 cpu=10950 gpu=10950 tri=999999  missing=0 extra=0 desc=0
[CUTPROBE] thr=2.000   equal=1 cpu=10950 gpu=10950 tri=999999
[CUTPROBE] thr=8.000   equal=1 cpu=10392 gpu=10392 tri=944313
[CUTPROBE] thr=32.000  equal=1 cpu=1537  gpu=1537  tri=108647
[CUTPROBE] thr=128.000 equal=1 cpu=896   gpu=896   tri=54405
[CUTPROBE] PASS（5 档阈值，GPU 与 CPU 逐 ID 相等且三角形数单调不增）
```

即：在上述**单资产、五档统一阈值、探针私有缓冲**范围内，GPU 与 CPU 的 flat 规则结果逐 ID 相等，
所选三角形数随阈值单调下降（999999 → 54405）。这不能外推为任意阈值成立，也不能替代相机
逐 group 判定、细化闭包、合法替代 oracle 和近/远相机对拍。探针未读取 C1 全局池：后续生产接线须
正确处理 Geometry-local group ID 与非零 `group_first`，并验证多 Geometry、多实例、容量和同步。
**C3 整体尚未验收**；执行顺序与门禁见设计计划 §0.12b。

### 4.2e C3-1：运行时相机 cut 契约（2026-12-03，本节是 W2/W3 的判据真源）

运行时（CPU 参考实现 `inc/hgl/scene/geo/ClusterReferenceCut.h` + GPU kernel）**必须独立实现**，
**禁止**引用 `src/Tools/GLTFConvert/lod/ClusterLodOracle.*`（工具链真相源，仅用于对拍口径的镜像）。
两侧与离线 oracle 的一致性是**跨实现**验证，任一侧抄另一侧即失去意义。

**相机参数**（与 `ClusterLodOracleCamera` 同语义、独立类型）：

| 字段 | 语义 | 有效性判据（`IsValid`） |
|---|---|---|
| `eye[3]` | 世界空间视点 | 三分量有限 |
| `forward[3]` | 世界空间相机前向（view 的负 Z 轴） | 三分量有限，长度近似 1 |
| `scale` | 几何局部 → 世界的一致缩放 `s` | 有限且 `> 0` |
| `proj11` | `projection[1][1]`（判定内部取绝对值，符号不参与） | 有限且 `!= 0` |
| `viewport_height` | 视口高度（像素） | 有限且 `> 0` |
| `near_plane` | 近裁剪面距离 | 有限且 `> 0` |
| `pixel_threshold` | 目标像素误差 | 有限且 `>= 0` |
| `ortho` | 正交相机（去掉距离分母） | — |

**逐组 `needs_finer`（全部按 double 中间量计算，逐字镜像 §8.1 公式）**：

```
px  = |proj11| * viewport_height * 0.5
thr = pixel_threshold
terminal(g) := groups[g].flags & kClusterGroupFlagTerminal    // 其 error_ext.x 恒为 FLT_MAX 标记
terminal(g)                                                 ⇒ nf[g] = 1，跳过距离与数值比较
error/radius/center 任一分量非有限，或 error/radius < 0 ⇒ 硬错误（整次判定作废，不回退成“保守为真”）
r_world = radius * s ; depth = dot(center_world − eye, normalize(forward))
guard = 16 * FLT_EPSILON * (1 + |center_world|₁ + |eye|₁ + r_world + near_plane)
depth − r_world <= near_plane + guard                   ⇒ nf[g] = 1   // 跨近面或在近面之后
e_world = error * s
pixel = ortho ? e_world * px : e_world * px / (depth − r_world)
nf[g] = pixel > thr
```

* 近裁剪守卫使用视空间深度，径向距离不能表示偏轴球与近裁剪面的相交。guard 为 float
  计算留出保守余量；误差估算不是严格像素上界。输入前向长度平方允许误差不超过 `1e-4`，
  判定时归一化。
* 禁止用 `cluster.bounds.error` 参与选择（§6.2、§4 明确 group 表是 cut 真源），
  禁止把 terminal 的 `FLT_MAX` 洗成有限值（§4 的 `FLT_MAX` 是契约内合法标记）。

**单调闭包（C 阶段两侧都做）**：`nf` 沿消费边向**粗侧**补真 —— 对每个 `nf[g]` 为真的组，
把「生产自 g 的更粗 cluster 所在组」置真。这是**只增不减**的单调算子，其最小不动点唯一：

* 迭代顺序无关（工作表法与按 `depth` 逐层扫描法收敛到同一结果，因此 CPU/GPU 可各自独立实现而**逐位一致**）；
* 只会强制**更多**细化，不会撤回细化 ⇒ 不产生空洞，只可能提高三角形预算；
* 计数写回 `closure_flips`。

> §6.22 把 `flips` 记为离线自检的 **report-only** 指标，那只针对**统一阈值**（`MonotoneClosure` 恒为 no-op）。
> 相机逐组判定不满足 §6.12，**C 阶段 CPU 与 GPU 都必须执行闭包**后才允许生成 cut；
> 阶段 D 的自顶向下层次遍历能否天然覆盖（从而省掉闭包）仍须在 D 显式确认并留对拍，不得在 C 提前假设。

**合法替代审计（§6.18 的运行时实现）**：从完整叶集出发按深度**由细到粗**，对 `nf[g] == 0` 且
`M(g)` 全活动的组执行原子替代（移除 `M(g)`、加入 `R(g)`）；`R(g)` 为空 ⇒ `hole_leaves += |M(g)|`；
重复移除/加入计入 `double_removals` / `double_additions`；最终活动集与 flat 选择规则**逐 ID 比对**，
不一致数计入 `substitute_mismatches`。`valid ⇔ hole_leaves == 0 && double_removals + double_additions == 0
&& substitute_mismatches == 0`。首个违规以「静态说明 + 下标」形式记录（运行时不格式化字符串）。

**`ClusterCutStats` 扩展**（新增字段，既有 5 个字段语义不变）：
`tri_leaf`（全叶三角形数）、`tri_lowest`（全 terminal 组成员三角形数）、`closure_flips`、
`hole_leaves`、`double_removals`、`double_additions`、`duplicate_leaves`（后两项之和）、
`substitute_mismatches`、`valid`、`first_violation` / `violation_index`。
统一阈值路径同样填充这些字段（`closure_flips` 必为 0），因此 §6.23 的阈值阶梯可以在运行时侧复核。

**`ClusterWorkItem.view_error_scale` 的定点编码**（GPU 侧唯一读入的屏幕缩放项）：

```
view_error_scale = round(|proj11| * viewport_height * 0.5 * 65536)   // 16.16 定点
```

* 上限饱和到 `0xFFFFFFFF`，下溢到 0；`EncodeViewErrorScale` 返回是否发生钳位，调用方必须记录。
* GPU 用同一 `px` 与逐组 `error*s`、`radius*s`、`dist` 做判定；`s` 在 C 阶段是 per-geometry
  统一缩放（`scale` 字段），per-instance 世界缩放在 §4.2f（W5）接入。
* 正交相机必须置 `kClusterWorkItemFlagOrtho = 1 << 1`（新增位，§4.2a 的「未知 flags 位拒绝」已覆盖），
  GPU 读到该位才走无分母分支；`bit0` 仍是 `kClusterWorkItemFlagHasLod`。

**push 常量预算**：C3b-2 是 56B（6×u64 + 2×u32）。W3 增加相机参数后不得超过 128B 的 push 上限，
实际布局见 §4.2f 的表（104B）；超出即改为 uniform buffer，不得静默截断字段。

### 4.2f C3-2：GPU 相机 cut 的三个核与数据面（2026-12-03，W3 判据真源）

阶段 C 的 GPU 路径拆成**三个 compute 核**（同一条命令缓冲内顺序派发，核之间插
`VkMemoryBarrier2`：`COMPUTE_SHADER` 写 → 下一核读；W6 把 barrier 与帧槽生命周期做成显式清单）：

| 核 | 文件 | local_size | dispatch | 读 | 写 |
|---|---|---|---|---|---|
| NF | `module/cluster/cluster_group_nf.comp` | `(64,1,1)` | `(ceil(group_count/64), work_item_count, 1)` | work item、group 表、push 的相机量 | `nf` |
| 闭包 | `module/cluster/cluster_closure.comp` | `(1,1,1)` | `(work_item_count,1,1)` | meta 表、`nf` | `nf`、`diag` |
| cut | `module/cluster/cluster_cut.comp` | `(64,1,1)` | `(ceil(cluster_count/64), work_item_count, 1)` | work item、meta、group、`nf` | `selected`、`header` |

**push block（三个核共用同一布局，104B = 8×u64 + 10×u32；`GL_EXT_scalar_block_layout`）**：

| 偏移 | 字段 | 语义 |
|---|---|---|
| 0 | `addr_work_item` | ClusterWorkItem 池首行（行号 = `gl_GlobalInvocationID.y`） |
| 8 | `addr_meta` | ClusterMetaPool 基址 |
| 16 | `addr_group` | ClusterGroupPool 基址 |
| 24 | `addr_descriptor` | ClusterDescriptorPool 基址（cut 暂未读，留作三角形统计） |
| 32 | `addr_selected` | Selected 表 |
| 40 | `addr_header` | ClusterSelectionHeader（单行） |
| 48 | `addr_nf` | NF 表（`uint32` × `work_item_count * nf_stride`） |
| 56 | `addr_diag` | 闭包诊断表（`uint32` × 4）：`[0]=closure_flips`、`[1]=invalid_balls`、`[2]=组号越界/步长不足/未收敛`、`[3]=保留（恒 0）` |
| 64 | `threshold_bits` | float 位模式，**一字段两用**：mode0 = 世界误差阈值 T；mode1 = 目标像素误差 |
| 68 | `selected_capacity` | Selected 表容量 |
| 72 | `mode_flags` | bit0：0=统一阈值（冻结基线）、1=相机；bit1 及以上保留（必须为 0） |
| 76 | `work_item_count` | 本次派发的 work item 行数 |
| 80 | `nf_stride` | NF 表每组步长（= 本批 `max(group_count)`） |
| 84 | `near_plane_bits` | mode1 的近裁剪面距离 |
| 88 | `eye_x_bits` | 世界空间视点 x |
| 92 | `eye_y_bits` | 世界空间视点 y |
| 96 | `eye_z_bits` | 世界空间视点 z |
| 100 | `view_scale_bits` | mode1 的 C 阶段 per-geometry 一致缩放 `s`（W5 改为逐实例 L2W 列长） |

C++ 侧对应 `ClusterCutPushConstants`（`static_assert(sizeof == 104)`）。字段顺序与类型必须逐字一致，
新增/调整字段先改本节再改两侧代码。u32 个数刻意取**偶数**：`8×u64 + 奇数个 u32` 会让 C++ 结构体
尾部补 4B（`sizeof` 变成 112），与 `GL_EXT_scalar_block_layout` 的无填充布局不一致，因此把
`pixel_threshold` 与 mode0 的 `threshold` 合并成同一个 `threshold_bits`（两者都是 float 位模式）。

**NF 表**：`nf[wi * nf_stride + g_local]`，`g_local` 是**局部**组下标（`0 ≤ g_local < wi.group_count`），
与 `ClusterMetaRow.owner_group / refined_group` 同一口径；值只允许 `0/1`。
组访问一律写成 `groups.rows[wi.group_first + g_local]`（探针阶段基址为 0，W4 换成共享池非零基址）。
判定与 §4.2e 逐式同构，唯一差别是 GPU 用 `float` 中间量、`px` 从 `wi.view_error_scale` 解码
（`float(encoded) / 65536.0`，16.16 ⇒ 该除法逐位精确），CPU 参考用 `double`。

* 正交分支**只**由 `ClusterWorkItem.flags` 的 `kClusterWorkItemFlagOrtho` 决定（`mode_flags.bit1` 保留且必须为 0），
  CPU oracle 的 `params.ortho` 必须与该行位一致；运行时入口在派发前按相机参数覆写该行并校验一致性。
* 三个核共享的 push block、NF/诊断表引用与逐组判定式集中在手写模块
  `ShaderLibrary/module/cluster/cluster_cut_common.glsl`（判定式**单一真源**，禁止在各核内复制一份）。

* `terminal` 位与近裁剪守卫的短路顺序、`nf` 的语义完全照 §4.2e。
* 误差球字段非有限/为负：CPU 侧是**硬错误**（整次 cut 作废）；GPU 无法回报布尔，
  因此约定「置 `nf=1`（只可能多细化，不会造空洞）并累加 `diag[1]`」。
  运行时入口必须在派发前先跑 CPU 判定，CPU 失败就不派发；`diag[1] != 0` 视为实现缺陷。
* **可比性门槛**：GPU(float) 与 CPU(double) 只在判定余量足够大时才保证同一结果。
  `ClusterCameraDecisionMargin()` 返回所有参与数值比较的组里最小的
  `|pixel − thr| / max(|pixel|, |thr|, 1)`（被 terminal/近裁剪强制的组不参与，余量为无穷）。
  对拍用例要求该余量 `≥ 1e-4`；低于门槛说明用例落在浮点判界上，属**用例无效**，
  不得靠放宽成“允许少数不一致”来通过。

**闭包核**：每个 work item 一个 invocation，单线程在该 item 的 cluster 段上做**工作表式不动点迭代**
（`nf[refined]` 为真而 `nf[owner]` 为假 ⇒ 置真并计入 `diag[0]`），直到一轮无变化。
它按 §4.2e 的单调算子性质收敛到与 CPU（顺序无关的工作表法）同一最小不动点，
`diag[0]` 必须与 CPU 的 `closure_flips` 相等。统一阈值模式下 `nf` 天然单调 ⇒ `diag[0] == 0`。
注释标明：**C 阶段是单线程闭包，阶段 D 由自顶向下层次遍历替换**。

**cut 核**：`mode_flags.bit0 == 0` 时代码路径与 C3b-2 **逐位不变**（同一判据、同一原子占位与溢出语义），
只是 work item 行号从固定 `rows[0]` 改为 `rows[gl_GlobalInvocationID.y]`（单 work item 时等价），
且 group 查找加上 `wi.group_first`（基址 0 时等价）。`bit0 == 1` 时把
`groups[g].error > T` 换成 `nf[g]`（`owner` 与 `refined` 各查一次），其余选择规则不变：
`selected(x) ⇔ nf[owner(x)] ∧ (refined(x) == none ∨ ¬nf[refined(x)])`。

> **哨兵值先于越界判定**：`refined_group == kClusterGroupNone`（`0xFFFFFFFF`）是合法哨兵，
> 必须先排除再做 `>= wi.group_count` 的越界检查。叶子 cluster 的 `refined_group` 正是该哨兵，
> 若把它当越界丢弃，最细档（选中集合恰好全是叶子）会整批选空——实测 `gpu=0 / cpu=10950`。

**验收口径**：统一阈值 5 档输出必须与 §4.2d 基线逐字相同（计数、三角形、`equal/missing/extra/desc`）；
相机用例（far / near / ortho）逐档 `equal=1 missing=0 extra=0 desc=0`，
且 `diag[0] == CPU.closure_flips`、`diag[1] == 0`、`diag[2] == 0`。
**闭包 flips>0 不在真实资产验收范围内**：离线构建的累积误差沿链单调，像素判据（§4.2e）因此天然单调，
探针在 8 档视点距离 × 正交/透视 × 5 个像素分位共 50 组候选上扫描，`closure_flips` 恒为 0；
补真分支由 §4.2e 的合成单元测试（`flips == 1` 用例）覆盖，GPU 侧的注入验证并入后续的
容量/异常注入验收（§4.2g 起的小节）。

#### 4.2f+ 共享池非零基址与两 Geometry 批次（C3-3，W4）

探针不再自带私有 meta/group 副本：`ClusterCutProbe::SetPoolSource` 接收两个 Geometry 在**全局共享池**
里的区间，三个核按 `wi.cluster_first / wi.group_first / wi.descriptor_first` 的绝对行号寻址，
WorkItem 一律由 `BuildClusterWorkItem` 依 `Geometry::GetCluster*Offset()`（本项新增的公有 getter）生成。

* **真实上传偏移**（参考资产，同一份资产加载两次 ⇒ 两个独立 `Geometry` 对象）：
  `A geometry_id=1 meta=0+25161 group=0+748 descriptor=0`，`B geometry_id=2 meta=25161+25161
  group=748+748 descriptor=25161`。A 的 meta 基址 0 是首个申请者的合法行号（`ActiveRowPool` 从
  历史最大 ID 起分配），只有 `geometry_id == 0` 才是"未上传"哨兵；B 的三个基址全非零，
  且两两区间不相交（示例内断言）。
* **可写状态仍是探针私有**：`selected` / `header` / `nf` / `diag` 由探针独占（CPUVisible + BDA），
  NF 条带按 **work-item 下标**索引（`wi_index * nf_stride`）；一次 dispatch 固定一个相机 + 一个阈值。
* **串扰自证**：每条批次打印 `total / part0 / part1 / foreign / dup / diag`，要求逐档 `part_k` 等于
  该 Geometry 单独运行时的计数（统一阈值 5 档 + 相机 5 例全等）、`foreign=0`（无越出自身区间的行）、
  `dup=0`（`(instance_row, part_row, cluster_index)` 唯一）、`diag[0]==Σ closure_flips` 且
  `diag[1]==diag[2]==0`、`overflow_flags==0`、`Σpart == total`。越界 WorkItem
  （`group_first == 池容量`）在 dispatch **之前**被拒。
* **上传时序**：池行是 staged buffer，`AcquireRun/CommitRun` 只标脏，真正 `CopyToDevice` 由每帧
  `RenderBufferUploadSystem::Update` 完成 ⇒ 探针必须在 `EnsureMeshDrawParams` 之后至少第 2 帧才
  dispatch（示例用 `pool_set_frame + 2` 门槛）。搬运没跟上只会表现为 GPU 与 CPU 参考不等，判据自证。
* **Meshlet 明细池预算上调**（唯一的引擎侧改动）：`RegisterMeshDrawParams` 的申请量是 **meshlet 级**
  而非 cluster 级——参考资产单份就要 `MeshletVertexRow 1,585,867` 行 / `MeshletTriangleRow 2,065,796` 行
  （10950 个 meshlet，均值 ≈145 顶点行、≈189 三角形行/meshlet），原 `1,048,576` 行/池连一份都放不下，
  这正是 §4.2 的 C1 全量表此前只能用零基址私有副本验证的原因。按"调表不改结构"把
  `MeshletVertexPool → 4,194,304` 行（16 MB）、`MeshletTrianglePool → 8,388,608` 行（32 MB），
  可容纳两份参考资产（`3,171,734` / `4,131,592` 行）；`TestGPUModelTemplate` 的源文本令牌门同步更新。
  其余池未改（`ClusterMemberPool` 1,048,576 行实测未溢出）。
* **顺手补上 C1 漏钉的断言**：`TestRowLayout` 仍写 `sizeof(GlobalAddresses) != 120`，而 C1
  （`be4addd85`）加入 6 个 cluster 池地址后结构已是 168B —— 该测试自此就是红的（早于本阶段）。
  改为钉 `168` 并逐字段钉住 `addr_cluster_*_pool @112/120/128/136/144/152`、`addr_viewport @160`，
  与 `kGlobalAddressesSlotStride = 192`（W5 仅剩 24B 余量）同口径。

### 4.1 阶段 B 的运行时发布策略（B6 决定）

`src/Scene/geo/GeometryLoader.cpp::ReadClusterData` 读取 Geometry v5 的 GPU-Native Standard / DGF 数据段并整段直达行数组，
不做逐字段转换、偏移重定位或三角形排序；快速安全门见 §3.6，离线全量校验由 GLTFConvert 承担。

| 目标 | 内容 |
|------|------|
| `MeshletGeometryData::descriptors` / `bounds` | v4 不再单独填充；叶即 `clusters.descriptors` / `clusters.bounds` 的 `[0, leaf_count)` 前缀 |
| `MeshletGeometryData::vertices` / `triangles` | 全量 cluster 顶点映射池 / 打包三角形池 |
| `MeshletGeometryData::clusters`（`ClusterGeometryData`） | 完整 DAG（`metas`、`descriptors`、`bounds`、`groups`、`members`、合成的 `leaf_ids[k].cluster_index=k`、`max_depth`）；`UploadClusterTables` 直接整段上传 |

* `ModelPartRow.meshlet_count` / `Geometry::GetMeshletCount()` 仍是叶 cluster 数；`GetMeshletOffset()` 已指 `ClusterDescriptorPool` 偏移（叶恒从 0 开始）。
* **主渲染动态选级**：`entity_gpu_cull.glsl` 按实际 `instance_row` 发射稀疏 Meshlet 工作项，并仅将具有粗层的实例追加到紧密候选表。`ClusterLodSelection` 在同一个 graphics command buffer 中接续 NF → 单调闭包 → 稳定 Cluster ID 压紧，再更新每桶的 Task X 组数；Y 实例数、桶归属与实例行基址保持不变。生产路径不调用自提交/等待的探针，也不将所有 LOD 层直接叠画。
* `MeshletWorkItem.meshlet_first` 始终为该几何的 descriptor 基址；`meshlet_flags.ClusterSelection` 置位时，`meshlet_count` 是选中数，Task/Mesh 将 ordinal 经实例的紧密 ID 表映射到 `descriptor_first + cluster_id`。payload 仍传 ordinal；bounds、descriptor、meta 和 DGF 块仍按稳定 Cluster ID 对齐。
* 像素误差预算为 1，复用 `cluster_cut_common.glsl::ClusterGroupNeedsFinerL2W` 的仿射变换、近裁剪守卫和闭包判据。每世界的 Early/Late scratch 各按 8 帧槽隔离；每相位每槽 40,960 个候选、1,048,576 个数据 word，合计约 69 MiB scratch。只清 64B header，不逐帧清空整个数据竞技场。候选表不得用稀疏工作项的 count 当作线性行上限。
* 容量溢出、非法数据或闭包未收敛时，该相位全部 Meshlet 桶的 X 组数清零，不绘制半份 cut；64B 统计异步复制到 host-visible 帧槽，在该槽完成后复用前显式报错。生产录制不提交独立队列、不增加 CPU fence 等待。阴影、无粗层几何、CullIdentity 与剔除诊断记录保持原来的叶路径。
* `LoadModel` 的 `LS_LOD_TRACE=1` 显式同步采样帧并输出生产统计；`LS_LOD_PARITY=1` 同时启用统计，额外读取实际 GPU 候选、L2W 与几何池，使用独立 CPU `BuildClusterCameraCut` 审计覆盖和逐 ID 集合相等。TwoPhase 模式分别采样 Early/Late；候选数为零的相位不算非空选级验收。两者均非生产热路径；仅退出码正常或场景 Ready 不算选级验收。
* `VKGeometry` 上传 7 段后回收 `vertices`/`triangles` 与旧独立数组 CPU 副本，`clusters` 元数据仍可供 CPU 参考路径读取。
* 加载器只接受当前 Geometry v5（Standard / DGF）；旧版本文件拒绝并需用新版 GLTFConvert 重新转换。
* 同步与异步路径共享同一快速安全门；全量对拍/排序只作为显式诊断或离线门禁。
* **内置/程序化几何**：`GeometryCreater` 调用 `BuildMeshletGeometryData` 时不再写旧独立 `descriptors/bounds`，而是产出同一 v5 行布局的叶 DAG（Standard 模式）（`cluster_count = group_count = member_total = leaf_count = meshlet 数`，每个 meshlet 一个 depth=0 的 terminal group，`refined_group = kClusterGroupNone`，`vertex/triangle/bounds` 均为几何内 0 基局部偏移），经同一 `SetMeshletData` → `RegisterMeshDrawParams` 7 池上传与相对寻址绘制。

### 4.2g C3-4：工作项生成核与逐实例 LocalToWorld（2026-12-03，W5 判据真源）

两件互相咬合的事：**候选 → 工作项**的压实（`ClusterWorkItemGen`）与**逐实例世界变换**
（LocalToWorld，下称 L2W）接入判定式。两者的硬约束都是「`mode_flags` 对应位为 0 时，
§4.2f 的三核与 §4.2e 的 CPU 参考逐位不变」。

**新增只读池 `ClusterGeometryBasePool`（一号双表）**

| 项 | 口径 |
|---|---|
| 行类型 | `ClusterGeometryBaseRow`（`ClusterRows.h`，64B = 16×u32，`alignas(16)`，逐字段 `static_assert` 钉偏移） |
| 索引 | **行号 = `geometry_id`**，与 `MeshDrawParams` 同 ID 空间；本池**从不 `Acquire`**，只由 `Geometry::RegisterMeshDrawParams` 成对静态写入（`VKGeometry::RefreshClusterGeometryBaseRow`） |
| 内容 | 该几何几何明细池的 `cluster_first/count`、`group_first/count`、`descriptor_first`、`bounds_first`、`member_first/count`、`vertex_first`、`leaf_count`、`flags`、`triangle_first`、`dgf_first`（DGF 块池起始行，Standard 为 0）；`flags bit1 = DGF 几何` |
| 存在理由 | 各池表独立分配，一个几何拿到互不相干的基址；GPU 侧只有 `geometry_id`，必须一次查全。叶 cluster 固定位于 `ClusterDescriptorPool` / `ClusterBoundsPool` 的 `[0, leaf_count)`，已取消独立的 `MeshletDescriptorPool` / `MeshletBoundsPool` / `ClusterLeafIdPool` |
| 哨兵 | 行 0 恒为「无 DAG」；`kClusterGeometryBaseFlagHasDag = bit0`（= `cluster_count != 0`）；`kClusterGeometryBaseFlagDgf = bit1`（= `dgf_count != 0`） |
| 边界 | 只放**几何级只读资产数据**。`selected` / `header` / `nf` 等可写状态属世界/视图/帧槽，**禁止**进本表 |
| 地址 | `GlobalAddresses::addr_cluster_geometry_base_pool`（含 DGF 地址共 160B / `kGlobalAddressesSlotStride = 192`）；BufferGen 登记 `ClusterGeometryBaseRow → ClusterGeometryBaseData / ClusterGeometryBaseBufferRef`、`DgfBlockRow → DgfBlockData / DgfBlockBufferRef` |

**生成核 `cluster_work_item_gen.comp`（候选压实）**

* 输入是**只带身份**的候选行（`instance_row` / `part_row` / `geometry_id` / `entity_index` /
  `material_variant` / `view_error_scale` / Ortho 位），六个基址字段必须为 0；核按 `geometry_id`
  查基址表一次性搬入绝对基址与计数，`flags = kClusterWorkItemFlagHasLod | (候选 Ortho 位)`。
* 单核单 dispatch `(ceil(candidate_count/64),1,1)`，push 48B（4×u64 + 4×u32）。
* 计数缓冲与 `MeshletWorkItemCountRef` 同形状并扩展一位：`values = [count, overflow, capacity, rejected]`
  （`capacity` 由调用方预置、核内只读；入口校验该槽未被改写）。
* **三类非法计入 `rejected`**：候选自带基址、`geometry_id == 0` 或 `>= geometry_base_capacity`、
  `HasDag` 却 `cluster_count/group_count == 0`。**「几何没有 DAG」不算 rejected**，是正常跳过
  （该几何走 leaf-only 旧路径），既不发射也不计数。
* 溢出与 cut 核同口径：**先 `atomicAdd` 占位再判容量**，`slot >= capacity` 时计入 `overflow` 且不写行，
  但 `count` 仍按占位累加 ⇒ `overflow > 0` 表示整批作废（§4.2a）。
* 发射表由包装层用 `0xDEADBEEF` 整段预填充，回读后 `[count, capacity)` 必须仍是哨兵 ⇒ 可自证「没多写」。
* **发射顺序由 `atomicAdd` 抢占决定，同一 dispatch 内跨 invocation 无序** ⇒ 对拍必须按身份
  `(instance_row, part_row)` 配对逐字节比较，**禁止按行号对拍**（生产期同理：消费者不得依赖行序）。
* `ClusterWorkItemGen::BuildReference` 是同一规则的 CPU oracle（同序判定、同序累加），
  与核内差异仅在数据来源（宿主镜像 vs `ClusterGeometryBasePool` 的 GPU 行）。

**逐实例 L2W 接入判定式（`mode_flags.bit1`）**

* `ClusterCameraParams::l2w` 为列主序 16 double。非空时世界球心为 `M·(center,1)`，误差及半径
  乘线性 3×3 的 Frobenius 范数并增加 `8 * FLT_EPSILON` 舍入余量；为空使用统一缩放 `scale`。
* 先以线性部分最大绝对值归一化以避免平方溢出。矩阵必须全有限、最后一行严格为 `(0,0,0,1)`，
  归一化线性部分的行列式绝对值必须大于 `1e-7`。因此极端病态但可逆的变换也被拒绝；
  反射、非均匀缩放和剪切可用。无效输入不能发布可靠 cut。
* 核内寻址 `mats[l2w_base_row + wi.instance_row]`；`instance_row >= l2w_capacity` 或 `addr_l2w == 0`
  属调用非法 ⇒ 计入 `diag[2]` 并**保守置真**（只可能多细化，不会造空洞）。矩阵/球非法同样计入
  `diag[2]` / `diag[1]`。生产期 `l2w_base_row` 与 `l2w_row_capacity` 来自 `ModelExpansionArena`。
* push block 现为 **120B（9×u64 + 12×u32，标量布局）**，≤128B 上限；新增
  `addr_l2w` / `l2w_base_row` / `l2w_capacity` 三个字段。判定式仍只在
  `cluster_cut_common.glsl` 一份（`ClusterGroupNeedsFiner` 与 `ClusterGroupNeedsFinerL2W`
  共享 `ClusterGroupBallValid` + `ClusterNeedsFinerFromBall`，禁止各核复制）。
* 探针侧：`ClusterCutProbePool` 增 `l2w`（**`const float*`** 列主序表）/ `l2w_rows` / `l2w_base_row`；
  每 item 把 float 转成 double 上传为 item 级矩阵。**批次级 `camera.l2w` 被拒**——矩阵只能来自探针
  上传的表，逐 item 定址，容量 = `l2w_rows - l2w_base_row`。

**W5 实机验收（2026-12-03，AMD RX 6700 XT / Vulkan 1.4，`ClusterCutProbe`）**

```
[CUTPROBE] gen: base gid=1 addr=13048479744 cap=16384 cluster=0+25161 group=0+748 desc=0
[CUTPROBE] gen-clean  cap=6 count=4/4 overflow=0/0 rejected=0/0 mismatch=0 dirty_tail=0
[CUTPROBE] gen-reject cap=8 count=4/4 overflow=0/0 rejected=2/2 mismatch=0 dirty_tail=0
[CUTPROBE] gen-ovf    cap=2 count=4/4 overflow=2/2 rejected=0/0 mismatch=0 dirty_tail=0
[CUTPROBE] l2w-inst   ok=1 equal=1 total=21022 n0=7070 n1=1006 n2=10950 n3=1996 foreign=0 dup=0 diag=0 ovf=0 margin=1.884e-04
[CUTPROBE] l2w-swap   ok=1 equal=1 total=21022 n0=1006 n1=7070 n2=10950 n3=1996 foreign=0 dup=0 diag=0 ovf=0 margin=1.884e-04
[CUTPROBE] PASS（5 档阈值，GPU 与 CPU 逐 ID 相等且三角形数单调不增）
```

* 生成核三个子用例：`clean`（4 候选 / 容量 6）、`reject`（6 候选，中间插入「自带基址」与
  「`geometry_id` 越界」各一条 ⇒ `rejected=2`，且四个合法行内容与 `clean` 按身份逐字节相同）、
  `ovf`（容量 2 ⇒ `count=4 overflow=2`、只写 2 行、尾行仍是哨兵）。GPU 与 CPU oracle 的
  `count/overflow/rejected/capacity/overflowed` 及发射行全部相等（按身份配对）。
* L2W 用例把基址表前 3 行填成**诱饵**（缩放 1024 的显著不同矩阵），实例行从 `l2w_base_row = 3` 起：
  漏加基行必然读到诱饵矩阵 ⇒ 命中数立刻偏离，可自证基址参与寻址。4 个实例深度
  `{8,12,16,24}×bound`、缩放 `{1,0.5,3,1.5}`、各带不同 yaw/pitch（绕 X·Z，使旋转换动到相机距离），
  第 3 例额外置 Ortho 位（证明正交位逐项而非逐项批级生效）。
* 两项**自检**：`distinct=4`（四个实例命中数互不相同 ⇒ 逐实例矩阵真的生效，而非共用一份）；
  `l2w-swap` 交换前两行的矩阵后命中数随之互换（`n0`/`n1` 对调）⇒ 结果跟随行内容而非行号。
* `margin=1.884e-04 ≥ 1e-4`（§4.2f 可比性门槛）；`foreign/dup/diag/ovf` 全 0；
  且 §4.2f+ 的 W1–W4 基线（统一阈值 5 档、两 Geometry 批次、相机 5 例、闭包 50 组扫描）
  **逐字不变**——L2W 表在旧用例里保持 `nullptr`，未改变任何既有判定路径。

### 4.2h C3-5：容量上界、溢出作废、链式提交与帧槽生命周期（2026-12-03，W6 判据真源）

W6 把 §4.2g 的生成核与 §4.2f 的三核**接成一次真实提交**：`gen → barrier → NF → 闭包 → cut → 回读`
全部录进同一条命令缓冲。接起来之后暴露出两类必须写死口径的问题：**上游容量从哪来**（提交前拿不到
存活行数）与**在飞帧之间谁写哪块内存**。

**历史 W6 push block 为 128B（10×u64 + 12×u32，标量布局）——已到上限**

阶段 C 生产接线开始后，将这一字段集合迁到按批次持有的只读参数缓冲，三核 push
只传参数缓冲设备地址。缓冲必须在提交完成前保持不变并存活；它不是全局共享资产。
本节其余 128B 描述记录 W6 历史实测，不能作为新参数通道的当前布局。

新增 `addr_wi_count`（第 10 个 u64，偏移 72）指向发射计数表。完整字段序：
`addr_work_item, addr_meta, addr_group, addr_descriptor, addr_selected, addr_header, addr_nf,
addr_diag, addr_l2w, addr_wi_count | threshold_bits, selected_capacity, mode_flags,
work_item_count, nf_stride, near_plane_bits, eye_x_bits, eye_y_bits, eye_z_bits,
view_scale_bits, l2w_base_row, l2w_capacity`。

* 128B **恰好等于 `maxPushConstantSize` 的规范下限**（Vulkan 只保证 ≥128B）⇒ **零余量**：
  此后任何新增 push 字段都会在合规下限设备上非法。当前三核已改为以 8B push
  传入 `ClusterCutParams` 参数缓冲地址；该缓冲按批次持有，不属于 `GlobalAddresses`。
* W6 的 C++ `ClusterCutPushConstants` 与 GLSL `ClusterCutPush` 曾逐字段同序；
  当前字段以 `ClusterCutParams` 及 BufferGen 派生 GLSL 为准。

**当前参数与发布边界**

`ClusterCutParams` 保存三核所需的十个地址、原有标量以及相机前向（`forward_x/y/z_bits`）；
完整布局与字段偏移以 `inc/hgl/scene/ssbo/ClusterCutParams.h` 为唯一真源
（当前 144B、`alignas(16)`，由 BufferGen 生成 `ClusterCutParamsBufferRef`）。宿主按提交绑定
16B 对齐地址；探针的缓冲在 fence 完成后才释放；生产世界/视图/帧槽所有权、资源代际和
GPU finalize 尚未接入。

生产批次必须从待处理转换为有效或无效：所有段成功且计数、容量、诊断和资源身份
校验通过才发布有效结果；任一失败均作废整批。空候选是有效空结果。该状态必须由
GPU 消费方检查，不能依赖 CPU 回读来阻止越界或消费部分结果。现有
`ClusterSelectionHeader` 的 CPU 侧 Ready 语义及探针回读不能冒充生产 finalize。

批次身份由所属世界、视图、帧槽及该槽内批次共同限定；参数缓冲和其指向的可写区
不得跨在途批次别名。相机及 L2W 取同一帧快照，几何资产地址有效至最后一次提交
完成。`ClusterWorkItem.cluster_first/group_first/descriptor_first` 是各池绝对
行，`owner_group/refined_group` 仍是 Geometry-local ID，selected 的
`descriptor_row` 是绝对行。实际资源 generation、帧槽 fence 与分段结果由后续
生产接线落实，不能依靠批次身份本身推断这些资源仍然有效。

**C4 生产提交与所有权契约（C4-A 已实现；C4-B/C 未完成，生产接线硬门禁）**

> C4-A 实现落点：`inc/hgl/vk/VKSubmissionToken.h`、`DeviceQueue::Submit(..., GpuSubmissionToken*)`、
> `Is/WaitSubmissionComplete(token)`、`IRenderTarget::PublishQueueSubmission/GetLastQueueSubmission`。
> C4-B 契约层落点：`inc/hgl/ecs/support/cull/ClusterSelectionSlot.h`（状态机、容量上界、派发网格、
> `ApplyFinalize`）。它不拥有 queue/cmd/context/registry/Geometry；三核录制与 `WorldRenderRunner` 接线仍未实现。

C4 解决的是“探针已完成一次 GPU 对拍”到“生产渲染可以长期持有共享资源”的边界，不能通过继续扩展
`ClusterCutProbe` 的私有队列证明。合同拆为：

1. **提交凭据。** queue submit 成功时必须原子返回/发布 `GpuSubmissionToken`，至少包含 queue instance、
   device generation、submit serial、fence index 和 submitted flag。token 在 submit 成功瞬间生成，不得在
   `RenderTarget::Submit()` 返回后重新调用 `GetQueue()` 组装。
2. **RenderTarget 发布。** `IRenderTarget` 保存最近一次真实 queue-submit token。present 失败、窗口重建或
   `current_slot` 前进不能改写该成功 token；`LastQueueSubmitStatus == Submitted` 必须与 token 有效同时成立。
3. **外部提交。** 生产选择器只录制既有 command buffer；不得创建生产 queue、submit 生产 command buffer、
   reset 生产 command buffer 或删除外部同步对象。探针 private queue 只适用于 probe。
4. **槽绑定。** 选择槽状态为 `Idle -> Prepared -> Recording -> Recorded -> Submitted -> Complete`；
   `Submitted` 只能由同一 token 退役。token 未完成时禁止覆盖、扩容和释放该槽候选/计数/NF/selected/params。
5. **失败语义。** submit 失败、录制失败、overflow、candidate rejected、capacity mismatch 或 GPU diag 非零
   均使整批 Invalid；不发布部分 selected，不自动重试。空候选是有效空批。
6. **完成判定。** CPU 回读只能用于诊断。生产 finalize 必须由 GPU 可见状态或提交方在受控时点发布，
   且消费者必须检查；探针回读 header 的 `Ready` 不能冒充生产同步。
7. **队列域。** token 只证明其 queue 提交对应的 fence 完成；多 queue 消费者必须各自保存依赖 token，
   不能用 world serial、swapchain frame index 或另一 queue 的完成代替。
8. **设备终态。** 有限 timeout 只表示尚未完成或硬错误两种状态；device lost 必须转入不可恢复终态，
   由上层停止生产、quiesce 或执行一次性销毁，不能继续轮询 token。

`ClusterSelectionSlot` 的 CPU `ApplyFinalize` 只能在 token 退役后的 `Complete` 调用；
`header.work_item_count` 是实际发射行数，可以小于派发容量，但不得超过容量。生产路径仍须负责将
GPU 计数正确发布到 header；当前契约层本身不实现该发布。在途批次变为 `Invalid` 时保留 token，
必须通过原队列 `TryRetire` 后才能 `ResetInvalid`；未提交但已录制的批次须先由命令缓冲所有者丢弃
相关录制命令。重置不会自动重试。

**Geometry/共享行退休顺序**

当前 Geometry 设备级资源跨世界共享，C4 首版没有运行时单资产卸载能力。生产选择启用期间禁止热替换已发布
Geometry；正常关闭必须在 `geometry_asset_registry_.Clear()` 之前完成设备 quiesce。若 future hot-unload
实现，以下动作必须作为一个退休事务：

```text
停止新 candidate 引用
    -> 收集所有相关 queue token
    -> 全部 token Complete
    -> 清空 ClusterGeometryBaseRow
    -> 释放 Cluster/Meshlet pool ranges
    -> 最后释放 MeshDrawParams geometry ID
```

只延迟 range、立即清 base row 或 ID 不合法。generation 只防止新候选错配，不能保护 GPU 已解出的 BDA，
也不能替代 token 完成证明。`VK_ERROR_DEVICE_LOST` 可视为设备已不再执行工作并进入一次性清理；其它
`WaitIdle` 失败必须停止释放共享 registry 并报告错误。

**探针与生产隔离**

以下机制只可作为有限帧 probe，不是生产实现：

- `ClusterWorkItemGen::StreamRun` 自建 queue
- `owned_queue` / 自有提交的 timeout 保留
- 探针重置自己的 command buffer
- 探针 `WaitPending`

生产实现不得依赖这些 API 的所有权语义。C4 放行需同时覆盖 swapchain/offscreen token、真实
`WorldRenderRunner` command buffer、关闭顺序和有限帧回归；只有 submit 后再次采样 `GetQueue()` 或只跑
private probe queue 的结果不得标记 C4 通过。

**发射计数门控 `ClusterWorkItemLive()`（三核共用）**

链式模式下 `pc.work_item_count` 是**派发上界**（= 申请容量），真实存活行数只有 GPU 自己知道。
发射表用 `0xDEADBEEF` 预填充，未写行若被当作工作项消费，会拿 `0xDEADBEEF` 当基址越界读池表。
三核的提前退出因此统一成同一个内联判定（`cluster_cut_common.glsl` 唯一一份）：

* `ClusterWiCountRef` = `[count, overflow, capacity, rejected]`（与 `MeshletWorkItemCountRef`
  同形状；`addr_wi_count == 0` 时后三位无意义）。
* 存活 ⇔ `wi_index < count`；**`addr_wi_count == 0` ⇒ 门控关闭**，存活 ⇔ `wi_index < pc.work_item_count`。
* NF / 闭包 / cut **共用同一判定**，禁止各写一份：三者对「哪些行有效」一旦分歧，就会出现
  cut 写了 `selected` 而 NF 没建对应区间，等价于静默漏检（正是本节要封死的错误）。
* 门控关闭路径必须与 §4.2f/§4.2g 的宿主直喂路径**逐位相同**：`pc{}` 零初始化天然给出
  `addr_wi_count = 0`，既有 40 帧基线数值一字不变（实测见下）。

**容量上界：谁来算、算不出怎么办**

链式模式提交前拿不到存活行数，上游容量一律按**最坏情况**申请（`ClusterWorkItemGen` 的静态式）：

| 量 | 上界 | 越界处理 |
|---|---|---|
| `selected` 行 | `work_item_capacity × max(cluster_count)` | `WorstCaseSelectedCapacity()` 返回 `false` ⇒ 拒绝提交 |
| `nf` 字 | `WorstCaseNfWords(capacity, max_group_count)` | 同上 |
| 派发网格 | `x = ceil(max_count/64)`、`y = 容量`，均 ≤ `limits.maxComputeWorkGroupCount[0]/[1]` | 提交前 `fail` |

* 两个 `WorstCase*` 用 uint64 累乘，**回绕或结果 > `0xFFFFFFFF` 一律返回 `false`**；任一操作数为 0
  ⇒ 返回 `true` 且输出 0（空批次合法）。池容量与 NF 字数都是 u32 语义，故约束是 **u32 上限**而非
  64 位回绕，单测三类（回绕 / 超 u32 / 零操作数）都要覆盖。
* `maxComputeWorkGroupCount` 在 `VkPhysicalDeviceLimits` 里是裸数组 `uint32_t[3]`，取 `[0]`/`[1]`。
  超出时驱动**静默截断**成半批，因此必须在提交前核对，不能靠核内收敛兜底。
* 帧槽号与申请容量在 `StreamPrepare` **提交前**校验：`slot >= kStreamSlots`（= `HGL_FRAME_SLOT_TOTAL = 8`）
  或 `capacity == 0 || capacity > kMaxCandidates` ⇒ 直接拒绝，绝不产生「已提交但非法」。
* 探针链里 `selected_capacity` 取 `Σ 宿主侧 cluster_count`，这是**探针专用捷径**：发射行 ⊆ 手工工作项
  （按身份可证，§4.2g oracle 已验），故该和是真上界。生产路径**必须**用 `WorstCaseSelectedCapacity()`，
  不得照抄捷径。NF 无此捷径，链式模式按 `nf_stride × work_item_capacity` 申请（生产形态）。

**溢出：整批作废，但统计照回**

`count` 是**先 `atomicAdd` 占位再判容量**，故 `count` 可能 > `capacity`，宿主提交前无法预知。
链式回读后（fence 之后才有真值）：

* `gen_overflow != 0` **或** `gen_rejected != 0` ⇒ **整批作废**：`ok = false`、`equal = false`、
  给出错误文案；但各档命中数、`gen_*` 四项、分区和等**统计原样返回**，供上层判断「差多少、往哪补」。
* 作废是**故意保守**：被截断工作项的 NF 区间与 parent 回退都不完整，留下的是「少切一档」的可见缺口，
  若照常当成合法 cut 使用会破坏 §4.2a 的覆盖不变式（出现空洞）。
* 注入溢出的用例（容量 3、候选 4）实测 `n3 = 0`、`total` 比满容量少 1996（正是被丢那项的命中数），
  而 `foreign/dup` 仍为 0、分区和 == GPU 总数 ⇒ 作废判定靠的是 `gen_overflow`，不是靠结果异常兜底。

**帧槽生命周期**

* 每个 `StreamSlot` 自带**候选表 / 发射表 / 发射计数表 / 命令缓冲**，共 `kStreamSlots` 份，
  `slot = frame_index % kStreamSlots` ⇒ 一帧的写域只有本槽那一份，在飞帧之间互不串写。
* 这些缓冲**按槽常驻**（`StreamPrepare` 建、`StreamRelease` 全量销毁），**禁止挂进 `GlobalAddresses`**：
  可写状态进 192B 全局槽会破坏 §4.2g 的「基址表只放几何级只读资产」边界，且当前只剩 16B 余量。
* `StreamRecord` 只录核与 barrier，回读由 `StreamReadback` 在 fence 之后执行；同一槽连续两次
  `StreamPrepare` 复用缓冲并重置计数表，不会残留上一帧的 `count`。
* 跨槽自证：相邻两帧用不同容量/候选数各跑一次 `StreamRun`，逐槽回读后要求「各自 `count` == 自身
  候选数」且读不到对方帧槽的内容（实测 `串槽=0`）。

**真实硬件证据（AMD Radeon RX 6700 XT / Vulkan 1.4，`CUTPROBE_FRAMES=40`，打印顺序
`gen=count/overflow/rejected/capacity`）**

```
[CUTPROBE] chain-exact ok=1 equal=1 total=21022 n0=7070 n1=1006 n2=10950 n3=1996 gen=4/0/0/4 foreign=0 dup=0 diag=0 err=-
[CUTPROBE] chain-spare ok=1 equal=1 total=21022 n0=7070 n1=1006 n2=10950 n3=1996 gen=4/0/0/6 foreign=0 dup=0 diag=0 err=-
[CUTPROBE] chain-ovf   ok=0 equal=0 total=19026 n0=7070 n1=1006 n2=10950 n3=0   gen=4/1/0/3 foreign=0 dup=0 diag=0 err=生成链容量不足/候选非法，整批作废
[CUTPROBE] chain-neg: 越界帧槽/容量提交前拒绝 ok（帧槽号超出 HGL_FRAME_SLOT_TOTAL / 发射表容量非法）
[CUTPROBE] slot: A(4/4 cap=4) B(4 cap=5) 串槽=0
```

* `chain-exact`（容量 == 候选数，无哨兵行）：链式结果与 §4.2g 宿主直喂路径**逐工作项命中数相等**。
* `chain-spare`（容量 6 > 存活 4）：两行哨兵被门控跳过 ⇒ 与 exact 档完全一致，这是门控生效的正面证据。
* **负对照**（一次性改动，未提交）：把 `addr_wi_count` 置 0 后同一条链立即变成
  `chain-spare ok=0 … diag=1538 err=GPU 报出非法误差球或越界索引`（exact 档仍过，因无哨兵行）
  ⇒ 哨兵行确被消费，门控不是装饰；随后已还原并复跑全绿。
* `chain-ovf` 的 `equal=0` 而 `foreign/dup/diag` 全 0：说明**光看结果自洽性抓不到溢出**，必须由
  `gen_overflow` 显式作废。
* 同一轮里 §4.2f+/§4.2g 的 W1–W5 基线（5 档阈值、相机 5 例、`l2w inst/swap`、`gen-clean/reject/ovf`）
  数值逐字不变，`done frames=40` 正常收尾。

### 4.2i C4 收口：运行时 §6.23 阈值矩阵实测（2026-12-03，判据真源是 §6.23 第 23 条）

`ClusterCutProbe::RunThresholdMatrixCase`（`example/Geometry/ClusterCutProbe/ClusterCutProbe.cpp`）在
`RunProbeOnce` 内于 `RunCameraProbeOnce` 之后执行一次（`probe_done_` 门控），把 §6.23 第 23 条的阈值集合
原样搬到真机：阈值与 `depth_err` / `emax` **全部由运行时表独立重算**，不读离线统计，也不与
`src/Tools/GLTFConvert/lod/ClusterLodOracle.cpp` 共用代码。逐档断言与 §6.23 一致（`equal` 且
`missing/extra/descriptor_mismatch=0`、`cpu_valid` 且 `hole_leaves/duplicate_leaves/substitute_mismatches=0`、
`closure_flips=0`、`tri_leaf >= tri >= tri_lowest`、`tri` 随 `T` 单调不增），另加两条矩阵自身的有效性判据：
**至少一次严格下降**（`strict > 0`，否则阈值集对该资产无判定力直接 FAIL）与 **`T == 0` 且无零误差组时恰为全叶集**。
输出行格式 `thr=<T> equal cpu gpu tri low leaf hole dup mism flips`。

**真实硬件证据（AMD Radeon RX 6700 XT / Vulkan 1.4，`nordic_forest_rock_small_xjijbgx_raw`，
cluster 25161 / group 748 / 叶 10950 / 深度 12，`CUTPROBE_FRAMES=40`）**

```
[CUTPROBE] 6.23 thr=0            equal=1 cpu=10950 gpu=10950 tri=999999 low=9204 leaf=999999 hole=0 dup=0 mism=0 flips=0
[CUTPROBE] 6.23 thr=19.719       equal=1 cpu=3618  gpu=3618  tri=291403 low=9204 leaf=999999 hole=0 dup=0 mism=0 flips=0
[CUTPROBE] 6.23 thr=19.7388      equal=1 cpu=3561  gpu=3561  tri=286617 low=9204 leaf=999999 hole=0 dup=0 mism=0 flips=0
[CUTPROBE] 6.23 thr=19.7585      equal=1 cpu=3561  gpu=3561  tri=286617 low=9204 leaf=999999 hole=0 dup=0 mism=0 flips=0
[CUTPROBE] 6.23 thr=29.5608      equal=1 cpu=1661  gpu=1661  tri=119349 low=9204 leaf=999999 hole=0 dup=0 mism=0 flips=0
[CUTPROBE] 6.23 thr=29.5904      equal=1 cpu=1616  gpu=1616  tri=115407 low=9204 leaf=999999 hole=0 dup=0 mism=0 flips=0
[CUTPROBE] 6.23 thr=29.62        equal=1 cpu=1616  gpu=1616  tri=115407 low=9204 leaf=999999 hole=0 dup=0 mism=0 flips=0
[CUTPROBE] 6.23 thr=37.4153      equal=1 cpu=1212  gpu=1212  tri=80521  low=9204 leaf=999999 hole=0 dup=0 mism=0 flips=0
[CUTPROBE] 6.23 thr=37.4528      equal=1 cpu=1108  gpu=1108  tri=71491  low=9204 leaf=999999 hole=0 dup=0 mism=0 flips=0
[CUTPROBE] 6.23 thr=37.4902      equal=1 cpu=1108  gpu=1108  tri=71491  low=9204 leaf=999999 hole=0 dup=0 mism=0 flips=0
[CUTPROBE] 6.23 thr=47.4353      equal=1 cpu=1006  gpu=1006  tri=62693  low=9204 leaf=999999 hole=0 dup=0 mism=0 flips=0
[CUTPROBE] 6.23 thr=47.4828      equal=1 cpu=991   gpu=991   tri=61327  low=9204 leaf=999999 hole=0 dup=0 mism=0 flips=0
[CUTPROBE] 6.23 thr=47.5303      equal=1 cpu=991   gpu=991   tri=61327  low=9204 leaf=999999 hole=0 dup=0 mism=0 flips=0
[CUTPROBE] 6.23 thr=350.572      equal=1 cpu=607   gpu=607   tri=33575  low=9204 leaf=999999 hole=0 dup=0 mism=0 flips=0
[CUTPROBE] 6.23 thr=350.923      equal=1 cpu=164   gpu=164   tri=9204   low=9204 leaf=999999 hole=0 dup=0 mism=0 flips=0
[CUTPROBE] 6.23 thr=351.274      equal=1 cpu=164   gpu=164   tri=9204   low=9204 leaf=999999 hole=0 dup=0 mism=0 flips=0
[CUTPROBE] 6.23 thr=1.70141e+38  equal=1 cpu=164   gpu=164   tri=9204   low=9204 leaf=999999 hole=0 dup=0 mism=0 flips=0
[CUTPROBE] 6.23: 17 档全绿 strict=10 tri_leaf=999999 tri_lowest=9204 emax=350.923096 budget=emax
[CUTPROBE] 6.23 cam=far   equal=1 cpu=164 gpu=164 tri=9204 flips=0 gpu_flips=0 margin=1.000e+00 ratio=9/1000
[CUTPROBE] 6.23 cam=near  equal=1 cpu=10950 gpu=10950 tri=999999 flips=0 gpu_flips=0 margin=1.000e+00 ratio=1000/1000
[CUTPROBE] 6.23 cam: rmax=102.6517 far=9204(==tri_lowest) near=999999(tri_leaf=999999)，两点合法且 far<=near
```

* 阈值集合共 **17 档**：`{0}` ∪ 每个非 terminal 层的 `{derr*0.999, derr, derr*1.001}`（实测 5 个有限跃变误差
  19.7388 / 29.5904 / 37.4528 / 47.4828 / 350.923）∪ `{FLT_MAX*0.5}`；`emax == 350.923` 与最深一层完全重合，
  去重后不新增档位，这本身印证了「`emax` 就是 `depth_err` 的最大值」。
* `T=0` 恰为全叶集（10950 cluster / 999999 三角 == `tri_leaf`）；`T >= emax` 的三档（350.923 / 351.274 /
  1.70141e+38）逐 ID 相同且 `tri == tri_lowest == 9204`（164 个 cluster 的 terminal 集），
  即 §6.12 的「粗端前缀」在真机 GPU 上成立。
* 单调性 `strict=10`：17 档里 10 次严格下降，中间平台的档位（同一层三件）是**边界两侧阈值不改变判定**的正确
  结果，不是缺陷。
* 相机两点用 §6.23 原常量：`rmax = 102.6517`（`sqrt(center^2) + radius` 的最大值），far 取 `eye.z = rmax*100`、
  `pixel_threshold = 1e6`，near 取 `eye.z = rmax*0.05`、`pixel_threshold = 1`。far 档**恰等于 terminal cut**
  （`tri == tri_lowest`，选中比例 9/1000），near 档**恰等于全叶集**（1000/1000），两点都合法且
  `far.tri <= near.tri`；`decision_margin` 两侧都是 `1.000e+00`，说明极端位置上 group 判定的分歧度量并不脆弱。
* 本轮 W1–W6 的全部既有输出行（5 档阈值、相机 5 例、`l2w inst/swap`、`gen-*`、`chain-*`、`slot`、5 档
  `uniform-batch`）**数值逐字不变**，仍以 `[CUTPROBE] PASS` 与 `done frames=40` 收尾。矩阵是一次性的
  （`probe_done_` 门控），把 `avg_ms` 从 9.144 抬到 12.190（19 个额外用例的一次 dispatch 摊到 40 帧）。

**本节未覆盖（C 阶段遗留，见设计文档 §0.1 与 §0.12b）**：非均匀缩放与剪切下的 cut 等价、多 Part /
多材质 / 多世界与资源代际、满载容量与分段派发。这些属于生产接线，不影响 §6.23 阈值矩阵的判定力。

### 4.2 阶段 C1：全量表已上传（2026-12-02）

`VKGeometry::UploadClusterTables` 在四个 meshlet 池申请成功之后、`ClearAndDeallocate()` 之前
把 `clusters` 的六张表整段上传。稳定 cluster / group ID 是 **Geometry-local** 行号，
全局池地址必须叠加各自的区间基址；它们不是叶发布行号。零基址私有副本阶段已结束：
共享池的非零基址寻址与两 Geometry 批次的验收见 §4.2f+。

| 池（`GlobalSSBOType`） | 行类型 / 宽度 | 行数 | 默认容量 | 内容 |
|---|---|---|---|---|
| `ClusterMetaPool` | `ClusterMetaRow` / 16B | cluster 数 | 262144 | `owner_group` / `refined_group` / `depth+flags` |
| `ClusterDescriptorPool` | `MeshletDescriptorRow` / 16B | cluster 数 | 262144 | **全部** cluster 的可绘制描述符（行号 = cluster ID） |
| `ClusterBoundsPool` | `MeshletBoundsRow` / 32B | cluster 数 | 262144 | **全部** cluster 的可见性 bounds（含累计误差） |
| `ClusterGroupPool` | `ClusterGroupRow` / 48B | group 数 | 65536 | 误差球 + 成员段（cut 判定真源） |
| `ClusterMemberPool` | `ClusterMemberRow` / 4B | member 总数 | 1048576 | group 成员 cluster 下标 |
| `ClusterDgfBlockPool` | `DgfBlockRow` / 128B | DGF cluster 数 | 262144 | DGF 专用：1 Cluster = 1 个 128B 块（Standard 不分配） |

> 从 0 到 1 精简（2026-12）：叶 cluster 固定排在 `ClusterDescriptorPool` / `ClusterBoundsPool`
> 的本几何区间 `[0, leaf_count)`，取消 `MeshletDescriptorPool`、`MeshletBoundsPool`、`ClusterLeafIdPool`
> 三个冗余池；7 个几何明细池均由 `ArenaRangePool` 按连续区间分配与整段退休。
> `MeshletDescriptorRow` 的 `vertex_offset` / `triangle_offset` / `bounds_index` 为几何内 0 基相对偏移，
> GPU 侧经 `ClusterGeometryBasePool[geometry_id]` 取基址相加。

* **不产生第二份几何池**：`ClusterDescriptorPool` 行里的 `vertex_offset` / `triangle_offset`
  为几何内 0 基局部偏移，指向本次申请的同一段 `MeshletVertexPool` / `MeshletTrianglePool`；`bounds_index` 即行号 `i`。
  GPU 侧经 `ClusterGeometryBasePool[geometry_id]` 的 `vertex_first` / `triangle_first` / `bounds_first` 相加。
* **零 CPU 重定位**：`UploadClusterTables` 直接把 `src.metas/descriptors/bounds/groups/members` 整段写入 7 个 `ArenaRangePool`；
  `BuildClusterUploadDescriptors` 不再参与生产路径。
* **默认不回读**：逐字段 `memcmp` 对拍仅在 `ULRE_GEOMETRY_DIAGNOSTIC` 环境变量设置时执行；失败路径整体回滚区间并保留 CPU 数组可重试。
* 地址进 `GlobalAddresses::addr_cluster_*`（7 个 Cluster 地址，含 `addr_cluster_dgf_block_pool`；结构 160B，单槽步长保持 192B）。
* 叶前置约定：`[0, leaf_count)` 为叶 cluster，GPU 绘制/剔除只需 `ClusterMetaRow + MeshletDescriptorRow + MeshletBoundsRow` 的 0 基相对寻址。

---

## 5. 参数块（A4）

`GLTFConvertOptions` 在 `build_meshlets` 之后追加（LOD 默认关闭，关闭时不改变既有 CLI/GUI 行为）：

| 字段 | 默认 | 语义与校验 |
|---|---|---|
| `cluster_lod` | `false` | 关闭时写出 leaf-only DAG（每个 cluster 自成一个 depth-0 terminal group，`error=FLT_MAX`），渲染行为与今日逐字节等价 |
| `lod_max_depth` | `0` | 深度上限（三端一致）：**`0` = 仅叶**，不构建任何粗层（仍输出合法 v2 叶集合，等价于今天的 leaf-only DAG）；**`-1` = 不限**，由误差/目标自然收敛，必须显式选择；`>0` = 允许的最大 `group.depth`。GUI 标签写「深度上限」而非「N 级」，"不限" 是独立复选框，不复用 `0` |
| `lod_reduction` | `0.5f` | `simplify_ratio`，必须 `0 < r < 0.8`（上限原因见 §1.1 的 `simplify_threshold` 说明；`r ≥ 0.8` 报错） |
| `lod_error` | `-1`（未设置） | **局部空间绝对跃变误差预算**，三态：`> 0` = 按该值丢弃更粗层（§2）；`-2` = **显式自动**（CLI `--lod-error=auto`、GUI「自动」复选框）：离线不裁剪、保留完整 DAG，内部按 `FLT_MAX*0.5` 参与 cut，报告输出 `thr=auto`，**不构成已验证的质量预算**；`-1` = 未设置，只在「仅叶」时允许。构建粗层（`max_depth != 0`）时必须显式给出前两种之一，否则报错——不接受"默认自动"悄悄放行。理由：该量是位置+属性合并的绝对值，跨资产不可移植（2% 尺寸这类经验值对 DamagedHelmet 会退化到 `levels=1`），运行时按逐实例屏幕像素误差选择（design §8.2） |
| `lod_group_size` | `32` | `partition_size`，必须 `1 ≤ n ≤ 1024` |
| `lod_target_triangles` | `0` | `0` = 未设置；含义是**最粗层完整表示**的目标三角形数，不是每组上限 |
| `lod_min_triangles` | `0` | `0` = 用 `max_triangles/3`；必须 `< 124` |
| `lod_strict_target` | `false` | true 时若最终最粗层仍超过 `lod_target_triangles` 判定失败；false 时只警告 |

集中校验位于 `core/GLTFConvertCore.cpp::ValidateClusterLodOptions`（无条件调用）与 `lod/ClusterLodBuild.cpp::BuildClusterDag`（二次防御）：
- `cluster_lod == true` 且 `build_meshlets == false` → **明确报错**（`--cluster-lod` 与 `--no-meshlet` 互斥）。
- `cluster_lod == true` 且 `lod_reduction` 不在 `(0, 0.8)` → 报错，消息点明 0.85 停滞门限（§1.1）。
- 构建粗层（`lod_max_depth != 0`）而 `lod_error` 仍为 `-1`（未设置）→ 报错，要求显式给预算或 `auto`。
- `lod_error` 既非 `> 0` 也非 `-2`（例如 `0` 或其它负值）→ 报错；非有限值同样报错。
- 越界一律报错而不是静默夹紧。

CLI：`--cluster-lod` / `--no-cluster-lod`、`--lod-max-depth=N|auto`（`0` = 仅叶、`auto` = `-1` 不限）、
`--lod-reduction=R`（`0<R<0.8`）、`--lod-error=E|auto`、`--lod-group-size=N`、`--lod-target-triangles=N`、
`--lod-min-triangles=N`、`--lod-strict-target`、
`--lod-boundary-check=error|warn`（默认 `error` = §6.24 缺口使转换失败；`warn` = 记 `bmiss=<n>` 并继续，
**仅用于已知缺口未修好、又必须先出资产**，产出的粗层可能带裂缝）、
`--lod-boundary-lock=edges|triangles`（默认 `edges` = 只锁边界边端点；`triangles` = 连含被锁边的三角形的
第三个角点一起锁，`bmiss` 由构造成立，代价见 §6.24 实测压缩率）。
GUI（`MainWindow` + `ConvertOptions` + `ConvertWorker`）提供同一组控件：reduction 范围 `0.05–0.75`；
error 为显式数值（`0.0001–1000`，默认 `0.02`）加上独立的「自动」复选框（= `-2`）；
「不限深度」是独立复选框（= `-1`），深度 0 显示为「仅叶 (0)」；
「边界链缺口仅告警」是独立复选框（= `--lod-boundary-check=warn`，默认不勾选）；
「边界链加固: 连三角形角点也锁」是独立复选框（= `--lod-boundary-lock=triangles`，默认不勾选）；
默认不勾选 LOD。
**忙碌状态只禁用控件，不修改用户配置**（R6）：勾选状态与数值只在用户动作下改变。

---

## 6. 校验与发布规则（B6/B7 依据）

加载器与离线校验器（`check/verify_meshlets.py`、`check/test_clusterlod.cpp`）都必须验证：

> 运行方式（Debug 配置，`E:\ULRE\build`）：
> ```powershell
> cmake --build E:\ULRE\build --config Debug --target GLTFConvertClusterLodCheck  # B8/B9 手工 DAG 单测（无 DLL 依赖）
> python E:\ULRE\src\Tools\GLTFConvert\check\verify_meshlets.py --exe E:\ULRE\build\out\Windows_64_Debug\GLTFConvert.exe
> ```
> `GLTFConvertClusterLodCheck` 依赖 `GLTFConvertClusterLodTest`（`EXCLUDE_FROM_ALL`，不随主构建产出），
> 断言失败时自定义目标以非 0 退出。

**区间与宽度**
1. 各段长度 == 记录宽度 × 计数；`cluster_header` 各 `*_record_size` 与本文一致；保留字段全 0。
2. `0 < vertex_count ≤ 64`、`0 < triangle_count ≤ 124`；
   `vertex_offset + vertex_count ≤ cluster_vertex_total`；`triangle_offset + triangle_count ≤ cluster_triangle_total`。
   **严格拼满（R4）**：`cluster_vertices` / `cluster_triangles` 必须被全部 cluster 的区间**逐元素**划分——
   既不能重叠也不能有空洞。加载器用覆盖位图核对（`[ClusterLOD 6.2]`），不接受「总和相等」这种可以
   被「区间重叠 + 末尾补数」蒙混的判据；Python 校验器同样按起点排序做 cursor 扫描。
3. `cluster_vertices` 的每个值 `< GeometryHeader.vertexCount`（顶点映射指向本 Geometry）。
4. `cluster_triangles` 每个分量 `< 该 cluster 的 vertex_count`；`bounds_index < cluster_count`。
5. 所有加法用 64 位中间量，防溢出（§7.3.7）；文件 offset → 全局 pool offset 只重定位一次。

**DAG 结构**
6. `cluster_members` 恰好是 cluster 下标的一个**划分**：每个 cluster 出现且仅出现一次；`member_offset/​count` 区间互不重叠且拼成整段。
6a. `cluster_groups[].cluster_first/cluster_limit` 同样构成 cluster 下标的**划分**：`cluster_limit ≥ 1`、
    `cluster_first + cluster_limit ≤ cluster_count`、区间互不重叠且 `Σ cluster_limit == cluster_count`
    （阶段 D 直接用该区间取成员；写出侧 `ValidateClusterDag` 与加载侧 `ReadClusterData` 同步强制）。
    > 扫描时必须同时拒绝**重叠**与**空洞**（判据是 `first != cursor` 而非 `first < cursor`）：
    > 只查重叠会放过「区间之间有 gap、末尾用另一组补数」的畸形布局，使 §6.6 的划分性质名义成立而实际漏 cluster。
7. `owner_group < group_count`；`ClusterRecord.depth == groups[owner_group].depth`；`flags bit0 == (refined_group == -1)`。
8. `refined_group == -1`（叶）**当且仅当** 该 cluster 是 depth-0 的初始 cluster；否则 `groups[refined_group].depth == owner.depth - 1`（由此自动保证无环与深度单调）。
   **只接受精确的 `-1` 或合法组 id（R4）**：`-2` 之类的其它负值不得被当作叶（旧实现用 `< 0` 判定，
   会把「丢弃哨兵」的粗 cluster 当成原始叶）。
9. `cluster_leaf_ids` 与「`refined_group == -1` 的 cluster 集合」完全一致（计数与内容，升序）。
10. **terminal 等价性**：`groups[g].flags bit0 == 1` ⟺ 不存在任何 cluster 满足 `refined_group == g`。
11. 每个 group 的 `member_count ≥ 1`；`depth ≤ max_depth`；至少存在一个 depth == `max_depth` 的 group。
12. 跃变误差沿精炼链单调不减：`error(groups[owner(x)]) >= error(groups[refined(x)])`（`refined == -1` 时右端取 0；owner 为 terminal 时左端 FLT_MAX，自然成立）。
13. 误差 sphere 保守包含：对每个非叶 cluster x，令 `g = groups[refined(x)]`（生产 x 的更细组），
    `|c(g) - b(x)| + r(x) <= r(g) + 2 * error(g) + eps`，`eps = 1e-4 * (extent + 1)`（可用 `ClusterDagValidateOptions::eps` 覆盖）。
    此处 `b(x)/r(x)` 是 cluster 的可见性 bounds（写出侧已 `+= bounds.error` 放大，见 §2/§3.5），
    `r(g)` 是成员 cluster **几何**球的并集（`clodBoundsMerge` 不含误差），
    因此左端已含一份 `error(g)`（= x 的自身误差），右端再放宽一份覆盖简化顶点位移。
    > 写出侧**由构造保证**本条：`clodGroup::simplified` 球只界定「本组几何」，简化出的粗 cluster 球可能略大
    > （实测 FlightHelmet mesh#1 cluster#330 超出 0.0333），故 `FinalizeGroups` 末尾按消费关系
    > 对**非 terminal** 生产组半径做最小膨胀（计入报告 `dil=`）。膨胀方向保守：只会让 runtime 更早细化，
    > 不产生空洞或重复；terminal 组误差为 FLT_MAX，跳过。
    > **膨胀判据只能带一份 `eps`（2026-12-02 修）**：所需半径是
    > `need = dist + r(cluster) - 2*error(group) - eps`，只要 `need > radius` 就必须补到 `need + eps`。
    > 旧实现写成「`need > radius + eps` 才补」，等价于**容忍差一个 `eps`**，而本校验用同一个 `eps`
    > ⇒ 恰好留下 `0..eps` 的负 slack。实测大模型报
    > `超出 0.0312687（dist=22.3705 r=67.6282，组球 r=74.892 err=7.46117）`：
    > `need = 89.9987 - 14.92234 - 0.1531 = 74.9233 > 74.892`，只因 `74.9233 <= 74.892 + eps` 被跳过。
    > 膨胀后构建器还会**自证**一遍本条（不满足即失败），不再把账留给校验器。
14. `radius`、`center` 必须有限非负；`error` 必须非负，且 **仅 terminal 组允许 `error == FLT_MAX`**：
    `groups[g].flags bit0 == 1` ⟺ `groups[g].error == FLT_MAX`（写出侧成对生成，读取侧**原样保留**，不得清洗为 0，否则顶部选择规则出现空洞）。

**覆盖**
15. 叶集必须**不重不漏**地覆盖 `indices` 段的全部源三角形（多重集相等）；strip/fan 已在写出侧展开为 Triangles。
    **比较必须保留绕序（R5）**：`(a,b,c)`、`(b,c,a)`、`(c,a,b)` 三种循环旋转视为同一三角形并取字典序最小者作键；
    反向排列 `(a,c,b)` **不**等价。不得对三个索引排序后比较——排序会把反向面判成相同，
    于是"删掉一个正向面 + 复制它的反向面"这种数量相同的畸形叶集会通过校验。
    > 分工：多重集精确比较需要源索引。**写出侧**在 `BuildClusterDag` 末尾调用 `ValidateClusterDag`
    > 时携带 `source_indices`；**加载侧**（R4 后续）在 `ReadMeshletData` 读到 cluster 段后、**任何资源发布之前**
    > 由 `GeometryLoader.cpp::VerifyLeafContent` 独立读取 `indices` 段（与 `ReadIndicesData` 同一 stride 解码规则），
    > 把每个叶 cluster 的三角形从 cluster-local 还原成 Geometry 顶点索引后按同一 R5 规则做**多重集精确比较**，
    > 不一致即 `[ClusterLOD 6.15]` 拒绝（旧实现只能比计数，见 §6.20）。
    > 两侧是**独立实现**（C++ 校验器 / 加载器 / Python 校验器），互为交叉验证；
    > 计数级等价 `Σ leaf.triangle_count == indexCount / 3` 仍保留为廉价前置判据。
    > 代价：加载期多一次 `indices` 段读取 + 两次排序（573k 三角形约百毫秒级），只在带 cluster 段的几何上发生。
16. 空 Geometry（0 cluster）合法：不写 cluster 段；孤立组、零成员组、非法深度、**非 terminal 组**的 `error` 为 Inf/NaN 均为非法并拒绝发布。

**cut 有效性（CPU oracle）**
17. 选择规则只用误差（§2 的等价式），不引入 `needs_finer` 状态量：对任意阈值 `T`，
    `selected(x) ⇔ error(groups[owner(x)]) > T ∧ (refined(x) == -1 ∨ error(groups[refined(x)]) <= T)`。
    对每个 group g：`represented(g) = any_selected(members(g)) XOR represented(refined_group_of_members)` 恰取一真；
    因 terminal 组 `error = FLT_MAX`，任何 `T < FLT_MAX` 下顶部必有被选中项，递归表示必终止且非空。
18. `ClusterLodOracle` 以 design §8.1/§8.2 公式（透视距离 `d = max(dist(center, cam) - r_world, near)`，
    正交去掉距离分母；`abs(proj[1][1]) * viewport_h / 2`；相机位于误差球内或球穿越近平面时保守细化）把屏幕像素阈值换算为局部误差阈值，
    全量扫描 cluster 得出选择集，作为阶段 D GPU 选择的正确性基准。
    **合法性判定用「合法替代」，不用包围球猜父（R1.3）**：从完整叶集合出发，按深度由细到粗，
    对 `needs_finer[g] == 0` 且 `M(g)` 全部仍活动的组执行原子替代（移除 `M(g)`、加入 `R(g)`）；
    `R(g)` 为空时替代即空洞（直接报错）；成员不全活动说明切面在更细处穿过，跳过该组。
    最终活动集必须与 §17 逐 cluster 选择规则**逐 ID 相等**，否则记 `mism`；同一 cluster 被重复加入记 `dup`。
    球体只用于可见性与误差投影，不再参与父归属推断。
19. 离线预裁剪一致性：以 `T = lod_error`（自动时 `FLT_MAX*0.5`）做 §17 全量扫描，
    必有 `tri_cut == tri_lowest`（等于全部 terminal 组的三角形数），且 `dropped_groups/dropped_clusters` 与被丢弃的组一致。
    > 阈值本身不写入文件（§3.1 无该字段），因此该规则在 `BuildClusterDag` 末尾以 `stats.error_used`
    > 调用 `ValidateClusterDag` 闭合；导出侧与加载侧复用同一校验器时 `cut_threshold` 传 0（跳过本条）。
20. 可达性：每个保留 cluster 都能从某个被选中的 cut 项沿 `refined_group` 链到达；`cluster_leaf_ids` 非空且 `tri_leaf == GeometryHeader.triangleCount`。
21. terminal 组集合非空（至少 depth-0 链末端一个），且 terminal 组一定没有下游（`refined_group == g` 的 cluster 不存在，见 §6.10）。
21a. **全量描述符与叶发布一致（R3）**：加载器必须为**全部** cluster 建立可绘制描述符
    （`ClusterGeometryData::descriptors`，与 `metas`/`bounds` 同序，`bounds_index == cluster id`），
    并保持「叶发布行 → 稳定 cluster ID」的显式映射（`leaf_ids`）；发布行的 offset/count
    必须与全量表中该 cluster 完全相同，否则拒绝加载（`[ClusterLOD 6.21]`）。
    阶段 B 仍只发布叶集合，但粗 cluster 的 offset/count 不得在读取函数返回时丢失。
22. **cut 单调性方向**：由 §6.12（误差沿精炼链不减）可知 `NF(g) = terminal(g) ∨ error(g) > T` 在链上是
    **粗端为真的前缀**（terminal/粗端真，一旦为假则更细方向必须全假）。因此
    * 平铺（flat）规则 `x ∈ cut ⇔ NF(owner(x)) ∧ (refined(x) == -1 ∨ ¬NF(refined(x)))` 恰覆盖的**充要条件**
      是每条链满足该前缀形状；§6.12 由构造保证，故**统一阈值**天然满足（`MonotoneClosure` 恒为 no-op）。
    * **相机**逐 group 阈值不满足 §6.12，可能出现 `T(g) < T(producer)` 的真值反转（粗端假、细端真 → 链断裂）。
      `MonotoneClosure` 沿**消费边向粗端**补真（迭代 depth 升序，一次反向遍历即闭包）；**离线自检**中把它作为
      **report-only** 指标 `flips`，因为阶段 D 用**自顶向下层次遍历**推送 work item 时，
      对任意 NF 序列都天然恰覆盖（前提：链头 terminal 为 NF）—— 该差异须在阶段 D 设计里显式确认。
    * 例外的适用范围仅此一条：**运行时（阶段 C）的相机路径必须真的执行闭包**，
      CPU 参考实现与 GPU kernel 都要在闭包后的 `nf` 上生成 cut（判据与不动点唯一性见 §4.2e）。
      「report-only」不得被读成「运行时可以跳过闭包」。
23. **CPU oracle 自检**（`lod/ClusterLodOracle.cpp`，由 `BuildClusterDag` 在 `ValidateClusterDag` 之后调用）：
    阈值集合 `{0, derr[d]*0.999/1.001 边界两侧, error_used, FLT_MAX*0.5}` 上的统一阈值 cut 必须
    * 无空洞、无重复、`flips == 0`；
    * `tri` 随 `T` 增大单调不增，且 `tri_leaf >= tri >= tri_lowest`；
    * `T == FLT_MAX*0.5` 时 `tri == tri_lowest`（§6.19 的 oracle 侧复核）；
    * `T == error_used` 时 `tri == stats.tri_budget`（与构建器的平铺扫描互验，独立实现）；
    * 相机 far/near 两点（`rmax*100` / `rmax*0.05`，像素阈值 1 / 1e6）下同样合法，且 `far.tri <= near.tri`；
    * 合法性由 §6.18 的**合法替代**判定：最终活动集与 flat 选择规则必须逐 ID 相等（`mism == 0`），
      且没有把组替换成空集（`hole_leaves == 0`）或重复加入同一 cluster（`dup == 0`）。
      包围球**不参与**父归属推断（R1.3）；结构性无法判断的「粗输出本就不完整」由 R1.4 的几何覆盖回归负责。
      > R1.4 的回归（`check/verify_meshlets.py`）：取全部 terminal 组成员的 cluster 集合作为最粗 cut，
      > 要求源表面每个顶点落在其中某个 cluster 的保守球内（容差 `1e-4 * extent`，只吸收浮点误差），
      > 并用「去掉一个 cut cluster 必须报空洞」验证该检查确实有检出能力；混合深度 cut（如 `--lod-max-depth=1`
      > 裁剪后的 11 个 cluster）同样受检。

      > **运行时侧同一矩阵（C4 收口）**：`example/Geometry/ClusterCutProbe` 的 `RunThresholdMatrixCase`
      > 在真实硬件上（GPU 三核 + CPU 参考 + §6.18 合法替代自证）跑**同一阈值集合**，与本条离线自检**独立实现**，
      > 只在「逐 ID 集合、覆盖界、单调性、terminal 边界」上互相印证；两条运行时口径：
      > * 文件不落 `error_used`（§3.1 无该字段），运行时等价物是**最大有限跃变误差 `emax`**（`groups[].error_ext.x`
      >   在非 terminal 组上的有限最大值，与 `ClusterLodBuild` 求 `depth_err` 同式）。由 §6.12 知 `T >= emax` ⇒
      >   全部非 terminal 组 ¬NF ⇒ cut 恰为 terminal 成员集，故 `T == emax` 与 `T == FLT_MAX*0.5` 两档都断言
      >   `tri == tri_lowest`；`T == error_used ⇒ tri == tri_budget` 的等式只在构建侧成立，不由运行时自证。
      > * `tri_leaf` / `tri_lowest` 不以 flat 公式自证：探针从 `leaf_ids` 与 terminal 组的 `members` ×
      >   `descriptors[].packed_counts` 独立重算，逐档要求与 `ClusterCutStats` 自报值相等（本条第 23 项「以独立
      >   合法替代结果和稳定 ID 为准」的运行时形态）。
      > 实测矩阵与逐档数值见 §4.2i 与设计文档 §0.12j。
24. **边界链保持（R2 后续）**：每个**非 terminal** group `g` 的粗表示 `R(g)`（`refined_group == g` 的 cluster）
    必须完整包含其成员 `M(g)` 里出现过的全部**被锁源边**（§1.1 的 `vertex_lock` 判据：无向边出现次数 `!= 2`）。
    * 边键用**位置同一性**：两端点先经 position remap（`meshopt_generatePositionRemap`，与 `clodBuild` 内部
      的锁传播/顶点合并同一口径）取规范顶点 `ca/cb`，键为 `(min<<32)|max`；`ca == cb` 的边在简化里必然退化成
      自环，不参与对拍。
      > 为什么不是「坐标近似」：键仍然是**离散的身份**，不同位置的顶点永远得不到同一个键，
      > 因此「相近但不相连的薄片被焊在一起」仍会被检出；而位置完全相同的属性接缝双顶点之间的退化边
      > 消失是正确行为（实测 `Roof_Tower_RoundTiles` 的 `(1034,1038)`）。
    * 判据按 group 而不是按绝对深度：R1.2 的闭包裁剪会合法地整层撤掉一些组，按深度求并集会假红。
    * **退化三角形不参与（2026-12-02 查清）**：任两角点**位置相同**的三角形面积为 0，
      meshopt 简化前会把同位置顶点归并成同一索引，从而直接剔除它 —— 只被它引用的顶点/边必然消失，
      这是正确行为而非缺面。最小复现（160×160 网格 + 边界环顶点复制）里 `tri=(25996,25997,237)`
      的两个角点同位置，三点都已 `Lock` 仍被剔除，导致本条误报。因此构建器在**建边表/加锁**与
      **逐 cluster 记录被锁边**两处都跳过退化三角形（判据 `position_remap[a] == position_remap[b]`），
      并在报告输出 `deg=<n>`。
      > 跳过的另一个作用：退化三角形不会再把邻居真实边界边的 `count` 从 1 抬到 2（那会漏锁）。
    * 语义：被锁边的端点在每层都被 `meshopt_SimplifyVertex_Lock` 保护（`clusterlod.h:442-443` 每层 OR 进 `locks`），
      所以这些边在简化里只能**保持**、不能被缩短。粗层缺少其中一条 ⇒ 链上中间顶点被合并而细层仍在
      ⇒ 出现 T-junction / 裂缝。
    * 实现：`lod/ClusterLodValidate.cpp::VerifyBoundaryChains`（构建期在 `FinalizeGroups` 之后调用，失败即
      中止转换并报 `[ClusterLOD 6.24]`）；报告输出 `bopen=` / `bchain=`（§7）。
      `check/test_clusterlod.cpp` 的 `BoundaryChains` 用例用人工 DAG 钉住正例、缺边、冒充不同源边、
      边表长度错位、闭合网格五种情形；`check/verify_meshlets.py` 的 `lod_boundary_lock` 钉住
      「开放网格 `bopen == 4*32` 且 `bchain >= 1`」「闭合网格两者皆为 0」，
      `lod_boundary_lock_triangles` 钉住按需加固模式（锁得更多、`bmiss` 仍为 0）。
    * **曾经的缺口（2026-12-02 结案）**：带 UV/硬边接缝的大模型曾真实触发本条。最小复现是
      160×160 网格 + 边界环顶点复制。诊断 `ULRE_CLOD_CHAIN_DEBUG=1` 曾输出
      `group=3 ... edge=(237,25996) locks=(1,1) in_members=(1,1) in_coarse=(1,0)`，
      “三点全锁仍消失”的现象最终定位到**退化三角形**（见上条），不是 `vertex_lock` 失效。
      结案后本仓库全部回归资产（网格、环面、`Roof_RoundTiles_8x14`、`Roof_Tower_RoundTiles`、
      `Wall_Plaster_Door_Flat`、`Prop_Wagon`）均 `bmiss=0`。
    * **按需加固（`--lod-boundary-lock=triangles`，默认关）**：只锁端点时，边界边 (a,b) 的第三个角点 x
      仍可折叠进 a/b，使三角形退化成 (a,b,a) 被剔除、边随之消失，这是一个已识别的破坏风险。
      加固模式把“凡含被锁边的三角形”三个角点全部锁定，但不能据此断言已覆盖所有失效路径，
      因此仍须执行 6.24 的边链对拍。
      **代价已实测**（同一输入，命令行对比）：160×160 网格最粗层 `tri_lowest 160→386`、
      `locked 136→256`、`levels 5→4`；`Roof_RoundTiles_8x14` mesh#1 `tri_lowest 3152→4149`、
      `clusters 128→108`。对“大部分是边界”的开放板件会显著吃掉压缩率，因此**不默认开启**：
      只在真实资产报告 `bmiss>0` 时作为首选补救（优于 `warn`，因为它保住不变量），
      命令行为 `--lod-boundary-lock=triangles`，GUI 为「边界链加固: 连三角形角点也锁」。
    * 出资产兜底：`--lod-max-depth=0`（无粗层 ⇒ 不触发）或
      `--lod-boundary-check=warn`（GUI「边界链缺口仅告警」，转换继续并在报告里记 `bmiss=<n>`，
      产出的粗层可能带裂缝）。定位入口：`ULRE_CLOD_CHAIN_DEBUG=1` 会额外打印两端点的同位置孪生数量
      与粗层出现情况。

---

## 7. 报告字段（A5）

`GLTFConvert` 转换完成后，对启用了 cluster/DAG 的 Geometry 输出一行结构化信息。
`lod/` 无日志通道，故报告经 `lod::AppendBuildReport()` 暂存，由 `core/GLTFConvertCore.cpp` 调 `lod::ClearBuildReports()` 取回并走既有 `log_cb`（`GLTF_LOG_INFO`），CLI 打印到 stdout。

实测格式（`lod/ClusterLodBuild.cpp::FormatBuildReport`）：

```text
[ClusterLOD] mesh#<i> levels=<n> clusters=<n> leaf=<n> groups=<n> terminal=<n> dropped=<g>/<c> dil=<n> locked=<v>
  bopen=<e> bchain=<g> bmiss=<n> deg=<n>
  tri_leaf=<n> tri_lowest=<n> tri_cut=<n> ext=<f> thr=<f|auto> derr=<e0/e1/...>
  err_max=<f> err_mean=<f> attr=<used>/<total> comp=<n> target=ok|miss note=ok|leafonly|target_over|attr_partial
oracle[<n>thr] sel<=<n> tri_leaf=<n> tri_lowest=<n> far=<a>/<n> near=<b>/<n> flips=<n> dup=<n> mism=<n> budget=ok|skip mode=auto|explicit
```

- `levels` = `max(group.depth)+1`；`dropped=<组>/<cluster>` 为离线裁剪（`lod_error` / `lod_depth`）丢弃量。
- `dil` = 为满足 §6.13 而膨胀误差球的组数（保守方向，仅使 runtime 更早细化）。`locked` = 因开放边/非流形边被锁死的源顶点数（R2；闭合网格应为 0）。
- `bopen` = 参与 §6.24 边界链对拍的被锁源边数（按位置同一性去重；闭合网格为 0），
  `bchain` = 实际覆盖到的非 terminal group 数（0 = 无粗层可对拍，如 `note=leafonly`）。
  `bmiss` = §6.24 未通过的 (group, 边) 数：默认模式下任何缺口都直接失败、不打印报告；
  只有 `--lod-boundary-check=warn` 会让 `bmiss > 0` 出现在报告里（此时粗层可能带裂缝）。
  `deg` = 被跳过的**退化三角形**数（任两角点同位置；它们不参与加锁与边链对拍，见 §6.24）。
  当 `deg > 0` 时，紧随该 mesh 的报告行之后还会追加一行
  `[ClusterLOD.warn] mesh#<i> degenerate_triangles=<n>（…建议在 DCC 侧清理）`：
  退化三角形仍会被导出（渲染不出面、只浪费索引），属于资产问题，
  前缀刻意写成 `[ClusterLOD.warn]` 以便与报告行区分（按 `[ClusterLOD]` 抓报告的工具不会误抓）。
  不提供自动剔除开关：剔除会改变三角形计数与既有 golden，且清理属资产侧责任。
- `oracle[...]` 行是 §6.22/§6.23 的 CPU 全量扫描自检结果：`<n>thr` 为阈值数，`sel<=` 是任一阈值下最多选中的 leaf cluster 数
  （上界，实际更少），`far/near` 是远/近相机点的选择集与 leaf 数之比，`flips` 是相机模式下的单调性修补数（统一阈值恒为 0），
  `dup`/`mism` 是合法替代自检的重复替代数与「替代集 ≠ 选择规则」的 cluster 数（见 §6.18），`budget=ok` 表示 `T=thr` 的 cut 与构建器 `tri_cut` 一致
  （无源索引时降级为 `skip`），`mode` 对应 `thr=auto|<f>`。任一项不合法都会使转换失败，不会打印出 `oracle` 行。
- `tri_leaf` 必等于源三角形数（§6.20 的覆盖自检）；`tri_lowest` = 全部 terminal 组的三角形数；`tri_cut` = 按 `thr` 全量扫描的选择集大小，裁剪后必有 `tri_cut == tri_lowest`。
- `ext` = 源几何局部 AABB 对角线长度，用于把 `lod_error` 读成相对尺寸；`thr=auto` 表示未做离线裁剪（§5）。
- `derr` = 逐 depth 的**最大跃变误差**（对 `lod_error` 标定的唯一依据；因取每层最大值，跨层可不单调）。
- `attr=<used>/<total>`、`comp` 记录参与误差度量的属性分量（受 `kMaxComponents = 31` 限制），`note=attr_partial` 表示有属性被跳过。
- `target` 对应用 `lod_target_triangles` 的验收；`note=leafonly` 表示 DAG 退化单层（LOD 实际不生效），是最需要关注的告警。

DamagedHelmet 实测（`ext=3.667`、15452 三角形、`attr=2/2 comp=4`、`--lod-reduction=0.5 --lod-max-depth=6`）：

| thr | levels | clusters | groups | terminal | dropped | tri_lowest=tri_cut | 文件字节 |
|---|---|---|---|---|---|---|---|
| auto | 3 | 470 | 15 | 3 | 0/0 | 4467 | 679013 |
| 0.6 | 2 | 389 | 12 | 5 | 3/81 | 7717 | 640396 |
| 0.01 | 1 | 248 | 7 | 7 | 8/222 | 15452 | 573241 |
| auto（`--lod-reduction=0.75`） | 7 | 855 | 27 | 3 | 0/0 | 4264 | 864218 |
| `--lod-error=0.15`（< `derr[0]`=0.5726） | 1 | 248 | 7 | 7 | 8/222 | 15452 | — |

（无 LOD 的 leaf-only 基线 = 573241 字节。`--lod-error` 小于首层跃变误差时 DAG 退化为单层 `note=leafonly`，
此时 LOD 不生效，属预期的保守行为；参考值：`auto` 模式 `derr=0.5726/2.395`、`err_max=2.39498`、`err_mean=0.985727`。）

其它资产实测（均 `--cluster-lod --lod-max-depth=6..8 --lod-reduction=0.5 --no-images`，`thr=auto`）：

| 资产 | 网格数 | 每网格 levels | `tri_leaf` 合计 | `tri_lowest` 合计 | 最粗层压缩比 | `dil` 合计 | oracle |
|---|---|---|---|---|---|---|---|
| FlightHelmet | 6 | 3–6 | 94,722 | 9,639 | 9.8× | 1 | 全部 `flips=0 dup=0 mism=0 budget=ok` |
| Chess/ABeautifulGame | 15 | 4–5 | 573,952 | 162,240 | 3.5× | 12 | 全部 `flips=0 dup=0 mism=0 budget=ok` |

> `MedievalVillage` 目录只有已转换的 `.geometry`（无 gltf 源），无法在本阶段重转换（见 B10 说明）。

---

## 8. 单层 Meshlet 假设审计（A6）

阶段 B 只写格式、不改渲染行为。渲染侧现存的「几何体 Meshlet 数据是单层扁平集合」隐含假设全部
落在阶段 C/D 的工作面上；下表为实现路径逐点核对结果（`OK-for-v1-leaf-only` = 在阶段 B 的发布策略下无影响）。

| 位置 | 隐含假设 | 判定 | 阶段 C/D 最小改动 |
|---|---|---|---|
| `src/Scene/geo/GeometryLoader.cpp:944-956` | 读入全部 DAG cluster 到 CPU，但只把叶 cluster 发布为现有 meshlet descriptor/bounds（发布策略见 §4.1） | `OK-for-v1-leaf-only` | 渲染分层 DAG 时改为发布「选定 cut」的 descriptor/work item |
| `src/Scene/geo/VKGeometry.cpp:30-40,348-351` | meshlet descriptor 与 bounds 是等长连续行，count = 已发布 descriptor 数 | `NEEDS-PHASE-C/D` | 增加 cluster 感知的池/区间，区分「cut 选中数 / DAG 总数 / 叶数」 |
| `src/Scene/asset/ModelTemplateManager.cpp:133-134` | 以 `GetMeshletOffset/Count()` 作为每个 part 的可绘制 meshlet 区间 | `NEEDS-PHASE-C/D` | 改携带 cluster 区间与 cut 选择状态 |
| `src/ecs/support/material/ModelTemplateBuilder.cpp:256,263-265,314-315` | 模板行与每槽位计数把 meshlet 区间当作完整工作区间 | `NEEDS-PHASE-C/D` | 填充 cluster work 元数据与选定 cut 的 work 数 |
| `ShaderLibrary/module/descriptor/ecs/entity_gpu_cull.glsl:525-526,569,585-616` | 间接 mesh-task dispatch 数由 `meshlet_count` 推出，每 part 发射一个连续 `{meshlet_first, meshlet_count}` work item | `NEEDS-PHASE-C/D` | 选定 cut 后发射 cluster work item，dispatch 数由选中 cluster 数导出 |
| `ShaderLibrary/topology/meshlet.task:85-97` | 遍历 work item 连续区间内每个 meshlet 并逐个剔除 | `NEEDS-PHASE-C/D` | 消费 cluster work item，不得按整个 DAG 区间派发 |
| `ShaderLibrary/topology/meshlet_64.mesh:67-86,119` | 以 `meshlet_first + local_index` 解析 descriptor 行，调试色也按该行取值 | `NEEDS-PHASE-C/D` | 用选定 cluster ID → descriptor 行映射；诊断改用稳定 cluster 身份 |
| `inc/hgl/scene/ssbo/ModelTemplateRows.h:157-189`、`inc/hgl/scene/ssbo/MeshletWorkItem.h:12-28` | part/work item 的 ABI 就是「一段连续 meshlet 区间 + 单一 count」 | `NEEDS-PHASE-C/D` | 活跃渲染切换到 `inc/hgl/scene/ssbo/ClusterWorkItem.h` |
| `inc/hgl/scene/ssbo/ClusterRows.h:24-37,60-61` | 无单层假设：已定义 owner/refined group、叶标志与 cut 选择规则 | `OK-for-v1-leaf-only` | 阶段 C/D 的选择与绘制路径直接使用 |
| `src/Scene/geo/GeometryLoader.cpp:98-101,1021-1035` | 接受 Geometry v2 并路由到 `ReadClusterData`；legacy 段只在 v1 生效 | `OK-for-v1-leaf-only` | 无「版本必须为 1」的拒绝逻辑，保持 v2 路由 |
| `src/Scene/geo/GeometryLoader.cpp:1393-1400` | direct-DMA 快速路径的排除条件只针对 legacy meshlet 段，v2 cluster 段走常规路径 | `OK-for-v1-leaf-only` | 若要给 v2 加 direct-DMA，需确认上传/发布的是正确的行 |

**v1 边界**：legacy meshlet 数据是单一扁平集合，无 meshlet 资产走直接绘制路径；阶段 B 的 loader
只为 `cluster_leaf_ids` 发布 descriptor/bounds（完整 DAG 保留在 CPU），因此当前渲染器等价于「叶层」，
但这**不代表**现有的连续区间剔除/绘制路径可以直接用于渲染任意 DAG cut。

**最高风险三处**：① `entity_gpu_cull.glsl` 按给定区间全量发射并以该计数决定间接派发规模；
② `meshlet.task` / `meshlet_64.mesh` 假设 descriptor 行是连续区间，选定 cut 需要显式的 cluster→行映射；
③ 模板/part 层携带的是 meshlet offset/count，没有 cut 选择状态。

---

## 9. `res` 资产迁移记录（B10）

### 9.1 现状盘点

`res` 下全部 `.geometry` 仍为 **v1**，分三类：

| 类别 | 资产 | 段特征 |
|---|---|---|
| v1 + legacy meshlet | `res/DamagedHelmet.StaticMesh/DamagedHelmet.geometry`、`res/FlightHelmet.StaticMesh/FlightHelmet.{0..5}.geometry` | `meshlets` / `meshlet_vertices` / `meshlet_triangles` / `meshlet_bounds` |
| v1 无 meshlet | `res/ABeautifulGame.StaticMesh/ABeautifulGame.{0..14}.geometry`、`res/model/vulkan_logo/scene.StaticMesh/scene.geometry`、`res/model/MedievalVillage/*.geometry` | 仅属性 + `indices` + `BoundingVolumes` |

`res/model` 中可被 GLTFConvert 消费的源：`DamagedHelmet`、`FlightHelmet`、`Chess`（→ `ABeautifulGame.StaticMesh`）、
`vulkan_logo`。`AdobeMaximo` 只有 `.fbx`（转换器不支持），`MedievalVillage` 只有已转换的 `.geometry`（无源），
两者本阶段无法重转换。

### 9.2 决定：阶段 A/B **不**就地替换 `res` 资产

三个可验证的理由：

1. **渲染侧尚不消费分层 DAG**（§8）：loader 只发布叶 cluster，替换后画面与收益均为零，纯属风险。
2. **`DamagedHelmet` 包内含手工后处理产物**：glTF 的 SPLIT 贴图已离线重打包为真 ORM
   （`DamagedHelmet.ORM.png` → `.Tex2D`，见 `example/Material/GLTF_DamagedHelmet.cpp:3-7`）；
   直接重烘会丢失该重打包，造成 PBR 口径回退。
3. **演示自检比对冻结的屏幕摘要**（`HDH_SELFCHECK=1` golden，见同文件自检台架说明）：重建 cluster 会改变
   光栅化结果，golden 必须在渲染器实跑下重新生成 —— 属阶段 C/D 动作。

### 9.3 已完成的等价验证

- 四个可转换资产族全部在 staging 目录用文档化参数转出 **v2 + DAG** 并通过 §6 校验：
  `DamagedHelmet`（§7 实测）、`FlightHelmet`（6 网格 levels=3–6）、`Chess`（15 网格 levels=4–5）、
  `vulkan_logo`（138 叶 / 7846 三角形 → `levels=3 clusters=269 groups=8 tri_lowest=2554`，
  `derr=0.3787/1.057 err_mean=0.5797 dil=0 oracle=ok`）。
- `vulkan_logo` 在 `--lod-error=0.02` 与 `0.2`（`ext=3.46`）下均 `dropped=4/131 note=leafonly`，
  与 §5 的保守退化语义一致；改用 `auto` 阈值才产生多层，说明该资产的层间跃变误差高于 0.2。
- `check/verify_meshlets.py --exe GLTFConvert.exe` 全绿：拓扑/索引/禁用/非法用例之外，
  `lod_leafonly passed`、`lod_build passed levels=6 clusters=46 groups=6`、`lod_trim passed dropped=5/23`、
  `lod_bad_reduction rejected`。

### 9.4 已执行的迁移（R7，2026-12-02）

R7 只统一**格式**，不引入粗层：全部使用中的资产以「仅叶 v2/v3」重转，语义与迁移前等价。
带真实 DAG 的烘焙留给阶段 F（需要实跑渲染器做画面验收）。

命令（每族一次，输出目录就是既有资产目录，纹理产物因此不被覆盖）：

```
GLTFConvert --meshlet --cluster-lod --lod-max-depth=0 --lod-error=auto --no-images <源> <目标目录>
```

| 资产族 | 源 | 文件数 | 结果 |
|---|---|---|---|
| DamagedHelmet | `res/model/DamagedHelmet/glTF/DamagedHelmet.gltf` | 1 | 246 leaf cluster / 15452 tri；**保留手工 ORM**（转换后恢复 ORM recipe） |
| FlightHelmet | `res/model/FlightHelmet/glTF/FlightHelmet.gltf` | 6 | 214/276/89/248/245/9 leaf cluster |
| ABeautifulGame | `res/model/Chess/ABeautifulGame.glb` | 15 | 24–1936 leaf cluster，文件名/数量与既有资产一致 |
| vulkan_logo | `res/model/vulkan_logo/scene.gltf` | 1 | 138 leaf cluster |
| MedievalVillage | `G:\itch.io\quaternius\Medieval Village MegaKit[Standard]\glTF` | 2 源 → 5 文件 | Balcony 8 cluster；Roof_Tower 按材质拆成 `.0`–`.3`（合计 idx 12072，与原合并版一致） |

校验口径（每个文件都跑过）：`version == 3`、`flags == 1`、`max_depth == 0`、
`cluster_count == leaf_count`、§6 全部结构规则、`vertexCount/indexCount` 与 v1 相同、
`indices` 段逐字节相同。

注意事项（已按此执行）：
1. **不要加图像导出**：`--no-images` 避免覆盖手工纹理产物；`DamagedHelmet` 转换后必须把
   `GLTF.DamagedHelmet.Material_MR.recipe.toml` 恢复成引用 `DamagedHelmet.ORM.Tex2D` 的版本。
2. **MedievalVillage 需要 staging**：源 glTF 的 image URI 是裸**文件名**，纹理分散在两处
   （`glTF/` 22 个 png、`Textures/` 26 个 png）。本次 staging 只从 `Textures/` 复制，
   因此漏掉了只在 `glTF/` 的 `T_MetalOrnaments_BaseColor.png` 与 `T_MetalOrnaments_Roughness.png`；
   由于本步用 `--no-images` 且不发布材质产物，当前资产不受影响，但**阶段 F 导出纹理前必须先补上**
   —— 转换器目前没有多根搜索，见 design §0.13（R8+ 需求）。
3. **Roof_Tower_RoundTiles 会拆分**：转换器按材质 primitive 输出 4 个 geometry，manifest 由 1 条变为 4 条；
   第 0 条沿用原 id，其余为新 id。
4. **`.geometry/.model/.Tex2D` 是被 `.gitignore` 排除的构建产物**：res 子模块里提交的是
   `*.json`（boundsTable）、`*.recipe.toml`、`*.material_data.toml` 与 `.asset_manifest.toml` 的 size/mtime。
5. **材质产物不擅自升级**：`vulkan_logo` 与 `MedievalVillage` 不引入转换器新生成的
   `*.recipe.toml` / `*.material_data.toml`（解析器会把 `.recipe.toml` 与旧 `.material` 视为同一逻辑材质），
   避免未经图像验收的材质切换；纹理完整可用，留给阶段 F。

遗留（明确未完成）：
- `AssetManifestTool --check-only` 仍报 `新增 1`（`model/vulkan_logo/scene.staticmesh/scene` 的 `.model` 条目）
  与 299 条「内容变化」（清单里本就没有内容哈希）。写回清单会给全仓引入大量哈希变更，故未在 R7 执行。
- 叶路径图像/golden 验收已执行（三例第 40 帧记录见设计计划 §0.12a）；真实混合 LOD 图像与接缝验收仍待 D/F。

---


## 10. MDL3 模型描述合集契约（显式引用、无旧格式兼容）

### 10.1 职责与单一数据源

- **`.geometry`**：渲染几何唯一数据源（顶点/索引/包围体/Cluster DAG/DGF 块）。本次不修改 `.geometry` ABI。
- **`.model`（MDL3）**：只描述场景装配和资产身份，不内嵌渲染几何，不复制配方/纹理内容。
  - 头：`magic='MDL3'`（`0x334C444D`）、`version_major=3`、`version_minor=0`、`flags=1`（little-endian）、`reserved=0`。
    本项目从 0 到 1 使用 MDL3，不提供 MDL2 或内嵌几何旧格式的兼容读取路径。
  - 核心表：`NameTable(1)`、`NodeTable(2)`、`NodePrimIndex(3)`、`NodeChildIndex(4)`、`RootIndex(5)`、
    `TRSTable(6)`、`BoundsTable(7)`、`PrimitiveTable(8)`、`MaterialTable(9)`、`GeometryTable(10)`、`StringPool(11)`。
  - `PackedPrimitive`（16B）：`original_index`、`geometry_index`、`material_index(-1=无材质)`、`reserved=0`。
    几何身份只有一条链：`Primitive.geometry_index -> GeometryTable -> StringPool 相对路径`。
  - `PackedGeometry`（16B）：`original_index`、`file_offset`、`file_length`、`reserved=0`。路径必须是以 `/`
    分隔的包内相对 `.geometry` 路径（无 `.`/`..`、盘符、前导分隔符、反斜杠或 NUL）。
  - `PackedMaterial`（32B）：`original_index`、`name_index(-1=无名)`、`recipe_offset/length`、
    `data_offset/length`、`data_row`、`flags=0`。recipe 必须是包内相对 `*.recipe.toml` 路径；data 为空时
    `data_row` 必须为 -1，非空时必须是 `*.material_data.toml/.mdb/.fb` 相对路径且 `data_row>=0`。
    材质身份由 recipe 路径及可选 data 路径+行号确定，展示名不参与查找。
  - 节点层级：子索引唯一父节点、无环、根索引合法；节点图元范围总和必须恰好覆盖 `NodePrimIndex` / `NodeChildIndex`。
  - 三个核心计数表与 header 的 node/root/primitive/material/geometry 计数一致。核心表必须存在（允许 0 行），
    StringPool 在存在任何引用时必须存在。各表 stride 必须与行宽一致，范围计算使用无溢出检查，目录不得与载荷表重叠。
  - `TRSTable` 保存局部 TRS；`BoundsTable` 保存几何/节点局部包围体；`ModelBoundsSummary(20)` 为整模型局部汇总。

### 10.2 扩展表（全部可选，仅结构校验）

| type | Packed 结构 / 字节数 | 状态 |
|---|---|---|
| 20 | `PackedModelBoundsSummary` / 40B | 已导出/读取到 `ModelMeta::bounds` |
| 21 | `PackedShadowProxyDesc` / 20B | 预留接口，仅校验结构 |
| 30 | `PackedSimpleCollider` / 64B | 预留接口，仅校验结构 |
| 31/32/33/34 | `PackedConvexHullLod` / `PackedConvexHull` / 顶点、索引 blob | 预留接口，仅校验结构 |
| 40/41 | `PackedModelLight` / 36B，`PackedModelSocket` / 48B | 预留接口，仅校验结构 |
| 50..54 | Skeleton/Joint/AnimationClip/AnimChannel/AnimFloatBlob | 预留接口，仅校验结构 |

保留值 12..19 为非核心/非扩展开区间：出现即判结构错误；已存在的已知扩展表必须范围合法、行宽与元素尺寸匹配；
未知扩展 type（不落在保留区间）跳过。未知关键版本拒绝；不实现物理世界、凸包分解、阴影代理渲染、骨骼或动画播放。

### 10.3 单一校验入口与消费者

- `inc/hgl/scene/mesh/ModelPackView.h` + `src/Scene/mesh/ModelPackView.cpp::ParseModelPack` 是唯一 MDL3 schema/索引校验入口。
- `LoadStaticMesh.cpp`、`ModelDependencyExtractor.cpp`、`ModelLoadPlan.cpp` 和异步材质流送均消费该视图同一套表与路径规则；
  依赖图只从 `MaterialTable` 的显式 recipe/data 和 `Primitive -> GeometryTable` 生成，不再枚举目录或按名称猜配方。
- `LoadStaticMesh` 同一 GeometryTable 行只加载一次并复用 `GeometryAssetRegistry`；任一几何加载失败整包装配失败，不发布部分成功模型。
- 调用方仍可通过显式 `recipe` / `recipe_table` 覆盖整场景默认材质；自动包内材质装配只由 `auto_scene_materials` 触发。

### 10.4 GLTFConvert 导出与手工资产保护

- `ModelExportPack.cpp` 写入 MDL3：几何路径只在 `GeometryTable/StringPool` 出现一次，`PackedPrimitive` 不再带几何路径。
  材质行由 `MakeNativeRecipeName`/`MakeNativeRecipeFileName` 统一生成确定性 recipe 身份（无名/重名按稳定下标消歧），
  数据块行号 = 原 glTF 材质下标。
- 导出器遇到已存在的 recipe/material_data 不覆盖，继续在包中显式引用原路径；贴图转换结果 `.Tex2D` 已存在时跳过覆盖，
  以保护 DamagedHelmet 手工 ORM 等人工修改资产。未支持的非 PBR 材质仍写出显式预期 recipe 路径但不伪造文件，
  运行期会报告可定位的材质回退。
- 已用 Release GLTFConvert 在会话 staging 重导 `ABeautifulGame`、`DamagedHelmet`、`FlightHelmet`（`--cluster-lod --no-images`），
  保留原有 `.geometry`（测试新描述符时回拷旧几何以隔离 ABI）、配方、数据块和贴图，校验哈希未变化。
  本地 `res` 的旧 `.model` 未覆盖；由于不再兼容旧包，需按上述命令重新导出后才能运行新引擎。

### 10.5 材质错误分类与回退

- 结构错误（版本/目录/范围/stride/索引/路径/必需表缺失）拒绝整包并报告 `ModelPackView` 错误码、表号与行号；不可降级为材质错误。
- 结构合法但材质资源不可用：按统一规则生成 `ErrorChecker3D` 棋盘格配方并记录失败种类，单个坏材质不影响其他材质与几何：
  - recipe 缺失/无法加载/无可用来源 → `MissingMaterialSource`（洋红）
  - 领域不可解析/错误 → `UnknownMaterialDomain`（橙）
  - 必需纹理缺失（资源 ID 为空或包内必需 `.Tex2D` 文件不存在）→ `MissingTextureResource`（青）
  - 必需 material_data 缺失或失败 → `MissingMaterialData`（红，新增）
  - material_data 行号越界或绑定失败 → `InvalidMaterialDataRow`（棕，新增）
- 已有几何级缺失法线/UV 规则仍为黄/蓝。`SelfContainedModelMaterials::errors` 与 `HasErrors()` 保留降级状态与日志，
  不把资源失败伪装成成功；错误详情包含模型目录、材质行、展示名、recipe/data 路径与行号。
- 运行时异步纹理进入 `LoadFailed` 后，渲染配方刷新路径可按 `MissingTextureResource` 替换为错误棋盘格；仍处于
  `Loading/MetaOnly` 的正常在途不误报。

### 10.6 验证摘要

- Debug 构建通过：`ULRE.SceneGraph` / `GLTFConvert` 及相关示例、测试目标；Release `GLTFConvert` 构建通过。
- 回归通过：`TestModelDependencyExtractor`（MDL3 显式依赖、共享去重、重复提取、旧魔数/保留表/重复表/范围/stride/坏索引/坏材质负例、未知可选扩展）、
  `TestModelLoadPlan`（正则任务构成与拓扑序、缺失配方计划降级、坏输入拒绝）、`TestModelMaterialBinding`
  （缺失 recipe/data/坏行/缺失纹理五类分类回退与健康材质保留）、`TestModelAsset`、`TestModelStreamingSystem`、
  `TestRenderStrategyTable`、`TestMaterialTextureFallback`、`TestCSMIncrementalPass`。
- 实跑（有限帧）：staged `ABeautifulGame` 在 `LoadModel` 默认异步与 `LS_SYNC=1` 同步模式下均以 15 几何/15 配方/15 数据行加载成功；
  staged `DamagedHelmet`、`FlightHelmet` 示例加载成功；staged `FlightHelmet` 删除一个必需贴图时日志记录
  `missing_texture_resource` 并继续以错误棋盘格运行；删除一个 recipe 时记录 `missing_material_source` 且其余材质健康。
- 说明：staged `DamagedHelmet` 的第 40 帧自检摘要 `0x0F446619FD94D26B` 与历史固定基线 `0x93FE048E22AEAFB8` 不同
  （两次运行结果一致），该基线差异未归因于本次模型包契约改动，需独立核查/重录。
