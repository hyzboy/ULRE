#include <hgl/scene/vulkan/assets/MaterialDataBlockAsset.h>

#include <hgl/asset/AssetURI.h>
#include <hgl/asset/AssetID.h>
#include <hgl/asset/generated/MaterialDataBlockMeta.gen.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/utf.h>

#include <utility>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::mtl
{
    MaterialDataBlockAsset::MaterialDataBlockAsset(scene::MaterialDataBlock &&in_block,
                                                   MaterialDataBlockSpec    &&in_spec,
                                                   MaterialDataBlockParseError in_parse_error,
                                                   const bool                in_has_spec)
        : spec(in_has_spec ? std::move(in_spec) : MaterialDataBlockSpec{}),
          has_spec(in_has_spec),
          block(std::move(in_block)),
          parse_error(std::move(in_parse_error))
    {
        if (has_spec && !spec.name.IsEmpty())
            asset_name = spec.name;
    }

    const hgl::asset::ClassMetaInfo *MaterialDataBlockAsset::GetClassMetaInfo() const
    {
        return &hgl::asset::generated::Class_MaterialDataBlockSpec;
    }

    void MaterialDataBlockAsset::SetSource(const os_char *label)
    {
        // 类型段一律从类型表派生，避免和 `AssetTypeTable` 各写一份拼写。
        const U8String type_prefix(ToU8String(
            AnsiString(hgl::asset::GetAssetTypeName(hgl::asset::AssetType::MaterialData))));

        if (label && label[0])
            source_path = label;
        else
            source_path.Clear();

        hgl::asset::AssetID id;
        if (has_spec && hgl::asset::AssetID::Parse(spec.id, id))
        {
            resource_id = type_prefix;
            resource_id += u8":id:";
            resource_id += ToU8String(id.ToString());
            return;
        }

        if (!asset_name.IsEmpty())
        {
            resource_id = type_prefix;
            resource_id += u8":@";
            resource_id += ToU8String(asset_name);
            return;
        }

        // 无名块（`MDB1` 二进制、检查器生成物）用路径做身份，保证身份唯一。
        resource_id = type_prefix;
        resource_id += u8":file:";
        resource_id += ToU8String(source_path);
    }

    void MaterialDataBlockAsset::MarkFailed(const char *reason)
    {
        MarkFailed(reason, 0ull);
    }

    void MaterialDataBlockAsset::MarkFailed(const char *reason, uint64_t submit_serial)
    {
        state = hgl::asset::AssetState::Failed;

        if (reason && reason[0])
            failure_reason = reason;
        else
            failure_reason.Clear();

        // 失败即放弃已占的行：留下半截区间比失败本身更难查。
        // 无凭据（serial=0）时阈值退化成 UINT64_MAX，与旧的 Release() 完全等价；
        // 带凭据时整段转为有界退休，运行期即可回收（rh7-material-data-retire）。
        if (!row_lease.IsValid())
            return;

        if (!row_lease.RetireBounded(scene::MaterialDataRowRetireEpoch(submit_serial)))
        {
            // 有界退休被拒（无提交凭据 / 区间校验不过）⇒ 再按触碰记账试一次。
            // 两个入口都会清空租约，所以这里不损失任何归还能力；未记账时
            // RetireByEvidence 整段退回 pin，与原来的 Release() 完全等价，
            // 有记账时则把整段交给证据水位而不是永久 pin（rh7-production-retire-wiring）。
            if (!row_lease.RetireByEvidence())
                row_lease.Release();
        }
    }

    bool MaterialDataBlockAsset::RetireRows(const uint64_t submit_serial)
    {
        // 未上传 ⇒ 没有 GPU 层可退休，不是错误。
        if (!row_lease.IsValid())
            return true;

        if (row_lease.RetireBounded(scene::MaterialDataRowRetireEpoch(submit_serial)))
            return true;

        // 区间校验不过（重复归还等）：保留租约，交回的只是「没排上」。
        MLogErrorF(SceneAsset,"[MaterialDataBlockAsset] 行有界退休被拒: {} rows={} first={}",
                  asset_name.c_str(), row_lease.GetRowCount(), row_lease.GetFirstRow());
        return false;
    }

    bool MaterialDataBlockAsset::Upload(scene::GlobalSSBOBufferRegistry *registry)
    {
        if (IsUploaded())
            return true;

        if (state == hgl::asset::AssetState::Failed)
            return false;

        if (!block.IsValid())
        {
            MarkFailed("material data block: payload invalid (row_bytes/row_count)");
            return false;
        }

        // 未绑池（无图形设备）不是数据错误 ⇒ 停在 `Parsed`，工具仍可读行。
        if (!registry)
        {
            failure_reason = "material data block: ssbo registry not bound";
            return false;
        }

        scene::GlobalSSBORowRangeLease lease;
        if (!registry->UploadMaterialDataBlock(scene::MakeBlockView(block), lease))
        {
            failure_reason = "material data block: upload rejected (row_bytes mismatch or pool exhausted)";
            MLogErrorF(SceneAsset,"[MaterialDataBlockAsset] 数据块上传失败: {} rows={} row_bytes={}",
                      asset_name.c_str(), block.GetRowCount(), block.row_bytes);
            return false;
        }

        row_lease = std::move(lease);
        state = hgl::asset::AssetState::Ready;
        failure_reason.Clear();

        MLogInfoF(SceneAsset,"[MaterialDataBlockAsset] 数据块已上传: {} type={} rows={} first={} ssbo={}",
                 asset_name.c_str(),
                 hgl::serialize::EnumNameOf(block.type),
                 block.GetRowCount(),
                 row_lease.GetFirstRow(),
                 row_lease.GetSSBOId());

        return true;
    }
}//namespace hgl::mtl
