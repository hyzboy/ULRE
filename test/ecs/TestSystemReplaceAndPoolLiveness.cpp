// TestSystemReplaceAndPoolLiveness.cpp —— §1 无争议补充项 S1 / S2 的判据用例
//
// S1：系统替换必须按**键（类型）**摘旧实例 —— 同类型注册两次后，`systems_by_element_type`
//     里只应留新实例；组开关（`SetSystemGroupEnabled`）不得再碰被替换掉的旧实例。
// S2：裸行池 `Row()` 必须验活跃（`DestroyRow` 之后返回 nullptr，与 `SharedComponentPool` 语义一致）；
//     且 `DestroyRowAt` 必须**先摘宿主再析构**（原顺序是对已结束生命周期的对象写基类子对象）。
//
// 判据（红的样子）：S1 红 = 「替换后 element-type 列表有 2 个实例」或「组开关改到了旧实例」；
//                  S2 红 = 「DestroyRow 后 Row() 仍返回非空（悬垂指针）」；
//                  S2-b 红 = DestroyRowAt 里 SetOwner 出现在 ~T() 之后。
#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/render/SystemGroupPolicy.h>
#include <hgl/ecs/core/render/PhaseGraph.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/system/System.h>
#include <hgl/ecs/core/system/SystemOrderPlanner.h>
#include <hgl/ecs/support/storage/ComponentPool.h>
#include <hgl/ecs/components/GeometryData.h>
#include <hgl/ecs/support/line/LineCollectSystem.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <fstream>
#include <iterator>
#include <string>
#include <vector>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::vulkan;

using namespace hgl;
using namespace hgl::ecs;

namespace hgl::ecs
{
    struct RenderPassSetupTestAccess
    {
        static void Activate(ECSContext &context) { context.active = true; }
    };
}

namespace
{
    ValueArray<int> scheduled_updates;

    class LateProbeSystem final : public System
    {
    public:
        LateProbeSystem() : System("LateProbeSystem") { SetExecutionPhase(ExecutionPhase::TickTransform); }
        void Update(float) override { scheduled_updates.Add(3); }
    };

    class DependentProbeSystem final : public System
    {
    public:
        DependentProbeSystem() : System("DependentProbeSystem")
        {
            SetExecutionPhase(ExecutionPhase::TickInput);
            AddDependency<LateProbeSystem>();
        }
        void Update(float) override { scheduled_updates.Add(1); }
    };

    class MiddleProbeSystem final : public System
    {
    public:
        MiddleProbeSystem() : System("MiddleProbeSystem") { SetExecutionPhase(ExecutionPhase::TickPhysics); }
        void Update(float) override { scheduled_updates.Add(2); }
    };

    class GroupProbeSystem final : public System
    {
    public:
        explicit GroupProbeSystem(const char *element_type)
            : System(element_type)
        {
            SetExecutionPhase(ExecutionPhase::TickInput);
            SetRenderElementType(element_type);
        }
    };

    class GroupProbeSystemB final : public System
    {
    public:
        explicit GroupProbeSystemB(const char *element_type)
            : System(element_type)
        {
            SetExecutionPhase(ExecutionPhase::TickInput);
            SetRenderElementType(element_type);
        }
    };

    bool read_text_file(const char *path, std::string &out)
    {
        std::ifstream fis(path, std::ios::binary);

        if (!fis)
            return false;

        out.assign(std::istreambuf_iterator<char>(fis), std::istreambuf_iterator<char>());
        return true;
    }

    /// S1-b 探针系统：替换时旧实例必须收到一次 Shutdown（否则它持有的
    /// GPU 缓冲/纹理/监听器在 sys_map 覆盖后永远没人释放）。
    class ReplaceProbeSystem final : public System
    {
    public:

        int shutdown_count = 0;

        ReplaceProbeSystem() : System("ReplaceProbeSystem")
        {
            SetExecutionPhase(ExecutionPhase::TickTransform);
        }

        void Shutdown() override
        {
            ++shutdown_count;
        }
    };
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestSystemReplaceAndPoolLiveness"));

