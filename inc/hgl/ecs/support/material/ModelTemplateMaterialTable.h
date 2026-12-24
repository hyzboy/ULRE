#pragma once

#include <hgl/type/ValueArray.h>
#include <hgl/type/NonTrivialValueArray.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/UnorderedMap.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/core/ResourceHolderRights.h>
#include <hgl/ecs/support/material/MaterialRuntimeTable.h>
#include <hgl/render/contracts/PrimitiveType.h>
#include <hgl/util/hash/FNV1a.h>
#include <cstdint>

namespace hgl::scene
{
    class GeometryVertexFormat;
    class GlobalSSBOBufferRegistry;
}


namespace hgl::ecs
{
    class WorldRenderData;

    /**
     * 单图元模型模板缓存键
     */
    struct SinglePrimitiveTemplateKey
    {
        uint32_t geometry_id = 0;
        bool can_cast_shadow = true;
        bool is_opaque = true;
        ::hgl::render::PrimitiveType primitive_type = ::hgl::render::PrimitiveType::Triangles;

        bool operator==(const SinglePrimitiveTemplateKey &rhs) const
        {
            return geometry_id == rhs.geometry_id
                && can_cast_shadow == rhs.can_cast_shadow
                && is_opaque == rhs.is_opaque
                && primitive_type == rhs.primitive_type;
        }
    };

    struct SinglePrimitiveTemplateKeyHash
    {
        std::size_t operator()(const SinglePrimitiveTemplateKey &k) const
        {
            hgl::hash::FNV1aHasher64 h;
            h << k.geometry_id << (k.can_cast_shadow ? 1u : 0u) << (k.is_opaque ? 1u : 0u);
            h << static_cast<uint32_t>(k.primitive_type);
            return static_cast<std::size_t>(h.Result());
        }
    };

    /**
     * 单图元缓存项：行号 + 代际身份（模型模板身份 P0）。
     * 只存行号会在行号被复用后命中别人的模板（ABA）；命中时必须核对身份仍解析到本行。
     */
    struct SinglePrimitiveCacheEntry
    {
        uint32_t template_id = 0;
        hgl::ModelTemplateHandle template_handle;
    };

    /**
     * 模板内一个 Shading Group 的渲染元数据描述
     */
    struct TemplateShadingGroupDesc
    {
        MaterialRuntimeRowID runtime_row = INVALID_MATERIAL_RUNTIME_ROW_ID; ///< 该组代表运行期材质行
        ValueArray<uint32_t> slot_geometry; ///< 组内各 bucket_slot 对应的 geometry_id
        ValueArray<uint32_t> slot_count;    ///< 组内各 bucket_slot 在单实例中出现的部件次数
        ValueArray<uint32_t> slot_meshlet_counts; ///< 各 bucket_slot 几何体的 Meshlet 数量
        bool casts_shadow = true;           ///< 组内是否存在 CanCastShadow 部件
        const scene::GeometryVertexFormat *vertex_format = nullptr; ///< Borrowed from the retained geometry asset.
        ::hgl::render::PrimitiveType primitive_type = ::hgl::render::PrimitiveType::Triangles;
        uint32_t synced_material_id = uint32_t(-1); ///< 上次同步至 GPU 部件行的 material_id
        uint32_t synced_texture_id = uint32_t(-1);  ///< 上次同步至 GPU 部件行的 texture_id

        bool HasCompleteMeshletData() const
        {
            const int slot_total = slot_geometry.GetCount();
            if (slot_total == 0
                || slot_count.GetCount() != slot_total
                || slot_meshlet_counts.GetCount() != slot_total)
                return false;

            bool has_geometry = false;
            for (int i = 0; i < slot_total; ++i)
            {
                if (slot_count[i] == 0u)
                    continue;

                if (slot_geometry[i] == 0u || slot_meshlet_counts[i] == 0u)
                    return false;

                has_geometry = true;
            }

            return has_geometry;
        }
    };

    /**
     * 模板级渲染绑定：持有本模板全部部件的材质行引用与 Shading Group 划分
     */
    struct TemplateRenderBinding
    {
        uint32_t template_id = 0;

        /**
         * 模板行号的**代际身份**（rh5-template-owner）。
         *
         * `template_id` 只是「当前解析结果」：行号由
         * `GlobalSSBOBufferRegistry::Acquire(ModelTemplatePool)` 发出、`ReleaseID` 归还，
         * 归还后会被下一个模板复用（ABA）。本表以裸行号为键 ⇒ 旧绑定会在行号被复用后
         * **命中别人的模板**（材质行与 Shading Group 全错，且不报错）。
         *
         * 身份源可用时，`FindBinding` 要求绑定**携带有效身份**且注册表按该身份解析出的
         * 行号仍等于本绑定记录的行号；缺身份或解析失败一律 fail-closed（裸行号无法证明
         * 历史归属）。仅当世界没有身份源（离屏/无图形上下文）时才沿用直接命中语义。
         */
        hgl::ModelTemplateHandle template_handle;

        bool owns_gpu_rows = false;           ///< 模板和部件 GPU 行由表负责退休
        bool uses_instance_material = false;  ///< 单组模板从实体事实读取材质，不持有材质行

