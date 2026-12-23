#pragma once

/**
 * ResourceHandle —— 全引擎统一的 128-bit 强类型代际句柄。
 *
 * 解决的问题（见 `doc/resource-handle-inventory.md`）：
 *  - 裸指针持有可能已销毁的资源 ⇒ 悬空引用（只能靠 pin 规避，等于放弃热卸载）；
 *  - 裸 uint32 行号在池内复用后 ⇒ **静默**画错对象（ABA），比崩溃更难定位；
 *  - 只靠 (kind, slot, generation, device_gen) ⇒ 无法区分**同类型的不同注册表**，
 *    也无法区分「注册表销毁后重建」，跨表旧句柄会命中别人的对象。
 *
 * 因此身份由四部分组成：
 *
 *   domain_id        —— 注册域（注册表实例/所有权域），进程内唯一且**永不复用**
 *   kind             —— 资源大类，运行时类型防护
 *   slot_index       —— 域内槽位
 *   slot_generation  —— 槽位代际（32 位；耗尽时**封存槽位**，不回绕重用）
 *
 * 线格式（恰好两个 uint64，不用编译器位域，避免位域次序的实现定义行为）：
 *
 *   low  (word 0):  bit 63..32 slot_generation | bit 31..8 slot_index | bit 7..0 kind
 *   high (word 1):  bit 63..0  domain_id
 *
 * 设备代际**不在句柄内**：它由注册域记录以完整 `uint64` 保存（见
 * `hgl/core/ResourceDomain.h`）。旧 64 位布局只有 16 位设备代际，会截断高位，
 * 已删除；本类不再提供 `ToUint64/FromUint64`。
 *
 * 语义约定：
 *  - 默认构造 = **无效句柄**（domain == 0）；
 *  - `IsValid()` 只说明"结构上像某个域的资源"，**不**说明该资源仍然存活 ——
 *    存活判定必须经 `GenerationalSlotMap::IsAlive()`；取数据要么用 `ResourceBorrow`
 *    拿租约，要么用会计数的 `PeekForDiagnostics()`（rh2-borrow）；
 *  - 句柄只在本进程/本引擎实例内有意义，**不是**可持久化资产 URI；
 *  - 原始字通道只有 `LowWord/HighWord` 与 `FromRaw`，供序列化、协议与遥测。
 *
 * 头文件只依赖 CoreType + HGL 的 FNV1a（供容器显式哈希），不含任何业务语义。
 */

