#include <hgl/scene/module/SSBOBufferRegistry.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/type/Smart.h>

#include<hgl/mtl/MtlIncludes.h>



namespace hgl::scene
{
namespace
{
    bool ValidateStructStrideForDomain(const ::hgl::mtl::SSBOAddress &address,
                                       const uint32_t element_stride,
                                       const char *source_tag)
    {
        const uint32_t expected_version = ::hgl::mtl::GetSSBOTypeStructVersion(address.ssbo_type);
        const uint32_t expected_stride = ::hgl::mtl::GetSSBOTypeStructStride(address.ssbo_type);

        if (expected_version == 0 || expected_stride == 0)
            return true;

        if (element_stride == expected_stride)
            return true;

        MLogErrorF(SceneModule,"[R11] {} rejected SSBO domain binding: type={} ssbo_id={} version={} expected_stride={} actual_stride={}",
                  source_tag ? source_tag : "SSBOBufferRegistry",
                  ::hgl::mtl::GetSSBOTypeName(address.ssbo_type),
                  address.ssbo_id,
                  expected_version,
                  expected_stride,
                  element_stride);
        return false;
    }
}

GRAPH_MODULE_CONSTRUCT(SSBOBufferRegistry)
{
}

uint64_t SSBOBufferRegistry::MakeKey(const ::hgl::mtl::SSBOAddress &address) noexcept
{
    return (static_cast<uint64_t>(address.ssbo_type) << 32) | static_cast<uint64_t>(address.ssbo_id);
}

SSBOBufferBinding *SSBOBufferRegistry::FindMutable(const ::hgl::mtl::SSBOAddress &address)
{
    auto it = domain_map.find(MakeKey(address));
    return it == domain_map.end() ? nullptr : &it->second;
}

const SSBOBufferBinding *SSBOBufferRegistry::Find(const ::hgl::mtl::SSBOAddress &address) const
{
    auto it = domain_map.find(MakeKey(address));
    return it == domain_map.end() ? nullptr : &it->second;
}

MaterialTextureReferencePool *
    SSBOBufferRegistry::FindMaterialTextureReferencePool(
        const ::hgl::mtl::ResolvedMaterial &definition,
        const ::hgl::mtl::MaterialTextureReferenceLayout &layout)
{
    for (int i = 0;
         i < material_texture_reference_pools.GetCount();
         ++i)
    {
        MaterialTextureReferencePool *pool =
            material_texture_reference_pools[i];
        if (pool && pool->Matches(definition, layout))
            return pool;
    }
    return nullptr;
}

MaterialTextureReferencePool *
    SSBOBufferRegistry::FindMaterialTextureReferencePool(
        const MaterialTextureConfigurationAllocation &allocation)
{
    if (!allocation.IsValid())
        return nullptr;

    for (int i = 0;
         i < material_texture_reference_pools.GetCount();
         ++i)
    {
        MaterialTextureReferencePool *pool =
            material_texture_reference_pools[i];
        if (pool && pool->GetPoolKey() == allocation.pool_key)
            return pool;
    }
    return nullptr;
}

uint64_t SSBOBufferRegistry::GetNullRowAddress()
{
    if (null_row_address)
        return null_row_address;

    auto *device = GetDevice();
    if (!device)
        return 0;

    null_row_buffer = device->CreateArenaBuffer("NullMaterialRow", 64);
    if (!null_row_buffer)
        return 0;

    if (auto *m = null_row_buffer->GetGPUBuffer()->Map(0, 64))
        memset(m, 0, 64);

    null_row_address = device->GetBufferDeviceAddress(null_row_buffer->GetBuffer());
    return null_row_address;
}

void SSBOBufferRegistry::Release()
{
    for (int i = 0;
         i < material_texture_reference_pools.GetCount();
         ++i)
    {
        if (MaterialTextureReferencePool *pool =
                material_texture_reference_pools[i])
            pool->Release();
    }
    material_texture_reference_pools.Clear();

    if (null_row_buffer)
    {
        ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(null_row_buffer);
        null_row_buffer = nullptr;
    }
    null_row_address = 0;

    auto *buffer_manager = GetGraphicsContext() ? GetGraphicsContext()->GetBufferManager() : nullptr;

    for (auto &kv : domain_map)
    {
        auto &binding = kv.second;
        if (!binding.buffer)
            continue;

        if (buffer_manager)
            buffer_manager->ReleaseByHandle(binding.buffer->GetHandle(), binding.buffer->GetBufferKind(), "ssbo-binding");
        else
            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(binding.buffer);

        binding.buffer = nullptr;
        binding.element_capacity = 0;
        binding.element_stride = 0;
    }

    domain_map.clear();
}

bool SSBOBufferRegistry::AcquireMaterialTextureConfiguration(
    const ::hgl::mtl::ResolvedMaterial &definition,
    const ::hgl::mtl::MaterialTextureReferenceLayout &layout,
    MaterialTextureConfigurationAllocation &out_allocation)
{
    out_allocation = {};
    if (!layout.HasReferences())
    {
        MLogErrorF(SceneModule,"[MaterialTextureReferencePool] allocation rejected: definition={} has no texture references",
            definition.domain_name.c_str());
        return false;
    }

    MaterialTextureReferencePool *pool =
        FindMaterialTextureReferencePool(definition, layout);
    if (!pool)
    {
        pool = material_texture_reference_pools.Create();
        if (!pool)
            return false;

        if (!pool->Initialize(GetDevice(), definition, layout))
        {
            MLogErrorF(SceneModule,"[MaterialTextureReferencePool] initialization failed: definition={} layout_hash={} references={} row_stride={} capacity={}",
                definition.domain_name.c_str(),
                static_cast<unsigned long long>(layout.layout_hash),
                layout.reference_count,
                layout.row_stride,
                layout.max_configuration_count);
            material_texture_reference_pools.DeleteAt(
                material_texture_reference_pools.GetCount() - 1);
            return false;
        }
    }

    return pool->Acquire(out_allocation);
}

bool SSBOBufferRegistry::WriteMaterialTextureConfiguration(
    const MaterialTextureConfigurationAllocation &allocation,
    const ::hgl::mtl::MaterialTextureReference *references,
    const uint32_t reference_count)
{
    MaterialTextureReferencePool *pool =
        FindMaterialTextureReferencePool(allocation);
    if (!pool || !pool->Write(allocation, references, reference_count))
    {
        MLogErrorF(SceneModule,"[MaterialTextureReferencePool] write rejected: pool={} row={} generation={} references={}",
            static_cast<unsigned long long>(allocation.pool_key),
            allocation.row_index,
            static_cast<unsigned long long>(
                allocation.allocation_generation),
            reference_count);
        return false;
    }
    return true;
}

bool SSBOBufferRegistry::IsMaterialTextureConfigurationValid(
    const MaterialTextureConfigurationAllocation &allocation)
{
    MaterialTextureReferencePool *pool =
        FindMaterialTextureReferencePool(allocation);
    return pool && pool->IsValidAllocation(allocation);
}

uint64_t SSBOBufferRegistry::GetMaterialTextureConfigurationZeroRowAddress(
    const ::hgl::mtl::ResolvedMaterial &definition,
    const ::hgl::mtl::MaterialTextureReferenceLayout &layout)
{
    MaterialTextureReferencePool *pool =
        FindMaterialTextureReferencePool(definition, layout);
    return pool ? pool->GetZeroRowAddress() : 0;
}

::hgl::render::vulkan::Buffer *
    SSBOBufferRegistry::GetMaterialTextureConfigurationBuffer(
        const MaterialTextureConfigurationAllocation &allocation) const
{
    if (!allocation.IsValid())
        return nullptr;
    for (int i = 0;
         i < material_texture_reference_pools.GetCount();
         ++i)
    {
        MaterialTextureReferencePool *pool =
            material_texture_reference_pools[i];
        if (pool && pool->GetPoolKey() == allocation.pool_key)
            return pool->GetBuffer();
    }
    return nullptr;
}

bool SSBOBufferRegistry::RetireMaterialTextureConfiguration(
    const MaterialTextureConfigurationAllocation &allocation,
    const uint64_t retire_epoch)
{
    MaterialTextureReferencePool *pool =
        FindMaterialTextureReferencePool(allocation);
    if (!pool || !pool->Retire(allocation, retire_epoch))
    {
        MLogErrorF(SceneModule,"[MaterialTextureReferencePool] retirement rejected: pool={} row={} generation={} retire_epoch={}",
            static_cast<unsigned long long>(allocation.pool_key),
            allocation.row_index,
            static_cast<unsigned long long>(
                allocation.allocation_generation),
            static_cast<unsigned long long>(retire_epoch));
        return false;
    }
    return true;
}

bool SSBOBufferRegistry::NoteMaterialTextureConfigurationReferenced(
    const MaterialTextureConfigurationAllocation &allocation,
    const uint64_t submit_serial)
{
    MaterialTextureReferencePool *pool =
        FindMaterialTextureReferencePool(allocation);
    return pool && pool->NoteRowReferenced(allocation, submit_serial);
}

uint64_t SSBOBufferRegistry::GetMaterialTextureConfigurationTouchSerial(
    const MaterialTextureConfigurationAllocation &allocation)
{
    MaterialTextureReferencePool *pool =
        FindMaterialTextureReferencePool(allocation);
    return pool ? pool->GetRowTouchSerial(allocation)
                : ::hgl::render::vulkan::ActiveRowPool::UnknownTouchSerial;
}

bool SSBOBufferRegistry::RetireMaterialTextureConfigurationByEvidence(
    const MaterialTextureConfigurationAllocation &allocation)
{
    MaterialTextureReferencePool *pool =
        FindMaterialTextureReferencePool(allocation);
    if (!pool || !pool->RetireByEvidence(allocation))
    {
        MLogErrorF(SceneModule,"[MaterialTextureReferencePool] evidence retirement rejected: pool={} row={} generation={} touch={}",
            static_cast<unsigned long long>(allocation.pool_key),
            allocation.row_index,
            static_cast<unsigned long long>(
                allocation.allocation_generation),
            static_cast<unsigned long long>(
                pool ? pool->GetRowTouchSerial(allocation)
                     : ::hgl::render::vulkan::ActiveRowPool::UnknownTouchSerial));
        return false;
    }
    return true;
}

void SSBOBufferRegistry::CollectRetiredMaterialTextureConfigurations(
    const uint64_t completed_epoch)
{
    for (int i = 0;
         i < material_texture_reference_pools.GetCount();
         ++i)
    {
        if (MaterialTextureReferencePool *pool =
                material_texture_reference_pools[i])
            pool->CollectRetired(completed_epoch);
    }
}

bool SSBOBufferRegistry::IsTextureHandleReferenced(
    const uint32_t tex_handle) const
{
    if (tex_handle == 0)
        return false;

    for (int i = 0;
         i < material_texture_reference_pools.GetCount();
         ++i)
    {
        MaterialTextureReferencePool *pool =
            material_texture_reference_pools[i];

        if (pool && pool->ReferencesTextureHandle(tex_handle))
            return true;
    }

    return false;
}

bool SSBOBufferRegistry::Touch(const ::hgl::mtl::SSBOAddress &address)
{
    const uint64_t key = MakeKey(address);
    auto it = domain_map.find(key);
    if (it != domain_map.end())
        return true;

    SSBOBufferBinding binding{};
    binding.ssbo_type = address.ssbo_type;
    binding.ssbo_id = address.ssbo_id;
    domain_map.emplace(key, binding);
    return true;
}

bool SSBOBufferRegistry::RegisterBuffer(const ::hgl::mtl::SSBOAddress &address,
                                           ::hgl::render::vulkan::Buffer *buffer,
                                           const uint32_t element_capacity)
{
    if (!buffer)
        return false;

    uint32_t element_stride = 0;
    if (element_capacity > 0)
    {
        const VkDeviceSize bytes = buffer->GetSize();
        if (bytes == 0 || (bytes % element_capacity) != 0)
        {
            MLogErrorF(SceneModule,"[R11] RegisterBuffer rejected SSBO domain binding: type={} ssbo_id={} buffer_bytes={} element_capacity={}",
                      ::hgl::mtl::GetSSBOTypeName(address.ssbo_type),
                      address.ssbo_id,
                      static_cast<unsigned long long>(bytes),
                      element_capacity);
            return false;
        }

        element_stride = static_cast<uint32_t>(bytes / element_capacity);
    }

    if (!ValidateStructStrideForDomain(address, element_stride, "RegisterBuffer"))
        return false;

    const uint64_t key = MakeKey(address);
    auto &binding = domain_map[key];

    // 同域已有不同 buffer 时拒绝注册（fail-fast），要求调用方先 ClearDomain。
    // 历史上这里是"静默 Release 旧 buffer 并接管"——旧实例仍持有该指针，
    // 会造成悬空/二次释放（多 ECSContext 世界互踩即源于此，见 ShadowMap 用例记录）。
    if (binding.buffer && binding.buffer != buffer)
    {
        MLogErrorF(SceneModule,"[R11] RegisterBuffer rejected: SSBO domain already bound to another buffer (type={} ssbo_id={} old_buffer={:p} new_buffer={:p})。如确需替换，请先调用 ClearDomain，并确保旧 buffer 的持有者已不再引用它。",
                  ::hgl::mtl::GetSSBOTypeName(address.ssbo_type),
                  address.ssbo_id,
                  static_cast<void *>(binding.buffer),
                  static_cast<void *>(buffer));
        return false;
    }

    binding.ssbo_type = address.ssbo_type;
    binding.ssbo_id = address.ssbo_id;
    binding.buffer = buffer;
    binding.element_capacity = element_capacity;
    binding.element_stride = element_stride;
    return true;
}

bool SSBOBufferRegistry::ClearDomain(const ::hgl::mtl::SSBOAddress &address)
{
    auto it = domain_map.find(MakeKey(address));
    if (it == domain_map.end())
        return false;

    auto &binding = it->second;
    if (binding.buffer)
    {
        auto *buffer_manager = GetGraphicsContext() ? GetGraphicsContext()->GetBufferManager() : nullptr;
        if (buffer_manager)
            buffer_manager->ReleaseByHandle(binding.buffer->GetHandle(), binding.buffer->GetBufferKind(), "ssbo-binding");
        else
            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(binding.buffer);
    }

    binding.element_capacity = 0;
    binding.element_stride = 0;

    domain_map.erase(it);
    return true;
}

bool SSBOBufferRegistry::HasBinding(const ::hgl::mtl::SSBOAddress &address) const
{
    return Find(address) != nullptr;
}

bool SSBOBufferRegistry::TryGetBinding(const ::hgl::mtl::SSBOAddress &address, SSBOBufferBinding &out_binding) const
{
    const auto *binding = Find(address);
    if (!binding)
        return false;

    out_binding = *binding;
    return true;
}

uint32_t SSBOBufferRegistry::GetElementCapacity(const ::hgl::mtl::SSBOAddress &address) const
{
    const auto *binding = Find(address);
    return binding ? binding->element_capacity : 0;
}
} // namespace hgl::scene
