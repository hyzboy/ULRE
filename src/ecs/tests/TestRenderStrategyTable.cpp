#define ULRE_STRATEGY_PARITY_ENABLED 1
#include <hgl/ecs/support/pipeline/EcsRenderPlanningAdapter.h>
#include <hgl/ecs/support/pipeline/RenderStrategyParity.h>
#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/mtl/MaterialResolver.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <cstring>

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

using namespace hgl;
using namespace hgl::ecs;
using namespace hgl::mtl;

namespace
{
    constexpr uint32_t kGeoSlot      = ComponentTypeBit(ComponentType::Geometry);
    constexpr uint32_t kMatRtSlot    = ComponentTypeBit(ComponentType::MaterialRuntime);

    constexpr uint32_t EvaluateConvertedRenderNeed(const uint32_t component_mask,
                                                   const uint32_t fact_mask) noexcept
    {
        return EvaluateRenderNeed(
            ConvertEcsComponentMaskToPlanningMask(component_mask), fact_mask);
    }

    /// 全部事实为正（主视图）：随后按需翻某个事实来构造用例
    StrategyFacts AllGoodFacts()
    {
        StrategyFacts f;
        f.entity_visible      = true;
        f.has_owner           = true;
        f.renderable          = true;
        f.has_material_source = true;
        f.cast_shadow         = true;
        f.receive_shadow      = true;
        f.shadow_pass         = false;
        f.in_shadow_range     = true;
        return f;
    }

    bool Collect(const uint32_t mask,const StrategyFacts &facts)
    {
        return HasRenderNeed(EvaluateConvertedRenderNeed(mask,facts.ToMask()),RenderNeed::CollectForCurrentPass);
    }
}

// 编译期自检：空组件集合 ⇒ 不产生任何"需要槽位"的需求
static_assert(EvaluateConvertedRenderNeed(0u,(1u << STRATEGY_FACT_COUNT) - 1u) == 0u,
              "没有组件槽位就不该有任何渲染需求（规则都要求槽位）");
static_assert(ComponentTypeBit(ComponentType::MaterialRuntime) == ComponentTypeBit(ComponentType::MaterialRuntime), "");
static_assert(ConvertEcsComponentMaskToPlanningMask(ComponentTypeBit(ComponentType::Geometry))
              == RenderPlanningSlotBit(RenderPlanningSlot::Geometry),
              "Geometry component mask must convert to the planning slot");
static_assert(ConvertEcsComponentMaskToPlanningMask(
                  ComponentTypeBit(ComponentType::Geometry)
                  | ComponentTypeBit(ComponentType::GPUModelRef)
                  | ComponentTypeBit(ComponentType::GPUInstancedModelBatch))
              == (RenderPlanningSlotBit(RenderPlanningSlot::Geometry)
                  | RenderPlanningSlotBit(RenderPlanningSlot::GPUModelRef)
                  | RenderPlanningSlotBit(RenderPlanningSlot::GPUInstancedModelBatch)),
              "combined ECS component masks must map to union of planning slots");
static_assert(ConvertEcsComponentMaskToPlanningMask(ComponentTypeBit(ComponentType::Transform)) == 0u,
              "non-rendering ECS components must not leak bits into planning");

/**
 * A1 策略判定表（v2 §9.2 P2）
 *
 *   · 表是**声明式**的：输入 = 组件槽位掩码 + 事实；输出 = 需求位；
 *   · 逐条镜像收集 / 阴影能力判据（`RenderCollectSystem.cpp` 的两个收集循环、
 *     `RenderBatchPipeline.cpp` 的接收侧）——A7a 起这些判据由本表驱动，旧链降为
 *     对拍参考实现（见 `RenderStrategyParity.h` 的反向守卫）；
 *   · 规则表的自洽性由头文件里的 static_assert 保证（新增需求/事实自动纳入）。
 */
