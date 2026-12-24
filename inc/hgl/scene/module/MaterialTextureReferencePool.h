#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/String.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/buffer/ActiveRowPool.h>
#include <hgl/render/vulkan/buffer/ActiveRowView.h>
#include <cstdint>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{

/// 退休延迟：以「已成功提交数」为单位（Queue::GetSubmitCount 口径，R3-G）。
/// 基准若误用帧计数（未提交帧也推进），到期会先于 GPU 真实完成。
constexpr uint64_t MaterialTextureConfigurationRetireEpochDelay = 3u;

/// 退休阈值换算（fail-closed）。`submit_serial` 必须是「已成功提交数」（R3-G）。
///
/// 为 0 表示至今没有任何一次成功提交（CPU 台架 / 设备尚未起来），此时没有凭据能证明
/// GPU 已放手，一律给 `UINT64_MAX`（永久 pin），**不得**退化成 `0 + Delay` 的有限阈值：
/// 那会让回收水位线一旦从别处推进到 Delay 就把仍在引用的行收走（fail-open）。
/// 语义与 `MaterialDataRowRetireEpoch` / `CustomDataRowRetireEpoch` 逐字相同。
inline uint64_t MaterialTextureConfigurationRetireEpoch(const uint64_t submit_serial)
{
    return (submit_serial > 0ull)
        ? (submit_serial + MaterialTextureConfigurationRetireEpochDelay)
        : UINT64_MAX;
}

struct MaterialTextureConfigurationAllocation
{
    uint64_t pool_key = 0;
    uint32_t row_index = 0;
    uint32_t reference_count = 0;
    uint32_t row_stride = 0;
    uint64_t allocation_generation = 0;
    void *cpu_row = nullptr;
    uint64_t gpu_row = 0;

    bool IsValid() const noexcept
    {
        return pool_key != 0
            && row_index != 0
            && reference_count != 0
            && row_stride != 0
            && allocation_generation != 0
            && cpu_row != nullptr
            && gpu_row != 0;
    }
};

/**
 * MaterialTextureReferencePool —— 每个 (definition, layout) 一份的**字节行池**。
 *
 * 行 = 「该材质的纹理引用列表」（uvec2[reference_count]，元数随材质变化、
 * 行距运行时才知道）——**没有 C++ 结构体**，故内部换装通用件：
 *   - `ActiveRowPool`：Buffer + 行号空间（物理行 = max+1，**行 0 预留为零行**）
 *   - `ActiveRowView`：行视图（按字节访问：整行写 / 偏移写 / 类型化便利）
 *   - 延迟回收走池的 `ReleaseDeferred`/`CollectRecyclable`（retire epoch 由调用方算好）
 * 本类只保留池外的语义：pool_key/layout 匹配、每行分配代（陈旧分配检测）、活跃计数。
 */
class MaterialTextureReferencePool
{
    AnsiString domain_name;
    uint64_t pool_key = 0;
    uint64_t layout_hash = 0;
    uint32_t reference_count = 0;
    uint32_t max_configuration_count = 0;
    uint32_t live_configuration_count = 0;
    uint64_t next_allocation_generation = 1;

    ::hgl::render::vulkan::ActiveRowPool row_pool;                 ///< 行池：Buffer + 行号空间；行 0 = 预留零行
    ::hgl::render::vulkan::ActiveRowView row_view;                 ///< 行池上的行视图（按字节访问）
    ValueArray<uint64_t> row_generations;   ///< 每行的分配代（0 = 无主）

    bool IsOwnedAllocation(
        const MaterialTextureConfigurationAllocation &allocation) const noexcept;

public:

    MaterialTextureReferencePool() = default;
    ~MaterialTextureReferencePool();

    MaterialTextureReferencePool(const MaterialTextureReferencePool &) = delete;
    MaterialTextureReferencePool &operator=(
        const MaterialTextureReferencePool &) = delete;

    static uint64_t MakePoolKey(
        const ::hgl::mtl::ResolvedMaterial &definition,
        const ::hgl::mtl::MaterialTextureReferenceLayout &layout) noexcept
    {
        if (definition.domain_name.empty()
         || layout.layout_hash == 0
         || !layout.HasReferences()
         || layout.row_stride == 0
         || layout.max_configuration_count == 0)
            return 0;

        hgl::hash::FNV1aHasher64 hasher;
        hasher << definition.domain_name
               << layout.layout_hash
               << layout.max_configuration_count;
        return hasher;
    }

