# 场景折线/曲线系统（SceneCurve）

> 相关代码：
> - CPU 核心库：`CMMath/inc/hgl/curve/CurveTypes.h`、`CurveDocument.h`、`CurvePath.h`、`CurveExchange.h`；实现位于 `CMMath/src/curve/`
> - 世界级预览管理：`inc/hgl/ecs/support/curve/SceneCurveManager.h`、`SceneCurveSystems.h`；实现位于 `src/ecs/support/curve/`
> - 示例：`example/DebugDraw/RenderSceneCurves.cpp`
> - 测试：`TestCurveEvaluator`、`TestCurvePath`、`TestCurveDocument`、`TestCurveExchange`、`TestSceneCurveContract`

## 1. 定位与边界

曲线 CPU 核心位于 `CMMath` 的 `hgl/curve` 模块，是纯 CPU、无 Vulkan/ECS 依赖的曲线数据与查询库，为编辑器场景曲线、轨迹和 Spline Mesh 提供统一权威数据：

- 支持 `Polyline`、`CubicBezier`、`CubicHermite`、`NURBS` 一维曲线。
- CPU 求值/采样结果可绘制、可烘焙、可按弧长/时间查询；不实现 NURBS 曲面、GPU 求值或曲线细分 shader。
- 世界级 `SceneCurveManager` 持有一个 `CurveDocument` 与独立原生 LineList 预览，不创建 Entity/Component；与 `DebugLineShapeManager` 完全分离。
- 绘画复用 `VertexPaletteLines + linelist_128.mesh`、调色板颜色、1px 实线、单 LineBuffer 合并 dispatch；无新 shader/TaskShader。
- 提供 Blender/Unreal 纯 CPU 数据适配与有损诊断；不写 `.blend`/`.uasset`，不提供插件或独立编辑器 GUI。编辑器前端调用文档/管理器 API 完成交互。

曲线核心作为 `CMMath` 库的一部分编译与链接；ULRE 侧仅保留 `SceneCurveManager` / `SceneCurveSystems` 渲染集成，不再存在 `ULRE.Curve` 目标。曲线数组与诊断字符串使用 CMMath 自带的 HGL 分配容器，避免 `CMMath` 反向依赖 `CMCore`。

## 2. 数据模型

`CurveData` 是单条曲线权威数据：

| 字段 | 说明 |
|---|---|
| `kind` | `Polyline`、`CubicBezier`、`CubicHermite`、`Nurbs` |
| `space` | `Curve3D` 或 `Curve2D`（2D 要求本地 z≈0） |
| `closed` | 开/闭；NURBS 的 `closed` 表示周期均匀节点回绕 |
| `explicit_keys` | 可选归一化参数 key（仅开放非 NURBS），首尾固定 0/1，严格递增 |
| `degree` / `weights` / `knots` | 仅 NURBS 使用：阶数、对应控制点权重（>0）、完整节点向量 |
| `nodes` | 有序 `CurveNode` 数组，节点数 <= 4096 |

`CurveNode`：

- `id`：文档内稳定节点 ID。
- `position`：局部位置。
- `handle_in/handle_out`：Bezier 控制柄相对节点位置的偏移；`handle_mode` 为 `Free/Aligned/Vector/Auto`。
- `arrive_tangent/leave_tangent`：Hermite 到达/离开切线，对局部段参数 `u∈[0,1]` 求导。
- `interp`：Hermite 从该节点到下一节点的插值方式：
  - `Linear`：直线段；
  - `Constant`：保持当前节点位置到段末，再跳到下一节点（显式不连续，路径烘焙记录 `break_before`，不生成斜线连接）；
  - `CurveCustom`：使用 `leave_tangent`/`arrive_tangent`；
  - `CurveAuto`：均匀参数自动切线（相邻位置中心差分）；
  - `CurveClamped`：自动切线在方向反转处归零并限制长度，抑制过冲。
- `key`：归一化参数 key，`explicit_keys=true` 时生效。
- `attributes`：`width`、`roll_rad`、`scale`、可选 `rotation_euler_deg`；仅用于轨迹/Spline Mesh/交换元数据，不改变几何求值。

