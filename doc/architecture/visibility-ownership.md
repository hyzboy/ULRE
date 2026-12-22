# 可见性数据与算法归属（P13）

- 纯无设备包围体算法 `BoundingVolumeCull` 归 `ULRE.Render.Planning`（`hgl::render::planning`），不包含实体、设备或注册表类型。
- 变换/可见性存储与实体反向索引归 `ULRE.World.Core`；`BoundingBoxAccessor`、`BoundingBoxDataStorage` 与 `VisibilityDataStorage`、`TransformDataStorage` 不再归 `ULRE.ECS.Core`。
- GPU 剔除结果及 HZB/诊断历史留在执行/诊断层；P14 已将 `HistoryVisibilityBuffer` 与 `CullDiagnosticContract`/HZB oracle 等迁至 `ULRE.Render.CullDiagnostics`，见 `doc/architecture/cull-observation-layer.md`。
- 本包未添加 CPU 回读，也未改变统一剔除判定；已有 GPU 剔除输入与输出路径保持原实现。