    bool Matches(
        const ::hgl::mtl::ResolvedMaterial &definition,
        const ::hgl::mtl::MaterialTextureReferenceLayout &layout) const noexcept;
    bool Initialize(
        ::hgl::render::vulkan::Device *device,
        const ::hgl::mtl::ResolvedMaterial &definition,
        const ::hgl::mtl::MaterialTextureReferenceLayout &layout);
    void Release();

    bool Acquire(MaterialTextureConfigurationAllocation &out_allocation);
    bool Write(
        const MaterialTextureConfigurationAllocation &allocation,
        const ::hgl::mtl::MaterialTextureReference *references,
        uint32_t reference_count);
    /// retire_epoch/completed_epoch 时钟契约见 ActiveRowPool::ReleaseDeferred（R3-G）：
    /// 成功提交数口径；CollectRetired 只应在 GPU 静默点用当前提交数调用。
    bool Retire(
        const MaterialTextureConfigurationAllocation &allocation,
        uint64_t retire_epoch);

    /**
     * 记「该行在此已成功提交序号仍可能被 GPU 引用」（R5-b 记账，取 max 不回退）。
     * `submit_serial` 必须是主图形队列「已成功提交」计数（R3-G），未知（0）⇒ 拒绝。
     * 已转入延迟回收的行仍接受记账：收割前它的历史引用仍需保留。
     */
    bool NoteRowReferenced(
        const MaterialTextureConfigurationAllocation &allocation,
        uint64_t submit_serial);

    /// 该行最后触碰序号；非本池分配 / 未记账 ⇒ ActiveRowPool::UnknownTouchSerial。
    uint64_t GetRowTouchSerial(
        const MaterialTextureConfigurationAllocation &allocation) const noexcept;

    /**
     * 凭据退休：阈值取该行的触碰序号，而不是「当前提交数 + 固定宽限」的启发式。
     *
     * **fail-closed**：无记账 ⇒ 直接拒绝，行保持活跃。本池不挂退休闸门
     * （owner = nullptr 的回收域），若退回 UINT64_MAX 会被行池当作「立即归还」，
     * 反而在 GPU 仍引用时把行号交给别人 —— 故这里不得转调 ReleaseByEvidence。
     * 受理后进的是与 Retire 相同的回收域，由 CollectRetired(已证明完成水位) 收割。
     */
    bool RetireByEvidence(
        const MaterialTextureConfigurationAllocation &allocation);

    void CollectRetired(uint64_t completed_epoch);
    bool IsValidAllocation(
        const MaterialTextureConfigurationAllocation &allocation)
        const noexcept;

    /**
     * 是否还有任何「仍可能被 GPU 按行号读到」的行引用该 bindless 纹理句柄（c24d）。
     *
     * 为什么需要它：bindless 材质采样是**着色器按行号间接寻址**，CPU 在录制期
     * 无法枚举一次 draw 采了哪几张图，因此无法把每次采样登记进命令单元的用途集合
     * （该集合还有 48 槽的编译期硬上限，真实场景远超此数）。纹理退休侧要的
     * 「这张图还有没有人用」，在材质采样这条路径上唯一的权威就是**行本身**。
     *
     * 判据范围：`Active` 行**全部计入**，包括已进入延迟回收但尚未收割的行 ——
     * 那些行号仍可能被在飞提交按行号读到，收走纹理就是 UAF。
     * 行 0（预留零行）不参与：它的 `descriptor_index` 恒为 0，不算任何真实纹理。
     *
     * 本查询每次只读一行字节，不做缓存/记账：纹理销毁不是每帧热点，
     * 「现算」比维护一份会与行内容失同步的反向索引更可靠。
     */
    bool ReferencesTextureHandle(uint32_t tex_handle) const noexcept;

    uint64_t GetPoolKey() const noexcept { return pool_key; }
    uint64_t GetLayoutHash() const noexcept { return layout_hash; }
    ::hgl::render::vulkan::Buffer *GetBuffer() const noexcept
    {
        return row_pool.GetBuffer();
    }
    uint32_t GetReferenceCount() const noexcept { return reference_count; }
    uint32_t GetRowStride() const noexcept { return row_pool.GetRowBytes(); }
    uint32_t GetConfigurationCapacity() const noexcept
    {
        return max_configuration_count;
    }
    uint32_t GetLiveConfigurationCount() const noexcept
    {
        return live_configuration_count;
    }
    uint64_t GetZeroRowAddress() const noexcept { return row_pool.RowGPU(0); }
};
}