    {
        ComponentPoolRegistry registry;
        if (registry.Get<GeometryData>() || registry.Get(ComponentType::None))
        {
            GLogError(u8"Component pools must be created lazily");
            return 1;
        }
        auto *pool = registry.Ensure<GeometryData>();
        if (!pool || registry.Ensure<GeometryData>() != pool || !pool->Create(nullptr))
        {
            GLogError(u8"Component pool registration failed");
            return 1;
        }
        registry.Clear();
        if (registry.Get<GeometryData>() || registry.Ensure<GeometryData>()->GetActiveCount() != 0)
        {
            GLogError(u8"Component pool registry did not clear its slots and rows");
            return 1;
        }
    }

    {
        SystemScheduleState schedule;
        schedule.AddDependency(false, 1, 2);
        schedule.AddDependency(false, 1, 2);
        schedule.AddDependency(false, 1, 1);
        schedule.AddDependency(true, 1, 3);
        const auto *tick = schedule.Dependencies(false).GetValuePointer(1);
        const auto *render = schedule.Dependencies(true).GetValuePointer(1);
        if (!tick || tick->GetCount() != 1 || (*tick)[0] != 2
            || !render || render->GetCount() != 1 || (*render)[0] != 3
            || !schedule.Dirty(false) || !schedule.Dirty(true)
            || schedule.NextInsertionOrder() != 1 || schedule.NextInsertionOrder() != 2)
        {
            GLogError(u8"System schedule dependency or insertion state is incorrect");
            return 1;
        }
        schedule.RemoveDependencies(false, 1);
        if (schedule.Dependencies(false).GetValuePointer(1)
            || !schedule.Dependencies(true).GetValuePointer(1))
        {
            GLogError(u8"System schedule removed dependencies from the wrong phase");
            return 1;
        }
    }

    {
        SystemOrderPlanner planner;
        planner.AddSystem(1, 0, 0, 1);
        planner.AddSystem(2, 0, 0, 2);
        planner.AddSystem(3, 1, 0, 3);
        if (planner.AddDependency(1, 3) != SystemOrderPlanner::DependencyResult::Added
            || planner.AddDependency(1, 99) != SystemOrderPlanner::DependencyResult::MissingDependency
            || planner.AddDependency(99, 1) != SystemOrderPlanner::DependencyResult::MissingDependent)
        {
            GLogError(u8"System ordering dependency resolution failed");
            return 1;
        }
        ValueArray<int> order;
        if (!planner.Build(order) || order.GetCount() != 3
            || order[0] != 1 || order[1] != 2 || order[2] != 0)
        {
            GLogError(u8"System ordering did not honor dependencies and phase ordering");
            return 1;
        }
        planner.AddDependency(3, 1);
        if (planner.Build(order) || order.GetCount() != 3
            || order[0] != 0 || order[1] != 1 || order[2] != 2)
        {
            GLogError(u8"System ordering did not fall back on a dependency cycle");
            return 1;
        }
    }

    {
        ECSContext context;
        context.RegisterSystem<DependentProbeSystem>();
        context.RegisterSystem<MiddleProbeSystem>();
        context.RegisterSystem<LateProbeSystem>();
        RenderPassSetupTestAccess::Activate(context);
        scheduled_updates.Clear();
        context.Tick(0);
        if (scheduled_updates.GetCount() != 3 || scheduled_updates[0] != 2
            || scheduled_updates[1] != 3 || scheduled_updates[2] != 1)
        {
            GLogError(u8"ECS tick did not execute systems in planned dependency order");
            return 1;
        }
    }

    {
        SystemGroupActivity activity;
        const SystemGroupKey line_key = ToSystemGroupKey(SystemGroupID::Line);
        const SystemGroupKey text_key = ToSystemGroupKey(SystemGroupID::Text);
        const SystemGroupKey none_key = ToSystemGroupKey(SystemGroupID::None);

        activity.Add(none_key);
        activity.Add(line_key);
        activity.Add(line_key);
        activity.Add(text_key);
        activity.MarkInstalled(none_key);
        activity.MarkInstalled(line_key);
        if (activity.IsInstalled(none_key)
            || activity.Remove(line_key)
            || !activity.Remove(line_key)
            || !activity.Remove(line_key)
            || !activity.IsInstalled(line_key)
            || activity.IsInstalled(text_key))
        {
            GLogError(u8"System group activity counts or installation state are incorrect");
            return 1;
        }
        activity.Reset();
        if (activity.IsInstalled(line_key) || !activity.Remove(text_key))
        {
            GLogError(u8"System group activity reset did not clear all groups");
            return 1;
        }
    }

