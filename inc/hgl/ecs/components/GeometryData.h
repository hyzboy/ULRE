#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include<hgl/ecs/core/entity/ComponentRow.h>
#include<hgl/ecs/support/storage/ComponentTypeTable.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/core/ResourceHandle.h>
#include<hgl/core/ResourceBorrow.h>
#include<hgl/core/ResourceHolderRights.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<cstdint>
#include<utility>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{
    struct GeometryDataBuffer;
    struct GeometryDrawRange;
    class Geometry;
}

// Forward declarations to avoid heavy includes
namespace hgl
{
    namespace math
    {
        class AABB;
    }

}

namespace hgl::ecs
{
    /**
     * GeometryData —— 几何**资产侧**数据层（v2 §9.1-3 / A5a）。
     *
     * 职责：承载"这块可渲染物用什么几何、选哪个变体、运行期解析出的几何绑定"，
     * 即原图元渲染组件的几何/资产侧状态。资源引用（`PrimitiveAsset`）**非拥有**，
     * asset 生命周期由作者/资源管理器决定。
     *
     * 渲染侧依赖（管线缓存 / render_item 4-ID / 多实例绑定）**不在本组件**——A5b 删除渲染组件后
     * 归世界 `MaterialRuntimeTable` 的每实例 slot（见 support/PrimitiveState.h）。变体/asset 变化
     * 会经 `InvalidateOwnerRuntimePipeline()` 作废同实体 slot 上按 RenderPass 解析出的管线缓存。
     *
     * A5b：渲染组件删除后，本组件是"该实体是一个 Primitive 渲染元素"的**唯一标记** ⇒
     * **类型表**声明系统组 `Primitive`（渲染图据此为该世界启用图元 pass；与 LinesComponent 的 `Line` 同构）。
     * T2-c：组归属是**类型属性**（`kComponentTypeTable[].group`），不再由组件对象上的虚函数声明。
     *
     * 世界访问器：`ECSContext::GetGeometryData(EntityID)` / `GetOrCreateGeometryData(EntityID)`。
     */
    class GeometryData : public ComponentRow
    {
    private:

        /**
         * 图元资产的**跨帧身份**（P2-2）。
         *
         * 两条来源，互斥，`BorrowPrimitiveAsset()` 是唯一读取入口：
         *  · `primitive_handle`：注册表发行的代际句柄。`PrimitiveAssetRegistry::Clear()`
         *    后借用失败 ⇒ 消费方 fail-closed，不会读到已释放内存。
         *  · `inline_asset`：**调用方自持**的内联资产（示例里常见的成员对象）。
         *    它不走注册表，寿命由调用方按所有权契约保证 —— 该契约仍是硬约束，
         *    只是被显式隔离到这一条路径上，不再与注册表资产混为一谈。
         */
        hgl::PrimitiveHandle primitive_handle;
        const hgl::scene::PrimitiveAsset *inline_asset = nullptr;

        /**
         * 注册表来源的**消费者份额**（c43d）：跨帧持有必须有它，否则管理侧
         * 单条退休看不到「这个实体还在用」。
         *
         * 只在 `primitive_handle` 路径成立；解绑 / 换绑 / 组件卸载即归还。
         * 注册表可用却取不到份额 ⇒ 绑定不成立（fail-closed），不得只存句柄。
         * 无注册表上下文（工具/单测直接摆句柄）保持改造前的惰性 token 行为。
         */
        hgl::ResourceHolderShare<hgl::PrimitiveAssetTag> primitive_share;

        uint32_t primitiveVariantIndex = 0;
        hgl::scene::PrimitiveVariantPurpose primitiveVariantPurpose =
            hgl::scene::PrimitiveVariantPurpose::Surface;

        /// 几何/变体变化 ⇒ 同实体 slot 上按-pass 解析出的运行期管线不再可信（A5b：管线缓存归 slot）
        void InvalidateOwnerRuntimePipeline();

        /// 资产绑定变化后的统一通知（材质授权代前进 + 主帧拓扑变更）
        void NotifyAssetBindingChanged();

