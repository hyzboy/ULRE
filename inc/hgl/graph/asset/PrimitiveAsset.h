#pragma once

#include <hgl/graph/geo/VKGeometry.h>
#include <hgl/graph/asset/GeometryAsset.h>
#include <hgl/graph/asset/GeometryAssetRegistry.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/common/PrimitiveType.h>

namespace hgl::graph
{
    class GeometryAsset;

    enum class PrimitiveVariantPurpose : uint8_t
    {
        Surface = 0,
        DepthOnly,
        ShadowCaster,
        Picking,
        Debug
    };

    struct PrimitiveVariant
    {
        const mtl::MaterialRecipe *material_recipe = nullptr;

        /**
         * 配方的代际身份（P2-4）。
         *
         * 配方来自 `MaterialRecipeRegistry` 时由装配方填这里：注册表 `Clear()` 或摘除
         * 失败记录后句柄失效，消费方解析为 nullptr 并 fail-closed。
         *
         * 句柄无效 ⇒ `material_recipe` 是**内联/调用方自持**的配方（示例、测试、
         * 关卡装载都会这样做），按所有权契约保证寿命 —— 与改造前语义一致。
         */
        hgl::MaterialRecipeHandle recipe_handle;

        PrimitiveVariantPurpose purpose = PrimitiveVariantPurpose::Surface;
        uint16_t lod_index = 0;

        bool IsValid() const { return material_recipe != nullptr || recipe_handle.IsValid(); }

        /// 容器（`ValueArray`）内部的查找需要相等比较：按配方指针 + 用途 + LOD 判定。
        bool operator==(const PrimitiveVariant &rhs) const
        {
            return material_recipe == rhs.material_recipe
                && recipe_handle == rhs.recipe_handle
                && purpose == rhs.purpose
                && lod_index == rhs.lod_index;
        }

        bool operator!=(const PrimitiveVariant &rhs) const { return !(*this == rhs); }
    };

    /**
     * PrimitiveAsset — immutable asset-level pairing of Geometry + PrimitiveVariant[].
     *
     * Design intent:
     * - asset-only data
     * - serializable by reference (Geometry asset ref + PrimitiveVariant asset refs)
     * - shared by multiple entities / runtime draw objects
     *
     * It intentionally does NOT carry runtime-only state such as:
     * - ShaderProgram / MaterialInstance
     * - DescriptorBindingSet
     * - Pipeline
     * - SSBO rows / bindless handles
     */
    class PrimitiveAsset
    {
    private:
        Geometry *geometry_ = nullptr;
        /// 几何的**资产句柄**（非拥有，可为空）。为空表示「无从判断就绪度」，
        /// 门禁按「已就绪」放行，保持手工 `PrimitiveAsset(Geometry*,...)` 的既有行为。
        const GeometryAsset *geometry_asset_ = nullptr;
        /**
         * 几何的**代际身份**（rh4-pc-4b，非拥有，值语义随拷贝/移动传递）。
         *
         * 与 `geometry_asset_` 观察指针不同：句柄在几何退休/清表/换代后确定失配，
         * 消费门禁可经 `GeometryAssetRegistry::BorrowGeometry` 做 fail-closed 判定。
         * 无效 = 同步手工来源或未入表资产（过渡期），不证明就绪也不证明失败。
         * 本字段只携带身份，**不改变**任何既有门禁行为（就绪判定在 4c 迁到消费边界）。
         */
        hgl::GeometryHandle geometry_handle_;
        PrimitiveType primitive_type_ = PrimitiveType::Triangles;
        PrimitiveVariant inline_variant_{};
        const PrimitiveVariant *variants_ = nullptr;
        uint32_t variant_count_ = 0;
        int32_t material_index_ = -1;

    private:
        void CopyFrom(const PrimitiveAsset &src)
        {
            geometry_ = src.geometry_;
            geometry_asset_ = src.geometry_asset_;
            geometry_handle_ = src.geometry_handle_;
            primitive_type_ = src.primitive_type_;
            inline_variant_ = src.inline_variant_;
            variant_count_ = src.variant_count_;
            material_index_ = src.material_index_;

            if (!src.variants_ || src.variant_count_ == 0)
            {
                variants_ = nullptr;
                return;
            }

            variants_ = (src.variants_ == &src.inline_variant_) ? &inline_variant_ : src.variants_;
        }

