#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/type/String.h>
#include <hgl/type/UnorderedMap.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/ValueArray.h>
#include <hgl/mtl/PipelineConfig.h>

#include <hgl/asset/AssetAnnotation.h>

namespace hgl::mtl
{
    /**
     * contract/sampler.toml 里一个 [[samplers]] 条目的字段规约（文本契约层）。
     *
     * 由 `[group.SamplerPreset]`（src/Tools/AssetGen/asset_gen.toml）生成序列化器，
     * 缺键 = 保留这里的类内缺省值；枚举一律用文本（空串 = 引擎默认），
     * 非法拼写在解析层报错。
     */
    struct HGL_ASSET_STRUCT SamplerPresetSpec
    {
        AnsiString name;                    // 组内唯一，必填
        AnsiString mag_filter;              // 空 = Linear
        AnsiString min_filter;              // 空 = Linear
        AnsiString mipmap_mode;             // 空 = Linear
        AnsiString address_mode;            // 空 = Repeat（同时作用 U/V/W）
        bool   anisotropy = false;
        float  max_anisotropy = 16.0f;      // 仅 anisotropy=true 时生效
        float  max_lod = 15.0f;
        AnsiString compare_op;              // 空 = 不做比较采样
    };

    enum class SamplerFilter : uint8
    {
        Nearest,
        Linear
    };

    enum class SamplerMipmapMode : uint8
    {
        Nearest,
        Linear
    };

    enum class SamplerAddressMode : uint8
    {
        Repeat,
        MirroredRepeat,
        ClampToEdge,
        ClampToBorder,
        MirrorClampToEdge
    };

    /// 已校验的设备无关采样器预设；Vulkan 后端负责转换为 API 参数。
    struct SamplerPresetValue
    {
        SamplerFilter mag_filter = SamplerFilter::Linear;
        SamplerFilter min_filter = SamplerFilter::Linear;
        SamplerMipmapMode mipmap_mode = SamplerMipmapMode::Linear;
        SamplerAddressMode address_mode = SamplerAddressMode::Repeat;
        bool anisotropy = false;
        float max_anisotropy = 16.0f;
        float max_lod = 15.0f;
        MaterialCompareOp compare_op = MaterialCompareOp::Never;
        bool compare_enabled = false;
    };

    /// sampler.toml 文件根规约：schema 版本 + 采样器条目表。
    struct HGL_ASSET_STRUCT SamplerPresetFileSpec
    {
        uint32 schema = 1;
        hgl::ManagedArray<SamplerPresetSpec> samplers;
    };

    /**
     * 全局 Sampler 预设库（进程内单例，统一注册机制的唯一权威）。
     *
     * 数据源：ShaderLibrary/contract/sampler.toml（单一 array-of-tables，出现顺序即索引）。
     * 全链路以名字为键：
     *   运行时   Scene/Vulkan 按序创建预设并写入 binding=1
     *   ShaderGen StageSPVCompiler 生成 "#define <name>Sampler <idx>u" 宏
     * 二者引用本库，保证 name→index 唯一一致（避免两处独立读文件漂移）。
     * 索引一经注册即固定：运行时不存在替换单个 sampler 槽位的路径（如需动态 sampler，
     * 应重新注册整组，见 RegisterSamplers）。
     */
    class SamplerPresetLibrary
    {
    public:
        static SamplerPresetLibrary &Instance();

        /** 解析 contract/sampler.toml（物理路径入口，离线工具用）。失败返回 false（保留上次成功内容）。 */
        bool Load(const OSString &path);

        /**
         * 从已读取的 TOML 文本解析（运行期包内访问入口，配合
         * 资产层 ShaderLibrarySource API 使用）。失败返回 false（保留上次成功内容）。
         * @param origin 文本来源描述，仅用于日志定位。
         */
        bool LoadFromText(const AnsiString &text, const OSString &origin);

        void Clear();

        /** 名字 → 索引（数组顺序）；查不到或空名返回 ~0u。 */
        uint32 GetIndex(const char *name) const;

        /** 预设总数。 */
        uint32 GetCount() const;

        /** 按索引取已校验的中立预设；越界返回 nullptr。 */
        const SamplerPresetValue *GetPreset(uint32 index) const;

    private:
        SamplerPresetLibrary() = default;

        /// 文本 → presets_/name_to_index_ 原子替换；调用方须已持有写锁。
        bool ParseTextLocked(const char *data, size_t size, const OSString &origin);

        hgl::ValueArray<SamplerPresetValue> presets_;         // 索引 = 数组顺序
        hgl::UnorderedMap<AnsiString, uint32> name_to_index_; // 名字 → 索引
    };
}//namespace hgl::mtl
