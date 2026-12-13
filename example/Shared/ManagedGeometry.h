#pragma once

#include <hgl/graph/asset/GeometryAsset.h>
#include <hgl/graph/asset/GeometryAssetRegistry.h>
#include <hgl/graph/geo/VKGeometry.h>
#include <hgl/graph/module/BufferManager.h>
#include <hgl/type/String.h>
#include <hgl/log/Log.h>

namespace ulre_example
{
    /**
     * @brief 把同步读盘得到的裸 `Geometry*` 交给设备级 `GeometryAssetRegistry` 持有。
     *
     * 语义与 `GetOrLoad*` 一致：入表后由注册表在关闭序列（设备静默之后）统一销毁，
     * 业务层只得到观察指针，不得 `delete`，也不得在失败回滚里补删除。
     *
     * **所有权（R6-a）**：本函数从进入起接管 `geometry`，并保证每个失败分支都按
     * `GeometryCommit` 的契约**恰好处置一次**：
     *   · 登记失败            ⇒ 壳与几何都由本函数销毁（两者都未入表）；
     *   · 壳装配失败          ⇒ 壳已入表（注册表回收），几何由本函数销毁；
     *   · `CallerDeletes`     ⇒ 本函数销毁几何（恰好一次）；
     *   · `RegistryRetains`   ⇒ 已记账保活，本函数**不**销毁。
     *
     * 因此返回 `nullptr` 时调用方**不得**再 `delete` 任何一方，只需把初始化判为失败。
     */
    inline hgl::graph::Geometry *AdoptLoadedGeometry(hgl::graph::GeometryAssetRegistry *registry,
                                                     hgl::graph::VulkanDevice *device,
                                                     hgl::graph::BufferManager *buffer_manager,
                                                     hgl::graph::Geometry *geometry,
                                                     const hgl::OSString &filename,
                                                     const hgl::graph::GeometryVertexFormat &format,
                                                     const char *log_tag)
    {
        if (!registry || !geometry)
        {
            // 没有接管者：几何仍归调用方，但本函数已承诺接管 ⇒ 就地销毁，
            // 不让"返回 nullptr"变成泄漏。
            if (geometry)
                delete geometry;

            return nullptr;
        }

        hgl::graph::GeometryAsset *asset =
            new hgl::graph::GeometryAsset(registry, device, buffer_manager);

        // 壳无论装配成败都交给注册表：失败壳没有载荷，清表时自然回收，
        // 业务层因此不需要（也不允许）直接 delete。
        const bool shell_ready = asset->SetupFromMiniPackFile(filename, format);

        if (!registry->RegisterOwnedAsset(asset))
        {
            // 登记失败 ⇒ 资产**没有**入表也没有身份，所有权仍在本地。
            // 旧实现只 return，壳与调用方的几何同时泄漏。
            GLogError(u8"%s: 几何资产登记失败（壳与几何就地销毁）", log_tag);
            delete asset;
            delete geometry;
            return nullptr;
        }

        if (!shell_ready)
        {
            // 壳已入表并由注册表持有；几何还没提交给它 ⇒ 由本函数销毁。
            GLogError(u8"%s: 几何资产壳装配失败", log_tag);
            delete geometry;
            return nullptr;
        }

        const hgl::graph::GeometryCommit commit = asset->CommitAsyncGeometry(geometry);

        if (commit == hgl::graph::GeometryCommit::Committed)
            return asset->GetGeometry();

        // 只有 `CallerDeletes` 要求本函数销毁；`RegistryRetains` 已记账保活，
        // 删除会砸在记账方手上（双重释放）。
        if (commit == hgl::graph::GeometryCommit::CallerDeletes)
            delete geometry;
        else
            GLogError(u8"%s: 几何提交被拒绝（关闭期），对象按 fail-closed 保留", log_tag);

        return nullptr;
    }
}//namespace ulre_example
