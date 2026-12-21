# SKILL: PhaseGraph 与渲染相位分段

## 目标

理解 `PhaseGraph` / `PhaseSlice` 的真实职责边界：它只描述 **CPU 侧 ExecutionPhase 分段**，
不负责渲染目标切换、附件、Barrier 或 Vulkan 物理 Pass。

## 核心概念

### PhaseSlice

```cpp
struct PhaseSlice
{
    ExecutionPhase startPhase;   // 起始相位（含）
    ExecutionPhase endPhase;     // 结束相位（含）
};
```

只有 `(startPhase, endPhase)` 两个字段。历史上出现过的 `renderTarget` / `enabled` /
`runUpdate` / `submitTransforms` / `runRender` / `onBeforePass` / `onAfterPass` **均已删除**，
不要恢复。

### PhaseGraph

```cpp
struct PhaseGraph
{
    ValueArray<PhaseSlice> slices;   // 有序切片序列
    void Add(const PhaseSlice& slice);
};
```

`PhaseGraph` 是切片容器，不是现代引擎意义上的资源图：
没有资源节点、没有自动 Barrier、没有跨 Phase 的依赖拓扑。

## 与物理 Pass 的分工

| 层 | 负责 | 入口 |
|---|---|---|
| `PhaseGraph` / `PhaseSlice` | 哪些系统相位在绘制区执行、按什么顺序 | `ECSContext::ExecutePhaseGraph` |
| `FramePassScheduler` | 真正的 Graphics Pass、附件初态、Barrier、提交 | `AddGraphicsPass` / `Execute` |
| `TargetPassRequest` + `RenderTo` | 离屏/阴影 pass 的目标、相机、剔除、移动性覆盖 | `ECSContext::RenderTo` |
| `RenderPassScopeState` | 当前 pass 的相机槽 / mobility / 阴影身份 | `Runner().PassScope()` |

**命名契约**：带 `Phase` 的是 CPU 时序分层；带 `Pass` 的是 GPU 物理通道。

## 固定分段（当前实现）

`CreateAdaptivePhaseGraph()` 输出固定、互不重叠的五段，与场景内容无关：

```
RenderDrawSubmit  → Scene（3D 场景图元 / 线条 / 常规文本）
RenderDebug       → Gizmo（无深度覆盖图元）
RenderUI2D        → 2D UI / HUD 文本
RenderOverlay     → 全屏覆盖文字（PROF）
RenderStat        → 统计系统
```

场景内容只影响 **系统组启用状态**，不影响切片数量与顺序。

## 使用方式

```cpp
// 每帧主入口
world.Render(deltaTime, pre_render);

// 内部顺序：
//   GatherSceneStats + AdaptivePhaseGraphCache（结构脏且哈希变化才重建）
//   BeginManagedRenderFrame（变换/相机/Collect/Batch/Upload/FrameSync 各跑一次）
//   ExecutePhaseGraph（按 slice 顺序执行 Render 相位）
//   EndManagedRenderFrame（提交）
```

自定义分段：

```cpp
PhaseGraph graph;
graph.Add(PhaseSlice(ExecutionPhase::RenderDrawSubmit, ExecutionPhase::RenderDrawSubmit));
graph.Add(PhaseSlice(ExecutionPhase::RenderUI2D,      ExecutionPhase::RenderUI2D));
```

注意：`ECSContext::Render(dt, const PhaseGraph&, pre_render)` 是私有路径，
应用层正常使用 `Render(dt, pre_render)`。

## 自适应缓存

```cpp
auto& cache = world.Runner().GetAdaptivePhaseGraphCache();
cache.MarkDirty();                    // 实体/组件结构变化
bool rebuild = cache.NeedsRebuild(stats.GetHash());
```

`ECSContext::MarkTopologyChanged(...)` 已包含标脏，一般不需要手动调用。

## 相关 API

| 函数 | 说明 |
|---|---|
| `GatherSceneStats(ECSContext*)` | 扫描实体组件，得到活跃系统组集合 |
| `CreateAdaptivePhaseGraph(context, stats)` | 推导组开关并生成固定五段 |
| `EnsureSystemGroupsRegistered(context)` | 幂等补齐组元数据（建图前自动调用） |
| `ECSContext::RenderTo(const TargetPassRequest&)` | 跨 RT / 阴影 pass 的唯一入口 |

## 调试

打开 `ULRE_DEBUG.toml` 的 `channels.phasegraph`：

```toml
phasegraph = true
```

输出：组注册清单、活跃组、帧起止、每个 slice 的完成记录。

## 参考源码

- `inc/hgl/ecs/core/render/PhaseGraph.h` — `PhaseSlice` / `PhaseGraph` / `SceneStats`
- `inc/hgl/ecs/core/AdaptivePhaseGraphCache.h` — 自适应缓存
- `src/ecs/core/render/PhaseGraph.cpp` — 分段生成与录制
- `src/ecs/render/vulkan/ContextRender.cpp` — 帧主入口
- `inc/hgl/ecs/support/render/FramePassScheduler.h` — 物理 Pass 调度
