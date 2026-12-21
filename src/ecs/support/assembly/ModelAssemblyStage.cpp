#include <hgl/ecs/support/assembly/ModelAssemblyStage.h>

#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/components/GPUModelRefComponent.h>
#include <hgl/scene/vulkan/assets/ModelAsset.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

namespace hgl::ecs::assembly
{
    const char *GetModelAssemblyStageName(ModelAssemblyStage stage)
    {
        switch (stage)
        {
            case ModelAssemblyStage::Request:  return "Request";
            case ModelAssemblyStage::Skeleton: return "Skeleton";
            case ModelAssemblyStage::Geometry: return "Geometry";
            case ModelAssemblyStage::Material: return "Material";
            case ModelAssemblyStage::Settled:  break;
        }

        return "Settled";
    }

    ModelAssemblyStage GetModelAssemblyStage(const ModelRefComponent &ref)
    {
        if (ref.IsSettled())
            return ModelAssemblyStage::Settled;

        if (!ref.skeleton_done)
            return ModelAssemblyStage::Request;

        if (!ref.geometry_done)
            return ModelAssemblyStage::Skeleton;

        if (!ref.material_done)
            return ModelAssemblyStage::Geometry;

        return ModelAssemblyStage::Material;
    }

    void FailModelAssembly(ModelRefComponent &ref, const char *reason)
    {
        MLogErrorF(ECSSupport,"ModelRef 装配失败：{}", reason);

        ref.instance.Release();
        ref.failed_reported = true;
        ref.asset_handle = ModelAssetHandle();   ///< 身份归 registry；组件不再观察它

        if (ref.policy)
            ref.policy->OnModelFailed(ref, reason);
    }

