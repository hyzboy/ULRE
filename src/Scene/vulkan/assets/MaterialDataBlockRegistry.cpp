#include <hgl/scene/vulkan/assets/MaterialDataBlockRegistry.h>
#include <hgl/asset/LoadedFile.h>
#include <hgl/core/ResourceRegistryTransaction.h>
#include <hgl/scene/assets/AssetSourceMount.h>

#include <hgl/filesystem/FileSystem.h>
#include <hgl/filesystem/Path.h>
#include <hgl/io/FileInputStream.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/mtl/MaterialDataBlockFlat.h>
#include <hgl/scene/assets/MaterialDataBlockPacking.h>
#include <hgl/type/Smart.h>
#include <hgl/type/ValueArray.h>
#include <hgl/utf.h>

#include <climits>

#include<hgl/mtl/MtlIncludes.h>



namespace hgl::mtl
{
    namespace
    {
        bool IsTomlFile(const OSString &name)
        {
            return name.EndsWith(OS_TEXT(".material_data.toml"))
                || name.EndsWith(OS_TEXT(".mtldata.toml"));
        }

        bool IsMdbFile(const OSString &name)
        {
            return name.EndsWith(OS_TEXT(".material_data.mdb"))
                || name.EndsWith(OS_TEXT(".mtldata.mdb"))
                || name.EndsWith(OS_TEXT(".mdb"));
        }

        bool IsFlatBufferFile(const OSString &name)
        {
            return name.EndsWith(OS_TEXT(".material_data.fb"))
                || name.EndsWith(OS_TEXT(".mtldata.fb"));
        }

        bool IsAnyFile(const OSString &name)
        {
            return IsTomlFile(name) || IsMdbFile(name) || IsFlatBufferFile(name);
        }

        /// 解析失败时给出「人类可读且带定位」的原因（写进句柄的 `failure_reason`）
        AnsiString MakeFailureReason(const char *stage,
                                     const MaterialDataBlockParseResult result,
                                     const MaterialDataBlockParseError &error)
        {
            AnsiString reason(stage);
            reason += ": ";
            reason += GetMaterialDataBlockParseResultName(result);

            if (error.line > 0)
                reason += AnsiString(" line=") + AnsiString::numberOf(error.line);
            if (!error.key.IsEmpty())
                reason += AnsiString(" key=") + error.key;
            if (!error.value.IsEmpty())
                reason += AnsiString(" value=\"") + error.value + "\"";
            if (!error.detail.IsEmpty())
                reason += AnsiString(" detail=") + error.detail;

            return reason;
        }

        /// 读整个文件到字节缓冲（`AutoDeleteArray` 自带 +1 尾巴，TOML 需要 '\0'）
        bool ReadWholeFile(const OSString &path, AutoDeleteArray<uint8> &out_buffer, int64 &out_size)
        {
            out_size = 0;

            hgl::io::OpenFileInputStream opener(path);
            if (!opener)
            {
                MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] 文件打不开: {}", path.c_str());
                return false;
            }