        /**
         * 消费者份额（c44-model-template）。
         *
         * 模板池是**全局**的：本表持有 `template_handle` 只能证明「这块行号是谁的」，
         * 不能阻止另一方执行 `RetireModelTemplate()`。没有份额时，那次退休会让本绑定
         * 静默变成陈旧绑定（`FindBinding` fail-closed ⇒ 该模型的部件全部不画），
         * 而这是**可见的功能丢失**，不是安全兜底。
         *
         * 持有份额后，`RetireModelTemplateDeferred` 会拒绝受理，直到本绑定注销
         * （`UnregisterBinding`）或表被清理。
         *
         * 声明在末尾：它是 move-only 的 RAII 责任，不参与任何值比较。
         */
        ResourceHolderShare<ModelTemplateTag> share;
        ValueArray<MaterialRuntimeRowID> owned_part_rows; ///< 本模板持有的全部部件 MaterialRuntimeRowID（管理 AddRef/Release）
        NonTrivialValueArray<TemplateShadingGroupDesc> groups;        ///< 长度 == ModelTemplateRow.shading_group_count

        /**
         * 绑定是否仍对应当前解析出的行号。
         *
         * 判据：绑定必须**携带有效身份**，且注册表按身份解析出的行号等于本绑定记录的行号。
         * 无身份 ⇒ 不成立（fail-closed）：裸行号不含代际，行号被复用后无法证明历史归属。
         * **不比身份本身**：注册表重建后所有身份都失效，那时正确结论是「整份绑定作废」，
         * 而不是「换了个模板」。
         */
        static bool IsCurrent(const TemplateRenderBinding &binding,
                              const uint32_t resolved_template_id)
        {
            return binding.template_handle.IsValid()
                && resolved_template_id == binding.template_id;
        }
    };

    /**
     * ModelTemplateMaterialTable
     *
     * 管理 template_id -> TemplateRenderBinding 的生命周期映射。
     * 由 ECSContext 持有。注册绑定时对所引用的 MaterialRuntimeRow 加引用，
     * 注销或世界销毁时统一释放引用，使模板材质常驻于 GPU 材质池中。
     */
    class ModelTemplateMaterialTable
    {
    private:
        WorldRenderData *render_data = nullptr;
        ManagedArray<TemplateRenderBinding> binding_storage;
        ValueArray<TemplateRenderBinding *> retired_bindings;
        UnorderedMap<uint32_t, TemplateRenderBinding *> bindings;
        UnorderedMap<SinglePrimitiveTemplateKey, SinglePrimitiveCacheEntry, SinglePrimitiveTemplateKeyHash> single_primitive_cache;
        UnorderedMap<uint32_t, SinglePrimitiveTemplateKey> template_to_single_key;

        void ReleaseBindingRows(const TemplateRenderBinding &binding);
        bool IsGPUQuiescent() const;

        /// 命中但身份已陈旧（行号被复用）的拒绝次数（诊断：非 0 说明有残留绑定）
        uint32_t stale_binding_rejects = 0;

        /// 未经身份校验的原始命中（注册合并/注销用）
        TemplateRenderBinding *FindBindingRaw(uint32_t template_id) const;

        /// 模板行号身份的来源（世界 → 图形上下文 → 全局 SSBO 注册表；未就绪为 nullptr）
        const scene::GlobalSSBOBufferRegistry *ResolveTemplateIdentitySource() const;

        /// 同源的非 const 入口（发行份额需要，c44）
        scene::GlobalSSBOBufferRegistry *ResolveTemplateIdentityOwner();

    public:
        explicit ModelTemplateMaterialTable(WorldRenderData *data = nullptr) : render_data(data) {}
        ~ModelTemplateMaterialTable();

        ModelTemplateMaterialTable(const ModelTemplateMaterialTable &) = delete;
        ModelTemplateMaterialTable &operator=(const ModelTemplateMaterialTable &) = delete;

        void SetWorldRenderData(WorldRenderData *data) { render_data = data; }

        bool RegisterBinding(const TemplateRenderBinding &binding);
        bool UnregisterBinding(uint32_t template_id);

        const TemplateRenderBinding *FindBinding(uint32_t template_id) const;
        TemplateRenderBinding *FindBinding(uint32_t template_id);
        bool HasBinding(uint32_t template_id) const;

        uint32_t FindSinglePrimitiveTemplate(const SinglePrimitiveTemplateKey &key) const;
        // A key and a template each have at most one cache mapping; registration replaces either.
        void RegisterSinglePrimitiveTemplate(const SinglePrimitiveTemplateKey &key, uint32_t template_id);

        uint32_t GetCount() const { return static_cast<uint32_t>(bindings.GetCount()); }

        /// 因身份陈旧被拒绝的命中次数（rh5-template-owner 诊断；`Clear` 归零）
        uint32_t GetStaleBindingRejects() const { return stale_binding_rejects; }

        /**
         * 解除本表对该模板的消费者份额（c44-model-template）。
         *
         * **退休前必须先调**：`RetireModelTemplateDeferred` 会先问份额，本表自己的
         * 份额没交出去，退休就永远被自己挡住。幂等；绑定不存在或已无份额时返回
         * true（没有责任可交）。
         *
         * 只交份额、不动绑定内容：调用方随后可以继续用 `FindBinding` 读到它，
         * 直到自己 `UnregisterBinding` / `Clear`。
         */
        bool ReleaseTemplateShare(uint32_t template_id);

        /**
         * 重新取得本表对该模板的消费者份额（fix-model-template-retire）。
         *
         * 只用于「预检通过、份额已交、退休仍失败」的就地恢复：绑定必须仍然存在。
         * 返回 false 表示恢复失败 —— 调用方必须如实报告（绑定仍在但没有保护），
         * 不得当成成功。
         */
        bool AcquireTemplateShare(uint32_t template_id);

        void CollectRetiredTemplates();        // Partial cleanup is possible on failure; failed bindings remain for retry.
        bool Clear();
        // The supplied registry must own every retained GPU-row identity.
        bool Clear(scene::GlobalSSBOBufferRegistry *registry);
    };
}
