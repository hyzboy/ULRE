#pragma once

/**
 * ResourceHandle —— 全引擎统一的 64-bit 强类型代际句柄。
 *
 * 解决的问题（见 `doc/resource-handle-migration-plan.md` P0 审计）：
 *  - 裸指针持有可能已销毁的资源 ⇒ 悬空引用（只能靠 pin 规避，等于放弃热卸载）；
 *  - 裸 uint32 行号在池内复用后 ⇒ **静默**画错对象（ABA），比崩溃更难定位。
 *
 * 本类型把「资源是谁」从「内存地址是多少 / 行号是多少」里分离出来：
 * 句柄 = (类型, 槽位, 槽位代际, 设备代际)。槽位被复用或设备重建后，旧句柄的
 * 代际不再匹配，任何解析都必然失败 —— 失败是**确定的**，不是"读到别的对象"。
 *
 * 布局契约（64 位，显式移位而非位域，避免位域次序的实现定义行为）：
 *
 *   bit 63..48 | 47..28     | 27..8    | 7..0
 *   device_gen | generation | index    | kind
 *        16          20         20        8
 *
 * 与 `hgl::graph::SyncResourceHandle`（index / generation / device_generation）
 * 语义一致；本类是**带类型标签的通用版本**，不得再造第二套代际定义。
 *
 * 为什么 index 只有 20 位：句柄按**资源类型分表**（kind 区分表），单表 1,048,575
 * 槽位对几何/纹理/模板/管线都远超实际规模；超过时应显式分片，不允许静默回绕。
 *
 * 头文件零依赖（只吃 CoreType），可被任意层 include；不含任何业务语义。
 */

#include <hgl/CoreType.h>

namespace hgl
{
    /**
     * 资源大类。既是**运行时类型防护**（跨类型误用即失效），也是遥测/调试的
     * 分组维度（`DebugBridge` 的 `resource.get_metrics` 按此分组输出）。
     */
    enum class ResourceKind : uint8
    {
        Invalid = 0,

        Geometry = 1,
        Texture = 2,
        MaterialRecipe = 3,
        ModelTemplate = 4,
        Pipeline = 5,
        Font = 6,
        Primitive = 7,

        Count
    };

    /// 编译期把「类型标签」映射到「资源大类」；新类型必须在这里登记，否则编译失败。
    template<typename Tag> struct ResourceKindOf;

    // ── 类型标签（只作编译期区分，不产生任何运行期实体）──
    struct GeometryAssetTag {};
    struct TextureAssetTag {};
    struct MaterialRecipeTag {};
    struct ModelTemplateTag {};
    struct PipelineTag {};
    struct FontSourceTag {};
    struct PrimitiveAssetTag {};

    template<> struct ResourceKindOf<GeometryAssetTag> { static constexpr ResourceKind value = ResourceKind::Geometry; };
    template<> struct ResourceKindOf<TextureAssetTag> { static constexpr ResourceKind value = ResourceKind::Texture; };
    template<> struct ResourceKindOf<MaterialRecipeTag> { static constexpr ResourceKind value = ResourceKind::MaterialRecipe; };
    template<> struct ResourceKindOf<ModelTemplateTag> { static constexpr ResourceKind value = ResourceKind::ModelTemplate; };
    template<> struct ResourceKindOf<PipelineTag> { static constexpr ResourceKind value = ResourceKind::Pipeline; };
    template<> struct ResourceKindOf<FontSourceTag> { static constexpr ResourceKind value = ResourceKind::Font; };
    template<> struct ResourceKindOf<PrimitiveAssetTag> { static constexpr ResourceKind value = ResourceKind::Primitive; };

    /**
     * 强类型代际句柄。`Tag` 只用于编译期类型区分（见上），运行期唯一载荷是 `value`。
     *
     * 语义约定：
     *  - 默认构造 = **无效句柄**（`kind == Invalid`）；
     *  - `IsValid()` 只说明"曾经指向过某个资源"，**不**说明该资源仍然存活 ——
     *    存活判定必须经对应注册表的 `Resolve()`；
     *  - `ToUint64()/FromUint64()` 是**唯一**允许的原始值通道（序列化、协议、
     *    遥测采集），往返必须逐位一致。
     */
    template<typename Tag>
    struct ResourceHandle
    {
    public:

        using TagType = Tag;

        static constexpr ResourceKind Kind = ResourceKindOf<Tag>::value;

        // ── 布局常量（改这里必须同步改 P1-3 的断言与迁移文档）──
        static constexpr uint32 KindShift            = 0;
        static constexpr uint32 IndexShift           = 8;
        static constexpr uint32 GenerationShift      = 28;
        static constexpr uint32 DeviceGenerationShift= 48;