    // ── S1：同类型系统替换 ──────────────────────────────────────────────────
    {
        ECSContext ctx;

        auto old_system = ctx.RegisterSystem<LineCollectSystem>();

        if (!old_system)
        {
            GLogError(u8"S1 Failed: 首个系统注册失败");
            return 1;
        }

        const AnsiString element_type = old_system->GetRenderElementType();

        if (element_type.IsEmpty())
        {
            GLogError(u8"S1 Failed: 被测系统未声明 render element type（本用例失去判据）");
            return 1;
        }

        const NonTrivialValueArray<std::shared_ptr<System>> *systems =
            ctx.GetSystemRegistry().FindByElementType(element_type);

        if (!systems || systems->GetCount() != 1 || (*systems)[0].get() != old_system.get())
        {
            GLogError(u8"S1 Failed: 首注册后列表异常");
            return 1;
        }

        auto new_system = ctx.RegisterSystem<LineCollectSystem>();      // 替换同类型系统

        systems = ctx.GetSystemRegistry().FindByElementType(element_type);

        if (!systems || systems->GetCount() != 1)
        {
            GLogError(u8"S1 Failed: 替换后 element-type 列表不再只包含 1 个实例");
            return 1;
        }

        if ((*systems)[0].get() != new_system.get())
        {
            GLogError(u8"S1 Failed: 列表里剩的不是新注册的实例");
            return 1;
        }

        const SystemGroupID group = SystemGroupFromName(element_type.c_str());

        if (group == SystemGroupID::None)
        {
            GLogError(u8"S1 Failed: 元素类型 %s 不是系统组名（本用例依赖两者同名）", element_type.c_str());
            return 1;
        }

        ctx.SetSystemGroupEnabled(ToSystemGroupKey(group), false);

        if (new_system->IsEnabled())
        {
            GLogError(u8"S1 Failed: 组关闭没有作用到当前实例");
            return 1;
        }

        if (!old_system->IsEnabled())
        {
            GLogError(u8"S1 Failed: 组开关改到了**已被替换**的旧实例（僵尸仍被当成员关掉）");
            return 1;
        }

        ctx.SetSystemGroupEnabled(ToSystemGroupKey(group), true);

        if (!new_system->IsEnabled())
        {
            GLogError(u8"S1 Failed: 组重新打开没有作用到当前实例");
            return 1;
        }

        GLogInfo(u8"S1 Passed: 系统替换按类型摘旧实例成立（列表只留新实例 / 组开关不再碰到旧实例）。");
    }

    // ── S1-b：替换同类型系统时旧实例必须收到 Shutdown ──────────────────────
    {
        ECSContext ctx;

        auto first = ctx.RegisterSystem<ReplaceProbeSystem>();

        if (!first || first->shutdown_count != 0)
        {
            GLogError(u8"S1-b Failed: 首注册异常（shutdown=%d）", first ? first->shutdown_count : -1);
            return 1;
        }

        // 注册**同类型**的第二个实例 ⇒ 旧实例被摘出世界。
        auto second = ctx.RegisterSystem<ReplaceProbeSystem>();

        if (!second || second.get() == first.get())
        {
            GLogError(u8"S1-b Failed: 同类型替换没有产生新实例");
            return 1;
        }

        if (first->shutdown_count != 1)
        {
            GLogError(u8"S1-b Failed: 被替换的旧实例收到 %d 次 Shutdown（应为 1 —— 覆盖 sys_map "
                      u8"后它已不在世界里，资源永不释放）", first->shutdown_count);
            return 1;
        }

        if (second->shutdown_count != 0)
        {
            GLogError(u8"S1-b Failed: 新实例在注册期就被 Shutdown 了（%d 次）", second->shutdown_count);
            return 1;
        }

        GLogInfo(u8"S1-b Passed: 同类型替换会先 Shutdown 旧实例，新实例不受影响。");
    }