    public:

        GeometryData() = default;

        /// 非虚（T2-c：组件行里没有 vptr）；对象住**类型化对象池**，析构由池显式调用
        ~GeometryData() = default;

    public:

        // ── 资产（几何 + 默认配方）──
        /**
         * @brief 绑定图元资产。
         *
         * 若 `asset` 属于本实体的 `GraphicsContext` 的 `PrimitiveAssetRegistry`，
         * 会自动升级为**代际句柄**（此后注册表清空/换代都会让本组件解析失败）；
         * 否则按**内联资产**处理（`inline_asset`），此时：
         *
         * ⚠ 指针稳定性契约：组件只借用，不延长资产寿命。`asset` 必须在
         * 组件生命周期内地址与内容均有效 —— 若资产住在会被增删/扩容的
         * `std::vector<PrimitiveAsset>` 里，vector 搬迁即造成静默悬垂。
         * 装载 `.model` 场景进 ECS 时请使用 `StaticMeshModelInstance`
         * （资产复制进实例自持的 `ManagedArray`，逐项堆分配，地址恒定），
         * 或保证外部容器本身满足同样的稳定性要求。传 `nullptr` 表示解绑。
         *
         * 需要显式走注册表句柄时用 `SetPrimitiveAssetHandle()`。
         */
        void SetPrimitiveAsset(const hgl::scene::PrimitiveAsset *asset);

        /// 直接绑定注册表句柄（不经过指针反查；句柄失效后 `BorrowPrimitiveAsset()` 借用失败）。
        ///
        /// 有注册表上下文时**同时取得消费者份额**；取不到（身份不可解析 / 已受理退休 /
        /// 份额未接线）⇒ 绑定不成立并清空 —— 不允许出现「有句柄、无保护」的跨帧引用。
        void SetPrimitiveAssetHandle(const hgl::PrimitiveHandle handle);

        /// 当前资产的代际句柄；内联资产 / 未绑定时为无效句柄。
        hgl::PrimitiveHandle GetPrimitiveHandle() const { return primitive_handle; }

        /**
         * 图元资产的**瞬态读取视图**（rh4-pc-4d）：两种互斥来源的统一包装。
         *
         *  · 注册表路径：内含 `ResourceBorrow` 租约 —— 视图存活期间载荷不会被物理
         *    回收，析构自动归还；句柄失效（Clear / 换代 / 域关闭）⇒ 空视图。
         *  · 内联路径：转发调用方自持的资产指针，寿命仍由所有权契约保证（见
         *    `SetPrimitiveAsset` 的指针稳定性说明）。内联资产是轻量同步来源，
         *    不强行入表，行为与改造前一致。
         *
         * 只可移动、不可拷贝（租约不可复制）。`Get()` 取得的裸指针**只在视图存活
         * 期内有效**，不得留存到视图析构之后 —— 这正是旧 `GetPrimitiveAsset()`
         * 裸指针逃逸口的封闭方式。
         */
        class PrimitiveAssetView
        {
            hgl::ResourceBorrow<hgl::PrimitiveAssetTag, hgl::scene::PrimitiveAsset> borrow;
            const hgl::scene::PrimitiveAsset *inline_asset = nullptr;

        public:

            PrimitiveAssetView() = default;

            explicit PrimitiveAssetView(hgl::ResourceBorrow<hgl::PrimitiveAssetTag, hgl::scene::PrimitiveAsset> &&lease)
                : borrow(std::move(lease)) {}

            explicit PrimitiveAssetView(const hgl::scene::PrimitiveAsset *asset)
                : inline_asset(asset) {}

            PrimitiveAssetView(const PrimitiveAssetView &) = delete;
            PrimitiveAssetView &operator=(const PrimitiveAssetView &) = delete;

            PrimitiveAssetView(PrimitiveAssetView &&other) noexcept
                : borrow(std::move(other.borrow)), inline_asset(other.inline_asset)
            {
                other.inline_asset = nullptr;
            }