UB 容差/上限：求值中非法输入返回 `CurveStatus`，不产生 NaN；节点上限 4096，NURBS degree 上限 64，细分段数在 API 内夹取或按最大段数失败。

## 3. CPU 求值与路径查询

### 3.1 参数求值（`CurveTypes.h` / `CurveEvaluator.cpp` / `CurveNurbs.cpp`）

- `EvaluateCurve(curve, normalized_t, out)`：`t∈[0,1]` 求位置、对 t 导数、归一化切线、段索引/段参数；闭合曲线 `t=1` 回到起点。
- `EvaluateCurveSegment(curve, segment_index, segment_t, out)`：Polyline/Bezier/Hermite 单段求值。
- `EvaluateCurveNative(curve, native_u, out)`：NURBS 在节点向量域 `[U[p], U[ext]]` 求值；其他类型映射到归一化参数。
- NURBS 使用齐次坐标 de Boor 与齐次导数转有理导数；周期闭合曲线通过重复前 p 个控制点/权重并利用均匀节点域 `[p, N+p]` 实现闭合，首尾位置/切线连续。
- `EvaluateCurveAttributes` 沿参数线性插值宽度/滚转/缩放/旋转。
- `GetCurveBreakpoints` 返回归一化断点：普通曲线为段边界，NURBS 为节点跨度边界，升序含 0/1。

### 3.2 烘焙与查询（`CurvePath.h`）

`CurveBakeOptions`：容差 `tolerance>0`、`max_segments`（上限 1,000,000）、`max_depth`（1..30）。自适应细分检查四分点弦偏差与切向夹角；超过最大深度或段数返回 `SegmentLimitExceeded`，不静默截断。

`CurvePath` 保存采样点 `{parameter, distance, position, tangent, break_before}`、`total_length`、是否闭合/含断点。Polyline 与 Hermite Linear 段直接取端点；Constant 段在跳跃位置增加 `break_before=true` 且距离不增加的采样点，渲染与最近点查询不会跨断点连线。

- `EvaluateCurveAtDistance(curve, path, distance, wrap_closed, out)`：弧长距离查询；闭合曲线可回绕总长，开放曲线夹取两端；落点按区间线性插值参数并在精确曲线上重求位置/切线。
- `FindNearestOnCurve(curve, path, point, out)`：逐段求最近点/距离/参数/路径距离，跳过断点连接。
- 轨迹采样：
  - `SampleCurveFrames`：按采样数量/是否含终点返回稳定框架；
  - `SampleCurveFramesBySpacing`：按间距采样并包含终点；
  - `SampleCurveTrajectory(curve, path, keys, count, time, wrap, out)`：调用方提供分段线性 `{time, normalized_distance}` 映射，核心不绑定动画系统。
- 稳定框架 `CurveFrame`：位置、切线、法线、副法线、滚转、缩放、宽度、距离、参数。采用平行传输，显式 `initial_up`；初始上方向与切线平行时确定性回退；零切线由相邻采样差分补齐；闭合曲线计算整圈扭转并把校正均匀分摊到各采样，首尾法线接缝一致；节点 `roll_rad` 绕切线施加。
- 世界变换：
  - `TransformCurvePositionToWorld` / `TransformCurveDirectionToWorld` / `TransformCurveFrameToWorld`；
  - 非均匀缩放世界矩阵下对切线/法线/副法线在**世界空间**重新归一化，不直接使用局部切线。
- Spline Mesh 接口：`BuildSplineMeshSections` 按段数输出每段 `start/end_position`、`start/end_tangent`、`start/end_normal/binormal`、`start/end_scale`、`start/end_roll_rad`、距离区间；只提供 CPU 数据，不生成网格。

## 4. 可编辑文档（`CurveDocument.h`）