    // ── S2-a：两个池的 Row() 对已释放行都必须返回 nullptr ────────────────────
    {
        ComponentPool<GeometryData> pool;               // 裸行池（块内就地构造）

        const uint32_t handle = pool.Create(nullptr);

        if (handle == 0 || pool.Row(handle) == nullptr)
        {
            GLogError(u8"S2 Failed: 新建行后 Row() 应非空（handle=%u）", handle);
            return 2;
        }

        pool.DestroyRow(handle);

        if (pool.Row(handle) != nullptr)
        {
            GLogError(u8"S2 Failed: DestroyRow 后 Row(%u) 仍返回非空（指向已析构行的悬垂指针）", handle);
            return 2;
        }

        pool.DestroyRow(handle);                        // 重复释放仍是 no-op

        if (pool.GetActiveCount() != 0)
        {
            GLogError(u8"S2 Failed: 重复释放改变了活跃计数（%u）", pool.GetActiveCount());
            return 2;
        }

        SharedComponentPool<GeometryData> shared_pool;  // shared_ptr 行池（同一 T ⇒ 语义可直接对比）

        const uint32_t shared_handle = shared_pool.Create(nullptr);

        if (shared_handle == 0 || shared_pool.Row(shared_handle) == nullptr)
        {
            GLogError(u8"S2 Failed: shared 池新建行后 Row() 应非空（handle=%u）", shared_handle);
            return 2;
        }

        shared_pool.DestroyRow(shared_handle);

        if (shared_pool.Row(shared_handle) != nullptr)
        {
            GLogError(u8"S2 Failed: shared 池 DestroyRow 后 Row(%u) 仍返回非空", shared_handle);
            return 2;
        }

        GLogInfo(u8"S2-a Passed: 两个池的 Row() 对已释放行都返回 nullptr（语义对齐）。");
    }

    // ── S2-b：DestroyRowAt 的顺序（源码针 —— 运行期读已析构行同样不安全，故钉顺序）──
    {
        std::string src;

        if (!read_text_file("inc/hgl/ecs/support/storage/ComponentPool.h", src))
        {
            GLogError(u8"S2-b Failed: cannot open ComponentPool.h (run from repo root)");
            return 3;
        }

        const size_t owner_pos = src.find("static_cast<ComponentRow *>(row)->SetOwner(nullptr);");
        const size_t dtor_pos  = src.find("row->~T();");

        if (owner_pos == std::string::npos || dtor_pos == std::string::npos || owner_pos > dtor_pos)
        {
            GLogError(u8"S2-b Failed: DestroyRowAt 必须**先摘宿主再析构**"
                      u8"（SetOwner 位置=%zu / ~T() 位置=%zu）", owner_pos, dtor_pos);
            return 3;
        }

        GLogInfo(u8"S2-b Passed: DestroyRowAt 顺序成立（先 SetOwner(nullptr) 再 row->~T()）。");
    }