        void MoveFrom(PrimitiveAsset &src)
        {
            CopyFrom(src);

            src.geometry_ = nullptr;
            src.geometry_asset_ = nullptr;
            src.geometry_handle_ = {};
            src.primitive_type_ = PrimitiveType::Triangles;
            src.inline_variant_ = {};
            src.variants_ = nullptr;
            src.variant_count_ = 0;
            src.material_index_ = -1;
        }

    public:
        PrimitiveAsset() = default;
        PrimitiveAsset(const PrimitiveAsset &src) { CopyFrom(src); }
        PrimitiveAsset(PrimitiveAsset &&src) noexcept { MoveFrom(src); }

        PrimitiveAsset(Geometry *geo,
                       const PrimitiveVariant *variants,
                       const uint32_t variant_count,
                       const PrimitiveType primitive_type = PrimitiveType::Triangles)
            : geometry_(geo), primitive_type_(primitive_type), variants_(variants), variant_count_(variant_count) {}

        PrimitiveAsset(Geometry *geo,
                       const mtl::MaterialRecipe *recipe,
                       const PrimitiveType primitive_type = PrimitiveType::Triangles,
                       const int32_t material_index = -1)
            : geometry_(geo), primitive_type_(primitive_type), material_index_(material_index)
        {
            inline_variant_.material_recipe = recipe;
            variants_ = recipe ? &inline_variant_ : nullptr;
            variant_count_ = recipe ? 1u : 0u;
        }

        /// 带几何资产句柄的构造：门禁可据此判断几何是否就绪。
        /// 入表资产经既有 `GetRegistry()` 观察面回填代际身份（rh4-pc-4b）；
        /// 未入表（栈上）资产 registry 为空 ⇒ 句柄无效，行为与改造前一致。
        PrimitiveAsset(Geometry *geo,
                       const GeometryAsset *geometry_asset,
                       const PrimitiveVariant *variants,
                       const uint32_t variant_count,
                       const PrimitiveType primitive_type = PrimitiveType::Triangles)
            : geometry_(geo), geometry_asset_(geometry_asset),
              primitive_type_(primitive_type), variants_(variants), variant_count_(variant_count)
        {
            if (geometry_asset_)
                if (GeometryAssetRegistry *reg = geometry_asset_->GetRegistry())
                    geometry_handle_ = reg->HandleOf(geometry_asset_);
        }

        PrimitiveAsset &operator=(const PrimitiveAsset &src)
        {
           if (this != &src)
               CopyFrom(src);

           return *this;
        }

        PrimitiveAsset &operator=(PrimitiveAsset &&src) noexcept
        {
           if (this != &src)
               MoveFrom(src);

           return *this;
        }

        bool IsValid() const { return geometry_ != nullptr && variant_count_ > 0 && variants_ != nullptr && variants_[0].IsValid(); }

        /**
         * 是否**已声明**（配方与变体齐全），但几何可能还没就绪。
         *
         * 异步几何的存在使「已声明」与「可画」必须分开：
         * - 图元资产注册器装配时要 `IsDeclared()`（几何还在后台读盘是正常状态）；
         * - 渲染门禁才用 `IsGeometryReady()` / `IsValid()`。
         */
        bool IsDeclared() const
        {
            return (geometry_ != nullptr || geometry_asset_ != nullptr)
                && variant_count_ > 0 && variants_ != nullptr && variants_[0].IsValid();
        }

        Geometry *GetGeometry() const
        {
            return geometry_asset_ ? geometry_asset_->GetGeometry() : geometry_;
        }
        const GeometryAsset *GetGeometryAsset() const { return geometry_asset_; }

        /// 几何代际身份（rh4-pc-4b）。无效 = 同步手工来源 / 未入表资产。
        hgl::GeometryHandle GetGeometryHandle() const { return geometry_handle_; }