- 曲线句柄 `{index, generation}` 防槽位复用误命中；节点 ID 在文档内唯一且稳定，插入/删除/撤销后既有节点的 ID 不串位。
- 文档方法每次调用是一次事务：非法参数/非法拓扑原子失败，不推进 revision、不写历史。
- API：`CreateCurve`、`DestroyCurve`、`Clear`、`GetCurve`、`GetWorldMatrix`、`GetCurveWorld`、`GetCurveRevision`、`SetWorldMatrix`、`SetVisible`；`GetActiveHandles`。
- 编辑：
  - 通用：`SetNodePosition`、`SetNodeAttributes`、`SetClosed`、`InsertNodeAfter`、`RemoveNode`；
  - Bezier：`SetBezierHandle`、`SetHandleMode`。`Auto` 根据相邻节点计算切线/3 切柄；显式拖动 Auto 节点控制柄会切到 `Free`；`Aligned` 保持相反方向与各自长度，`Vector` 保持相反方向且等长；
  - Hermite：`SetHermiteTangent`、`SetNodeInterp`、`SetExplicitKeys`、`SetNodeKey`；
  - NURBS：`SetNurbsWeight`、`SetNurbsDegree`（重建 canonical 节点向量）、`SetNurbsKnots`。插入/删除 NURBS 控制点时权重对应维护并重建默认节点向量。
- 历史：有界撤销/重做栈（默认 64，可 `SetHistoryLimit`），快照保存曲线/可见性/世界矩阵与选择；撤销/重做恢复数据和稳定 ID/选择，并推进全局 revision 使所有受影响缓存失效。新建/销毁曲线也可撤销。
- 选择：`CurveSelection{curve, node_id, part}`；`SetSelection` 校验句柄与节点存在。
- 命中测试（世界空间，先局部烘焙再变换世界）：
  - `PickPoint(world_point, tolerance, hits)` / `PickRay(origin, dir, tolerance, hits)`；
  - 支持 `Node`、`HandleIn/Out`、`TangentIn/Out`、`Body`，按优先级（节点 > 控制柄/切线 > 曲线本体）与距离排序；隐藏曲线不参与；Body 对每曲线仅返回最近一条命中。

## 5. 预览管理器与渲染（`SceneCurveManager` / `SceneCurveSystems`）

- `SceneCurveManager`（`SceneCurve`）实现 `RenderPipelineBase`，世界级持有 `CurveDocument`、每曲线视觉槽与渲染缓存。
- 创建/编辑入口：`CreateCurve(desc, colors, world_matrix)`、`DestroyCurve`、`Clear`；文档编辑用 `GetDocument()`；渲染属性 `SetColorScheme`、`SetLayerSettings`、`SetSampling`、`SetVisible`、`SetWorldMatrix`。`GetCacheRebuildCount()` 观测缓存重建次数。
- 颜色角色 `CurveColorScheme`（调色板索引 0..255）：
  | 角色 | 默认颜色 | 用途 |
  |---|---|---|
  | Body | GoldenYellow | 曲线本体 |
  | ControlPolygon | LightGray | 控制多边形 |
  | Node | White | 节点十字标记 |
  | Handle | Cyan | Bezier 控制柄 / Hermite 切线叠加 |
  | FrameTangent | BlenderAxisRed | 轨迹/分段框架切线 |
  | FrameNormal | BlenderAxisGreen | 法线 |
  | FrameBinormal | BlenderAxisBlue | 副法线 |
- 图层 `CurveRenderLayer`：`CurveLayer_Body`、`CurveLayer_ControlPolygon`、`CurveLayer_Nodes`、`CurveLayer_Handles`、`CurveLayer_Frames`；默认前四层，示例为轨迹曲线开启 Frames。采样设置 `SceneCurveSamplingSettings` 包含烘焙容差/最大段数、框架采样数、初始上方向、节点标记大小、框架轴长度。
- 缓存：
  - 每曲线 `RenderCache` 记录 `generation/revision/layers/sampling` 与烘焙后的世界空间 `SceneCurveLineSegment`；
  - `RunBuild` 只当曲线 revision、句柄 generation、图层或采样设置变化时重建该曲线缓存（`cache_rebuild_count_` 递增），静态帧零重建；
  - 颜色变化只重写顶点颜色，不重建曲线采样缓存。
  - Body 尊重 `break_before`（Constant 不连续不连线）；ControlPolygon 按段连接控制点；Node 绘制三轴小十字；Handle 绘制 Bezier 控制柄/非零 Hermite 切线；Frames 使用 CPU `SampleCurveFrames`+世界框架变换。
