#include <hgl/scene/assets/PackSummaryRegistry.h>
#include <hgl/asset/AssetSource.h>
#include <hgl/asset/AssetIndex.h>
#include <hgl/asset/AssetURI.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/sync/RWLock.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/ValueArray.h>
#include <hgl/utf.h>

DEFINE_LOGGER_MODULE(PackSummary)
USE_MODULE_LOGGER(PackSummary)

namespace hgl::scene
{
    using namespace hgl::asset;
    using namespace hgl::scene::pack_summary;

    namespace
    {
        struct MountSummary
        {
            AnsiString name;
            ValueArray<uint8_t> bytes;
            PackSummaryView view;
        };

        RWLock g_summary_lock;
        ManagedArray<MountSummary> g_summaries;

        int FindSummaryIndex(const AnsiString &mount_name)
        {
            for (int i = 0; i < g_summaries.GetCount(); ++i)
            {
                MountSummary *s = g_summaries[i];
                if (s && s->name == mount_name)
                    return i;
            }
            return -1;
        }

        bool ResolveSummaryID(const OSString &uri, AssetType type, AssetID &out)
        {
            out.Clear();
            const AssetURI parsed = AssetURI::Parse(uri, type);
            if (parsed.GetIDTarget(out))
                return !out.IsZero();
            if (!parsed.IsMounted())
                return false;

            AssetSource *source = asset::GetSource(parsed.pack_name);
            const AssetIndexTable *index = source ? source->GetIndexTable() : nullptr;
            if (!index)
                return false;

            const U8String target = ToU8String(parsed.target);
            AssetType derived_type = AssetType::Unknown;
            U8String logical;
            if (!DeriveLogical(target, type, derived_type, logical)
                || derived_type != type)
                return false;

            AssetIndexEntry entry;
            if (!index->FindByPath(type, logical, entry) || entry.id.IsZero())
                return false;
            out = entry.id;
            return true;
        }
    }

    bool LoadPackSummaryForMount(const AnsiString &mount_name, const OSString &root)
    {
        const OSString summary_path =
            hgl::filesystem::JoinPathWithFilename(root, OS_TEXT(".asset_summary.bin"));

        if (!hgl::filesystem::FileCanRead(summary_path))
        {
            UnloadPackSummaryForMount(mount_name);
            FLogInfoF("包裹 <{}> 未发现 .asset_summary.bin，摘要预统计降级", mount_name.c_str());
            return false;
        }

        hgl::io::OpenFileInputStream input(summary_path);
        if (!input)
        {
            FLogWarningF("包裹 <{}> 无法打开 .asset_summary.bin，摘要预统计降级", mount_name.c_str());
            return false;
        }
        const int64 size = input->GetSize();
        if (size < static_cast<int64>(kPackSummaryHeaderSize) || size > 64 * 1024 * 1024)
        {
            FLogWarningF("包裹 <{}> .asset_summary.bin 大小非法（{}），摘要预统计降级",
                        mount_name.c_str(), static_cast<long long>(size));
            return false;
        }

        ValueArray<uint8_t> bytes;
        bytes.Resize(static_cast<int>(size));
        if (input->Read(bytes.GetData(), size) != size)
        {
            FLogWarningF("包裹 <{}> .asset_summary.bin 读取不完整，摘要预统计降级", mount_name.c_str());
            return false;
        }

        PackSummaryView view;
        PackSummaryError parse_error = PackSummaryError::Ok;
        if (!ParsePackSummary(bytes.GetData(), static_cast<size_t>(size), view, &parse_error))
        {
            FLogWarningF("包裹 <{}> .asset_summary.bin 校验失败：{}，摘要预统计降级",
                        mount_name.c_str(), GetPackSummaryErrorName(parse_error));
            return false;
        }

        WriteLockGuard lock(g_summary_lock);
        const int old_index = FindSummaryIndex(mount_name);
        if (old_index >= 0)
            g_summaries.DeleteOwnedElementAtPosition(old_index);

        MountSummary *summary = g_summaries.Create();
        if (!summary)
            return false;
        summary->name = mount_name;
        summary->bytes = bytes;
        summary->view = view;
        // view 指向本对象自持 bytes；ValueArray 赋值后需要把视图指针重绑到新缓冲。
        summary->view = PackSummaryView{};
        if (!ParsePackSummary(summary->bytes.GetData(),
                              static_cast<size_t>(summary->bytes.GetCount()),
                              summary->view))
        {
            g_summaries.DeleteOwnedElementAtPosition(g_summaries.GetCount() - 1);
            return false;
        }

        FLogInfoF("包裹 <{}> .asset_summary.bin 已加载：textures={} models={} bytes={}",
                 mount_name.c_str(), summary->view.TextureCount(),
                 summary->view.ModelCount(), static_cast<long long>(size));
        return true;
    }

    void UnloadPackSummaryForMount(const AnsiString &mount_name)
    {
        WriteLockGuard lock(g_summary_lock);
        const int index = FindSummaryIndex(mount_name);
        if (index >= 0)
            g_summaries.DeleteOwnedElementAtPosition(index);
    }

    void ClearPackSummaries()
    {
        WriteLockGuard lock(g_summary_lock);
        g_summaries.Clear();
    }

    bool TryGetTextureSummary(const AssetID &id, TextureSummaryEntry &out)
    {
        ReadLockGuard lock(g_summary_lock);
        for (int i = 0; i < g_summaries.GetCount(); ++i)
        {
            const MountSummary *summary = g_summaries[i];
            if (summary && summary->view.FindTextureSummary(id, out))
                return true;
        }
        return false;
    }

    bool TryGetTextureSummaryByURI(const OSString &uri, TextureSummaryEntry &out)
    {
        AssetID id;
        if (!ResolveSummaryID(uri, AssetType::Texture, id))
            return false;
        return TryGetTextureSummary(id, out);
    }

    bool TryGetModelSummary(const AssetID &id, ModelSummaryEntry &out)
    {
        ReadLockGuard lock(g_summary_lock);
        for (int i = 0; i < g_summaries.GetCount(); ++i)
        {
            const MountSummary *summary = g_summaries[i];
            if (summary && summary->view.FindModelSummary(id, out))
                return true;
        }
        return false;
    }

    bool TryGetModelSummaryByURI(const OSString &uri, ModelSummaryEntry &out)
    {
        AssetID id;
        if (!ResolveSummaryID(uri, AssetType::Model, id))
            return false;
        return TryGetModelSummary(id, out);
    }
}