    // ── D2：渲染组策略与 Core 通用键 ────────────────────────────────────────
    {
        if (static_cast<uint32_t>(SystemGroupID::None) != 0
            || static_cast<uint32_t>(SystemGroupID::Primitive) != 1
            || static_cast<uint32_t>(SystemGroupID::Line) != 2
            || static_cast<uint32_t>(SystemGroupID::Text) != 3
            || static_cast<uint32_t>(SystemGroupID::Hierarchy2D) != 4
            || static_cast<uint32_t>(SystemGroupID::SplineMesh) != 5
            || static_cast<uint32_t>(SystemGroupID::Particle) != 6
            || static_cast<uint32_t>(SystemGroupID::DynamicMesh) != 7
            || kSystemGroupCount != 8
            || std::string(kSystemGroupNames[0]) != ""
            || std::string(kSystemGroupNames[1]) != "Primitive"
            || std::string(kSystemGroupNames[2]) != "Line"
            || std::string(kSystemGroupNames[3]) != "Text"
            || std::string(kSystemGroupNames[4]) != "Hierarchy2D"
            || std::string(kSystemGroupNames[5]) != "SplineMesh"
            || std::string(kSystemGroupNames[6]) != "Particle"
            || std::string(kSystemGroupNames[7]) != "DynamicMesh")
        {
            GLogError(u8"D2: system group IDs or names changed");
            return 4;
        }

        if (SystemGroupFromName("Primitive") != SystemGroupID::Primitive
            || SystemGroupFromName("Line") != SystemGroupID::Line
            || SystemGroupFromName("Text") != SystemGroupID::Text
            || SystemGroupFromName("Hierarchy2D") != SystemGroupID::Hierarchy2D
            || SystemGroupFromName("SplineMesh") != SystemGroupID::SplineMesh
            || SystemGroupFromName("Particle") != SystemGroupID::Particle
            || SystemGroupFromName("DynamicMesh") != SystemGroupID::DynamicMesh
            || SystemGroupFromName("Unknown") != SystemGroupID::None
            || SystemGroupFromName("") != SystemGroupID::None
            || SystemGroupFromName(nullptr) != SystemGroupID::None)
        {
            GLogError(u8"D2: system group name lookup or unknown-name handling changed");
            return 4;
        }

        if (GetComponentGroup(ComponentType::Geometry) != SystemGroupID::Primitive
            || GetComponentGroup(ComponentType::Lines) != SystemGroupID::Line
            || GetComponentGroup(ComponentType::SimpleLines) != SystemGroupID::Line
            || GetComponentGroup(ComponentType::Text) != SystemGroupID::Text
            || GetComponentGroup(ComponentType::Transform2D) != SystemGroupID::Hierarchy2D
            || GetComponentGroup(ComponentType::Layer2D) != SystemGroupID::Hierarchy2D
            || GetComponentGroup(ComponentType::Sprite2D) != SystemGroupID::Hierarchy2D
            || GetComponentGroup(ComponentType::SplineMesh) != SystemGroupID::SplineMesh
            || GetComponentGroup(ComponentType::InstancedSplineMesh) != SystemGroupID::SplineMesh
            || GetComponentGroup(ComponentType::ParticleEmitter) != SystemGroupID::Particle
            || GetComponentGroup(ComponentType::DynamicMesh) != SystemGroupID::DynamicMesh
            || GetComponentGroup(ComponentType::None) != SystemGroupID::None
            || GetComponentGroup(ComponentType::Transform) != SystemGroupID::None
            || GetComponentGroup(ComponentType::Camera) != SystemGroupID::None
            || GetComponentGroup(static_cast<ComponentType>(250)) != SystemGroupID::None)
        {
            GLogError(u8"D2: component-to-system-group policy changed");
            return 4;
        }

        const SystemGroupKey prim_key = ToSystemGroupKey(SystemGroupID::Primitive);
        const SystemGroupKey line_key = ToSystemGroupKey(SystemGroupID::Line);
        const SystemGroupKey text_key = ToSystemGroupKey(SystemGroupID::Text);
        const SystemGroupKey hierarchy_key = ToSystemGroupKey(SystemGroupID::Hierarchy2D);
        const SystemGroupKey none_key = ToSystemGroupKey(SystemGroupID::None);
        const SystemGroupKey unknown_key = ToSystemGroupKey(SystemGroupFromName("Unknown"));

        if (!none_key.IsNone() || !unknown_key.IsNone()
            || SystemGroupFromKey(line_key) != SystemGroupID::Line
            || SystemGroupFromKey(SystemGroupKey{99}) != SystemGroupID::None)
        {
            GLogError(u8"D2: generic group key conversion changed");
            return 4;
        }

        ECSContext ctx("GroupPolicyWorld");
        auto &registry = ctx.GetSystemRegistry();
        auto prim = std::make_shared<GroupProbeSystem>("Primitive");
        auto line_a = std::make_shared<GroupProbeSystem>("Line");
        auto line_b = std::make_shared<GroupProbeSystemB>("Line");
        auto text = std::make_shared<GroupProbeSystem>("Text");
        auto hierarchy = std::make_shared<GroupProbeSystem>("Hierarchy2D");
        auto unknown = std::make_shared<GroupProbeSystem>("UnregisteredGroup");
        registry.AddOrUpdate(801, prim);
        registry.AddOrUpdate(802, line_a);
        registry.AddOrUpdate(803, line_b);
        registry.AddOrUpdate(804, text);
        registry.AddOrUpdate(805, hierarchy);
        registry.AddOrUpdate(806, unknown);

        ctx.SetSystemGroupEnabled(line_key, false);
        if (line_a->IsEnabled() || line_b->IsEnabled()
            || !prim->IsEnabled() || !text->IsEnabled()
            || !hierarchy->IsEnabled() || !unknown->IsEnabled())
        {
            GLogError(u8"D2: disabling a generic group did not cover exactly all systems in that group (line_a=%d line_b=%d prim=%d text=%d hierarchy=%d unknown=%d)",
                      line_a->IsEnabled(), line_b->IsEnabled(), prim->IsEnabled(), text->IsEnabled(),
                      hierarchy->IsEnabled(), unknown->IsEnabled());
            return 4;
        }

        ctx.SetSystemGroupEnabled(line_key, false);
        ctx.SetSystemGroupEnabled(none_key, false);
        ctx.SetSystemGroupEnabled(SystemGroupKey{99}, false);
        if (line_a->IsEnabled() || line_b->IsEnabled()
            || !prim->IsEnabled() || !text->IsEnabled()
            || !hierarchy->IsEnabled() || !unknown->IsEnabled())
        {
            GLogError(u8"D2: None/unknown/empty generic group key changed other systems");
            return 4;
        }

        ctx.SetSystemGroupEnabled(line_key, true);
        if (!line_a->IsEnabled() || !line_b->IsEnabled())
        {
            GLogError(u8"D2: re-enabling a generic group failed");
            return 4;
        }

        ctx.SetSystemGroupEnabled(prim_key, false);
        ctx.SetSystemGroupEnabled(hierarchy_key, false);
        if (prim->IsEnabled() || hierarchy->IsEnabled()
            || !line_a->IsEnabled() || !text->IsEnabled())
        {
            GLogError(u8"D2: Primitive/Hierarchy2D group mapping was not bound at context construction");
            return 4;
        }

        // 多世界隔离：同名组在另一个世界拥有独立的活动计数、安装状态和系统快照。
        ECSContext world_a("GroupPolicyWorldA");
        ECSContext world_b("GroupPolicyWorldB");
        auto a_line = std::make_shared<GroupProbeSystem>("Line");
        auto b_line = std::make_shared<GroupProbeSystem>("Line");
        auto &registry_a = world_a.GetSystemRegistry();
        auto &registry_b = world_b.GetSystemRegistry();
        registry_a.AddOrUpdate(811, a_line);
        registry_b.AddOrUpdate(812, b_line);
        registry_a.AddGroupActivity(line_key);
        registry_a.AddGroupActivity(line_key);
        registry_b.AddGroupActivity(line_key);
        registry_b.AddGroupActivity(line_key);
        registry_a.MarkSystemGroupInstalled(line_key);
        registry_b.MarkSystemGroupInstalled(line_key);
        world_a.SetSystemGroupEnabled(line_key, false);
        if (a_line->IsEnabled() || !b_line->IsEnabled()
            || !registry_a.IsSystemGroupInstalled(line_key)
            || !registry_b.IsSystemGroupInstalled(line_key))
        {
            GLogError(u8"D2: system group snapshot enabled state leaked across worlds");
            return 4;
        }
        if (registry_a.RemoveGroupActivity(line_key)
            || registry_b.RemoveGroupActivity(line_key))
        {
            GLogError(u8"D2: system group activity counts leaked across worlds");
            return 4;
        }
        registry_a.ResetComponentDrivenGroups();
        if (registry_a.IsSystemGroupInstalled(line_key)
            || !registry_b.IsSystemGroupInstalled(line_key)
            || !registry_b.RemoveGroupActivity(line_key))
        {
            GLogError(u8"D2: resetting one world corrupted another world's group bookkeeping");
            return 4;
        }
    }