- 合并绘制：所有可见曲线缓存线段写入单一 LineBuffer（`VertexPaletteLines` 顶点 ABI：Position V3F + Color R8_UINT + TransformID R32_UINT；世界矩阵 CPU 烘焙、TransformID=0），每帧最多一次 `DrawMeshTasks`；空集/全隐藏零 GPU 初始化。
- 渲染门禁与用途：`ComputeSimpleLineDispatchPlan` 校验派发上限；`draw_ready = build_ok && params_row_ok && command_ok`；绘制前 `RecordGeometryReadUses` 与 `RecordBufferReadUse`；使用 `MakeLineMeshConfig()`。
- 系统接入：`SceneCurveBuildSystem` 在 `ExecutionPhase::RenderBatch` 调 `RunBuild`；`SceneCurveRenderSystem` 在 `ExecutionPhase::RenderDrawSubmit` 调 `Render`；两者不设置 `RenderElementType`，在 `DefaultSystems.cpp::EnsureCoreEcsSystems` 中注册，不依赖组件活跃度。
- 缓冲扩容/退休复用 `LineBufferCommon` 的候选创建、容量粒度、有界退休与 `BufferManager` 托管路径。

## 6. Blender / Unreal 数据适配（`CurveExchange.h`）

纯 CPU DTO 与转换函数，不修改源 `CurveData`；`CurveExchangeResult` 返回 `Exact` / `Approximated(max_error + diagnostic)` / `Unsupported(diagnostic)`，失败时输出清空。

公共选项：`unit_scale`（>0，源单位->目标单位；Unreal 厘米场景传 100）、`unreal_left_handed`（默认 true，对 Y 取反转换手性）、近似容差/最大段数与 `allow_approximation`。

### Blender

`BlenderSplineData`：`Poly/Bezier/Nurbs`、`cyclic`、`order_u`、`use_endpoint_u`、`use_bezier_u`、点列表 `co`/绝对 `handle_left/right`/`handle_type`/`weight`。

| ULRE | Blender 输出 | 状态/说明 |
|---|---|---|
| Polyline | Poly | `Exact`；坐标乘 `unit_scale`，`cyclic` 保留 |
| CubicBezier | Bezier | `Exact`；绝对控制柄 = `(pos+offset)*scale`，模式 Free/Aligned/Vector/Auto 直接映射 |
| CubicHermite（非 Constant） | Bezier | `Exact`；每段 `P1=P0+T0/3`、`P2=P3-T1/3` 写入左右柄，逐段参数 u 一致 |
| CubicHermite 含 Constant | - | `Unsupported`：单个连续 Blender spline 无法表达跳跃 |
| NURBS canonical（开口 clamped/闭口 periodic） | Nurbs | `Exact`；`order_u=degree+1`、`use_endpoint_u=!cyclic`、权重保留 |
| NURBS 自定义节点向量 | Poly 采样（允许近似时） | `Approximated`，`max_error≈tolerance*scale`，诊断说明有损；禁止近似则 `Unsupported` |

反向 `ConvertFromBlender`：支持 Poly/Bezier/canonical NURBS（含 cyclic/endpoint 开关）；反转缩放与柄偏移；Blender 非 endpoint 的开放 NURBS、`use_bezier_u` 等不可表达形式返回 `Unsupported`；cyclic NURBS 映射为 ULRE 周期 NURBS。

### Unreal

`UnrealSplineData`：`closed_loop` + `UnrealSplinePoint` 列表（`input_key`、`position`、`arrive_tangent`、`leave_tangent`、`rotation_euler_deg`、`scale`、`type`）。`type` 对应 `Linear/Curve/Constant/CurveClamped/CurveCustomTangent`。切线是**对输出 input_key 域求导**：若段归一化局部切线为 T 且 key 跨度 dt，则输出切线=T/dt。

| ULRE | Unreal 输出 | 状态/说明 |
|---|---|---|
| Polyline | Linear 点 | `Exact`；闭合映射 `closed_loop` |
| CubicBezier | `CurveCustomTangent` 点 | `Exact`；段起点切线 `3*handle_out/dt`，终点切线 `-3*handle_in/dt`，与 Hermite 三次等价 |
| CubicHermite | 逐点插值类型 + 到达/离开切线 | Linear/Constant/Custom 为 `Exact`；Auto/Clamped 携带切线但目标可能按自身公式重算，标记 `Approximated` 并给出诊断 |
| NURBS | 按弧长采样的 Linear 点 | 允许近似时 `Approximated`，key=distance/total，误差容限=approximation_tolerance；否则 `Unsupported` |

