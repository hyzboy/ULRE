#include<hgl/render/vulkan/SyncShadowContrast.h>
#include<hgl/log/Log.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    namespace
    {
        bool IsComputePass(const uint32_t pass_index,const SyncContrastOptions &options)
        {
            for(uint32_t i=0;i<options.compute_pass_count;++i)
                if(options.compute_pass_indices[i]==pass_index)
                    return true;

            return false;
        }

        bool RangeContains(const SyncTraceEvent &actual,const SyncPlanBarrier &plan)
        {
            if(plan.is_image)
            {
                if(actual.resource_kind!=(uint32_t)SyncResourceKind::Image)
                    return false;

                const VkImageSubresourceRange &r = plan.range;

                const uint32_t plan_aspect = static_cast<uint32_t>(r.aspectMask);
                const uint32_t actual_aspect = actual.aspect_mask;

                if((plan_aspect & ~actual_aspect)!=0)
                    return false;

                const uint32_t plan_mip_end = r.baseMipLevel + r.levelCount;
                const uint32_t actual_mip_end = actual.base_mip + actual.level_count;

                if(r.baseMipLevel < actual.base_mip || plan_mip_end > actual_mip_end)
                    return false;

                const uint32_t plan_layer_end = r.baseArrayLayer + r.layerCount;
                const uint32_t actual_layer_end = actual.base_layer + actual.layer_count;

                if(r.baseArrayLayer < actual.base_layer || plan_layer_end > actual_layer_end)
                    return false;

                return true;
            }

            if(actual.resource_kind!=(uint32_t)SyncResourceKind::Buffer)
                return false;

            if(actual.offset > plan.buffer.offset)
                return false;

            const uint64_t plan_end = plan.buffer.offset + plan.buffer.size;

            if((actual.flags & kSyncEventWholeSize)!=0)
                return true;

            const uint64_t actual_end = actual.offset + actual.size;

            return actual_end >= plan_end;
        }

        bool MatchesEdge(const SyncTraceEvent &actual,const SyncPlanBarrier &plan)
        {
            if(actual.dst_stage!=plan.image.dstStageMask && actual.dst_stage!=plan.buffer.dstStageMask)
                return false;

            if(actual.dst_access!=plan.image.dstAccessMask && actual.dst_access!=plan.buffer.dstAccessMask)
                return false;

            if(plan.is_image
            && (actual.old_layout!=plan.image.oldLayout || actual.new_layout!=plan.image.newLayout))
                return false;

            // src 只需覆盖 plan 的 src（legacy 常常更保守）。
            if((plan.image.srcStageMask & ~actual.src_stage)!=0
            && (plan.buffer.srcStageMask & ~actual.src_stage)!=0)
                return false;

            if((plan.image.srcAccessMask & ~actual.src_access)!=0
            && (plan.buffer.srcAccessMask & ~actual.src_access)!=0)
                return false;

            return true;
        }

        void AddDetail(SyncContrastDetail *list,uint32_t &count,
                       const uint64_t resource,const uint32_t pass_index,
                       const uint32_t reason,const uint32_t kind)
        {
            if(count>=kMaxSyncContrastDetails)
                return;

            SyncContrastDetail &detail = list[count++];
            detail.resource   = resource;
            detail.pass_index = pass_index;
            detail.reason     = reason;
            detail.kind       = kind;
        }
    }//namespace

    bool BuildSyncContrast(const ValueArray<SyncPlanBarrier> &plan,
                           const ValueArray<SyncPlanFailure> &plan_failures,
                           const SyncPlanStatus plan_status,
                           const SyncTraceFrame *actual,
                           const SyncContrastOptions &options,
                           SyncContrastReport &out)
    {
        out = SyncContrastReport{};
        out.plan_status = static_cast<uint32_t>(plan_status);
        out.planner_failures = static_cast<uint32_t>(plan_failures.GetCount());

        for(uint32_t i=0;i<out.planner_failures;++i)
            AddDetail(out.failures,out.failure_detail_count,0,
                      plan_failures[i].use_index,
                      static_cast<uint32_t>(plan_failures[i].status),
                      static_cast<uint32_t>(plan_failures[i].detail));

        out.planned_barriers = static_cast<uint32_t>(plan.GetCount());

        if(!actual)
        {
            out.valid = false;
            return false;
        }

        out.valid = true;

        // 预标记：哪些 actual 事件已被某个 plan 屏障认领。
        bool matched_actual[kMaxSyncEvents] = {};
        const uint32_t event_count = actual->event_count < kMaxSyncEvents
                                   ? actual->event_count
                                   : kMaxSyncEvents;

        for(uint32_t p=0;p<out.planned_barriers;++p)
        {
            const SyncPlanBarrier &planned = plan[p];

            const uint64_t plan_resource = planned.is_image
                                         ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(planned.image.image))
                                         : static_cast<uint64_t>(reinterpret_cast<uintptr_t>(planned.buffer.buffer));

            bool covered = false;

            for(uint32_t e=0;e<event_count;++e)
            {
                const SyncTraceEvent &event = actual->events[e];

                if(event.origin!=(uint32_t)SyncBarrierOrigin::Automatic)
                    continue;

                if(event.resource_handle!=plan_resource)
                    continue;

                if(!RangeContains(event,planned) || !MatchesEdge(event,planned))
                    continue;

                covered = true;
                matched_actual[e] = true;
                break;
            }

            if(covered)
            {
                ++out.matched;
            }
            else
            {
                ++out.planned_missing;
                AddDetail(out.missing,out.missing_detail_count,plan_resource,
                          0xFFFFFFFFu,planned.reason,
                          planned.is_image ? (uint32_t)SyncResourceKind::Image
                                           : (uint32_t)SyncResourceKind::Buffer);
            }
        }

        for(uint32_t e=0;e<event_count;++e)
        {
            const SyncTraceEvent &event = actual->events[e];

            if(event.origin==(uint32_t)SyncBarrierOrigin::Automatic)
            {
                ++out.actual_automatic;

                if(!matched_actual[e])
                {
                    ++out.actual_extra;
                    AddDetail(out.extra,out.extra_detail_count,event.resource_handle,
                              event.pass_index,0,event.resource_kind);
                }

                continue;
            }

            if(event.origin==(uint32_t)SyncBarrierOrigin::Manual)
            {
                if(IsComputePass(event.pass_index,options))
                    ++out.manual_compute;
                else
                    ++out.manual_graphics;
            }
        }

        return true;
    }
}//namespace hgl::render::vulkan
