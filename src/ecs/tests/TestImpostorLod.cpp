#include<hgl/ecs/support/impostor/ImpostorLod.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/support/cull/VisibilityDataStorage.h>
#include<hgl/math/Projection.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>

#include<glm/gtc/matrix_transform.hpp>
#include<cmath>
#include<cstring>

using namespace hgl;
using namespace hgl::ecs;
using namespace hgl::scene::impostor;

namespace
{
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError("[ImpostorLodCPU] %s", what);
        }
        return ok;
    }

    bool Near(const float a, const float b, const float eps = 1.0e-4f)
    {
        return std::fabs(a - b) <= eps;
    }

    bool TestPresentationFacts()
    {
        bool ok = true;
        const EntityID id(7u, 3u);
        ImpostorLodDecision loading{};
        loading.state = ImpostorLodState::Impostor;
        loading.use_impostor = true;
        loading.quad.draw_billboard = false;
        loading.fallback_reason = ImpostorStatusReason::ResourceNotReady;
        const presentation::FamilyPresentationFacts loading_facts =
            MakeImpostorPresentationFacts(id, loading, true);
        ok = Check(loading_facts.family == presentation::PresentationFamily::Impostor
                && loading_facts.stable_id == ((uint64_t(7u) << 32u) | 3u)
                && loading_facts.visible && !loading_facts.drawable
                && loading_facts.item_count == 0u,
                   "loading impostor publishes no drawable candidate") && ok;

        ImpostorLodDecision completed{};
        completed.state = ImpostorLodState::Impostor;
        completed.use_impostor = true;
        completed.model_color_visible = false;
        completed.quad.draw_billboard = true;
        completed.fallback_reason = ImpostorStatusReason::None;
        const presentation::FamilyPresentationFacts completed_facts =
            MakeImpostorPresentationFacts(id, completed, true);
        ok = Check(completed_facts.visible && completed_facts.drawable
                && completed_facts.item_count == 1u
                && completed.model_color_visible == false
                && completed.model_shadow_visible == true,
                   "completed impostor publishes one drawable candidate and keeps shadow policy") && ok;

        const presentation::FamilyPresentationFacts disabled_facts =
            MakeImpostorPresentationFacts(id, completed, false);
        ok = Check(!disabled_facts.visible && !disabled_facts.drawable,
                   "disabled impostor binding publishes nothing") && ok;
        return ok;
    }

    bool TestConfigValidation()
    {
        bool ok = true;
        ok = Check(ImpostorLodConfig().IsValid(), "default hysteresis config valid") && ok;
        ImpostorLodConfig bad = ImpostorLodConfig();
        bad.exit_screen_ratio = bad.enter_screen_ratio;
        ok = Check(!bad.IsValid(), "equal thresholds rejected") && ok;
        bad = ImpostorLodConfig();
        bad.exit_screen_ratio = bad.enter_screen_ratio - 0.01f;
        ok = Check(!bad.IsValid(), "inverted thresholds rejected") && ok;
        bad = ImpostorLodConfig();
        bad.enter_screen_ratio = 0.0f;
        ok = Check(!bad.IsValid(), "zero enter threshold rejected") && ok;
        bad = ImpostorLodConfig();
        bad.enter_screen_ratio = NAN;
        ok = Check(!bad.IsValid(), "NaN threshold rejected") && ok;
        return ok;
    }

    bool TestScreenRatio()
    {
        bool ok = true;
        const ImpostorBounds bounds{ glm::vec3(-1.0f), glm::vec3(1.0f) };
        const glm::mat4 identity(1.0f);
        const glm::mat4 proj = hgl::math::PerspectiveMatrixReversedZ(45.0f, 1.0f, 0.1f, 100.0f);

        float near_ratio = 0.0f, mid_ratio = 0.0f, far_ratio = 0.0f, invalid = 0.0f;
        const glm::mat4 vp8 = proj * hgl::math::LookAtMatrix(
            hgl::math::Vector3f(0.0f, 0.0f, 8.0f), hgl::math::Vector3f(0.0f, 0.0f, 0.0f),
            hgl::math::Vector3f(0.0f, 1.0f, 0.0f));
        const glm::mat4 vp16 = proj * hgl::math::LookAtMatrix(
            hgl::math::Vector3f(0.0f, 0.0f, 16.0f), hgl::math::Vector3f(0.0f, 0.0f, 0.0f),
            hgl::math::Vector3f(0.0f, 1.0f, 0.0f));
        const glm::mat4 vp4 = proj * hgl::math::LookAtMatrix(
            hgl::math::Vector3f(0.0f, 0.0f, 4.0f), hgl::math::Vector3f(0.0f, 0.0f, 0.0f),
            hgl::math::Vector3f(0.0f, 1.0f, 0.0f));
        const bool mid_ok = ComputeImpostorScreenRatio(bounds, identity, vp8, 256u, 256u, mid_ratio);
        ok = Check(mid_ok
                && Near(mid_ratio, 1.0f / (7.0f * std::tan(glm::radians(22.5f))), 0.02f),
                "perspective screen ratio matches analytic value") && ok;
        ok = Check(ComputeImpostorScreenRatio(bounds, identity, vp16, 256u, 256u, far_ratio)
                && Near(far_ratio, 1.0f / (15.0f * std::tan(glm::radians(22.5f))), 0.02f),
                "farther model has smaller screen ratio") && ok;
        ok = Check(ComputeImpostorScreenRatio(bounds, identity, vp4, 256u, 256u, near_ratio)
                && near_ratio > mid_ratio && mid_ratio > far_ratio,
                "screen ratio monotonically decreases with distance") && ok;

        ok = Check(!ComputeImpostorScreenRatio(bounds, identity, vp8, 0u, 256u, invalid),
                "zero viewport width rejected") && ok;
        ok = Check(!ComputeImpostorScreenRatio(ImpostorBounds{ glm::vec3(NAN), glm::vec3(1.0f) },
                                               identity, vp8, 256u, 256u, invalid),
                "non-finite bounds rejected") && ok;
        const glm::mat4 behind = glm::translate(identity, glm::vec3(0.0f, 0.0f, 20.0f));
        ok = Check(!ComputeImpostorScreenRatio(bounds, behind, vp8, 256u, 256u, invalid),
                "model behind camera rejected") && ok;
        return ok;
    }

    bool TestMainPassSuppression()
    {
        bool ok = true;
        ECSContext world("ImpostorLodCPU");

        Entity *parent = world.CreateEntity<Entity>("LodParent");
        Entity *child = world.CreateEntity<Entity>("LodChild");
        ok = Check(parent && child, "create entities") && ok;
        if (!ok)
            return false;

        const EntityID parent_id = parent->GetEntityID();
        const EntityID child_id = child->GetEntityID();

        ok = Check(!world.Spatial().IsEntityMainPassSuppressed(parent_id)
                && world.Spatial().IsEntityVisible(parent_id),
                "new entity visible in all passes") && ok;

        const uint64_t vis_rev_before = world.Runner().GetMainFrameTopology().Ledger()
            .GetDynamicFactRevision(DynamicFactChange::Visibility);
        world.Spatial().SetEntityMainPassSuppressed(parent_id, true);
        ok = Check(world.Spatial().IsEntityMainPassSuppressed(parent_id)
                && world.Spatial().Visibility()->IsDirectlyMainPassSuppressed(parent_id)
                && world.Spatial().IsEntityVisible(parent_id)
                && world.Spatial().IsEntityVisible(child_id),
                "main pass suppression hides color but keeps visibility truth") && ok;
        const uint64_t vis_rev_suppressed = world.Runner().GetMainFrameTopology().Ledger()
            .GetDynamicFactRevision(DynamicFactChange::Visibility);
        ok = Check(vis_rev_suppressed == vis_rev_before + 1u,
                   "suppression change marks visibility dynamic fact") && ok;
        world.Spatial().SetEntityMainPassSuppressed(parent_id, true);
        ok = Check(world.Runner().GetMainFrameTopology().Ledger()
                .GetDynamicFactRevision(DynamicFactChange::Visibility) == vis_rev_suppressed,
                   "idempotent suppression does not bump revision") && ok;

        world.Spatial().SetEntityMainPassSuppressed(parent_id, false);
        ok = Check(!world.Spatial().IsEntityMainPassSuppressed(parent_id)
                && world.Spatial().Visibility()->GetMainPassSuppressedCount() == 0u,
                "clearing suppression removes entry") && ok;

        // 父子继承：主颜色 pass 抑制沿变换父链传播，直接标志仍只在父实体。
        const TransformID parent_transform = world.Spatial().CreateTransform(parent_id, Mobility::Static);
        const TransformID child_transform = world.Spatial().CreateTransform(child_id, Mobility::Movable);
        ok = Check(IsValidTransformID(parent_transform) && IsValidTransformID(child_transform),
                   "create transforms") && ok;
        world.Spatial().GetTransform(child_transform).SetParent(parent_transform);
        world.Spatial().SetEntityMainPassSuppressed(parent_id, true);
        ok = Check(world.Spatial().IsEntityMainPassSuppressed(child_id)
                && !world.Spatial().Visibility()->IsDirectlyMainPassSuppressed(child_id),
                "suppression inherits through transform parent") && ok;
        ok = Check(world.Spatial().IsEntityVisible(parent_id) && world.Spatial().IsEntityVisible(child_id),
                "suppression leaves spatial visibility true") && ok;

        world.Spatial().SetEntityMainPassSuppressed(parent_id, false);
        world.Spatial().SetEntityMainPassSuppressed(child_id, true);
        world.Spatial().SetEntityVisible(child_id, false);
        ok = Check(!world.Spatial().IsEntityVisible(child_id)
                && world.Spatial().IsEntityMainPassSuppressed(child_id),
                "spatial visibility and main suppression are independent") && ok;
        world.Spatial().SetEntityVisible(child_id, true);
        world.Spatial().SetEntityMainPassSuppressed(child_id, false);

        world.Spatial().SetEntityMainPassSuppressed(parent_id, true);
        world.Spatial().SetEntityVisible(parent_id, false);
        ok = Check(!world.Spatial().IsEntityVisible(parent_id)
                && !world.Spatial().IsEntityVisible(child_id),
                "hidden parent hides child spatially") && ok;
        world.Spatial().SetEntityVisible(parent_id, true);
        ok = Check(world.Spatial().IsEntityMainPassSuppressed(child_id),
                "suppression persists across visibility toggle") && ok;

        // 销毁清理：同索引新实体不得继承抑制。
        world.Spatial().SetEntityVisible(parent_id, true);
        world.Spatial().DestroyTransform(child_transform);
        world.Spatial().DestroyTransform(parent_transform);
        const EntityID doomed = parent_id;
        world.DestroyEntity(doomed);
        Entity *reborn = world.CreateEntity<Entity>("LodReborn");
        ok = Check(reborn && !world.Spatial().IsEntityMainPassSuppressed(reborn->GetEntityID()),
                   "destroyed entity suppression cleared") && ok;
        ok = Check(world.Spatial().Visibility()->GetMainPassSuppressedCount() == 0u,
                   "suppression set empty after destroy") && ok;
        world.Spatial().Visibility()->Clear();
        ok = Check(!world.Spatial().IsEntityMainPassSuppressed(child_id),
                   "clear removes suppression") && ok;
        return ok;
    }

    bool TestBatchLodSystemAndTransforms()
    {
        bool ok = true;
        ECSContext world("TestImpostorLodSystem");
        ImpostorLodSystem sys(&world);
        ok = Check(sys.GetBindingCount() == 0u
                && sys.AddBinding(nullptr, 0u, EntityID()) == UINT32_MAX,
                   "LodSystem rejects null batch/entity") && ok;
        ImpostorBillboardCamera cam{};
        ok = Check(sys.UpdateAll(cam, glm::mat4(1.0f), 1280u, 720u) == 0u,
                   "empty LodSystem updates 0 entries") && ok;

        // Crossfade config validation & non-uniform/mirrored fallback verification on screen ratio.
        ImpostorLodConfig cf;
        cf.enter_screen_ratio = 0.10f;
        cf.exit_screen_ratio = 0.20f;
        cf.enable_dither_crossfade = true;
        ok = Check(cf.IsValid(), "crossfade config valid") && ok;

        ImpostorSnapshot snap;
        snap.bounds.min = glm::vec3(-1.0f);
        snap.bounds.max = glm::vec3(1.0f);
        ImpostorBillboardQuad q;
        ImpostorStatusReason r = ImpostorStatusReason::None;
        const glm::mat4 non_uniform = glm::scale(glm::mat4(1.0f), glm::vec3(1.0f, 2.0f, 1.0f));
        const glm::mat4 mirrored = glm::scale(glm::mat4(1.0f), glm::vec3(-1.0f, 1.0f, 1.0f));
        // Unready snapshot / invalid transforms must fail-closed safely.
        ok = Check(!BuildImpostorBillboardQuad(snap, non_uniform, cam, ImpostorOutsidePolicy::FallbackToModel, q, &r)
                && !q.draw_billboard, "non-uniform transform rejected") && ok;
        ok = Check(!BuildImpostorBillboardQuad(snap, mirrored, cam, ImpostorOutsidePolicy::FallbackToModel, q, &r)
                && !q.draw_billboard, "mirrored transform rejected") && ok;
        return ok;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestImpostorLod"));
    bool ok = true;
    ok = TestPresentationFacts() && ok;
    ok = TestConfigValidation() && ok;
    ok = TestScreenRatio() && ok;
    ok = TestMainPassSuppression() && ok;
    ok = TestBatchLodSystemAndTransforms() && ok;
    if (ok && g_failed == 0)
        GLogInfo(u8"=== TestImpostorLod passed ===");
    return ok && g_failed == 0 ? 0 : 1;
}