坐标/属性转换：Unreal RH->LH 默认对 Y 取反，位置/切线乘 `unit_scale`；欧拉旋转属性按反射转换 `(-rx, ry, -rz)`；scale 保留。`ConvertFromUnreal` 对开放曲线归一化 input key 到 [0,1] 并按 `span` 还原局部切线；拒绝非递增 key/非有限值/非法 scale；闭合 loop 的 key/切线归一化标记 `Approximated`。

说明：自动/Clamped 切线公式在不同工具间可能存在参数化差异，因此适配器明确区分精确形状与目标重算，不伪装为无损；原生插件/文件写入不在本系统范围。

## 7. 示例与测试

`example/DebugDraw/RenderSceneCurves.cpp`（目标 `RenderSceneCurves`）展示 6 条曲线：

1. 开放 3D Polyline；
2. 闭合 Polyline；
3. CubicBezier（控制柄、Aligned 模式；启动时通过 `CurveDocument` 演示节点移动、Undo 恢复、Redo 再应用并设置选择）；
4. CubicHermite 混合模式（`CurveCustom` → `Linear` → `Constant` 不连续保持）；
5. NURBS 加权有理二次精确圆（控制多边形与节点）；
6. 轨迹/Spline Mesh 示例 Hermite（开启 Frames 图层，显示稳定切/法/副法线框架），并用 CPU 验证 `BuildSplineMeshSections`（6 段）与 `SampleCurveTrajectory`（分段线性时间映射）。

运行自检：

```
set SCENE_CURVES_SELFCHECK=1
RenderSceneCurves.exe
```

自检在有限帧内校验 `curves=6`、`draw_ready`、`lines>0`、回读非清屏像素阈值、连续 3 帧 FNV1a 哈希一致，以及静态帧 `cache_rebuilds` 不增长；当前实测 325 lines、non_clear=1178、连续 3 帧哈希一致并退出 0（最终以实际运行日志为准）。

纯 CPU 测试：

- `TestCurveEvaluator`（源文件位于 `CMMath/tests/`）：Polyline/Bezier/Hermite/NURBS 求值、切线与非法参数；有理二次圆恒半径、闭合周期首尾一致。
- `TestCurvePath`：长度/距离/最近点、最大段数拒绝、Constant 断点、框架稳定与闭合接缝校正、初值平行回退、轨迹映射、Spline Mesh 分段、世界变换。
- `TestCurveDocument`：句柄/节点稳定 ID、编辑/Undo/Redo/历史上限、原子失败、Bezier 柄模式、Hermite key/闭合、NURBS 权重/阶数/节点/插入删除、世界空间命中优先级。
- `TestCurveExchange`：Blender Poly/Bezier/NURBS 精确与近似映射、Hermite→Bezier 形状一致、Constant 拒绝；Unreal 类型/切线/坐标/手性/缩放、非单位 key、NURBS 近似开关、非法输入拒绝。
- `TestSceneCurveContract`：管理器句柄/颜色/图层/采样校验、无 Entity/Component/TaskShader、复用调色板 LineList/派发/用途门禁/独立缓存重建与系统注册契约。

## 8. 已知边界

- 无 NURBS 曲面、GPU 求值、曲线求交/偏移/倒角/曲面蒙皮生成；Spline Mesh 仅提供 CPU 分段与框架数据。
- 无编辑 GUI/鼠标视图操控器/面板；交互由上层编辑器调用文档与管理器 API。
- Constant 跳跃在轨迹采样中同距离处有左右位置，按弧长查询返回断点后位置；需要区分左右极限的消费方应按段参数查询。
- 闭合曲线框架校正假设没有净节点滚转；如首尾 roll 不同，会体现为设计的名义扭转。
- `SceneCurveManager` 与现有 `DebugLineShapeManager` 一样在主线程构建/绘制；不提供线程安全编辑并发。
- Blender/Unreal 自动切线模式仅按上述约定转换并显式标记近似；不保证目标工具重新编辑后的自动切线形状与 ULRE 相同。