        /// 权威装配定格用（`PrimitiveAssetRegistry` 装配段）；消费端不得改写。
        void SetGeometryHandle(const hgl::GeometryHandle handle) { geometry_handle_ = handle; }

        PrimitiveType GetPrimitiveType() const { return primitive_type_; }
        uint32_t GetVariantCount() const { return variant_count_; }

        /// 源场景（glTF/`.scene`）材质表下标；-1 = 未提供（单材质场景等既有情形）。
        /// 多材质场景装载时由 loader 填入，供实例化层按材质下标绑定数据行。
        int32_t GetMaterialIndex() const { return material_index_; }
        void SetMaterialIndex(const int32_t material_index) { material_index_ = material_index; }

        /**
         * 几何是否**已就绪可画**。
         *
         * 没有几何资产句柄（手工 `PrimitiveAsset(Geometry*, recipe)` 构造）⇒ 视为就绪，
         * 保持既有行为；有句柄则以句柄状态为准 —— 这正是异步流送的门禁依据。
         */
        bool IsGeometryReady() const
        {
            return GetGeometry() != nullptr
                && (!geometry_asset_ || geometry_asset_->IsReady());
        }

        const PrimitiveVariant *GetVariant(const uint32_t index) const
        {
            if (!variants_ || index >= variant_count_)
                return nullptr;

            return variants_ + index;
        }

        const PrimitiveVariant *GetDefaultVariant() const
        {
            return GetVariant(0);
        }

        const PrimitiveVariant *FindVariantByPurpose(
            const PrimitiveVariantPurpose purpose,
            const uint32_t preferred_index = 0) const
        {
            const PrimitiveVariant *preferred =
                GetVariant(preferred_index);
            if (preferred
             && preferred->IsValid()
             && preferred->purpose == purpose)
                return preferred;

            for (uint32_t i = 0; i < variant_count_; ++i)
            {
                const PrimitiveVariant *variant = GetVariant(i);
                if (variant
                 && variant->IsValid()
                 && variant->purpose == purpose)
                    return variant;
            }

            if (purpose != PrimitiveVariantPurpose::Surface)
            {
                for (uint32_t i = 0; i < variant_count_; ++i)
                {
                    const PrimitiveVariant *variant = GetVariant(i);
                    if (variant
                     && variant->IsValid()
                     && variant->purpose
                        == PrimitiveVariantPurpose::Surface)
                        return variant;
                }
            }

            return preferred && preferred->IsValid()
                ? preferred : GetDefaultVariant();
        }

        const mtl::MaterialRecipe *GetMaterialRecipe() const
        {
            const PrimitiveVariant *variant = GetDefaultVariant();
            return variant ? variant->material_recipe : nullptr;
        }
    };

    /**
     * 4c 安全就绪门禁（消费边界执行，契约见 doc/resource-handle-r4-correction.md §23.3）。
     *
     * 注册表由**持有上下文的消费方**传入，本函数不经 PrimitiveAsset 内可能已退休的
     * 观察指针取表。解析顺序：
     *   1. 几何代际句柄有效 ⇒ `BorrowGeometry`：借用成功且载荷 `IsReady()` 才算就绪；
     *      借用失败（退休/清表）或无注册表上下文 ⇒ **fail-closed**，绝不回退裸几何指针。
     *   2/3. 句柄无效 ⇒ 沿用 `IsGeometryReady()`（未入表栈资产的过渡观察 / 同步手工来源）。
     *
     * 借用是作用域内的：函数返回即归还，不跨帧持有，也不延长载荷的可解析性。
     */
    inline bool IsPrimitiveGeometryReady(const PrimitiveAsset &asset,
                                         GeometryAssetRegistry *registry)
    {
        const hgl::GeometryHandle handle = asset.GetGeometryHandle();
        if (handle.IsValid())
        {
            if (!registry)
                return false;

            const auto borrow = registry->BorrowGeometry(handle);
            if (!borrow)
                return false;

            return borrow->IsReady();
        }

        return asset.IsGeometryReady();
    }
}//namespace hgl::graph
