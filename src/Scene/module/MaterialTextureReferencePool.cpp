#include <hgl/scene/module/MaterialTextureReferencePool.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

#include <cstring>

#include<hgl/mtl/MtlIncludes.h>



namespace hgl::scene
{
MaterialTextureReferencePool::~MaterialTextureReferencePool()
{
    Release();
}

bool MaterialTextureReferencePool::Matches(
    const ::hgl::mtl::ResolvedMaterial &definition,
    const ::hgl::mtl::MaterialTextureReferenceLayout &layout) const noexcept
{
    return pool_key != 0
        && pool_key == MakePoolKey(definition, layout)
        && domain_name == definition.domain_name.c_str()
        && layout_hash == layout.layout_hash
        && reference_count == layout.reference_count
        && row_pool.GetRowBytes() == layout.row_stride
        && max_configuration_count == layout.max_configuration_count;
}

bool MaterialTextureReferencePool::Initialize(
    ::hgl::render::vulkan::Device *device,
    const ::hgl::mtl::ResolvedMaterial &definition,
    const ::hgl::mtl::MaterialTextureReferenceLayout &layout)
{
    if (row_pool.IsReady() || !device || !layout.HasReferences()
     || layout.row_stride == 0
     || layout.max_configuration_count == 0
     || layout.max_configuration_count
        >= static_cast<uint32_t>(hgl::HGL_S32_MAX))
        return false;

    const uint64_t key = MakePoolKey(definition, layout);
    if (key == 0)
        return false;

    // 物理行 = 配置行 + 1（行 0 恒为零行，永不分配）
    const uint64_t physical_row_count =
        static_cast<uint64_t>(layout.max_configuration_count) + 1u;
    if (physical_row_count > static_cast<uint64_t>(INT_MAX)
     || static_cast<uint64_t>(layout.row_stride)
        > ~uint64_t(0) / physical_row_count)
        return false;

    ValueArray<uint64_t> new_row_generations;
    if (!new_row_generations.Resize(static_cast<int>(physical_row_count)))
        return false;

    const AnsiString buffer_name =
        AnsiString("MaterialTextureReferences:")
        + AnsiString(definition.domain_name.c_str());

    if (!row_pool.Create(device,
                         buffer_name,
                         layout.row_stride,
                         static_cast<uint32_t>(physical_row_count),
                         0,      // ssbo_id：本池不使用 SSBO id 语义
                         1,      // reserve_rows：行 0 = 零行
                         true))  // bda_align16：纹理引用行取 16B 对齐设备地址
        return false;

    if (!row_view.Attach(&row_pool))
    {
        row_pool.Reset();
        return false;
    }

    domain_name = definition.domain_name.c_str();
    pool_key = key;
    layout_hash = layout.layout_hash;
    reference_count = layout.reference_count;
    max_configuration_count = layout.max_configuration_count;
    live_configuration_count = 0;
    next_allocation_generation = 1;
    row_generations = new_row_generations;

    MLogInfoF(SceneModule,"[MaterialTextureReferencePool] created definition={} references={} row_stride={} capacity={} bytes={}",
        domain_name.c_str(),
        reference_count,
        layout.row_stride,
        max_configuration_count,
        static_cast<unsigned long long>(
            static_cast<uint64_t>(layout.row_stride) * physical_row_count));
    return true;
}

void MaterialTextureReferencePool::Release()
{
    row_view.Detach();
    row_pool.Reset();

    domain_name = "";
    pool_key = 0;
    layout_hash = 0;
    reference_count = 0;
    max_configuration_count = 0;
    live_configuration_count = 0;
    next_allocation_generation = 1;
    row_generations.ClearAndDeallocate();
}

bool MaterialTextureReferencePool::IsOwnedAllocation(
    const MaterialTextureConfigurationAllocation &allocation) const noexcept
{
    if (!allocation.IsValid()
     || allocation.pool_key != pool_key
     || allocation.row_index > max_configuration_count
     || allocation.reference_count != reference_count
     || allocation.row_stride != row_pool.GetRowBytes()
     || allocation.allocation_generation
        != row_generations[static_cast<int>(allocation.row_index)]
     || !row_pool.IsReady())
        return false;

    return allocation.cpu_row == row_pool.RowCPU(allocation.row_index)
        && allocation.gpu_row == row_pool.RowGPU(allocation.row_index);
}

bool MaterialTextureReferencePool::Acquire(
    MaterialTextureConfigurationAllocation &out_allocation)
{
    out_allocation = {};
    if (!row_pool.IsReady())
    {
        MLogErrorF(SceneModule,"[MaterialTextureReferencePool] acquire rejected: pool not ready definition={}",
            domain_name.c_str());
        return false;
    }

    const ::hgl::render::vulkan::ActiveRowPool::RowID row_index = row_pool.Acquire();
    if (row_index == ::hgl::render::vulkan::ActiveRowPool::InvalidRowID)
    {
        MLogErrorF(SceneModule,"[MaterialTextureReferencePool] exhausted definition={} live={} capacity={}",
            domain_name.c_str(),
            live_configuration_count,
            max_configuration_count);
        return false;
    }

    void *row = row_pool.RowCPU(row_index);
    if (!row)
    {
        row_pool.Release(row_index);
        return false;
    }

    memset(row, 0, row_pool.GetRowBytes());

    uint64_t allocation_generation = next_allocation_generation++;
    if (allocation_generation == 0)
        allocation_generation = next_allocation_generation++;
    row_generations[static_cast<int>(row_index)] = allocation_generation;

    ++live_configuration_count;
    out_allocation.pool_key = pool_key;
    out_allocation.row_index = row_index;
    out_allocation.reference_count = reference_count;
    out_allocation.row_stride = row_pool.GetRowBytes();
    out_allocation.allocation_generation = allocation_generation;
    out_allocation.cpu_row = row;
    out_allocation.gpu_row = row_pool.RowGPU(row_index);
    return true;
}

bool MaterialTextureReferencePool::Write(
    const MaterialTextureConfigurationAllocation &allocation,
    const ::hgl::mtl::MaterialTextureReference *references,
    const uint32_t in_reference_count)
{
    if (!IsOwnedAllocation(allocation)
     || row_pool.IsPendingRelease(allocation.row_index)
     || !references
     || in_reference_count != reference_count)
        return false;

    const uint32_t byte_count = static_cast<uint32_t>(
        static_cast<size_t>(reference_count)
            * sizeof(::hgl::mtl::MaterialTextureReference));

    // 整行写（先清零整行再拷贝）+ 按行提交
    return row_view.WriteRow(allocation.row_index, references, byte_count);
}

bool MaterialTextureReferencePool::IsValidAllocation(
    const MaterialTextureConfigurationAllocation &allocation)
    const noexcept
{
    return IsOwnedAllocation(allocation)
        && !row_pool.IsPendingRelease(allocation.row_index);
}

bool MaterialTextureReferencePool::Retire(
    const MaterialTextureConfigurationAllocation &allocation,
    const uint64_t retire_epoch)
{
    if (!IsOwnedAllocation(allocation)
     || row_pool.IsPendingRelease(allocation.row_index))
        return false;

    // retire_epoch 由调用方算好（现在 + MaterialTextureConfigurationRetireEpochDelay）
    return row_pool.ReleaseDeferred(allocation.row_index, retire_epoch);
}

bool MaterialTextureReferencePool::NoteRowReferenced(
    const MaterialTextureConfigurationAllocation &allocation,
    const uint64_t submit_serial)
{
    if (!IsOwnedAllocation(allocation))
        return false;

    return row_pool.NoteRowTouch(allocation.row_index, submit_serial);
}

uint64_t MaterialTextureReferencePool::GetRowTouchSerial(
    const MaterialTextureConfigurationAllocation &allocation)
    const noexcept
{
    if (!IsOwnedAllocation(allocation))
        return ::hgl::render::vulkan::ActiveRowPool::UnknownTouchSerial;

    return row_pool.GetRowTouchSerial(allocation.row_index);
}

bool MaterialTextureReferencePool::RetireByEvidence(
    const MaterialTextureConfigurationAllocation &allocation)
{
    if (!IsOwnedAllocation(allocation)
     || row_pool.IsPendingRelease(allocation.row_index))
        return false;

    // 无记账 ⇒ 拒绝受理（fail-closed）。本池无退休闸门，退回 UINT64_MAX 会被
    // ActiveRowPool::Release 当成立即归还，故绝不能走 ReleaseByEvidence 的退化分支。
    const uint64_t touch_serial =
        row_pool.GetRowTouchSerial(allocation.row_index);
    if (touch_serial == ::hgl::render::vulkan::ActiveRowPool::UnknownTouchSerial)
        return false;

    // 与 Retire 同一回收域（owner = nullptr），由 CollectRetired 在证明完成后收割。
    return row_pool.ReleaseDeferred(allocation.row_index, touch_serial);
}

bool MaterialTextureReferencePool::ReferencesTextureHandle(
    const uint32_t tex_handle) const noexcept
{
    // 句柄 0 = 行里那个槽没有纹理（着色器 `SampleOptional` 走 fallback），
    // 它不对应任何可销毁的本体，因此永远不算「引用」。
    if (tex_handle == 0 || !row_pool.IsReady())
        return false;

    const uint32_t reserved = row_pool.GetReservedRowCount();
    const uint32_t capacity = row_pool.GetRowCapacity();

    for (uint32_t row_index = reserved; row_index < capacity; ++row_index)
    {
        // 只认 Active 行：已收割的行已清零，行号也可被别人复用。
        // 延迟回收中的行仍是 Active —— 正是它们最需要在飞保护。
        if (!row_pool.IsActive(row_index))
            continue;

        const auto *references = static_cast<const ::hgl::mtl::MaterialTextureReference *>(
            row_pool.RowCPU(row_index));

        if (!references)
            continue;

        for (uint32_t i = 0; i < reference_count; ++i)
        {
            if (references[i].descriptor_index == tex_handle)
                return true;
        }
    }

    return false;
}

void MaterialTextureReferencePool::CollectRetired(
    const uint64_t completed_epoch){
    ValueArray<::hgl::render::vulkan::ActiveRowPool::RowID> recycled;
    const uint32_t collected =
        row_pool.CollectRecyclable(completed_epoch, &recycled);

    if (collected == 0)
        return;

    for (const auto row_index : recycled)
    {
        if (row_index < static_cast<uint32_t>(row_generations.GetCount()))
            row_generations[static_cast<int>(row_index)] = 0;
    }

    live_configuration_count = (live_configuration_count >= collected)
        ? (live_configuration_count - collected)
        : 0;
}
}