int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    hgl::logger::InitLogger(OS_TEXT("TestRenderStrategyTable"));

    GLogInfo(u8"=== Testing 渲染策略判定表（A1）===");

    // ─────────────────────────────────────────────────────────────
    // Test 1: 主视图正常路径 —— 有几何、一切正常 ⇒ 进收集 + 参与阴影能力位
    // ─────────────────────────────────────────────────────────────
    {
        const StrategyFacts facts = AllGoodFacts();
        const uint32_t needs = EvaluateConvertedRenderNeed(kGeoSlot,facts.ToMask());

        if (!HasRenderNeed(needs,RenderNeed::CollectForCurrentPass))
        {
            GLogError(u8"Test 1 Failed: 正常实体应进当前 pass 收集");
            return 10;
        }

        if (!HasRenderNeed(needs,RenderNeed::ShadowCaster) || !HasRenderNeed(needs,RenderNeed::ShadowReceiver))
        {
            GLogError(u8"Test 1 Failed: 应具备阴影 caster/receiver 能力位");
            return 10;
        }

        if (!HasRenderNeed(needs,RenderNeed::EarlyZ))
        {
            GLogError(u8"Test 1 Failed: 有几何即可进 EarlyZ");
            return 10;
        }

        if (HasRenderNeed(needs,RenderNeed::NeedsMaterialRuntime))
        {
            GLogError(u8"Test 1 Failed: 没有 MaterialRuntime 槽位却要求材质运行期行");
            return 10;
        }

        const auto template_needs = EvaluateConvertedRenderNeed(
            ComponentTypeBit(ComponentType::GPUModelRef), facts.ToMask());
        if (!HasRenderNeed(template_needs, RenderNeed::ShadowReceiver)
         || !HasRenderNeed(template_needs, RenderNeed::ShadowCaster))
        {
            GLogError(u8"Test 1 Failed: 纯模型模板实体必须具有阴影能力位");
            return 10;
        }
        GLogInfo(u8"Test 1 Passed: 主视图正常路径的需求位正确。");
    }

    // ─────────────────────────────────────────────────────────────
    // Test 2: 阴影 pass 的条件要求（镜像收集循环的阴影分支：CanCastShadow + 距离裁剪）
    // ─────────────────────────────────────────────────────────────
    {
        StrategyFacts facts = AllGoodFacts();
        facts.shadow_pass = true;

        if (!Collect(kGeoSlot,facts))
        {
            GLogError(u8"Test 2 Failed: 阴影 pass 下允许投射且在距离内 ⇒ 应进收集");
            return 11;
        }

        StrategyFacts no_cast = facts;
        no_cast.cast_shadow = false;

        if (Collect(kGeoSlot,no_cast))
        {
            GLogError(u8"Test 2 Failed: 阴影 pass 下不允许投射 ⇒ 不得进收集（镜像 :1364）");
            return 11;
        }

        StrategyFacts out_of_range = facts;
        out_of_range.in_shadow_range = false;

        if (Collect(kGeoSlot,out_of_range))
        {
            GLogError(u8"Test 2 Failed: 阴影 pass 下超出距离 ⇒ 不得进收集（镜像 :1376）");
            return 11;
        }

        // 同一实体在主视图下**不受**这两条约束
        StrategyFacts main_pass = no_cast;
        main_pass.shadow_pass = false;

        if (!Collect(kGeoSlot,main_pass))
        {
            GLogError(u8"Test 2 Failed: 主视图不受阴影条件约束");
            return 11;
        }

        GLogInfo(u8"Test 2 Passed: 阴影 pass 的条件要求（cast_shadow / 距离）与现有判据一致，主视图不受影响。");
    }

    // ─────────────────────────────────────────────────────────────
    // Test 3: 可见性（实体级唯一真值）/资源/owner 事实逐条生效
    //         + A7b：**无材质来源不再是剔除条件**（改为回退材质需求位）
    // ─────────────────────────────────────────────────────────────
    {
        const char *what = nullptr;

        StrategyFacts f2 = AllGoodFacts(); f2.entity_visible = false;
        if (Collect(kGeoSlot,f2)) { what = "实体级不可见（含祖先继承）"; }

        StrategyFacts f3 = AllGoodFacts(); f3.renderable = false;
        if (!what && Collect(kGeoSlot,f3)) { what = "无渲染资源"; }

        StrategyFacts f5 = AllGoodFacts(); f5.has_owner = false;
        if (!what && Collect(kGeoSlot,f5)) { what = "无 owner"; }

        if (what)
        {
            GLogError(u8"Test 3 Failed: %s 时仍被判为进收集", what);
            return 12;
        }

        // ── A7b 新语义：有几何但**无材质来源** ────────────────────────────────
        // 用户定稿：它不是剔除条件，而是**材质错误** ⇒ 照常进收集 + 取回退（错误）材质。
        StrategyFacts no_source = AllGoodFacts();
        no_source.has_material_source = false;
        const uint32_t no_source_needs = EvaluateConvertedRenderNeed(kGeoSlot,no_source.ToMask());

        if (!HasRenderNeed(no_source_needs,RenderNeed::CollectForCurrentPass))
        {
            GLogError(u8"Test 3 Failed: 无材质来源被当成剔除条件（新语义：必须走回退材质渲染出来）");
            return 12;
        }

        if (!HasRenderNeed(no_source_needs,RenderNeed::FallbackMaterial))
        {
            GLogError(u8"Test 3 Failed: 无材质来源却没有置回退材质需求位（错误种类/根颜色无处落）");
            return 12;
        }

        // 反例：有材质来源 ⇒ 不得置回退位（否则正常材质也会被标成错误色）
        if (HasRenderNeed(EvaluateConvertedRenderNeed(kGeoSlot,AllGoodFacts().ToMask()),
                          RenderNeed::FallbackMaterial))
        {
            GLogError(u8"Test 3 Failed: 有材质来源也置了回退材质需求位");
            return 12;
        }

        // 反例：没有几何槽位 ⇒ 不得置回退位（回退材质是给几何图元的）
        if (HasRenderNeed(EvaluateConvertedRenderNeed(0u,no_source.ToMask()),
                          RenderNeed::FallbackMaterial))
        {
            GLogError(u8"Test 3 Failed: 没有几何槽位也置了回退材质需求位");
            return 12;
        }

        // 无几何槽位 ⇒ 不进任何 pass（规则都要求 Geometry 槽位）
        if (Collect(0u,AllGoodFacts()))
        {
            GLogError(u8"Test 3 Failed: 没有几何槽位却进了收集");
            return 12;
        }

        GLogInfo(u8"Test 3 Passed: 可见性/资源/owner 逐条生效；无材质来源改走回退材质（仍进收集）；无槽位即无需求。");
    }

    // ─────────────────────────────────────────────────────────────
    // Test 4: 组件集合蕴含（implies）与"需要材质运行期行"
    // ─────────────────────────────────────────────────────────────
    {
        // （2026-11 MaterialData 组件退役：「MaterialRuntime ⇒ MaterialData」蕴含随
        //  数据层槽位一并归零 ⇒ 闭包只剩自身位。）
        if (GetImpliedComponentMask(ComponentType::MaterialRuntime) != kMatRtSlot)
        {
            GLogError(u8"Test 4 Failed: MaterialRuntime 蕴含应已归零（只剩自身位）");
            return 13;
        }

        const uint32_t needs = EvaluateConvertedRenderNeed(kMatRtSlot,AllGoodFacts().ToMask());

        if (!HasRenderNeed(needs,RenderNeed::NeedsMaterialRuntime))
        {
            GLogError(u8"Test 4 Failed: 有 MaterialRuntime 槽位 ⇒ 应需要材质运行期行");
            return 13;
        }

        if (Collect(kMatRtSlot,AllGoodFacts()))
        {
            GLogError(u8"Test 4 Failed: 只有材质槽位、没有几何槽位 ⇒ 不该进收集");
            return 13;
        }

        GLogInfo(u8"Test 4 Passed: implies 展开 + NeedsMaterialRuntime 判定正确。");
    }

    // ─────────────────────────────────────────────────────────────
    // Test 5: 对拍装置自身可信（能报不一致、不误报一致）
    //   这是"对拍证据"的前提：如果装置永远不报错，零不一致就毫无意义。
    // ─────────────────────────────────────────────────────────────
    {
        const uint64_t before = GetRenderStrategyParityStats().collect_mismatch;

        ParityCheckCollect(true,false,"TestRenderStrategyTable#selftest");
        ParityCheckCollect(false,true,"TestRenderStrategyTable#selftest");

        if (GetRenderStrategyParityStats().collect_mismatch != before + 2)
        {
            GLogError(u8"Test 5 Failed: 对拍装置没有报出故意制造的不一致（计数 %llu → %llu）",
                      (unsigned long long)before,
                      (unsigned long long)GetRenderStrategyParityStats().collect_mismatch);
            return 14;
        }

        const uint64_t equal_before = GetRenderStrategyParityStats().collect_mismatch;

        ParityCheckCollect(true,true,"TestRenderStrategyTable#selftest");
        ParityCheckCollect(false,false,"TestRenderStrategyTable#selftest");

        if (GetRenderStrategyParityStats().collect_mismatch != equal_before)
        {
            GLogError(u8"Test 5 Failed: 相等的判定被误报为不一致");
            return 14;
        }

        // A7b：回退材质对拍装置同样必须“能报不一致、不误报一致”——否则
        // “回退判定不一致 0 行”这条实测证据毫无意义。
        const uint64_t fallback_before = GetRenderStrategyParityStats().fallback_mismatch;

        ParityCheckFallbackMaterial(true,false,"TestRenderStrategyTable#selftest");
        if (GetRenderStrategyParityStats().fallback_mismatch != fallback_before + 1)
        {
            GLogError(u8"Test 5 Failed: 回退材质对拍装置没有报出故意制造的不一致");
            return 14;
        }

        ParityCheckFallbackMaterial(false,false,"TestRenderStrategyTable#selftest");
        ParityCheckFallbackMaterial(true,true,"TestRenderStrategyTable#selftest");
        if (GetRenderStrategyParityStats().fallback_mismatch != fallback_before + 1)
        {
            GLogError(u8"Test 5 Failed: 回退材质对拍装置把相等的判定误报为不一致");
            return 14;
        }

        GLogInfo(u8"Test 5 Passed: 对拍装置能报不一致、不误报一致（collect 自检计数 %llu → %llu，"
                 u8"fallback 不一致计数 %llu）。",
                 (unsigned long long)before,
                 (unsigned long long)GetRenderStrategyParityStats().collect_mismatch,
                 (unsigned long long)GetRenderStrategyParityStats().fallback_mismatch);
    }

    // ─────────────────────────────────────────────────────────────
    // Test 6: A7b 回退（错误）材质规则表
    //   · 保底**领域**与根颜色都来自 kFallbackMaterialRules（数据驱动、有界枚举）；
    //   · 每个错误种类的根颜色**两两不同** —— 否则“按颜色标注错误种类”不成立；
    //   · 分类表（事实 ⇒ 种类）与规则表一致：无材质来源 ⇒ MissingMaterialSource，
    //     有材质来源 ⇒ None（非材质错误，不得被标成错误色）。
    // 定义层移除后：规则表只给**领域**，材质定义由 (领域契约 + 配方) 当场合成，
    // 因此这里不再有“定义 ID 一致”这条断言，改为断言“规则表的领域都落在已闭环领域”。
    // ─────────────────────────────────────────────────────────────
    {
        // 无参回退 = 非错误回退，仍是既有保底材质（与门 F.fallback-dimension-neutral 同一判据）
        if (GetFallbackMaterialRule(MaterialErrorKind::None).domain
                != MaterialDomain::UnlitSolid)
        {
            GLogError(u8"Test 6 Failed: 无参回退材质领域不再是 UnlitSolid");
            return 15;
        }

        for (uint32_t i = 0; i < MATERIAL_ERROR_KIND_COUNT; ++i)
        {
            const MaterialErrorKind kind = static_cast<MaterialErrorKind>(i);
            const FallbackMaterialRule &rule = GetFallbackMaterialRule(kind);

            if (static_cast<uint32_t>(rule.kind) != i)
            {
                GLogError(u8"Test 6 Failed: 规则表第 %u 行与枚举不同序", i);
                return 15;
            }

            // 保底领域必须有契约（`Custom` 没有契约 ⇒ 回退里再回退，必须在此拦下）
            if (rule.domain == MaterialDomain::Custom)
            {
                GLogError(u8"Test 6 Failed: 种类 %u 没有保底领域", i);
                return 15;
            }

            if (!rule.marker_name || rule.marker_name[0] == '\0')
            {
                GLogError(u8"Test 6 Failed: 种类 %u 没有稳定名", i);
                return 15;
            }

            for (uint32_t c = 0; c < 4; ++c)
            {
                if (!(rule.marker_color[c] >= 0.0f && rule.marker_color[c] <= 1.0f))
                {
                    GLogError(u8"Test 6 Failed: 种类 %u 的根颜色通道 %u 越界", i, c);
                    return 15;
                }
            }
        }

        // 保底外观（2026-10-12 用户拍板）：非错误默认 = 纯色；**材质错误 = 棋盘格**
        // 2026-10-24：错误棋盘格另立一份**读标记色**的领域（两色由 marker_color 派生）；
        // 标记行不可得时降级到零依赖的灰度版 kMarkerlessFallbackMaterialDomain。
        if (GetFallbackMaterialRule(MaterialErrorKind::MissingMaterialSource).domain
                != MaterialDomain::ErrorChecker3D
         || GetFallbackMaterialRule(MaterialErrorKind::UnknownMaterialDomain).domain
                != MaterialDomain::ErrorChecker3D)
        {
            GLogError(u8"Test 6 Failed: 材质错误必须走错误棋盘格领域 ErrorChecker3D"
                      u8"（配置写错 ⇒ LOG + 棋盘格错误材质路径，两色由 marker_color 派生）");
            return 15;
        }

        if (kMarkerlessFallbackMaterialDomain != MaterialDomain::Checker3D)
        {
            GLogError(u8"Test 6 Failed: 标记行不可得时的降级领域必须是零依赖的 Checker3D");
            return 15;
        }

        // 错误种类（非 None）的根颜色两两不同
        for (uint32_t i = 1; i < MATERIAL_ERROR_KIND_COUNT; ++i)
        {
            for (uint32_t j = i + 1; j < MATERIAL_ERROR_KIND_COUNT; ++j)
            {
                const FallbackMaterialRule &a = GetFallbackMaterialRule(
                    static_cast<MaterialErrorKind>(i));
                const FallbackMaterialRule &b = GetFallbackMaterialRule(
                    static_cast<MaterialErrorKind>(j));

                const bool same =
                    a.marker_color[0] == b.marker_color[0]
                 && a.marker_color[1] == b.marker_color[1]
                 && a.marker_color[2] == b.marker_color[2]
                 && a.marker_color[3] == b.marker_color[3];

                if (same)
                {
                    GLogError(u8"Test 6 Failed: 错误种类 %u 与 %u 的根颜色相同（无法按颜色区分种类）",
                              i, j);
                    return 15;
                }
            }
        }

        // 分类表（数据驱动）：无材质来源 ⇒ MissingMaterialSource；有来源 ⇒ None
        if (ClassifyMaterialErrorKind(false) != MaterialErrorKind::MissingMaterialSource)
        {
            GLogError(u8"Test 6 Failed: 无材质来源没有被分类为 MissingMaterialSource");
            return 15;
        }

        if (ClassifyMaterialErrorKind(true) != MaterialErrorKind::None)
        {
            GLogError(u8"Test 6 Failed: 有材质来源被误分类为材质错误");
            return 15;
        }

        // 分类表落在规则表的定义域内（分类结果必须有规则可查）
        if (std::strcmp(GetFallbackMaterialRule(MaterialErrorKind::MissingMaterialSource)
                            .marker_name,
                        "missing_material_source") != 0)
        {
            GLogError(u8"Test 6 Failed: 规则表稳定名与契约不符");
            return 15;
        }

        // 运行期替换（**行为面**，不只是规则表）：领域不可解析 ⇒ 配方被换成错误棋盘格
        // 保底配方 + 错误种类。用户口径（2026-10-14）：材质未知 ⇒ 报错（mtl 侧 GLogError）
        // + 运行时走错误材质路径。这条路径曾长期**静默**（ECS 侧当"构建成功"），
        // 故用断言钉住"换过了"而不只是"表里有"。
        {
            // ① 未声明领域（`Custom` = 无材质来源）
            ::hgl::mtl::MaterialRecipe bare_recipe{};
            bare_recipe.recipe_name = "no_domain_recipe";

            ::hgl::mtl::NormalizeRecipe(bare_recipe);

            if (bare_recipe.fallback_error_kind
                    != ::hgl::mtl::MaterialErrorKind::MissingMaterialSource)
            {
                GLogError(u8"Test 6 Failed: 未声明领域未被分类为 MissingMaterialSource"
                          u8"（回退分类静默化？）kind=%u",
                          static_cast<uint32_t>(bare_recipe.fallback_error_kind));
                return 15;
            }

            if (bare_recipe.domain != ::hgl::mtl::MaterialDomain::ErrorChecker3D)
            {
                GLogError(u8"Test 6 Failed: 未声明领域未回退到错误棋盘格领域（实际 %s）",
                          ::hgl::mtl::GetMaterialDomainName(bare_recipe.domain));
                return 15;
            }

            // ② 领域非法（枚举值不可解析）
            ::hgl::mtl::MaterialRecipe bogus_recipe{};
            bogus_recipe.domain = static_cast<::hgl::mtl::MaterialDomain>(255);

            ::hgl::mtl::NormalizeRecipe(bogus_recipe);

            if (bogus_recipe.fallback_error_kind
                    != ::hgl::mtl::MaterialErrorKind::UnknownMaterialDomain)
            {
                GLogError(u8"Test 6 Failed: 非法领域未被分类为 UnknownMaterialDomain"
                          u8"（回退分类静默化？）kind=%u",
                          static_cast<uint32_t>(bogus_recipe.fallback_error_kind));
                return 15;
            }

            if (bogus_recipe.domain != ::hgl::mtl::MaterialDomain::ErrorChecker3D)
            {
                GLogError(u8"Test 6 Failed: 非法领域未回退到错误棋盘格领域（实际 %s）",
                          ::hgl::mtl::GetMaterialDomainName(bogus_recipe.domain));
                return 15;
            }
        }

        GLogInfo(u8"Test 6 Passed: 回退材质规则表 %u 行（保底领域 + 根颜色两两不同 + 稳定名），"
                 u8"分类表：无来源 ⇒ MissingMaterialSource、有来源 ⇒ None；"
                 u8"领域不可解析 ⇒ 配方被换成 ErrorChecker3D 错误棋盘格（行为断言），"
                 u8"标记行不可得时降级 Checker3D。",
                 static_cast<uint32_t>(MATERIAL_ERROR_KIND_COUNT));
    }

    // ─────────────────────────────────────────────────────────────
    // Test 7: A7c 资源级材质错误判据（声明 required 纹理却没有实际资源）
    //   `ClassifyMaterialResourceError` 是纯函数（inline，无副作用），这里逐条断言
    //   它的双向判据；错误种类必须落到「青色」规则上（示例靠颜色区分种类）。
    // ─────────────────────────────────────────────────────────────
    {
        using namespace hgl::mtl;

        ResolvedMaterial definition{};

        MaterialRecipe recipe{};

        // ① 无声明、无绑定 ⇒ 不是错误
        if (ClassifyMaterialResourceError(definition, recipe) != MaterialErrorKind::None)
        {
            GLogError(u8"Test 7 Failed: 无纹理声明/绑定时被误分类为资源错误");
            return 16;
        }

        // ② 声明 required 但配方里完全没有该纹理的绑定 ⇒ MissingTextureResource
        {
            MaterialTextureDeclaration declaration;
            declaration.name     = "base_color";
            declaration.required = true;
            definition.texture_declarations.push_back(declaration);

            if (ClassifyMaterialResourceError(definition, recipe)
                    != MaterialErrorKind::MissingTextureResource)
            {
                GLogError(u8"Test 7 Failed: required 声明没有绑定未被判为 MissingTextureResource");
                return 16;
            }

            // ③ 有绑定但 resource_id 为空（写漏资源）⇒ 仍然是 MissingTextureResource
            RecipeTextureBinding binding;
            binding.texture_name = "base_color";
            binding.required     = true;
            recipe.textures.push_back(binding);

            if (ClassifyMaterialResourceError(definition, recipe)
                    != MaterialErrorKind::MissingTextureResource)
            {
                GLogError(u8"Test 7 Failed: 绑定了纹理名但 resource_id 为空未被判为错误");
                return 16;
            }

            // ④ 给了实际资源 ⇒ 不是错误
            recipe.textures[0].resource_id = "texture/base_color.png";

            if (ClassifyMaterialResourceError(definition, recipe) != MaterialErrorKind::None)
            {
                GLogError(u8"Test 7 Failed: 给了实际纹理资源仍被判为错误");
                return 16;
            }
        }

        // ⑤ 声明 required=false ⇒ 缺绑定属正常，不得报错
        {
            ResolvedMaterial optional_definition{};
            MaterialTextureDeclaration declaration;
            declaration.name     = "emissive";
            declaration.required = false;
            optional_definition.texture_declarations.push_back(declaration);

            if (ClassifyMaterialResourceError(optional_definition, MaterialRecipe{})
                    != MaterialErrorKind::None)
            {
                GLogError(u8"Test 7 Failed: required=false 的纹理缺绑定被误判为错误"
                          u8"（可选纹理不得触发回退）");
                return 16;
            }
        }

        // ⑥ 反向判据：定义侧没有声明，但配方侧自己标了 required 且资源为空 ⇒ 仍是错误
        {
            ResolvedMaterial bare_definition{};
            MaterialRecipe bad_recipe{};

            RecipeTextureBinding binding;
            binding.texture_name = "any_texture";
            binding.required     = true;
            bad_recipe.textures.push_back(binding);

            if (ClassifyMaterialResourceError(bare_definition, bad_recipe)
                    != MaterialErrorKind::MissingTextureResource)
            {
                GLogError(u8"Test 7 Failed: 配方侧 required 绑定缺资源未被判为错误");
                return 16;
            }
        }

        // Sky 的默认和显式解析式表面不采样纹理；cube 表面仍必须绑定 sky_cube。
        {
            MaterialRecipe sky{};
            sky.domain = MaterialDomain::Sky;
            ResolvedMaterial sky_definition{};
            if (!ResolveMaterialFromRecipe(sky, sky_definition)
             || ClassifyMaterialResourceError(sky_definition, sky) != MaterialErrorKind::None)
            {
                GLogError(u8"Test 7 Failed: 默认解析式天空不应要求立方纹理");
                return 16;
            }

            sky.surface_module_name = "surface_sky_minimal";
            if (!ResolveMaterialFromRecipe(sky, sky_definition)
             || ClassifyMaterialResourceError(sky_definition, sky) != MaterialErrorKind::None)
            {
                GLogError(u8"Test 7 Failed: 显式解析式天空不应要求立方纹理");
                return 16;
            }

            RecipeTextureBinding cube;
            cube.texture_name = "sky_cube";
            cube.required = true;
            sky.textures.push_back(cube);
            if (ClassifyMaterialResourceError(sky_definition, sky) != MaterialErrorKind::MissingTextureResource)
            {
                GLogError(u8"Test 7 Failed: 解析式天空显式要求的纹理缺资源时必须报错");
                return 16;
            }
            sky.textures.clear();

            sky.surface_module_name = "surface_sky_cube";
            if (!ResolveMaterialFromRecipe(sky, sky_definition)
             || ClassifyMaterialResourceError(sky_definition, sky) != MaterialErrorKind::MissingTextureResource)
            {
                GLogError(u8"Test 7 Failed: 立方天空缺少 sky_cube 时必须报错");
                return 16;
            }

            cube.resource_id = "cubefile:sky.TexCube";
            sky.textures.push_back(cube);
            if (ClassifyMaterialResourceError(sky_definition, sky) != MaterialErrorKind::None)
            {
                GLogError(u8"Test 7 Failed: 立方天空已绑定 sky_cube 仍报错");
                return 16;
            }
        }

        // 规则表：新种类必须是错误棋盘格 + 青色标记（与示例的肉眼对照表一致）
        {
            const FallbackMaterialRule &rule =
                GetFallbackMaterialRule(MaterialErrorKind::MissingTextureResource);

            if (rule.domain != MaterialDomain::ErrorChecker3D)
            {
                GLogError(u8"Test 7 Failed: MissingTextureResource 没有回退到错误棋盘格（实际 %s）",
                          GetMaterialDomainName(rule.domain));
                return 16;
            }

            if (rule.marker_color[0] != 0.0f || rule.marker_color[1] != 1.0f
             || rule.marker_color[2] != 1.0f || rule.marker_color[3] != 1.0f)
            {
                GLogError(u8"Test 7 Failed: MissingTextureResource 的标记色不是青色"
                          u8"（示例用颜色区分错误种类）");
                return 16;
            }
        }

        GLogInfo(u8"Test 7 Passed: 资源级材质错误判据（required 声明缺资源 ⇒ MissingTextureResource，"
                 u8"可选纹理不误报，反向配方侧判据生效），标记色青 + 错误棋盘格。");
    }

    // ─────────────────────────────────────────────────────────────
    // Test 8: A7d 几何级材质错误判据（顶点格式与材质需求错配）
    //   `ClassifyMaterialGeometryError` 的输入是 `MaterialGeometryFacts`（由 ECS 渲染层
    //   从 `GeometryVertexFormat` 采集）⇒ 本测试不依赖 Vulkan/几何资产，纯数据断言。
    //   语义（用户 2026-10-24 定稿）：缺顶点法线 / 缺 UV **都必须回退错误棋盘格**，
    //   不允许静默降级（否则「法线数据坏了」会被面法线平面着色掩盖）。
    // ─────────────────────────────────────────────────────────────
    {
        using namespace hgl::mtl;

        // ① 不知道顶点格式 ⇒ 一律不判定（宁可不报，避免离线/测试路径误伤）
        {
            ResolvedMaterial definition{};
            definition.vertex_semantic_requirements.Add(
                MakeMaterialVertexSemanticRequirement(::hgl::render::VertexSemantic::Normal));

            MaterialGeometryFacts facts{};
            facts.has_geometry_format = false;

            if (ClassifyMaterialGeometryError(definition, facts) != MaterialErrorKind::None)
            {
                GLogError(u8"Test 8 Failed: 没有几何顶点格式时被误判为几何错配");
                return 17;
            }
        }

        // ② 要顶点法线 + 格式没有 Normal ⇒ MissingVertexNormal
        //    ③ 要顶点法线 + 格式有 Normal ⇒ 不是错误
        {
            ResolvedMaterial definition{};
            definition.vertex_semantic_requirements.Add(
                MakeMaterialVertexSemanticRequirement(::hgl::render::VertexSemantic::Normal));

            if (!MaterialRequiresVertexNormal(definition))
            {
                GLogError(u8"Test 8 Failed: 声明 Normal 需求的材质没有被判为「必须要顶点法线」");
                return 17;
            }

            MaterialGeometryFacts facts{};
            facts.has_geometry_format = true;
            facts.has_vertex_normal   = false;
            facts.has_texture_coord   = true;

            if (ClassifyMaterialGeometryError(definition, facts)
                    != MaterialErrorKind::MissingVertexNormal)
            {
                GLogError(u8"Test 8 Failed: 缺 Normal 语义未被判为 MissingVertexNormal");
                return 17;
            }

            facts.has_vertex_normal = true;

            if (ClassifyMaterialGeometryError(definition, facts) != MaterialErrorKind::None)
            {
                GLogError(u8"Test 8 Failed: 顶点格式有 Normal 仍被判为几何错配");
                return 17;
            }
        }

        // ④ 只要法线贴图模块（ntb_module_name）、不声明 Normal 语义 ⇒ 仍然必须要顶点法线
        //    （`stream_ntb*.glsl` 会按 ABI 读 Normal 槽 —— `Lit` 就是这种写法）
        {
            ResolvedMaterial definition{};
            definition.ntb_module_name = "ntb_tangent_vbo_normalmap";

            if (!MaterialRequiresVertexNormal(definition))
            {
                GLogError(u8"Test 8 Failed: 挂了法线贴图模块的材质没有被判为「必须要顶点法线」");
                return 17;
            }
        }

        // ⑤ `normal_mode = OptionalFaceFallback` 的材质**容忍**面法线兜底 ⇒ 缺法线不是错误
        //    （回退棋盘格自身就是这个模式，它必须能在任何几何上画出来）
        {
            ResolvedMaterial definition{};
            definition.vertex_normal_mode = MaterialVertexNormalMode::OptionalFaceFallback;

            if (MaterialRequiresVertexNormal(definition))
            {
                GLogError(u8"Test 8 Failed: OptionalFaceFallback 材质被误判为必须要顶点法线");
                return 17;
            }

            if (!MaterialWantsNormalLighting(definition))
            {
                GLogError(u8"Test 8 Failed: OptionalFaceFallback 材质应仍然要法线光照（面法线）");
                return 17;
            }

            MaterialGeometryFacts facts{};
            facts.has_geometry_format = true;
            facts.has_vertex_normal   = false;

            if (ClassifyMaterialGeometryError(definition, facts) != MaterialErrorKind::None)
            {
                GLogError(u8"Test 8 Failed: 容忍面法线兜底的材质被误判为缺顶点法线");
                return 17;
            }
        }

        // ⑥ 要 UV0 + 格式没有 TexCoord ⇒ MissingTextureUV；有 TexCoord ⇒ 不是错误
        {
            ResolvedMaterial definition{};
            definition.vertex_semantic_requirements.Add(
                MakeMaterialVertexSemanticRequirement(::hgl::render::VertexSemantic::TexCoord));

            if (!MaterialRequiresTextureCoordinate(definition))
            {
                GLogError(u8"Test 8 Failed: 声明 UV0 需求的材质没有被判为「要纹理坐标」");
                return 17;
            }

            MaterialGeometryFacts facts{};
            facts.has_geometry_format = true;
            facts.has_vertex_normal   = true;
            facts.has_texture_coord   = false;

            if (ClassifyMaterialGeometryError(definition, facts)
                    != MaterialErrorKind::MissingTextureUV)
            {
                GLogError(u8"Test 8 Failed: 缺 TexCoord 语义未被判为 MissingTextureUV");
                return 17;
            }

            facts.has_texture_coord = true;

            if (ClassifyMaterialGeometryError(definition, facts) != MaterialErrorKind::None)
            {
                GLogError(u8"Test 8 Failed: 顶点格式有 TexCoord 仍被判为几何错配");
                return 17;
            }
        }

        // ⑦ 两种错配同时成立只报一个（图元只有一个标记色，不可叠加）⇒ 法线优先
        {
            ResolvedMaterial definition{};
            definition.vertex_semantic_requirements.Add(
                MakeMaterialVertexSemanticRequirement(::hgl::render::VertexSemantic::Normal));
            definition.vertex_semantic_requirements.Add(
                MakeMaterialVertexSemanticRequirement(::hgl::render::VertexSemantic::TexCoord));

            MaterialGeometryFacts facts{};
            facts.has_geometry_format = true;

            if (ClassifyMaterialGeometryError(definition, facts)
                    != MaterialErrorKind::MissingVertexNormal)
            {
                GLogError(u8"Test 8 Failed: 法线与 UV 同时缺失时未优先报 MissingVertexNormal");
                return 17;
            }
        }

        // ⑧ 规则表：两个新种类都必须是错误棋盘格，且颜色与示例对照表一致（黄 / 蓝）
        {
            const FallbackMaterialRule &normal_rule =
                GetFallbackMaterialRule(MaterialErrorKind::MissingVertexNormal);

            if (normal_rule.domain != MaterialDomain::ErrorChecker3D)
            {
                GLogError(u8"Test 8 Failed: MissingVertexNormal 没有回退到错误棋盘格（实际 %s）",
                          GetMaterialDomainName(normal_rule.domain));
                return 17;
            }

            if (normal_rule.marker_color[0] != 1.0f || normal_rule.marker_color[1] != 1.0f
             || normal_rule.marker_color[2] != 0.0f || normal_rule.marker_color[3] != 1.0f)
            {
                GLogError(u8"Test 8 Failed: MissingVertexNormal 的标记色不是黄色");
                return 17;
            }

            const FallbackMaterialRule &uv_rule =
                GetFallbackMaterialRule(MaterialErrorKind::MissingTextureUV);

            if (uv_rule.domain != MaterialDomain::ErrorChecker3D)
            {
                GLogError(u8"Test 8 Failed: MissingTextureUV 没有回退到错误棋盘格（实际 %s）",
                          GetMaterialDomainName(uv_rule.domain));
                return 17;
            }

            if (uv_rule.marker_color[0] != 0.2f || uv_rule.marker_color[1] != 0.2f
             || uv_rule.marker_color[2] != 1.0f || uv_rule.marker_color[3] != 1.0f)
            {
                GLogError(u8"Test 8 Failed: MissingTextureUV 的标记色不是蓝色");
                return 17;
            }
        }

        GLogInfo(u8"Test 8 Passed: 几何级材质错误判据（缺顶点法线 ⇒ MissingVertexNormal 黄，"
                 u8"缺纹理 UV ⇒ MissingTextureUV 蓝；OptionalFaceFallback 材质不误报，"
                 u8"无几何格式时不判定），均回退错误棋盘格。");
    }

    GLogInfo(u8"=== All RenderStrategyTable tests passed successfully! ===");
    return 0;
}
