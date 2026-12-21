#pragma once

/**
 * S3 shadow 对照（纯 CPU）。
 *
 * 输入：规划器给出的建议屏障 + S1 SyncTrace 记录的实际屏障。
 * 输出：可解释的分类计数与有界明细。**不**判断"对错"、不发命令、
 * 不把实际事件当成已证明的依赖。
 *
 * 匹配语义：
 *  - plan 的某条屏障若被某条 actual(Automatic) 事件在范围上包含、
 *    且 dst stage/access 与 old/new layout 一致，记为 matched；
 *  - plan 有、没有 actual 覆盖 ⇒ planned_missing（缺口，S4/S5 要补）；
 *  - actual(Automatic) 未覆盖任何 plan ⇒ actual_extra（legacy 更粗/更多）；
 *  - actual(Manual) 按 pass 类型分到 manual_compute / manual_graphics，
 *    用于解释 cull/HZB 内层依赖与附件转换，而不是与 plan 混为一谈。
 */

#include<hgl/type/ValueArray.h>
#include<hgl/render/vulkan/SyncPlan.h>
#include<hgl/render/vulkan/VKSyncTrace.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    constexpr uint32_t kMaxSyncContrastDetails = 64;

    struct SyncContrastDetail
    {
        uint64_t resource    = 0;   ///< 原生句柄数值（仅展示/关联）
        uint32_t pass_index  = 0xFFFFFFFFu;
        uint32_t reason      = 0;   ///< SyncPlanReason 或 0
        uint32_t kind        = 0;   ///< SyncResourceKind
    };

    struct SyncContrastReport
    {
        bool     valid = false;
        uint32_t plan_status = 0;   ///< SyncPlanStatus

        uint32_t planned_barriers  = 0;
        uint32_t matched           = 0;
        uint32_t planned_missing   = 0;
        uint32_t actual_automatic  = 0;
        uint32_t actual_extra      = 0;
        uint32_t manual_compute    = 0;
        uint32_t manual_graphics   = 0;
        uint32_t planner_failures  = 0;

        uint32_t missing_detail_count  = 0;
        uint32_t extra_detail_count    = 0;
        uint32_t failure_detail_count  = 0;

        SyncContrastDetail missing[kMaxSyncContrastDetails];
        SyncContrastDetail extra[kMaxSyncContrastDetails];
        SyncContrastDetail failures[kMaxSyncContrastDetails];
    };

    struct SyncContrastOptions
    {
        /// compute pass 的下标集合：决定 Manual 事件归入 intra-pass 还是附件转换。
        const uint32_t *compute_pass_indices = nullptr;
        uint32_t        compute_pass_count   = 0;
    };

    /// 无实际帧快照时也返回报告（valid=false），用于"未采集"与"无缺口"的区分。
    bool BuildSyncContrast(const ValueArray<SyncPlanBarrier> &plan,
                           const ValueArray<SyncPlanFailure> &plan_failures,
                           SyncPlanStatus plan_status,
                           const SyncTraceFrame *actual,
                           const SyncContrastOptions &options,
                           SyncContrastReport &out);
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
