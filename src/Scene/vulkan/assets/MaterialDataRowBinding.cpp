#include <hgl/scene/vulkan/assets/MaterialDataRowBinding.h>
#include <hgl/scene/vulkan/assets/MaterialDataBlockRegistry.h>
#include <hgl/scene/vulkan/assets/MaterialDataBlockAsset.h>
#include <hgl/asset/AssetURI.h>
#include <hgl/log/Log.h>
#include <hgl/log/LogModules.h>

#include <utility>

namespace hgl::mtl
{
    const char *GetMaterialDataRowBindingStatusName(const MaterialDataRowBindingStatus status) noexcept
    {
        switch (status)
        {
            case MaterialDataRowBindingStatus::Unbound:             return "Unbound";
            case MaterialDataRowBindingStatus::Ok:                  return "Ok";
            case MaterialDataRowBindingStatus::InvalidUri:          return "InvalidUri";
            case MaterialDataRowBindingStatus::RegistryUnavailable: return "RegistryUnavailable";
            case MaterialDataRowBindingStatus::PoolUnavailable:     return "PoolUnavailable";
            case MaterialDataRowBindingStatus::LoadFailed:          return "LoadFailed";
            case MaterialDataRowBindingStatus::BlockFailed:         return "BlockFailed";
            case MaterialDataRowBindingStatus::ShareRejected:       return "ShareRejected";
            case MaterialDataRowBindingStatus::UploadFailed:        return "UploadFailed";
            case MaterialDataRowBindingStatus::RowOutOfRange:       return "RowOutOfRange";
        }
        return "Unknown";
    }

    void MaterialDataRowBinding::Fail(const MaterialDataRowBindingStatus in_status, const char *reason)
    {
        Reset();
        status = in_status;

        if (reason && reason[0])
            failure_reason = reason;
    }

    void MaterialDataRowBinding::MoveFrom(MaterialDataRowBinding &other)
    {
        block_handle = other.block_handle;
        block_share = std::move(other.block_share);
        binding = other.binding;
        row_index = other.row_index;
        row_count = other.row_count;
        status = other.status;
        failure_reason = other.failure_reason;

        other.block_handle = MaterialDataHandle();
        other.binding = {};
        other.row_index = InvalidRowIndex;
        other.row_count = 0;
        other.status = MaterialDataRowBindingStatus::Unbound;
        other.failure_reason.Clear();
    }

    bool MaterialDataBlockRegistry::GetRowBinding(scene::GlobalSSBOBufferRegistry *pool,
                                                  const OSString            &uri,
                                                  const uint32               row_index,
                                                  MaterialDataRowBinding    &out)
    {
        if (uri.IsEmpty())
        {
            out.Fail(MaterialDataRowBindingStatus::InvalidUri,
                     "material data row binding: URI is empty");
            MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] GetRowBinding 收到空 URI");
            return false;
        }

        MaterialDataBlockAsset *asset = GetOrLoadURI(uri);
        if (!asset)
        {
            AnsiString reason = "material data row binding: load failed for ";
            reason += hgl::asset::AssetURISegmentToAnsi(uri);
            out.Fail(MaterialDataRowBindingStatus::LoadFailed, reason.c_str());
            return false;
        }

        if (asset->IsFailed())
        {
            AnsiString reason = "material data row binding: block is failed";
            if (!asset->GetFailureReason().IsEmpty())
            {
                reason += ": ";
                reason += asset->GetFailureReason();
            }
            out.Fail(MaterialDataRowBindingStatus::BlockFailed, reason.c_str());
            MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] GetRowBinding 数据块处于失败态：{} ({})",
                      reason.c_str(), asset->GetFailureReason().c_str());
            return false;
        }

        const uint32 row_count = asset->GetRowCount();
        if (row_index >= row_count)
        {
            AnsiString reason = "material data row binding: row index out of range row=";
            reason += AnsiString::numberOf(row_index);
            reason += " rows=";
            reason += AnsiString::numberOf(row_count);
            out.Fail(MaterialDataRowBindingStatus::RowOutOfRange, reason.c_str());
            MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] GetRowBinding 行号越界：{} row={} rows={}",
                      uri.c_str(), row_index, row_count);
            return false;
        }

        const MaterialDataHandle handle = HandleOf(asset);
        if (!handle.IsValid())
        {
            out.Fail(MaterialDataRowBindingStatus::LoadFailed,
                     "material data row binding: block identity unavailable");
            MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] GetRowBinding 数据块身份无效：{}", uri.c_str());
            return false;
        }

        // 同一数据块同一行的重复请求是幂等的：不重复取份额、不重复上传。
        if (out.IsValid() && out.block_handle == handle && out.row_index == row_index)
            return true;

        if (!pool)
        {
            out.Fail(MaterialDataRowBindingStatus::PoolUnavailable,
                     "material data row binding: ssbo registry is not bound");
            MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] GetRowBinding 未提供 SSBO 池：{}", uri.c_str());
            return false;
        }

        ResourceHolderShare<MaterialDataTag> share;
        if (!AcquireShare(handle, share))
        {
            out.Fail(MaterialDataRowBindingStatus::ShareRejected,
                     "material data row binding: consumer share acquire failed");
            MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] GetRowBinding 份额取得失败：{}", uri.c_str());
            return false;
        }

        const MaterialDataBorrow borrow = Borrow(handle);
        if (!borrow.IsValid())
        {
            out.Fail(MaterialDataRowBindingStatus::LoadFailed,
                     "material data row binding: block borrow failed");
            MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] GetRowBinding 数据块借用失败：{}", uri.c_str());
            return false;
        }

        MaterialDataBlockAsset *const live = borrow.Get();
        if (!live->Upload(pool))
        {
            AnsiString reason = "material data row binding: upload failed";
            if (!live->GetFailureReason().IsEmpty())
            {
                reason += ": ";
                reason += live->GetFailureReason();
            }
            out.Fail(MaterialDataRowBindingStatus::UploadFailed, reason.c_str());
            MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] GetRowBinding 上传失败：{} ({})",
                      uri.c_str(), live->GetFailureReason().c_str());
            return false;
        }

        const scene::GlobalSSBOBinding binding = live->GetRowLease().GetGlobalSSBOBindingAt(row_index);
        if (!binding.IsValid())
        {
            out.Fail(MaterialDataRowBindingStatus::RowOutOfRange,
                     "material data row binding: committed row binding is invalid");
            MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] GetRowBinding 行绑定无效：{} row={}",
                      uri.c_str(), row_index);
            return false;
        }

        out.Reset();
        out.block_handle = handle;
        out.block_share = std::move(share);
        out.binding = binding;
        out.row_index = row_index;
        out.row_count = row_count;
        out.status = MaterialDataRowBindingStatus::Ok;
        out.failure_reason.Clear();
        return true;
    }
}//namespace hgl::mtl
