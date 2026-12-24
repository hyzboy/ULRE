#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/mtl/MtlIncludes.h>
#include<hgl/scene/ssbo/SSBOTypes.h>

#include <hgl/scene/module/GraphModule.h>
#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/scene/module/MaterialTextureReferencePool.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/type/ManagedArray.h>
#include <unordered_map>
#include <hgl/log/Log.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{


struct SSBOBufferBinding
{
    ::hgl::mtl::SSBOType ssbo_type = ::hgl::mtl::SSBOType::UserDefined;
    uint32_t ssbo_id = 0;
    ::hgl::render::vulkan::Buffer *buffer = nullptr;
    uint32_t element_capacity = 0;
    uint32_t element_stride = 0;
};

GRAPH_MODULE_CLASS(SSBOBufferRegistry)
{
private:

    std::unordered_map<uint64_t, SSBOBufferBinding> domain_map;

    ManagedArray<MaterialTextureReferencePool> material_texture_reference_pools;

    ::hgl::render::vulkan::Buffer *null_row_buffer  = nullptr;   ///< 64B 零填充"空行"
    uint64_t      null_row_address = 0;

private:

    SSBOBufferRegistry(GraphicsContext *);
    ~SSBOBufferRegistry() = default;

    friend class GraphModuleManager;

private:

    static uint64_t MakeKey(const ::hgl::mtl::SSBOAddress &address) noexcept;
    SSBOBufferBinding *FindMutable(const ::hgl::mtl::SSBOAddress &address);
    const SSBOBufferBinding *Find(const ::hgl::mtl::SSBOAddress &address) const;
    MaterialTextureReferencePool *FindMaterialTextureReferencePool(
        const ::hgl::mtl::ResolvedMaterial &definition,
        const ::hgl::mtl::MaterialTextureReferenceLayout &layout);
    MaterialTextureReferencePool *FindMaterialTextureReferencePool(
        const MaterialTextureConfigurationAllocation &allocation);

public:

    void Release() override;

    bool Touch(const ::hgl::mtl::SSBOAddress &address);

    bool RegisterBuffer(const ::hgl::mtl::SSBOAddress &address, ::hgl::render::vulkan::Buffer *buffer, uint32_t element_capacity = 0);

    bool ClearDomain(const ::hgl::mtl::SSBOAddress &address);

    bool HasBinding(const ::hgl::mtl::SSBOAddress &address) const;
    bool TryGetBinding(const ::hgl::mtl::SSBOAddress &address, SSBOBufferBinding &out_binding) const;

    uint32_t GetElementCapacity(const ::hgl::mtl::SSBOAddress &address) const;

    uint32_t GetCount() const { return static_cast<uint32_t>(domain_map.size()); }

    /**
     * Returns one dynamically-sized texture-reference configuration row from
     * the pool owned by this ResolvedMaterial/layout pair. Row zero remains
     * permanently reserved as a safe all-zero fallback.
     */
    bool AcquireMaterialTextureConfiguration(
        const ::hgl::mtl::ResolvedMaterial &definition,
        const ::hgl::mtl::MaterialTextureReferenceLayout &layout,
        MaterialTextureConfigurationAllocation &out_allocation);

    /**
     * Writes one complete descriptor-index/array-layer configuration. The
     * reference count must exactly match the definition layout.
     */
    bool WriteMaterialTextureConfiguration(
        const MaterialTextureConfigurationAllocation &allocation,
        const ::hgl::mtl::MaterialTextureReference *references,
        uint32_t reference_count);
    bool IsMaterialTextureConfigurationValid(
        const MaterialTextureConfigurationAllocation &allocation);
    uint64_t GetMaterialTextureConfigurationZeroRowAddress(
        const ::hgl::mtl::ResolvedMaterial &definition,
        const ::hgl::mtl::MaterialTextureReferenceLayout &layout);

    /// Backing buffer of the pool that owns an allocated texture configuration row.
    ::hgl::render::vulkan::Buffer *GetMaterialTextureConfigurationBuffer(
        const MaterialTextureConfigurationAllocation &allocation) const;

    /**
     * Defers row reuse until the caller's completed GPU epoch reaches
     * retire_epoch. Phase 4 wires this to the material-runtime row lifecycle
     * (support/MaterialRuntimeTable.h).
     *
     * 时钟契约（R3-G）：retire_epoch/completed_epoch 一律为主图形队列「已成功提交」
     * 计数口径（WorldRenderData/Environment::GetGraphicsSubmitSerial）；
     * CollectRetired 只应在 IsGPUQuiescent 成立的帧边界调用。
     */
    bool RetireMaterialTextureConfiguration(
        const MaterialTextureConfigurationAllocation &allocation,
        uint64_t retire_epoch);

    /**
     * R5-b 行触碰记账：submit_serial 必须是主图形队列「已成功提交」计数（R3-G），
     * 未知（0）或非本注册域分配 ⇒ 拒绝。
     */
    bool NoteMaterialTextureConfigurationReferenced(
        const MaterialTextureConfigurationAllocation &allocation,
        uint64_t submit_serial);
    /// 该行最后触碰序号；未记账 / 非本注册域 ⇒ ActiveRowPool::UnknownTouchSerial。
    uint64_t GetMaterialTextureConfigurationTouchSerial(
        const MaterialTextureConfigurationAllocation &allocation);
    /**
     * 凭据退休：阈值取行触碰序号，无记账 ⇒ fail-closed 拒绝（行保持活跃），
     * 受理后进与 RetireMaterialTextureConfiguration 相同的回收域。
     */
    bool RetireMaterialTextureConfigurationByEvidence(
        const MaterialTextureConfigurationAllocation &allocation);

    void CollectRetiredMaterialTextureConfigurations(uint64_t completed_epoch);
    uint32_t GetMaterialTextureReferencePoolCount() const
    {
        return static_cast<uint32_t>(
            material_texture_reference_pools.GetCount());
    }

    /**
     * 是否还有任何地方引用该 bindless 纹理句柄（c24d-material-texture-uses）。
     *
     * 唯一来源是**材质纹理引用行**：bindless 材质采样是着色器按行号间接寻址，
     * 无法在录制期登记成命令单元用途（且用途集合有 48 槽硬上限），因此纹理退休侧
     * 只能问行本池。逐池转调 `MaterialTextureReferencePool::ReferencesTextureHandle`。
     *
     * @param tex_handle bindless 句柄（1-based）；0 ⇒ 恒 false（不是任何本体）。
     */
    bool IsTextureHandleReferenced(uint32_t tex_handle) const;

    /**
     * Null 行地址：64B 零填充缓冲（惰性创建），地址行表中
     * "无有效行"条目的安全缺省——任何 BDA 解引用都不会踩非法地址。
     */
    uint64_t GetNullRowAddress();
};
} // namespace hgl::scene
