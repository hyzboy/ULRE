// PackSummaryRegistry.h — 运行时包级二进制摘要索引（`.asset_summary.bin`）注册表
//
// 挂载成功时随挂载名登记一份只读摘要；查询接口使用 RWLock 保护，可按 AssetID
// 或资产 URI 零打开文件查询纹理 Mip 预算与模型局部包围体。摘要缺失/损坏只降级
// 返回 false，不影响资产挂载与正常装载路径。
#pragma once

#include <hgl/scene/SceneIncludes.h>
#include <hgl/scene/vulkan/assets/PackSummaryFormat.h>
#include <hgl/asset/AssetID.h>
#include <hgl/type/String.h>

namespace hgl::scene
{
    /// 读取 <root>/.asset_summary.bin（若存在）并登记/替换到 mount_name。
    /// 文件缺失或损坏返回 false，仅记录诊断日志，不阻断挂载。
    bool LoadPackSummaryForMount(const AnsiString &mount_name, const OSString &root);

    /// 注销指定挂载的摘要（不存在时静默）。
    void UnloadPackSummaryForMount(const AnsiString &mount_name);

    /// 清空全部摘要（UnmountAllAssetSources 使用）。
    void ClearPackSummaries();

    bool TryGetTextureSummary(const hgl::asset::AssetID &id,
                              pack_summary::TextureSummaryEntry &out);
    bool TryGetTextureSummaryByURI(const OSString &uri,
                                   pack_summary::TextureSummaryEntry &out);

    bool TryGetModelSummary(const hgl::asset::AssetID &id,
                            pack_summary::ModelSummaryEntry &out);
    bool TryGetModelSummaryByURI(const OSString &uri,
                                 pack_summary::ModelSummaryEntry &out);
}