            const int64 size = opener->GetSize();
            if (size <= 0 || size > INT_MAX)
            {
                MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] 文件大小无效: {} ({})",
                          path.c_str(), static_cast<long long>(size));
                return false;
            }

            if (!out_buffer.alloc(static_cast<size_t>(size) + 1))
            {
                MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] 文件缓冲分配失败: {} ({})",
                          path.c_str(), static_cast<long long>(size));
                return false;
            }

            if (opener->Read(out_buffer.data(), size) != size)
            {
                MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] 文件读取失败: {}", path.c_str());
                return false;
            }

            out_buffer[static_cast<size_t>(size)] = 0;
            out_size = size;
            return true;
        }
    }//namespace

    MaterialDataBlockAsset *MaterialDataBlockRegistry::Attach(MaterialDataBlockFileData &&data,
                                                              MaterialDataBlockSpec    &&spec,
                                                              scene::MaterialDataBlock &&block,
                                                              const bool                has_spec,
                                                              const os_char            *label)
    {
        // R2-C：本函数是唯一建句柄的地方，准入关闭后一律拒绝（上层各 Register*/Commit*
        // 因此自然返回 nullptr，调用方已按失败处理）。
        if(!AdmissionsAllowed("MaterialDataBlockRegistry::Attach"))
            return nullptr;

        MaterialDataBlockAsset *asset =
            blocks.Create(std::move(block), std::move(spec),
                          std::move(data.parse_error), has_spec);

        if (!asset)
        {
            MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] 无法分配数据块记录: {}",
                      label ? label : OS_TEXT("<memory>"));
            return nullptr;
        }

        asset->SetSource(label);

        // 代际身份（c42）：两阶段登记，身份预留 + 提交全部成功才算入表。
        // 失败时把刚建的记录摘掉，绝不留下「表里有记录、身份没发」的半登记。
        {
            ResourceRegistryTransaction<MaterialDataTag, MaterialDataBlockAsset> tx;

            if (tx.PrepareUnnamed(slot_map, asset) != RegistryPrepareResult::Ok
                || !tx.Commit().IsValid())
            {
                MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] 数据块身份登记失败，记录已摘除: source={}",
                          label ? label : OS_TEXT("<memory>"));

                MaterialDataBlockAsset *detached = asset;
                blocks.DetachElementByPointer(detached);
                delete detached;
                return nullptr;
            }

            GetResourceTelemetryLedger().Publish(this, slot_map, sizeof(MaterialDataBlockAsset));
        }

        // 块名重复只告警不拒绝：数据块的身份首先由 URI / 路径决定，重名不会串数据，
        // 但会让 `FindByName` 只拿到第一个，属于作者该知道的事情。
        if (asset->HasSpec() && !asset->GetSpec().name.IsEmpty()
         && FindByName(asset->GetSpec().name.c_str()) != asset)
            MLogWarningF(SceneAsset,"[MaterialDataBlockRegistry] 数据块重名（先注册者优先）: {} source={}",
                        asset->GetSpec().name.c_str(), label ? label : OS_TEXT("<memory>"));

        return asset;
    }

    MaterialDataBlockAsset *MaterialDataBlockRegistry::CommitParsed(
        MaterialDataBlockFileData &&data,
        MaterialDataBlockSpec    &&spec,
        scene::MaterialDataBlock &&block,
        const bool                has_spec,
        const os_char            *label,
        const char               *failure_reason)
    {
        MaterialDataBlockAsset *asset =
            Attach(std::move(data), std::move(spec), std::move(block), has_spec, label);

        if (asset && failure_reason)
            asset->MarkFailed(failure_reason);

        return asset;
    }


    MaterialDataBlockAsset *MaterialDataBlockRegistry::RegisterFromToml(const os_char *label,
                                                                        const char *content,
                                                                        const int content_size)
    {
        const os_char *source_label = label ? label : OS_TEXT("<memory>");

        MaterialDataBlockFileData data;
        MaterialDataBlockSpec spec;
        scene::MaterialDataBlock block;

        MaterialDataBlockParseResult result =
            ParseMaterialDataBlockFile(content, content_size, data, &spec);

        if (result == MaterialDataBlockParseResult::OK
         && !scene::BuildMaterialDataBlock(spec, block))
        {
            data.parse_error.table = "rows";
            data.parse_error.detail = "摊平为物理行失败";
            result = MaterialDataBlockParseResult::InvalidValue;
        }

        MaterialDataBlockAsset *asset =
            Attach(std::move(data), std::move(spec), std::move(block), true, source_label);

        if (!asset)
            return nullptr;

        if (result != MaterialDataBlockParseResult::OK)
        {
            const AnsiString reason =
                MakeFailureReason("material data block toml", result, asset->GetParseError());

            asset->MarkFailed(reason.c_str());

            const MaterialDataBlockParseError &error = asset->GetParseError();
            const char *key = error.key.IsEmpty() ? "" : error.key.c_str();
            const char *value = error.value.IsEmpty() ? "" : error.value.c_str();
            const char *detail = error.detail.IsEmpty() ? "" : error.detail.c_str();
            MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] 数据块解析失败: {} ({}) line={} key={} value=\"{}\" detail={}",
                      source_label,
                      GetMaterialDataBlockParseResultName(result),
                      error.line,
                      key,
                      value,
                      detail);

            return asset;
        }

        MLogInfoF(SceneAsset,"[MaterialDataBlockRegistry] 数据块已加载: {} name={} type={} rows={} row_bytes={}",
                 source_label,
                 asset->GetSpec().name.c_str(),
                 hgl::serialize::EnumNameOf(asset->GetGlobalSSBOType()),
                 asset->GetRowCount(),
                 asset->GetRowBytes());

        return asset;
    }

    MaterialDataBlockAsset *MaterialDataBlockRegistry::RegisterFromBinary(const os_char *label,
                                                                          const uint8 *data,
                                                                          const uint64 size)
    {
        const os_char *source_label = label ? label : OS_TEXT("<memory>");

        scene::MaterialDataBlock block;
        AnsiString error;

        if (!scene::ReadMaterialDataBlockBinary(data, size, block, error))
        {
            // 连块都建不起来 ⇒ 仍给一个 `Failed` 句柄，工具能显示「这个文件坏了」
            MaterialDataBlockFileData failed_data;
            MaterialDataBlockAsset *asset =
                Attach(std::move(failed_data), MaterialDataBlockSpec{},
                       scene::MaterialDataBlock{}, false, source_label);

            if (asset)
            {
                AnsiString reason("material data block binary: ");
                reason += error;
                asset->MarkFailed(reason.c_str());
            }

            MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] 数据块二进制解析失败: {} ({})",
                      source_label, error.c_str());
            return asset;
        }

        MaterialDataBlockFileData file_data;

        MaterialDataBlockAsset *asset =
            Attach(std::move(file_data), MaterialDataBlockSpec{},
                   std::move(block), false, source_label);

        if (!asset)
            return nullptr;

        if (!asset->GetBlock().IsValid())
        {
            asset->MarkFailed("material data block binary: payload invalid (row_bytes/row_count)");
            return asset;
        }

        MLogInfoF(SceneAsset,"[MaterialDataBlockRegistry] 数据块二进制已加载（无授权形态）: {} type={} rows={} row_bytes={}",
                 source_label,
                 hgl::serialize::EnumNameOf(asset->GetGlobalSSBOType()),
                 asset->GetRowCount(),
                 asset->GetRowBytes());

        return asset;
    }

    MaterialDataBlockAsset *MaterialDataBlockRegistry::RegisterFromFlat(const os_char *label,
                                                                        const uint8 *data,
                                                                        const uint64 size)
    {
        const os_char *source_label = label ? label : OS_TEXT("<memory>");

        MaterialDataBlockSpec spec;
        AnsiString error;

        if (!DecodeMaterialDataBlockFlat(data, size, spec, &error))
        {
            MaterialDataBlockFileData failed_data;
            MaterialDataBlockAsset *asset =
                Attach(std::move(failed_data), MaterialDataBlockSpec{},
                       scene::MaterialDataBlock{}, false, source_label);

            if (asset)
            {
                AnsiString reason("material data block flatbuffers: ");
                reason += error;
                asset->MarkFailed(reason.c_str());
            }

            MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] 数据块 FlatBuffers 解析失败: {} ({})",
                      source_label, error.c_str());
            return asset;
        }

        scene::MaterialDataBlock block;
        if (!scene::BuildMaterialDataBlock(spec, block))
        {
            MaterialDataBlockFileData failed_data;
            MaterialDataBlockAsset *asset =
                Attach(std::move(failed_data), MaterialDataBlockSpec{},
                       scene::MaterialDataBlock{}, true, source_label);

            if (asset)
                asset->MarkFailed("material data block flatbuffers: flatten failed");

            return asset;
        }

        MaterialDataBlockFileData file_data;

        return Attach(std::move(file_data), std::move(spec),
                      std::move(block), true, source_label);
    }

    bool MaterialDataBlockRegistry::LoadFile(const OSString &path)
    {
        if (path.IsEmpty())
        {
            MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] LoadFile 收到空路径");
            return false;
        }

        AutoDeleteArray<uint8> buffer;
        int64 size = 0;

        if (!ReadWholeFile(path, buffer, size))
            return false;

        MaterialDataBlockAsset *asset = nullptr;

        if (IsTomlFile(path))
            asset = RegisterFromToml(path.c_str(), reinterpret_cast<const char *>(buffer.data()),
                                     static_cast<int>(size));
        else if (IsMdbFile(path))
            asset = RegisterFromBinary(path.c_str(), buffer.data(), static_cast<uint64>(size));
        else if (IsFlatBufferFile(path))
            asset = RegisterFromFlat(path.c_str(), buffer.data(), static_cast<uint64>(size));
        else
        {
            MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] 不是数据块文件（需 .material_data.toml/.mdb/.fb）: {}",
                      path.c_str());
            return false;
        }

        return asset && !asset->IsFailed();
    }

    bool MaterialDataBlockRegistry::LoadDirectory(const OSString &directory,
                                                  int *out_file_count,
                                                  int *out_error_count)
    {
        if (!hgl::filesystem::Path(directory).IsDirectory())
        {
            MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] 数据块目录不存在或不可访问: {}",
                      directory.c_str());
            return false;
        }

        hgl::ValueArray<hgl::filesystem::FileInfo> file_list;
        const int scan_count = hgl::filesystem::GetFileInfoList(
            file_list, directory, true, true, true);
        if (scan_count < 0)
        {
            MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] 数据块目录扫描失败: {} (result={})",
                      directory.c_str(), scan_count);
            return false;
        }

        int file_count = 0;
        int error_count = 0;
        for (int i = 0; i < file_list.GetCount(); ++i)
        {
            const hgl::filesystem::FileInfo &file = file_list[i];
            if (!file.is_file || !IsAnyFile(OSString(file.name)))
                continue;

            if (LoadFile(OSString(file.fullname)))
                ++file_count;
            else
                ++error_count;
        }

        if (out_file_count)
            *out_file_count = file_count;
        if (out_error_count)
            *out_error_count = error_count;

        MLogInfoF(SceneAsset,"[MaterialDataBlockRegistry] 数据块目录加载完成: directory={} loaded={} errors={} total={}",
                 directory.c_str(), file_count, error_count, blocks.GetCount());

        return true;
    }

    int MaterialDataBlockRegistry::UploadAll(scene::GlobalSSBOBufferRegistry *registry)
    {
        if (!registry)
        {
            MLogWarningF(SceneAsset,"[MaterialDataBlockRegistry] UploadAll 未绑定 SSBO 注册表，{} 个数据块留在 Parsed",
                        blocks.GetCount());
            return 0;
        }

        int uploaded = 0;
        for (int i = 0; i < blocks.GetCount(); ++i)
        {
            MaterialDataBlockAsset *asset = blocks.GetElementPointerAtPosition(i);
            if (!asset || asset->IsUploaded() || asset->IsFailed())
                continue;

            if (asset->Upload(registry))
                ++uploaded;
        }

        return uploaded;
    }

    MaterialDataBlockAsset *MaterialDataBlockRegistry::GetOrLoadURI(const OSString &uri)
    {
        if (uri.IsEmpty())
        {
            MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] GetOrLoadURI 收到空 URI");
            return nullptr;
        }

        const hgl::asset::AssetURI parsed =
            hgl::asset::AssetURI::Parse(uri, hgl::asset::AssetType::MaterialData);

        if (parsed.HasType() && parsed.type != hgl::asset::AssetType::MaterialData)
        {
            MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] URI 类型不是数据块：{}（实际 type=\"{}\"）",
                      hgl::asset::AssetURISegmentToAnsi(uri).c_str(),
                      hgl::asset::GetAssetTypeName(parsed.type));
            return nullptr;
        }

        // `mtldata:@<name>`（省略来源）⇒ 按名字查表；其余按路径。
        if (!parsed.IsFile() && !parsed.target.IsEmpty() && parsed.target[0] == OS_TEXT('@'))
        {
            const OSString name = parsed.target.GetSubString(1);

            MaterialDataBlockAsset *asset = FindByNameOS(name);

            if (!asset)
                MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] 数据块名未注册：{}", name.c_str());

            return asset;
        }

        if (parsed.source == hgl::asset::AssetSourceKind::RenderTarget)
        {
            MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] 数据块不支持 rt: 来源：{}",
                      hgl::asset::AssetURISegmentToAnsi(uri).c_str());
            return nullptr;
        }

        hgl::asset::AssetID requested_id;
        const bool has_id = parsed.IsMounted() && parsed.GetIDTarget(requested_id);
        if (has_id)
        {
            if (MaterialDataBlockAsset *existing = FindAssetByPath(uri))
                return existing;
        }

        // 挂载来源（pack / apk / ext / data）的路径段是「包内逻辑/相对路径」，
        // 本地磁盘上未必有同名文件：先经挂载索引反查出物理路径（顺带裁决
        // `.toml`/`.fb` 同名），file 来源原样直通。
        OSString load_path = parsed.target;

        if (parsed.IsMounted())
        {
            if (!scene::ResolveAssetPhysicalPath(uri, hgl::asset::AssetType::MaterialData, load_path) ||
                load_path.IsEmpty())
            {
                AnsiString open_error;
                hgl::io::InputStream *stream =
                    scene::OpenAssetInputStream(uri, hgl::asset::AssetType::MaterialData, &open_error);
                if (!stream)
                {
                    MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] 包裹路径解析/取流失败: {} ({})",
                              hgl::asset::AssetURISegmentToAnsi(uri).c_str(),
                              open_error.c_str());
                    return nullptr;
                }

                const int64 size = stream->CanSize() ? stream->GetSize() : -1;
                ValueArray<uint8> bytes;
                if (size <= 0 || size > INT_MAX)
                {
                    delete stream;
                    MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] 包裹数据块尺寸无效: {}",
                              hgl::asset::AssetURISegmentToAnsi(uri).c_str());
                    return nullptr;
                }
                bytes.Resize(static_cast<int>(size));
                const bool read_ok = stream->Read(bytes.GetData(), size) == size;
                delete stream;
                if (!read_ok)
                {
                    MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] 包裹数据块读取失败: {}",
                              hgl::asset::AssetURISegmentToAnsi(uri).c_str());
                    return nullptr;
                }

                const bool is_mdb = size >= 4
                    && bytes[0] == 'M' && bytes[1] == 'D'
                    && bytes[2] == 'B' && bytes[3] == '1';
                MaterialDataBlockAsset *loaded = is_mdb
                    ? RegisterFromBinary(uri.c_str(), bytes.GetData(), static_cast<uint64>(size))
                    : RegisterFromToml(uri.c_str(),
                        reinterpret_cast<const char *>(bytes.GetData()), static_cast<int>(size));
                if (loaded && !loaded->IsFailed() && has_id && loaded->HasSpec())
                {
                    hgl::asset::AssetID actual_id;
                    if (!hgl::asset::AssetID::Parse(loaded->GetSpec().id, actual_id)
                        || actual_id != requested_id)
                    {
                        MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] 包裹数据块 AssetID 不匹配: {}",
                                  hgl::asset::AssetURISegmentToAnsi(uri).c_str());
                        return nullptr;
                    }
                }
                return loaded && !loaded->IsFailed() ? loaded : nullptr;
            }
        }

        MaterialDataBlockAsset *result = FindAssetByPath(load_path);
        if (!result)
        {
            LoadFile(load_path);
            result = FindAssetByPath(load_path);
        }

        hgl::asset::AssetID requested;
        if (result && !result->IsFailed() && parsed.IsMounted() && parsed.GetIDTarget(requested)
            && result->HasSpec() && !result->GetSpec().id.IsEmpty())
        {
            hgl::asset::AssetID actual;
            if (!hgl::asset::AssetID::Parse(result->GetSpec().id, actual) || actual != requested)
            {
                MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] 数据块身份与包裹索引不一致: {}",
                          hgl::asset::AssetURISegmentToAnsi(uri).c_str());
                return nullptr;
            }
        }
        return result;
    }

    bool MaterialDataBlockRegistry::GetRowBinding(scene::GlobalSSBOBufferRegistry *pool,
                                                  const OSString            &uri,
                                                  const uint32               row_index,
                                                  scene::GlobalSSBOBinding         &out)
    {
        if (!pool)
        {
            MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] GetRowBinding 未提供 SSBO 池：{}", uri.c_str());
            return false;
        }

        MaterialDataBlockAsset *asset = GetOrLoadURI(uri);
        if (!asset)
            return false;

        if (asset->IsFailed())
        {
            MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] GetRowBinding 数据块处于失败态：{} ({})",
                      uri.c_str(), asset->GetFailureReason().IsEmpty() ? "" : asset->GetFailureReason().c_str());
            return false;
        }

        // 整块上传幂等：已上船的块直接返回 true。
        if (!asset->Upload(pool))
        {
            MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] GetRowBinding 上传失败：{} ({})",
                      uri.c_str(), asset->GetFailureReason().IsEmpty() ? "" : asset->GetFailureReason().c_str());
            return false;
        }

        const scene::GlobalSSBOBinding binding = asset->GetRowLease().GetGlobalSSBOBindingAt(row_index);

        if (!binding.IsValid())
        {
            MLogErrorF(SceneAsset,"[MaterialDataBlockRegistry] GetRowBinding 行号越界：{} row={} rows={}",
                      uri.c_str(), row_index, asset->GetRowCount());
            return false;
        }

        out = binding;
        return true;
    }

    MaterialDataBlockAsset *MaterialDataBlockRegistry::FindByName(const char *name)
    {
        if (!name || !name[0])
            return nullptr;

        for (int i = 0; i < blocks.GetCount(); ++i)
        {
            MaterialDataBlockAsset *asset = blocks.GetElementPointerAtPosition(i);
            if (asset && !asset->GetAssetName().IsEmpty()
             && asset->GetAssetName() == name)
                return asset;
        }

        return nullptr;
    }

    MaterialDataBlockAsset *MaterialDataBlockRegistry::FindByNameOS(const OSString &name)
    {
        if (name.IsEmpty())
            return nullptr;

        for (int i = 0; i < blocks.GetCount(); ++i)
        {
            MaterialDataBlockAsset *asset = blocks.GetElementPointerAtPosition(i);
            if (asset && !asset->GetAssetName().IsEmpty()
             && ToOSString(asset->GetAssetName().c_str()) == name)
                return asset;
        }

        return nullptr;
    }

    MaterialDataBlockAsset *MaterialDataBlockRegistry::FindAssetByPath(const OSString &path)
    {
        if (path.IsEmpty())
            return nullptr;
        const hgl::asset::AssetURI uri =
            hgl::asset::AssetURI::Parse(path, hgl::asset::AssetType::MaterialData);
        hgl::asset::AssetID requested_id;
        const bool has_id = uri.IsMounted() && uri.GetIDTarget(requested_id);

        // 调用方给的写法与入库时记下的写法未必一致（相对 / 绝对、分隔符）：
        // 折成比较键再比，否则同一个文件会被当成两个。
        const OSString key = MakeLoadedFileAbsKey(path);

        for (int i = 0; i < blocks.GetCount(); ++i)
        {
            MaterialDataBlockAsset *asset = blocks.GetElementPointerAtPosition(i);
            if (!asset)
                continue;
            if (!asset->GetSourcePath().IsEmpty()
                && MakeLoadedFileAbsKey(asset->GetSourcePath()) == key)
                return asset;
            if (has_id && asset->HasSpec())
            {
                hgl::asset::AssetID actual_id;
                if (hgl::asset::AssetID::Parse(asset->GetSpec().id, actual_id)
                    && actual_id == requested_id)
                    return asset;
            }
        }

        return nullptr;
    }

    // ── c42-material-data：身份级退休与消费者份额 ─────────────────────────────
    //
    // 最后归还**不安装钩子**（见头文件 `SetHolders` 的说明）。

    void MaterialDataBlockRegistry::ReconcileLastReturns()
    {
        if (!holders_)
            return;

        if (holders_->PendingReturnCount() == 0)
            return;

        ValueArray<MaterialDataHandle> handles;
        SnapshotHandles(handles);

        for (int i = 0; i < handles.GetCount(); ++i)
        {
            const MaterialDataHandle handle = handles[i];

            if (IsClosing(handle))
                continue;

            if (holders_->HasPendingReturn(handle))
                holders_->WithdrawPendingReturn(handle);
        }
    }

    RetireExecuteStatus MaterialDataBlockRegistry::OnExecuteRetirement(void *owner,
                                                                     const MaterialDataHandle handle,
                                                                     void *)
    {
        MaterialDataBlockRegistry *const self = static_cast<MaterialDataBlockRegistry *>(owner);

        if (!self || !handle.IsValid())
            return RetireExecuteStatus::RejectedStale;

        MaterialDataBlockAsset *const asset = self->slot_map.PeekForDiagnostics(handle);

        if (!asset)
            return RetireExecuteStatus::RejectedStale;

        // 还有消费者声明要长期持有它 ⇒ 等最后一份归还。归零时**不会**自动重新受理
        // （没有最后归还钩子）：记录仍在簿里，下一次 `PumpRetirement()` 会在份额
        // 归零后重试到这里。
        if (self->HasShares(handle))
            return RetireExecuteStatus::Waiting;

        // GPU 层：行区间按凭据阈值有界退休。收不掉 ⇒ 责任仍在，下一轮重试。
        // 必须早于身份失效：`RetireRows` 需要块自己的行租约。
        if (!asset->RetireRows(self->retire_submit_serial))
            return RetireExecuteStatus::Waiting;

        MaterialDataBlockAsset *handed_back = nullptr;

        switch (self->slot_map.ReleaseSlot(handle, handed_back))
        {
            case DataSlotMap::ReleaseResult::Released:
                // 必须先摘掉拥有型数组的引用，再销毁（否则双份释放）。
                self->DetachFromBlocks(handed_back ? handed_back : asset);

                if (handed_back)
                    delete handed_back;

                return RetireExecuteStatus::Retired;

            case DataSlotMap::ReleaseResult::DeferredUses:
                // 身份已失效、载荷被槽表扣留到借用归还 —— 退役已发生。
                self->DetachFromBlocks(asset);
                return RetireExecuteStatus::Retired;

            default:
                // 身份/容量未能变更 ⇒ 责任仍在（行已交还，下一轮重试仍安全）。
                return RetireExecuteStatus::Waiting;
        }
    }

    void MaterialDataBlockRegistry::DetachFromBlocks(MaterialDataBlockAsset *asset)
    {
        if (!asset)
            return;

        // `DetachByValue` 只断开所有权、不 delete；erase 会让后续元素左移，
        // 因此本函数一次只处理一条（退休执行器每条只调一次）。
        MaterialDataBlockAsset *detached = asset;
        blocks.DetachElementByPointer(detached);
    }
}//namespace hgl::mtl