            PrimitiveAssetView &operator=(PrimitiveAssetView &&other) noexcept
            {
                if (this != &other)
                {
                    borrow = std::move(other.borrow);
                    inline_asset = other.inline_asset;
                    other.inline_asset = nullptr;
                }
                return *this;
            }

            /// 两来源互斥：租约成功时必有载荷，否则只剩内联指针（可为 nullptr）。
            const hgl::scene::PrimitiveAsset *Get() const
            {
                return borrow.Get() ? borrow.Get() : inline_asset;
            }

            explicit operator bool() const { return Get() != nullptr; }
            const hgl::scene::PrimitiveAsset *operator->() const { return Get(); }
        };

        /**
         * 唯一读取入口：句柄优先经注册表**作用域借用**（失效 ⇒ 空视图），否则
         * 转发内联资产。每次都解析而不是缓存裸指针 —— 缓存等于把悬空风险重新请回来。
         * 返回值是瞬态视图：调用方在其存活期内提取所需值，不得留存裸指针。
         */
        PrimitiveAssetView BorrowPrimitiveAsset() const;

        /// 为跨帧捕获等消费者发行一份受管份额；内联资产或注册表不可用/已关闭时失败。
        bool AcquirePrimitiveAssetShare(hgl::ResourceHolderShare<hgl::PrimitiveAssetTag> &out_share) const;

        void ClearPrimitiveAsset() { SetPrimitiveAsset(nullptr); }

        // ── 变体选择 ──
        /// 变体索引参与 `FindVariantByPurpose`（决定几何变体与默认材质配方）⇒
        /// **不是**裸 setter：值变时让运行期管线与材质授权代失效，并记一次拓扑变更。
        void SetPrimitiveVariantIndex(const uint32_t index);
        uint32_t GetPrimitiveVariantIndex() const { return primitiveVariantIndex; }
        void SetPrimitiveVariantPurpose(const hgl::scene::PrimitiveVariantPurpose purpose);
        hgl::scene::PrimitiveVariantPurpose GetPrimitiveVariantPurpose() const { return primitiveVariantPurpose; }

        // ── 几何行号（GPU 可用形态；B3-iii 取代原先的三个运行期指针）──
        /// 几何在设备级 `MeshDrawParams` 池里的行号（= 4-ID 的 `geometry_id`）；0 = 无几何。
        /// **按需从 asset 的几何反算**（几何是行的宿主，行号由它在创建期取得）——
        /// 本组件不缓存第二份，也就不会出现"几何换了行号、组件里还是旧的"这种漂移。
        /// S2 起取的是 `Geometry::GetPublishedGeometryID()`：只有「已发布」的几何才返回非 0，
        /// 因此 0 的语义严格是「没有可用的、已发布的行」，与 collect 的就绪判据同口径（不变量 I1）。
        uint32_t GetGeometryID() const;

        // Asset 里的默认配方——材质解析链的**基底来源**。作者把材质授权搬到数据层
        // （MaterialData）之后，本访问器仍是 asset 归属的数据，由调用方作为
        // `MaterialData::BuildResolvedRecipe` 的 asset_default_recipe 传入。
        const hgl::mtl::MaterialRecipe *GetAssetMaterialRecipe() const;

        // 本地包围盒 / 包围球半径（几何派生量）
        bool GetLocalAABB(hgl::math::AABB& outAABB) const;

        /// 包围球半径（本地 AABB 的**半对角线长**；不含实体缩放；渲染侧视锥剔除用）。
        /// B3-ii：**不缓存第二份** —— 与 `GeometryAABB` 行同源同式（都取自 asset 几何的本地 AABB），
        /// 按需反算即可，消掉「两处各算一份、改一处会漂」的风险。
        float GetBoundingRadius() const;

    public:

        void OnDetach();          ///< 卸载钩子（非虚：由类型化池在析构前调用）
    };

    /// 槽位映射：`GeometryData` 承载几何来源（v2 §3 的 GPU 可见组件之一；scope Global）
    template<> struct ComponentTypeOf<GeometryData> { static constexpr ComponentType value = ComponentType::Geometry; };
}//namespace hgl::ecs