        static constexpr uint32 KindBits             = 8;
        static constexpr uint32 IndexBits            = 20;
        static constexpr uint32 GenerationBits       = 20;
        static constexpr uint32 DeviceGenerationBits = 16;

        static constexpr uint32 IndexMask            = (1u << IndexBits) - 1u;
        static constexpr uint32 GenerationMask       = (1u << GenerationBits) - 1u;
        static constexpr uint32 DeviceGenerationMask = (1u << DeviceGenerationBits) - 1u;

        /// 槽位索引上限（不含）。超过必须显式分片，不允许回绕。
        static constexpr uint32 MaxSlotCount         = IndexMask + 1u;

    public:

        uint64 value = 0;

    public:

        constexpr ResourceHandle() noexcept = default;

        constexpr explicit ResourceHandle(const uint64 raw) noexcept
            : value(raw) {}

        static constexpr ResourceHandle FromUint64(const uint64 raw) noexcept
        {
            return ResourceHandle(raw);
        }

        constexpr uint64 ToUint64() const noexcept { return value; }

        /// 由注册表在分配槽位时构造；kind 由 Tag 决定，调用方无法伪造类型。
        static constexpr ResourceHandle Make(const uint32 index,
                                             const uint32 generation,
                                             const uint32 device_generation) noexcept
        {
            return ResourceHandle(
                  (static_cast<uint64>(static_cast<uint8>(Kind)) << KindShift)
                | (static_cast<uint64>((index & IndexMask)) << IndexShift)
                | (static_cast<uint64>((generation & GenerationMask)) << GenerationShift)
                | (static_cast<uint64>((device_generation & DeviceGenerationMask)) << DeviceGenerationShift));
        }

        constexpr ResourceKind GetKind() const noexcept
        {
            return static_cast<ResourceKind>(static_cast<uint8>((value >> KindShift) & 0xFFu));
        }

        constexpr uint32 Index() const noexcept
        {
            return static_cast<uint32>((value >> IndexShift) & IndexMask);
        }

        constexpr uint32 Generation() const noexcept
        {
            return static_cast<uint32>((value >> GenerationShift) & GenerationMask);
        }

        constexpr uint32 DeviceGeneration() const noexcept
        {
            return static_cast<uint32>((value >> DeviceGenerationShift) & DeviceGenerationMask);
        }

        /// 只表示"不是默认构造的空值"；资源是否存活必须经 `Resolve()`。
        constexpr bool IsValid() const noexcept
        {
            const ResourceKind k = GetKind();
            return k != ResourceKind::Invalid && k != ResourceKind::Count;
        }

        /// 类型防护：kind 必须与本 Tag 的登记一致（跨类型误用即假）。
        constexpr bool IsKindOfTag() const noexcept
        {
            return GetKind() == Kind;
        }

        constexpr bool operator==(const ResourceHandle &rhs) const noexcept { return value == rhs.value; }
        constexpr bool operator!=(const ResourceHandle &rhs) const noexcept { return value != rhs.value; }
    };

    static_assert(sizeof(ResourceHandle<GeometryAssetTag>) == 8,
                  "ResourceHandle 必须恰为 8 字节（零开销句柄）");

    // ── 常用强类型别名 ──
    using GeometryHandle        = ResourceHandle<GeometryAssetTag>;
    using TextureHandle         = ResourceHandle<TextureAssetTag>;
    using MaterialRecipeHandle  = ResourceHandle<MaterialRecipeTag>;
    using ModelTemplateHandle   = ResourceHandle<ModelTemplateTag>;
    using PipelineHandle        = ResourceHandle<PipelineTag>;
    using FontHandle            = ResourceHandle<FontSourceTag>;
    using PrimitiveHandle       = ResourceHandle<PrimitiveAssetTag>;

    /**
     * 供 `hgl::UnorderedMap` 等容器显式指定 `Hash` 参数使用（不特化 `std::hash`：
     * 本仓库不使用 STL 容器默认哈希，显式传参比全局特化更可控）。
     */
    struct ResourceHandleHasher
    {
        template<typename Tag>
        uint64 operator()(const ResourceHandle<Tag> &handle) const noexcept
        {
            // 整个 64 位载荷就是身份，直接按整数混合即可（无需逐字段）。
            uint64 h = handle.ToUint64();
            h ^= h >> 33;
            h *= 0xFF51AFD7ED558CCDull;
            h ^= h >> 33;
            h *= 0xC4CEB9FE1A85EC53ull;
            h ^= h >> 33;
            return h;
        }
    };
}//namespace hgl
