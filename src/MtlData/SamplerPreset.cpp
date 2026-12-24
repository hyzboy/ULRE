#include <hgl/mtl/SamplerPreset.h>

#include <hgl/asset/generated/SamplerPresetSerialize.gen.h>
#include <hgl/io/FileInputStream.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/sync/Mutex.h>
#include <hgl/serialize/TomlCodec.h>
#include <hgl/type/Smart.h>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::mtl
{
    namespace
    {
        bool ParseSamplerFilter(const AnsiString &text, SamplerFilter &out) noexcept
        {
            if (text == "Nearest")
            {
                out = SamplerFilter::Nearest;
                return true;
            }
            if (text == "Linear")
            {
                out = SamplerFilter::Linear;
                return true;
            }
            return false;
        }

        bool ParseSamplerMipmapMode(const AnsiString &text, SamplerMipmapMode &out) noexcept
        {
            if (text == "Nearest")
            {
                out = SamplerMipmapMode::Nearest;
                return true;
            }
            if (text == "Linear")
            {
                out = SamplerMipmapMode::Linear;
                return true;
            }
            return false;
        }

        bool ParseSamplerAddressMode(const AnsiString &text, SamplerAddressMode &out) noexcept
        {
            if (text == "Repeat")
                out = SamplerAddressMode::Repeat;
            else if (text == "MirroredRepeat")
                out = SamplerAddressMode::MirroredRepeat;
            else if (text == "ClampToEdge")
                out = SamplerAddressMode::ClampToEdge;
            else if (text == "ClampToBorder")
                out = SamplerAddressMode::ClampToBorder;
            else if (text == "MirrorClampToEdge")
                out = SamplerAddressMode::MirrorClampToEdge;
            else
                return false;
            return true;
        }

        /// 全局采样器库写锁：并发 Load()/Clear() 串行化，防止双写损坏容器。
        /// 读侧（GetIndex/GetCount/GetPreset）保持无锁：假定「编译并发期
        /// 库不变」——Load 只在引擎初始化或单线程工具阶段调用（现状如此，
        /// 头文件注释已声明该契约）。
        hgl::Mutex g_sampler_library_write_mutex;
    }//anonymous namespace

    SamplerPresetLibrary &SamplerPresetLibrary::Instance()
    {
        // C++11 函数级 static（magic static）构造本身线程安全，无需额外加锁。
        static SamplerPresetLibrary instance;
        return instance;
    }

    void SamplerPresetLibrary::Clear()
    {
        hgl::MutexLock lock(&g_sampler_library_write_mutex);
        presets_.Clear();
        name_to_index_.Clear();
    }

    uint32 SamplerPresetLibrary::GetIndex(const char *name) const
    {
        // ~0u = 显式无效值：调用方必须处理查不到的情况。
        // 此前保底 0（=Nearest）会把"未声明采样器"静默错位成 Nearest，
        // 视觉问题难排查——显式无效让调用方报错暴露。
        if (!name || !name[0])
            return ~0u;
        const AnsiString key(name);
        const uint32 *idx = name_to_index_.GetValuePointerByKey(key);
        return idx ? *idx : ~0u;
    }

    uint32 SamplerPresetLibrary::GetCount() const
    {
        return static_cast<uint32>(presets_.GetCount());
    }

    const SamplerPresetValue *SamplerPresetLibrary::GetPreset(uint32 index) const
    {
        if (index >= static_cast<uint32>(presets_.GetCount()))
            return nullptr;
        return &presets_[static_cast<int>(index)];
    }

    bool SamplerPresetLibrary::Load(const OSString &path)
    {
        // 物理路径入口：离线工具（ShaderTooling 等）保留；运行期调用方
        // 运行期应由 Scene.Assets 读取 ShaderLibrary 文本后走 LoadFromText。
        hgl::io::OpenFileInputStream opener(path);
        if (!opener)
        {
            MLogErrorF(MtlData,"[SamplerPreset] 打开失败: {}", path.c_str());
            return false;
        }
        const int64 size = opener->GetSize();
        if (size <= 0)
        {
            MLogErrorF(MtlData,"[SamplerPreset] 文件为空: {}", path.c_str());
            return false;
        }

        AnsiString raw;
        char *buffer = raw.Resize(static_cast<int>(size));
        if (!buffer || opener->Read(buffer, size) != size)
        {
            MLogErrorF(MtlData,"[SamplerPreset] 读取失败: {}", path.c_str());
            return false;
        }

        // 写锁罩住解析+替换：临时容器构建与并发 Load/Clear 互斥。
        hgl::MutexLock write_lock(&g_sampler_library_write_mutex);
        return ParseTextLocked(buffer, static_cast<size_t>(size), path);
    }

    bool SamplerPresetLibrary::LoadFromText(const AnsiString &text, const OSString &origin)
    {
        if (text.IsEmpty())
        {
            MLogErrorF(MtlData,"[SamplerPreset] 文本为空: {}", origin.c_str());
            return false;
        }

        hgl::MutexLock write_lock(&g_sampler_library_write_mutex);
        return ParseTextLocked(text.c_str(), static_cast<size_t>(text.Length()), origin);
    }

    bool SamplerPresetLibrary::ParseTextLocked(const char *data, size_t size, const OSString &origin)
    {
        // 字段规约来自 [group.SamplerPreset] 生成的序列化器（asset_gen.toml）。
        // 这里将文本枚举转换成设备无关值；未知名使整个加载失败并保留上次数据。
        SamplerPresetFileSpec root;
        hgl::serialize::Archive archive;
        hgl::serialize::TomlParseError parse_error;
        if (!hgl::serialize::LoadFromTomlText(data, size,
                                              root, &archive, &parse_error))
        {
            AnsiString why = parse_error.Format();
            if (why.Length() == 0)
            {
                why = AnsiString(archive.FailedPath());
                if (why.Length() == 0)
                    why = AnsiString(archive.FailedField());
                why += ": ";
                why += AnsiString(archive.ErrorMessage());
            }
            MLogErrorF(MtlData,"[SamplerPreset] 解析失败: {} ({})", origin.c_str(), why.c_str());
            return false;
        }

        if (root.schema != 1)
        {
            MLogErrorF(MtlData,"[SamplerPreset] 不支持的 schema: {} ({})", root.schema, origin.c_str());
            return false;
        }

        const int count = root.samplers.GetCount();
        if (count <= 0)
        {
            MLogErrorF(MtlData,"[SamplerPreset] 缺少 samplers 数组: {}", origin.c_str());
            return false;
        }

        // 先解析到临时容器，全部成功后替换（失败保留上次成功内容）。
        hgl::ValueArray<SamplerPresetValue> new_presets;
        hgl::UnorderedMap<AnsiString, uint32> new_map;
        if (!new_presets.Reserve(count))
        {
            MLogErrorF(MtlData,"[SamplerPreset] 无法预留 {} 个预设", count);
            return false;
        }

        for (int i = 0; i < count; ++i)
        {
            const SamplerPresetSpec &spec = *root.samplers[i];

            const AnsiString name = spec.name;
            if (name.Length() == 0)
            {
                MLogErrorF(MtlData,"[SamplerPreset] 第 {} 项缺少 name", i);
                return false;
            }
            if (new_map.ContainsKey(name))
            {
                MLogErrorF(MtlData,"[SamplerPreset] 重复的 sampler 名: {}", name.c_str());
                return false;
            }

            SamplerPresetValue preset{};
            if (spec.mag_filter.Length() > 0)
            {
                if (!ParseSamplerFilter(spec.mag_filter, preset.mag_filter))
                {
                    MLogErrorF(MtlData,"[SamplerPreset] {}: 非法 mag_filter: {}", name.c_str(), spec.mag_filter.c_str());
                    return false;
                }
            }
            if (spec.min_filter.Length() > 0)
            {
                if (!ParseSamplerFilter(spec.min_filter, preset.min_filter))
                {
                    MLogErrorF(MtlData,"[SamplerPreset] {}: 非法 min_filter: {}", name.c_str(), spec.min_filter.c_str());
                    return false;
                }
            }
            if (spec.mipmap_mode.Length() > 0)
            {
                if (!ParseSamplerMipmapMode(spec.mipmap_mode, preset.mipmap_mode))
                {
                    MLogErrorF(MtlData,"[SamplerPreset] {}: 非法 mipmap_mode: {}", name.c_str(), spec.mipmap_mode.c_str());
                    return false;
                }
            }
            if (spec.address_mode.Length() > 0)
            {
                if (!ParseSamplerAddressMode(spec.address_mode, preset.address_mode))
                {
                    MLogErrorF(MtlData,"[SamplerPreset] {}: 非法 address_mode: {}", name.c_str(), spec.address_mode.c_str());
                    return false;
                }
            }
            if (spec.anisotropy)
            {
                preset.anisotropy = true;
                preset.max_anisotropy = spec.max_anisotropy;
            }
            if (spec.compare_op.Length() > 0)
            {
                if (!ParseMaterialCompareOp(spec.compare_op.c_str(), preset.compare_op))
                {
                    MLogErrorF(MtlData,"[SamplerPreset] {}: 非法 compare_op: {}", name.c_str(), spec.compare_op.c_str());
                    return false;
                }
                preset.compare_enabled = true;
            }
            preset.max_lod = spec.max_lod;

            new_map.Add(name, static_cast<uint32>(i));
            new_presets.Add(preset);
        }

        presets_ = new_presets;
        name_to_index_ = new_map;

        MLogInfoF(MtlData,"[SamplerPreset] 加载 {} 个 sampler: {}", static_cast<uint32>(count), origin.c_str());
        return true;
    }
}//namespace hgl::mtl