    // ── D3：固定 PhaseGraph 切片与场景统计无关，启用与缓存不跨世界 ─────────
    {
        ECSContext graph_world("FixedSliceWorld");
        ECSContext unaffected_world("FixedSliceOtherWorld");
        auto graph_prim = std::make_shared<GroupProbeSystem>("Primitive");
        auto graph_text = std::make_shared<GroupProbeSystem>("Text");
        auto graph_line = std::make_shared<GroupProbeSystem>("Line");
        auto other_prim = std::make_shared<GroupProbeSystem>("Primitive");
        graph_world.GetSystemRegistry().AddOrUpdate(901, graph_prim);
        graph_world.GetSystemRegistry().AddOrUpdate(902, graph_text);
        graph_world.GetSystemRegistry().AddOrUpdate(903, graph_line);
        unaffected_world.GetSystemRegistry().AddOrUpdate(911, other_prim);

        SceneStats empty_stats;
        const PhaseGraph empty_graph = CreateAdaptivePhaseGraph(&graph_world, empty_stats);
        if (graph_prim->IsEnabled() || graph_text->IsEnabled() || graph_line->IsEnabled()
            || !other_prim->IsEnabled())
        {
            GLogError(u8"D3: empty-scene group disable leaked or failed across worlds");
            return 5;
        }

        SceneStats populated_stats;
        populated_stats.active_render_groups.emplace("Primitive");
        populated_stats.active_render_groups.emplace("Text");
        populated_stats.active_render_groups.emplace("Hierarchy2D");
        populated_stats.active_render_groups.emplace("UnknownGroup");
        const PhaseGraph populated_graph = CreateAdaptivePhaseGraph(&graph_world, populated_stats);
        if (!graph_prim->IsEnabled() || !graph_text->IsEnabled() || graph_line->IsEnabled()
            || !other_prim->IsEnabled())
        {
            GLogError(u8"D3: per-world group enablement diverged from stats");
            return 5;
        }

        auto &cache_a = graph_world.Runner().GetAdaptivePhaseGraphCache();
        auto &cache_b = unaffected_world.Runner().GetAdaptivePhaseGraphCache();
        if (&cache_a == &cache_b || !cache_a.IsDirty() || !cache_b.IsDirty())
        {
            GLogError(u8"D3: phase graph cache was shared between worlds or not initially dirty");
            return 5;
        }
        cache_a.Store(empty_stats.GetHash(), PhaseGraph(empty_graph));
        cache_a.MarkClean();
        if (cache_a.IsDirty() || cache_a.NeedsRebuild(empty_stats.GetHash())
            || !cache_b.IsDirty())
        {
            GLogError(u8"D3: marking or storing one world's cache affected another world");
            return 5;
        }

        const ExecutionPhase expected[] =
        {
            ExecutionPhase::RenderDrawSubmit,
            ExecutionPhase::RenderDebug,
            ExecutionPhase::RenderUI2D,
            ExecutionPhase::RenderOverlay,
            ExecutionPhase::RenderStat,
        };

        if (empty_graph.slices.GetCount() != 5
            || populated_graph.slices.GetCount() != 5)
        {
            GLogError(u8"D3: adaptive phase graph no longer has the fixed 5 slices");
            return 5;
        }

        for (int i = 0; i < 5; ++i)
        {
            const PhaseSlice &a = empty_graph.slices[i];
            const PhaseSlice &b = populated_graph.slices[i];
            if (a.startPhase != expected[i] || a.endPhase != expected[i]
                || b.startPhase != expected[i] || b.endPhase != expected[i])
            {
                GLogError(u8"D3: phase slice %d changed with scene stats", i);
                return 5;
            }
            for (int j = 0; j < 5; ++j)
            {
                if (j != i && (a.startPhase == expected[j] || a.endPhase == expected[j]
                    || b.startPhase == expected[j] || b.endPhase == expected[j]))
                {
                    GLogError(u8"D3: phase slice %d overlaps another fixed phase", i);
                    return 5;
                }
            }
        }
    }

    GLogInfo(u8"=== System replace & pool liveness contracts passed! ===");
    return 0;
}
