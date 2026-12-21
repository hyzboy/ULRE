#pragma once

/**
 * WC-C：SyncResourceHandle ↔ ResourceHandle 的显式映射（rh5-wire-contract）。
 *
 * 背景（migration-plan L108 / r4-reference-gate :149）：
 * `hgl::scene::SyncResourceHandle`（同步规划域）与 `hgl::ResourceHandle<Tag>`
 * （统一资源句柄域）此前互不相通。要求是「语义对齐，不得造出第二套代际定义」，
 * 因此本头文件只做**无损转换**，不引入任何新的代际状态：
 *
 *  - `index`            → `slot_index`   （24 位上限，超出即拒绝，见下）
 *  - `generation`       → `slot_generation`（两体系都从 1 起、0 保留为无效，语义同源）
 *  - `device_generation`→ **不进入句柄线格式**。统一句柄的设计里设备代际由域记录
 *      以完整 64 位承载（`ResourceDomainDesc::Device(kind, context_id, device_generation)`），
 *      反向映射时从域记录取回。这消除了旧 64 位布局把设备代际截成 16 位的缺陷。
 *
 * fail-closed 边界（全部返回无效结果，绝不掩码截断）：
 *  - 无效 sync 句柄（index == 0xFFFFFFFF 或 generation == 0）；
 *  - index 超过 24 位槽位上限（>= MaxSlotCount）——sync 槽位空间增长到此值时
 *    必须显式分片，不允许静默碰撞；
 *  - 反向：域不匹配 / kind 不是 SyncResource / 句柄无效。
 *
 * 注意 `ResourceHandle` 的 `slot_index` 可取 0，而 sync 侧无此限制（index 从 0
 * 起合法），映射保持原值；sync 的无效哨兵 0xFFFFFFFF 大于 24 位上限，天然被
 * 越界分支拒绝，不会被误映射成合法句柄。
 */

#include<hgl/core/ResourceHandle.h>
#include<hgl/core/ResourceDomain.h>
#include<hgl/render/vulkan/SyncResourceRegistry.h>

namespace hgl
{
    /// sync 句柄 → 统一句柄。`domain_id` 必须是本 kind 的已分配域（见 MakeSyncResourceDomainDesc）。
    inline ResourceHandle<SyncResourceTag> MakeSyncResourceHandle(uint64 domain_id,
                                                                  const ::hgl::render::vulkan::SyncResourceHandle &sync) noexcept
    {
        using Handle = ResourceHandle<SyncResourceTag>;

        if (!sync.IsValid() || sync.generation == 0)
            return Handle();

        if (sync.index >= Handle::MaxSlotCount)
            return Handle();

        typename Handle::SlotRef slot;
        slot.index      = sync.index;
        slot.generation = sync.generation;

        return Handle::Make(domain_id, slot);
    }

    /**
     * 统一句柄 → sync 身份三元组。
     *
     * `device_generation` 必须由调用方从该句柄所属**域记录**取回
     * （`ResourceDomainRegistry::Query` 的 `device_generation` 字段），并与
     * `handle.Domain()` 属于同一域；本函数无法自行验证域归属，故要求
     * `domain_matches` 由调用点显式给出（域解析失败时传 false → 返回无效句柄）。
     */
    inline ::hgl::render::vulkan::SyncResourceHandle ToSyncResourceHandle(const ResourceHandle<SyncResourceTag> &handle,
                                                          uint64 device_generation,
                                                          bool domain_matches) noexcept
    {
        ::hgl::render::vulkan::SyncResourceHandle out;

        if (!domain_matches || !handle.IsValid() || !handle.IsKindOfTag())
            return out;

        out.index             = handle.Index();
        out.generation        = handle.Generation();
        out.device_generation = device_generation;
        return out;
    }

    /// Sync 资源域固定为 DeviceBound：设备重建靠新域（新 id）隔离，代际由域记录承载。
    inline ResourceDomainDesc MakeSyncResourceDomainDesc(uint64 context_id,
                                                         uint64 device_generation) noexcept
    {
        return ResourceDomainDesc::Device(ResourceKind::SyncResource,
                                          context_id,
                                          device_generation);
    }
}//namespace hgl

#include<hgl/render/vulkan/VkFwd.h>