#include <hgl/CoreType.h>
#include <hgl/util/hash/FNV1a.h>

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
        ModelAsset = 8,
        RenderPass = 9,
        Buffer = 10,
        Sampler = 11,
        RenderTarget = 12,
        ShaderProgram = 13,
        MaterialData = 14,
        Level = 15,
        Environment = 16,
        SyncResource = 17,

        Count
    };

    /**
     * kind 是否落在已定义区间内。
     *
     * 只排除 `Invalid` 与 `Count` 不够：`static_cast<ResourceKind>(200)` 这样的
     * 未知值会绕过登记校验，最终产生一个谁也解析不了的句柄。凡是要写入域记录或
     * 构造句柄的路径都必须先过这一关。
     */
    inline constexpr bool IsValidResourceKind(const ResourceKind kind) noexcept
    {
        return kind > ResourceKind::Invalid && kind < ResourceKind::Count;
    }

    inline const char * GetResourceKindName(const ResourceKind kind) noexcept
    {
        switch (kind)
        {
            case ResourceKind::Invalid:        return "invalid";
            case ResourceKind::Geometry:       return "geometry";
            case ResourceKind::Texture:        return "texture";
            case ResourceKind::MaterialRecipe: return "material_recipe";
            case ResourceKind::ModelTemplate:  return "model_template";
            case ResourceKind::Pipeline:       return "pipeline";
            case ResourceKind::Font:           return "font";
            case ResourceKind::Primitive:      return "primitive";
            case ResourceKind::ModelAsset:     return "model_asset";
            case ResourceKind::RenderPass:     return "render_pass";
            case ResourceKind::Buffer:         return "buffer";
            case ResourceKind::Sampler:        return "sampler";
            case ResourceKind::RenderTarget:   return "render_target";
            case ResourceKind::ShaderProgram:  return "shader_program";
            case ResourceKind::MaterialData:   return "material_data";
            case ResourceKind::Level:          return "level";
            case ResourceKind::Environment:    return "environment";
            case ResourceKind::SyncResource:   return "sync_resource";
            case ResourceKind::Count:          return "count";
        }

        return "invalid";
    }

    /**
     * 线格式的裸读取入口（rh2-dependencies）。
     *
     * 句柄布局与 `Tag` 无关，但依赖图的键、序列化与遥测只有「两个字」而没有 Tag，
     * 之前只能各写一遍位移常量 —— 一旦布局调整就会静默错位。这里给出唯一一套
     * 裸字读取常量与函数，`ResourceHandle<Tag>` 的常量也由它派生。
     */
    struct ResourceLineView
    {
        static constexpr uint32 KindBits       = 8;
        static constexpr uint32 IndexBits      = 24;
        static constexpr uint32 GenerationBits = 32;

        static constexpr uint32 KindShift       = 0;
        static constexpr uint32 IndexShift      = KindBits;                 // 8
        static constexpr uint32 GenerationShift = KindBits + IndexBits;     // 32

        static constexpr uint32 KindMask        = (1u << KindBits) - 1u;    // 0xFF
        static constexpr uint32 IndexMask       = (1u << IndexBits) - 1u;   // 0xFFFFFF
        static constexpr uint32 GenerationMask  = 0xFFFFFFFFu;

        static constexpr ResourceKind KindOf(const uint64 low) noexcept
        {
            return static_cast<ResourceKind>(static_cast<uint8>((low >> KindShift) & KindMask));
        }

        static constexpr uint32 IndexOf(const uint64 low) noexcept
        {
            return static_cast<uint32>((low >> IndexShift) & IndexMask);
        }

        static constexpr uint32 GenerationOf(const uint64 low) noexcept
        {
            return static_cast<uint32>((low >> GenerationShift) & GenerationMask);
        }

        /// kind 字段是否已定义（不含 Invalid/Count）。
        static constexpr bool KindDefined(const uint64 low) noexcept
        {
            return IsValidResourceKind(KindOf(low));
        }
    };

    /// 编译期把「类型标签」映射到「资源大类」；新类型必须在这里登记，否则编译失败。
    template<typename Tag> struct ResourceKindOf;

    // ── 类型标签（只作编译期区分，不产生任何运行期实体）──
    struct GeometryAssetTag {};
    struct TextureAssetTag {};
    /**
     * 缓冲**本体（分配对象）**的身份标签。
     *
     * 与托管访问句柄（`BufferTag` 的 `BufferSlotMap`，负责借用/释放/退休表）
     * 是不同职责：访问句柄回答「怎么安全借用这份分配」，本体句柄回答「这份分配是谁」。
     * 用途账本只认本体身份，因此设备工厂直接创建的 staging/回读缓冲也有身份。
     */
    struct BufferObjectTag {};
    /**
     * 纹理**本体（图像分配）**的身份标签。
     *
     * 与 `TextureAssetTag` 同为 `ResourceKind::Texture`，但登记域不同：
     * 资产句柄回答「材质引用了哪份资产」，本体句柄回答「这块图像分配是谁」。
     * 二者粒度与寿命不同（资产可跨附件重建保留，本体随重建换代），
     * 因此不能互相冒充，也不合并成同一权威。
     */
    struct TextureObjectTag {};
    /**
     * 图像**视图**身份标签（`::hgl::render::vulkan::ImageView`，c21-images）。
     *
     * 与 `TextureObjectTag` 是两个不同层级：一块图像分配可以有多张视图（附件视图、
     * 采样视图、bindless 的 2D_ARRAY/CUBE_ARRAY 伴生视图），它们共享同一个
     * `VkImage`，但**各自持有一份 GPU 视图资源**，必须能各自退休。
     *
     * 因此「最后一个视图释放后才销毁图像」：图像寿命挂在纹理壳体上，而纹理壳体
     * 的销毁由 `TextureManager` 在视图借用清零后才执行。
     *
     * 映射到 `ResourceKind::Texture`（同族不同域），与 `TextureAssetTag`/
     * `TextureObjectTag` 同一手法，互不冒充。
     */
    struct ImageViewTag {};
    struct MaterialRecipeTag {};
    struct ModelTemplateTag {};
    struct PipelineTag {};
    struct FontSourceTag {};

    /**
     * 字体**聚合体**身份标签（`scene::FontSource`），与 `FontSourceTag`
     * （数据源 `scene::FontDataSource`）同类不同域 —— 与
     * `TextureAssetTag`/`TextureObjectTag` 同一手法：两级所有权各自发身份，
     * 互不冒充。谁都不会拿一个聚合体句柄去解析数据源，反之亦然。
     */
    struct FontAggregateTag {};
    struct PrimitiveAssetTag {};
    struct ModelAssetTag {};
    struct RenderPassTag {};
    struct BufferTag {};
    /** 缓冲子区间（BufferRangePool 分配的生命周期单元）身份标签。 */
    struct BufferRangeTag {};
    /** 共享缓冲子区间（外部拥有 Buffer 的连续行区间，设备级证明设施）身份标签。 */
    struct SharedRangeTag {};
    struct SamplerTag {};
    struct RenderTargetTag {};
    struct ShaderProgramTag {};
    struct MaterialDataTag {};
    struct LevelTag {};
    struct EnvironmentTag {};
    struct SyncResourceTag {};
    /**
     * Vulkan **原生同步对象**的身份标签（`::hgl::render::vulkan::Fence` / `::hgl::render::vulkan::Semaphore`）。
     *
     * 与 `SyncResourceTag` 的差别（不得混用）：
     *   · `SyncResourceTag` 是 **CPU 规划表**（`::hgl::render::vulkan::SyncResourceRegistry`）的身份，回答
     *     「这是哪一次同步登记」，用于 barrier/trace 关联，**不进 GPU 对象体系**；
     *   · `FenceTag`/`SemaphoreTag` 是**真实 GPU 对象**的身份，回答「这个 fence/semaphore
     *     是谁」，用于退休前置判定（在飞引用未证明前不得销毁）。
     *
     * 两者都映射到 `ResourceKind::SyncResource`，但域不同 —— 与
     * `TextureAssetTag`/`TextureObjectTag` 同一手法：同类不同域，互不冒充。
     */
    struct FenceTag {};
    struct SemaphoreTag {};

    template<> struct ResourceKindOf<GeometryAssetTag>   { static constexpr ResourceKind value = ResourceKind::Geometry; };
    template<> struct ResourceKindOf<TextureAssetTag>    { static constexpr ResourceKind value = ResourceKind::Texture; };
    template<> struct ResourceKindOf<TextureObjectTag>   { static constexpr ResourceKind value = ResourceKind::Texture; };
    template<> struct ResourceKindOf<ImageViewTag>       { static constexpr ResourceKind value = ResourceKind::Texture; };
    template<> struct ResourceKindOf<BufferObjectTag>    { static constexpr ResourceKind value = ResourceKind::Buffer; };
    template<> struct ResourceKindOf<MaterialRecipeTag>  { static constexpr ResourceKind value = ResourceKind::MaterialRecipe; };
    template<> struct ResourceKindOf<ModelTemplateTag>   { static constexpr ResourceKind value = ResourceKind::ModelTemplate; };
    template<> struct ResourceKindOf<PipelineTag>        { static constexpr ResourceKind value = ResourceKind::Pipeline; };
    template<> struct ResourceKindOf<FontSourceTag>      { static constexpr ResourceKind value = ResourceKind::Font; };
    template<> struct ResourceKindOf<FontAggregateTag>   { static constexpr ResourceKind value = ResourceKind::Font; };
    template<> struct ResourceKindOf<PrimitiveAssetTag>  { static constexpr ResourceKind value = ResourceKind::Primitive; };
    template<> struct ResourceKindOf<ModelAssetTag>      { static constexpr ResourceKind value = ResourceKind::ModelAsset; };
    template<> struct ResourceKindOf<RenderPassTag>      { static constexpr ResourceKind value = ResourceKind::RenderPass; };
    template<> struct ResourceKindOf<BufferTag>          { static constexpr ResourceKind value = ResourceKind::Buffer; };
    template<> struct ResourceKindOf<BufferRangeTag>     { static constexpr ResourceKind value = ResourceKind::Buffer; };
    template<> struct ResourceKindOf<SharedRangeTag>     { static constexpr ResourceKind value = ResourceKind::Buffer; };
    template<> struct ResourceKindOf<SamplerTag>         { static constexpr ResourceKind value = ResourceKind::Sampler; };
    template<> struct ResourceKindOf<RenderTargetTag>    { static constexpr ResourceKind value = ResourceKind::RenderTarget; };
    template<> struct ResourceKindOf<ShaderProgramTag>   { static constexpr ResourceKind value = ResourceKind::ShaderProgram; };
    template<> struct ResourceKindOf<MaterialDataTag>    { static constexpr ResourceKind value = ResourceKind::MaterialData; };
    template<> struct ResourceKindOf<LevelTag>           { static constexpr ResourceKind value = ResourceKind::Level; };
    template<> struct ResourceKindOf<EnvironmentTag>     { static constexpr ResourceKind value = ResourceKind::Environment; };
    template<> struct ResourceKindOf<SyncResourceTag>    { static constexpr ResourceKind value = ResourceKind::SyncResource; };
    template<> struct ResourceKindOf<FenceTag>           { static constexpr ResourceKind value = ResourceKind::SyncResource; };
    template<> struct ResourceKindOf<SemaphoreTag>       { static constexpr ResourceKind value = ResourceKind::SyncResource; };

    /**
     * 强类型代际句柄。`Tag` 只用于编译期类型区分，运行期唯一载荷是两个字。
     */
    template<typename Tag>
    struct ResourceHandle
    {
    public:

        using TagType = Tag;

        static constexpr ResourceKind Kind = ResourceKindOf<Tag>::value;

        // ── 线格式常量（改这里必须同步改 R1 的断言与迁移文档）──
        // 唯一来源是 ResourceLineView：裸字场景（依赖图键、序列化）读同一套布局。
        static constexpr uint32 KindBits       = ResourceLineView::KindBits;
        static constexpr uint32 IndexBits      = ResourceLineView::IndexBits;
        static constexpr uint32 GenerationBits = ResourceLineView::GenerationBits;

        static constexpr uint32 KindShift       = ResourceLineView::KindShift;
        static constexpr uint32 IndexShift      = ResourceLineView::IndexShift;
        static constexpr uint32 GenerationShift = ResourceLineView::GenerationShift;

        static constexpr uint32 KindMask        = ResourceLineView::KindMask;
        static constexpr uint32 IndexMask       = ResourceLineView::IndexMask;
        static constexpr uint32 GenerationMask  = ResourceLineView::GenerationMask;

        /// 槽位索引上限（不含）。超过必须显式分片，不允许静默掩码回绕。
        static constexpr uint32 MaxSlotCount    = IndexMask + 1u;

    public:

        /// 线格式 word 0：kind | slot_index | slot_generation
        uint64 low  = 0;

        /// 线格式 word 1：domain_id
        uint64 high = 0;

    private:

        // 内部线格式构造。公开入口只有 Make（受控）与 FromRaw（线格式往返），
        // 避免出现「两个 uint64 随手一塞」就能伪造身份的路径。
        constexpr ResourceHandle(const uint64 low_word, const uint64 high_word) noexcept
            : low(low_word), high(high_word) {}

    public:

        constexpr ResourceHandle() noexcept = default;

        /**
         * 槽位引用：索引 + 代际必须成对出现。
         *
         * 存在的理由：旧的 `Make(domain, index, generation)` 与 64 位时代的
         * `Make(index, generation, device)` 参数个数完全相同，语义却不同；遗留调用
         * 会静默编译并写出错误身份。把「索引+代际」收成一个类型后，两者的调用形状
         * 不可能再互相冒充。
         */
        struct SlotRef
        {
            uint32 index      = 0;
            uint64 generation = 0;   ///< 故意用 64 位接收：超出 32 位必须被拒绝，而不是静默截断
        };

        /**
         * 由注册表在分配槽位时构造。
         *
         * `kind` 由 Tag 决定，调用方无法伪造类型。以下情况返回**无效句柄**，
         * 且绝不做掩码截断：
         *   · domain == 0（没有域身份）
         *   · index > IndexMask（越界）
         *   · generation == 0（代际 0 保留给无效句柄）
         *   · generation > GenerationMask（超出 32 位）
         */
        static constexpr ResourceHandle Make(const uint64 domain,
                                            const SlotRef slot) noexcept
        {
            if (domain == 0)
                return ResourceHandle();

            if (slot.index > IndexMask)
                return ResourceHandle();

            if (slot.generation == 0 || slot.generation > GenerationMask)
                return ResourceHandle();

            return ResourceHandle(
                  (static_cast<uint64>(kind_bits_value()) << KindShift)
                | (static_cast<uint64>(slot.index) << IndexShift)
                | (static_cast<uint64>(slot.generation) << GenerationShift),
                  domain);
        }

        /// 原始双字往返（序列化/协议/遥测的唯一通道）。
        static constexpr ResourceHandle FromRaw(const uint64 low_word,
                                                const uint64 high_word) noexcept
        {
            return ResourceHandle(low_word, high_word);
        }

        constexpr uint64 LowWord()  const noexcept { return low; }
        constexpr uint64 HighWord() const noexcept { return high; }

        /// 注册域身份；0 = 无效。
        constexpr uint64 Domain() const noexcept { return high; }

        constexpr ResourceKind GetKind() const noexcept
        {
            return static_cast<ResourceKind>(static_cast<uint8>((low >> KindShift) & KindMask));
        }

        constexpr uint32 Index() const noexcept
        {
            return static_cast<uint32>((low >> IndexShift) & IndexMask);
        }

        constexpr uint32 Generation() const noexcept
        {
            return static_cast<uint32>((low >> GenerationShift) & GenerationMask);
        }

        /// 只表示「域非零、kind 已定义、代际非零」；存活必须经 `Resolve()`。
        constexpr bool IsValid() const noexcept
        {
            if (high == 0)
                return false;

            if (Generation() == 0)
                return false;   // 代际 0 保留给「无效句柄」，不得作为真实身份

            return IsValidResourceKind(GetKind());
        }

        /// 类型防护：kind 必须与本 Tag 的登记一致（跨类型误用即假）。
        constexpr bool IsKindOfTag() const noexcept
        {
            return GetKind() == Kind;
        }

        constexpr bool operator==(const ResourceHandle &rhs) const noexcept
        {
            return low == rhs.low && high == rhs.high;
        }

        constexpr bool operator!=(const ResourceHandle &rhs) const noexcept
        {
            return !(*this == rhs);
        }

        constexpr bool operator<(const ResourceHandle &rhs) const noexcept
        {
            return high != rhs.high ? high < rhs.high : low < rhs.low;
        }

    private:

        static constexpr uint64 kind_bits_value() noexcept
        {
            return static_cast<uint64>(static_cast<uint8>(Kind));
        }
    };

    static_assert(sizeof(ResourceHandle<GeometryAssetTag>) == 16,
                  "ResourceHandle 必须恰为 16 字节（两个 uint64 的零开销句柄）");

    static_assert(alignof(ResourceHandle<GeometryAssetTag>) == alignof(uint64),
                  "ResourceHandle 必须是 uint64 对齐，便于原始字拷贝");

    // ── 常用强类型别名 ──
    using GeometryHandle        = ResourceHandle<GeometryAssetTag>;
    using TextureHandle         = ResourceHandle<TextureAssetTag>;
    using TextureObjectHandle   = ResourceHandle<TextureObjectTag>;
    using ImageViewHandle       = ResourceHandle<ImageViewTag>;
    using MaterialRecipeHandle  = ResourceHandle<MaterialRecipeTag>;
    using ModelTemplateHandle   = ResourceHandle<ModelTemplateTag>;
    using PipelineHandle        = ResourceHandle<PipelineTag>;
    using FontHandle            = ResourceHandle<FontSourceTag>;
    using FontAggregateHandle   = ResourceHandle<FontAggregateTag>;
    using PrimitiveHandle       = ResourceHandle<PrimitiveAssetTag>;
    using ModelAssetHandle      = ResourceHandle<ModelAssetTag>;
    using RenderPassHandle      = ResourceHandle<RenderPassTag>;
    using BufferHandle          = ResourceHandle<BufferTag>;
    using BufferRangeHandleId   = ResourceHandle<BufferRangeTag>;
    using SharedRangeHandleId   = ResourceHandle<SharedRangeTag>;
    using BufferObjectHandle    = ResourceHandle<BufferObjectTag>;
    using SamplerHandle         = ResourceHandle<SamplerTag>;
    using RenderTargetHandle    = ResourceHandle<RenderTargetTag>;
    using ShaderProgramHandle   = ResourceHandle<ShaderProgramTag>;
    using MaterialDataHandle    = ResourceHandle<MaterialDataTag>;
    using LevelHandle           = ResourceHandle<LevelTag>;
    using EnvironmentHandle     = ResourceHandle<EnvironmentTag>;

    /**
     * 供 `hgl::UnorderedMap` 等容器显式指定 `Hash` 参数使用（不特化 `std::hash`，
     * 也不用 STL 容器默认哈希：显式传参比全局特化更可控）。
     *
     * 必须覆盖**整个 128 位载荷**：只哈希低位会让「同槽位不同域」碰撞到同一桶，
     * 那是把两套代际定义重新混在一起的形态。
     */
    struct ResourceHandleHasher
    {
        template<typename Tag>
        uint64 operator()(const ResourceHandle<Tag> &handle) const noexcept
        {
            hgl::hash::FNV1aHasher64 hasher;

            hasher << handle.HighWord() << handle.LowWord();

            return static_cast<uint64>(hasher.Result());
        }
    };
}//namespace hgl
