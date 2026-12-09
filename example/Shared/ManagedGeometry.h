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
     * 返回 `nullptr` 表示未能接管：`geometry` 所有权仍在调用方。该路径只出现在
     * 资产壳装配/登记失败，或关闭期提交被拒（fail-closed 保留）等极端情形，
     * 调用方应把它当作初始化失败处理。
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
            return nullptr;

        hgl::graph::GeometryAsset *asset =
            new hgl::graph::GeometryAsset(registry, device, buffer_manager);

        // 壳无论装配成败都交给注册表：失败壳没有载荷，清表时自然回收，
        // 业务层因此不需要（也不允许）直接 delete。
        const bool shell_ready = asset->SetupFromMiniPackFile(filename, format);

        if (!registry->RegisterOwnedAsset(asset))
        {
            GLogError(u8"%s: 几何资产登记失败（初始化中止）", log_tag);
            return nullptr;
        }

        if (!shell_ready)
        {
            GLogError(u8"%s: 几何资产壳装配失败", log_tag);
            return nullptr;
        }

        if (asset->CommitAsyncGeometry(geometry) != hgl::graph::GeometryCommit::Committed)
        {
            // 关闭期拒绝提交：注册表按 fail-closed 保留对象，调用方同样不得 delete。
            GLogError(u8"%s: 几何提交被拒绝（关闭期），对象按 fail-closed 保留", log_tag);
            return nullptr;
        }

        return asset->GetGeometry();
    }
}//namespace ulre_example