    bool AdvanceModelAssembly(ECSContext &context,
                              ModelRefComponent &ref,
                              scene::ModelAssetRegistry *registry,
                              const MaterialRowsProvider &provider)
    {
        if (ref.IsSettled())
            return false;

        // ── 身份 → 载荷：整段装配期间持租约 ────────────────────────────────
        //
        // 借用把载荷钉住：装配途中 `registry->Clear()` 只能推迟销毁，本帧读到的
        // `asset` 与 `content` 不会在脚下被释放。租约解析失败（表被清空/重建、
        // 域已关闭）⇒ 身份陈旧，按失败收口，绝不用裸指针兜底。
        scene::ModelAssetRegistry::ModelAssetBorrow asset_borrow =
            (registry && ref.asset_handle.IsValid())
                ? registry->BorrowModelAsset(ref.asset_handle)
                : scene::ModelAssetRegistry::ModelAssetBorrow();

        scene::ModelAsset *asset = asset_borrow ? asset_borrow.Get() : nullptr;

        if (ref.asset_handle.IsValid() && !asset)
        {
            FailModelAssembly(ref,
                              registry ? "句柄已被 registry 回收（Clear?）"
                                       : "句柄无 registry 可解析");
            return true;
        }

        // ── 请求段：先问策略，再投句柄表 ────────────────────────────────
        if (!asset)
        {
            if (ref.request_started || ref.uri.IsEmpty())
                return false;   ///< 请求曾失败，或调用方自己管句柄：停在原地

            const int priority = ref.policy
                               ? ref.policy->OnBeforeRequest(ref, ref.uri)
                               : 0;
            if (priority < 0)
                return false;   ///< 策略压下了：下帧再问（宿主自己控制节奏）

            ref.request_started = true;

            // 请求 → 取身份 → 借用，三件事必须落在**同一个** registry（rh4 P1-A）。
            // 早先这里走进程级默认表入口（只认 `GetDefaultModelAssetRegistry()`），
            // 而下面的借用认的是参数表：默认表缺席时段先空转、参数表非空时又拿
            // 参数表去借默认表的句柄 —— 跨注册域必然错域。registry 为空按
            // fail-closed 收口，不退回默认表兜底。
            if (!registry)
            {
                FailModelAssembly(ref, "未提供 ModelAssetRegistry：无处发起请求");
                return true;
            }

            ref.asset_handle = registry->RequestHandle(ref.uri);
            if (!ref.asset_handle.IsValid())
            {
                FailModelAssembly(ref, "句柄表未受理请求（URI 为空或登记失败）");
                return true;
            }

            asset_borrow = registry->BorrowModelAsset(ref.asset_handle);
            asset = asset_borrow ? asset_borrow.Get() : nullptr;
            if (!asset)
            {
                FailModelAssembly(ref, "句柄表受理后身份不可解析");
                return true;
            }
        }

        // ── 句柄失败 ⇒ 终态（registry 不自动重试，这里同样不重试）──────
        if (asset->HasFailed())
        {
            FailModelAssembly(ref, asset->GetFailReason().c_str());
            return true;
        }

        const scene::ModelAssetContent &content = asset->GetContent();

        // ── 段一：骨架（节点树到位即建，一次）──────────────────────────
        if (!ref.skeleton_done)
        {
            if (content.GetNodeCount() <= 0)
                return false;   ///< 解析产物还没出来

            if (!ref.instance.InstantiateSkeleton(&context, content.nodes,
                                                  content.root_nodes,
                                                  ref.skeleton_options,
                                                  ref.GetOwner()))
            {
                FailModelAssembly(ref, "InstantiateSkeleton 失败");
                return true;
            }

            ref.skeleton_done = true;
            if (!ref.skeleton_reported)
            {
                ref.skeleton_reported = true;
                if (ref.policy)
                    ref.policy->OnSkeletonReady(ref);
            }

            return true;        ///< 每帧至多推进一段（与示例原行为一致）
        }

        // ── 段二：几何（增量挂接，句柄 Ready 时收口）───────────────────
        if (!ref.geometry_done)
        {
            if (!ref.options.material_rows && provider.resolve)
            {
                const scene::GlobalSSBOBinding *rows = nullptr;
                uint32_t row_count = 0;
                if (provider.resolve(provider.user, ref.asset_handle, rows, row_count))
                {
                    ref.options.material_rows = rows;
                    ref.options.material_row_count = row_count;
                    ref.options.rows_by_material_index = true;
                }
            }

            if (content.GetAssetCount() > 0 &&
                ref.instance.AttachGeometries(content.assets, content.nodes, ref.options) &&
                !ref.geometry_reported)
            {
                ref.geometry_reported = true;
                if (ref.policy)
                    ref.policy->OnGeometryAttached(ref);
            }

            if (!asset->IsReady())
                return false;   ///< 子项仍在途：下帧接着挂

            ref.geometry_done = true;
        }

        // ── 段三：材质（几何收口后一次）────────────────────────────────
        if (!ref.material_done)
        {
            if (!ref.instance.AttachMaterials(ref.options))
            {
                FailModelAssembly(ref, "AttachMaterials 失败（无已挂几何可补材质？）");
                return true;
            }

            ref.material_done = true;
            if (!ref.material_reported)
            {
                ref.material_reported = true;
                if (ref.policy)
                    ref.policy->OnMaterialAttached(ref);
            }
        }

        // ── 就绪上报：句柄 Ready 且三段落定（只报一次）─────────────────
        if (!ref.ready_reported && asset->IsReady())
        {
            ref.ready_reported = true;
            if (ref.policy)
                ref.policy->OnModelReady(ref);
        }

        return true;
    }

}//namespace hgl::ecs::assembly

namespace hgl::ecs
{
    void ModelRefComponent::OnDetach()
    {
        if (Entity *owner = GetOwner())
            if (GPUModelRefComponent *render_ref =
                    owner->GetComponent<GPUModelRefComponent>())
                render_ref->SetTemplateBinding(0u);

        instance.Release(true);
        asset_handle = ModelAssetHandle();
        policy = nullptr;
    }
}
