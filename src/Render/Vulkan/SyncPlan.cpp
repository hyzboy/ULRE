#include<hgl/render/vulkan/SyncPlan.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    namespace
    {
        struct ImageRect
        {
            uint32_t m0 = 0;
            uint32_t m1 = 0;
            uint32_t l0 = 0;
            uint32_t l1 = 0;
        };

        inline uint32_t MinU32(const uint32_t a,const uint32_t b) { return a < b ? a : b; }
        inline uint32_t MaxU32(const uint32_t a,const uint32_t b) { return a > b ? a : b; }
        inline uint64_t MinU64(const uint64_t a,const uint64_t b) { return a < b ? a : b; }
        inline uint64_t MaxU64(const uint64_t a,const uint64_t b) { return a > b ? a : b; }

        bool AddOverflows(const uint64_t a,const uint64_t b)
        {
            return a > (~static_cast<uint64_t>(0)) - b;
        }

        bool Reads(const SyncAccessIntent intent)
        {
            return intent == SyncAccessIntent::Read || intent == SyncAccessIntent::ReadWrite;
        }

        bool Writes(const SyncAccessIntent intent)
        {
            return intent == SyncAccessIntent::Write || intent == SyncAccessIntent::ReadWrite;
        }

        /// rect - cut，结果 0..4 块
        void SubtractRect(const ImageRect &rect,const ImageRect &cut,ValueArray<ImageRect> &out)
        {
            if(cut.m1 <= rect.m0 || cut.m0 >= rect.m1
            || cut.l1 <= rect.l0 || cut.l0 >= rect.l1)
            {
                out.Add(rect);
                return;
            }

            const uint32_t om0 = MaxU32(rect.m0,cut.m0);
            const uint32_t om1 = MinU32(rect.m1,cut.m1);
            const uint32_t ol0 = MaxU32(rect.l0,cut.l0);
            const uint32_t ol1 = MinU32(rect.l1,cut.l1);

            if(rect.m0 < om0)
            {
                ImageRect rest;
                rest.m0 = rect.m0; rest.m1 = om0;
                rest.l0 = rect.l0; rest.l1 = rect.l1;
                out.Add(rest);
            }

            if(om1 < rect.m1)
            {
                ImageRect rest;
                rest.m0 = om1; rest.m1 = rect.m1;
                rest.l0 = rect.l0; rest.l1 = rect.l1;
                out.Add(rest);
            }

            if(rect.l0 < ol0)
            {
                ImageRect rest;
                rest.m0 = om0; rest.m1 = om1;
                rest.l0 = rect.l0; rest.l1 = ol0;
                out.Add(rest);
            }

            if(ol1 < rect.l1)
            {
                ImageRect rest;
                rest.m0 = om0; rest.m1 = om1;
                rest.l0 = ol1; rest.l1 = rect.l1;
                out.Add(rest);
            }
        }

        bool Conservative(const VkPipelineStageFlags2 stage,const VkAccessFlags2 access)
        {
            if(stage & VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT)
                return true;

            const VkAccessFlags2 memory = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;

            return (access & memory) != 0;
        }
        bool WriteAccess(const VkAccessFlags2 access)
        {
            return (access & (VK_ACCESS_2_SHADER_WRITE_BIT
                            | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT
                            | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT
                            | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                            | VK_ACCESS_2_TRANSFER_WRITE_BIT
                            | VK_ACCESS_2_HOST_WRITE_BIT
                            | VK_ACCESS_2_MEMORY_WRITE_BIT))!=0;
        }

        /// 初始状态落到新段上：写访问记作 writer，纯读访问记作 reader。
        /// 这样上一帧以"采样读"结束时，本帧首次写会产生 WAR 而不是 WAW，
        /// 与 legacy 的 BuildTextureBarrier 语义一致。
        void ApplyInitialToSegment(const VkPipelineStageFlags2 stage,
                                   const VkAccessFlags2 access,
                                   bool &has_writer, bool &has_reader)
        {
            const bool writes = WriteAccess(access);
            has_writer = writes && stage!=VK_PIPELINE_STAGE_2_NONE;
            has_reader = !has_writer && stage!=VK_PIPELINE_STAGE_2_NONE;
        }
    }//namespace

    SyncPlanBuilder::ResourceState &SyncPlanBuilder::EnsureState(const SyncResourceHandle handle)
    {
        while(static_cast<int>(states.GetCount()) <= static_cast<int>(handle.index))
            states.Add(ResourceState{});

        ResourceState &state = states[handle.index];

        // 同一槽位的新分配：旧段表与初始状态一律作废。
        if(state.handle != handle)
        {
            state.handle   = handle;
            state.initial  = InitialState{};
            state.seg_begin = 0;
            state.seg_count = 0;
            state.external = false;
            state.disabled = false;
        }

        return state;
    }

    uint32_t SyncPlanBuilder::LiveSegmentCount() const
    {
        uint32_t count = 0;

        for(int i=0;i<states.GetCount();++i)
            if(static_cast<uint32_t>(states[i].seg_begin) + states[i].seg_count
               <= static_cast<uint32_t>(segments.GetCount()))
                count += states[i].seg_count;

        return count;
    }

    void SyncPlanBuilder::CompactSegments()
    {
        ValueArray<Segment> live;

        for(int i=0;i<states.GetCount();++i)
        {
            ResourceState &state = states[i];

            const uint32_t begin = state.seg_begin;
            const uint32_t count = state.seg_count;

            if(begin > static_cast<uint32_t>(segments.GetCount())
             || begin + count > static_cast<uint32_t>(segments.GetCount()))
            {
                state.seg_begin = 0;
                state.seg_count = 0;
                continue;
            }

            state.seg_begin = static_cast<uint32_t>(live.GetCount());

            for(uint32_t s=0;s<count;++s)
                live.Add(segments[begin+s]);
        }

        segments.Clear();

        for(int i=0;i<live.GetCount();++i)
            segments.Add(live[i]);
    }

    void SyncPlanBuilder::ReplaceSegments(ResourceState &state,const ValueArray<Segment> &list)
    {
        const uint32_t begin = static_cast<uint32_t>(segments.GetCount());

        for(int i=0;i<list.GetCount();++i)
            segments.Add(list[i]);

        state.seg_begin = begin;
        state.seg_count = static_cast<uint32_t>(list.GetCount());

        // 垃圾切片超过阈值时整体整理，避免扁平数组无限增长。
        if(static_cast<uint32_t>(segments.GetCount()) > 2u*LiveSegmentCount() + 512u)
            CompactSegments();
    }

    bool SyncPlanBuilder::SetInitialImageState(const SyncResourceHandle handle,
                                               const VkImageLayout layout,
                                               const VkPipelineStageFlags2 stage,
                                               const VkAccessFlags2 access)
    {
        if(!registry || !registry->IsValid(handle))
            return false;

        const SyncResourceDesc *desc = registry->Get(handle);

        if(!desc || desc->kind != SyncResourceKind::Image)
            return false;

        ResourceState &state = EnsureState(handle);
        state.initial.provided = true;
        state.initial.layout   = layout;
        state.initial.stage    = stage;
        state.initial.access   = access;
        return true;
    }

    bool SyncPlanBuilder::SetInitialBufferState(const SyncResourceHandle handle,
                                                const VkPipelineStageFlags2 stage,
                                                const VkAccessFlags2 access)
    {
        if(!registry || !registry->IsValid(handle))
            return false;

        const SyncResourceDesc *desc = registry->Get(handle);

        if(!desc || desc->kind != SyncResourceKind::Buffer)
            return false;

        ResourceState &state = EnsureState(handle);
        state.initial.provided = true;
        state.initial.layout   = VK_IMAGE_LAYOUT_UNDEFINED;
        state.initial.stage    = stage;
        state.initial.access   = access;
        return true;
    }

    bool SyncPlanBuilder::MarkExternal(const SyncResourceHandle handle)
    {
        if(!registry || !registry->IsValid(handle))
            return false;

        ResourceState &state = EnsureState(handle);
        state.external = true;
        state.initial.provided = false;
        return true;
    }

    bool SyncPlanBuilder::AddUse(const SyncResourceUse &use)
    {
        if(!use.resource.IsValid())
            return false;

        if(static_cast<uint32_t>(uses.GetCount()) >= kMaxSyncPlanUses)
            return false;

        uses.Add(use);
        return true;
    }

    SyncPlanStatus SyncPlanBuilder::ValidateUse(const uint32_t use_index,
                                                const SyncResourceUse &use,
                                                const SyncResourceDesc &desc,
                                                uint32_t &detail) const
    {
        (void)use_index;
        detail = 0;

        if(use.stage == VK_PIPELINE_STAGE_2_NONE)
        {
            detail = 1;
            return SyncPlanStatus::InvalidStage;
        }

        if(desc.kind == SyncResourceKind::Image)
        {
            const SyncImageSubresource &range = use.image_range;

            if(range.level_count == 0 || range.layer_count == 0)
            {
                detail = 2;
                return SyncPlanStatus::InvalidRange;
            }

            if(range.aspect == 0 || (range.aspect & ~desc.full_aspect) != 0)
            {
                detail = 3;
                return SyncPlanStatus::UnsupportedAccess;
            }

            if(range.base_mip + range.level_count > desc.mip_count
            || range.base_layer + range.layer_count > desc.layer_count)
            {
                detail = 4;
                return SyncPlanStatus::InvalidRange;
            }

            // 目标布局必须明确：UNDEFINED 不是可停留的布局。
            if(use.layout == VK_IMAGE_LAYOUT_UNDEFINED)
            {
                detail = 5;
                return SyncPlanStatus::InvisibleLayoutTransition;
            }

            return SyncPlanStatus::Ok;
        }

        // buffer
        if(desc.byte_size == 0 || use.buffer_offset > desc.byte_size)
        {
            detail = 6;
            return SyncPlanStatus::InvalidRange;
        }

        const uint64_t size = use.buffer_size == 0
                            ? desc.byte_size - use.buffer_offset
                            : use.buffer_size;

        if(AddOverflows(use.buffer_offset,size)
        || use.buffer_offset + size > desc.byte_size
        || size == 0)
        {
            detail = 7;
            return SyncPlanStatus::InvalidRange;
        }

        return SyncPlanStatus::Ok;
    }

    SyncPlanStatus SyncPlanBuilder::ApplyUse(const uint32_t use_index,
                                             const SyncResourceUse &use,
                                             const SyncResourceDesc &desc)
    {
        ResourceState &state = EnsureState(use.resource);

        if(state.disabled)
            return SyncPlanStatus::Ok;

        // 外部拥有的资源：模型不掌握其历史，一律拒绝自动接管。
        if(state.external)
            return SyncPlanStatus::UnknownInitialState;

        // R1：discard 只说明"旧内容不需要保留"，**不证明**前序访问已经结束，
        // 也不证明资源从未被使用。尚无任何段、又没有声明初态（新建/外部同步凭据）
        // 的资源，其来源不明——无论是否 discard 都必须报 UnknownInitialState，
        // 拒绝自动接管，绝不因 discard 猜测安全。
        if(state.seg_count==0 && !state.initial.provided)
            return SyncPlanStatus::UnknownInitialState;

        // discard 只对写意图有意义；声明"内容可丢弃"却又读取内容自相矛盾。
        if(use.discard && Reads(use.intent))
            return SyncPlanStatus::UnsupportedAccess;

        if(desc.kind == SyncResourceKind::Image)
            return ApplyImageUse(use_index,use,desc,state);

        return ApplyBufferUse(use_index,use,desc,state);
    }

    SyncPlanStatus SyncPlanBuilder::ApplyImageUse(const uint32_t use_index,
                                                  const SyncResourceUse &use,
                                                  const SyncResourceDesc &desc,
                                                  ResourceState &state)
    {
        const ImageRect use_rect{ use.image_range.base_mip,
                                  use.image_range.base_mip + use.image_range.level_count,
                                  use.image_range.base_layer,
                                  use.image_range.base_layer + use.image_range.layer_count };

        // 1. 找出 use 范围内尚未被任何段覆盖的空洞
        ValueArray<ImageRect> pending;
        pending.Add(use_rect);

        for(uint32_t i=0;i<state.seg_count;++i)
        {
            const Segment &seg = segments[state.seg_begin+i];

            if(seg.aspect != use.image_range.aspect)
            {
                // aspect 不同但位掩码相交 ⇒ 物理上重叠。不能当成"不同段"跳过，
                // 否则会静默丢掉写者依赖。声明不一致直接拒绝，绝不给错误的 PASS。
                if((seg.aspect & use.image_range.aspect)!=0)
                    return SyncPlanStatus::UnsupportedAccess;

                continue;
            }

            const ImageRect seg_rect{ seg.base_mip,seg.base_mip + seg.level_count,
                                      seg.base_layer,seg.base_layer + seg.layer_count };

            ValueArray<ImageRect> next_pending;

            for(int p=0;p<pending.GetCount();++p)
                SubtractRect(pending[p],seg_rect,next_pending);

            pending.Clear();

            for(int p=0;p<next_pending.GetCount();++p)
                pending.Add(next_pending[p]);
        }

        // 2. 已有段 + 空洞段（空洞用已知初始状态建段）一起参与迁移
        ValueArray<Segment> source;

        for(uint32_t i=0;i<state.seg_count;++i)
            source.Add(segments[state.seg_begin+i]);

        for(int p=0;p<pending.GetCount();++p)
        {
            bool has_writer = false;
            bool has_reader = false;
            ApplyInitialToSegment(state.initial.stage,state.initial.access,has_writer,has_reader);

            Segment created;
            created.aspect      = use.image_range.aspect;
            created.base_mip    = pending[p].m0;
            created.level_count = pending[p].m1 - pending[p].m0;
            created.base_layer  = pending[p].l0;
            created.layer_count = pending[p].l1 - pending[p].l0;
            created.layout      = state.initial.layout;
            created.writer_stage  = has_writer ? state.initial.stage : VK_PIPELINE_STAGE_2_NONE;
            created.writer_access = has_writer ? state.initial.access : VK_ACCESS_2_NONE;
            created.writer_use    = 0xFFFFFFFFu;
            created.reader_stage  = has_reader ? state.initial.stage : VK_PIPELINE_STAGE_2_NONE;
            created.reader_access = has_reader ? state.initial.access : VK_ACCESS_2_NONE;
            created.last_pass     = 0xFFFFFFFFu;
            source.Add(created);
        }

        // 3. 切分：与 use 重叠的部分参与迁移，其余原样保留
        ValueArray<Segment> next;

        for(int i=0;i<source.GetCount();++i)
        {
            const Segment seg = source[i];

            if(seg.aspect != use.image_range.aspect)
            {
                next.Add(seg);
                continue;
            }

            const ImageRect seg_rect{ seg.base_mip,seg.base_mip + seg.level_count,
                                      seg.base_layer,seg.base_layer + seg.layer_count };

            const uint32_t om0 = MaxU32(seg_rect.m0,use_rect.m0);
            const uint32_t om1 = MinU32(seg_rect.m1,use_rect.m1);
            const uint32_t ol0 = MaxU32(seg_rect.l0,use_rect.l0);
            const uint32_t ol1 = MinU32(seg_rect.l1,use_rect.l1);

            if(om0 >= om1 || ol0 >= ol1)
            {
                next.Add(seg);
                continue;
            }

            ValueArray<ImageRect> rest;
            SubtractRect(seg_rect,ImageRect{om0,om1,ol0,ol1},rest);

            for(int r=0;r<rest.GetCount();++r)
            {
                Segment keep = seg;
                keep.base_mip    = rest[r].m0;
                keep.level_count = rest[r].m1 - rest[r].m0;
                keep.base_layer  = rest[r].l0;
                keep.layer_count = rest[r].l1 - rest[r].l0;
                next.Add(keep);
            }

            Segment overlap = seg;
            overlap.base_mip    = om0;
            overlap.level_count = om1 - om0;
            overlap.base_layer  = ol0;
            overlap.layer_count = ol1 - ol0;

            if(!use.discard
            && overlap.last_pass == use.pass_index
            && overlap.layout != use.layout)
                return SyncPlanStatus::IncompatibleLayoutInPass;
            // R1：discard 只否定"保留旧内容"——oldLayout 以 UNDEFINED 为准；
            // 前序写/读仍可能在执行，**执行前沿必须保留**：已知写者→WAW（仍须内存依赖）、
            // 已知读者→WAR（纯执行顺序）。Emit 端按 discard 仅清读者可见性、保留前序写者 access。
            if(use.discard)
                overlap.layout = VK_IMAGE_LAYOUT_UNDEFINED;

            const bool reads  = Reads(use.intent);
            const bool writes = Writes(use.intent);

            uint32_t reason = kSyncPlanReasonNone;

            if(reads && overlap.writer_stage != VK_PIPELINE_STAGE_2_NONE)
                reason |= kSyncPlanReasonRAW;
            if(writes && overlap.reader_stage != VK_PIPELINE_STAGE_2_NONE)
                reason |= kSyncPlanReasonWAR;
            if(writes && overlap.writer_stage != VK_PIPELINE_STAGE_2_NONE)
                reason |= kSyncPlanReasonWAW;
            if(overlap.layout != use.layout)
                reason |= kSyncPlanReasonLayout;

            if(reason != kSyncPlanReasonNone)
                EmitImageBarrier(use_index,use,desc,overlap,reason);

            if(writes)
            {
                overlap.writer_stage  = use.stage;
                overlap.writer_access = use.access;
                overlap.writer_use    = use_index;
                overlap.reader_stage  = VK_PIPELINE_STAGE_2_NONE;
                overlap.reader_access = VK_ACCESS_2_NONE;
            }
            else
            {
                overlap.reader_stage  |= use.stage;
                overlap.reader_access |= use.access;
            }

            overlap.layout    = use.layout;
            overlap.last_pass = use.pass_index;

            next.Add(overlap);
        }

        if(static_cast<uint32_t>(next.GetCount()) > kMaxRangeSegmentsPerResource)
        {
            state.disabled = true;
            state.seg_count = 0;
            DropBarriersFor(use.resource);
            return SyncPlanStatus::RangeFragmented;
        }

        ReplaceSegments(state,next);
        return SyncPlanStatus::Ok;
    }

    SyncPlanStatus SyncPlanBuilder::ApplyBufferUse(const uint32_t use_index,
                                                   const SyncResourceUse &use,
                                                   const SyncResourceDesc &desc,
                                                   ResourceState &state)
    {
        const uint64_t size = use.buffer_size == 0
                            ? desc.byte_size - use.buffer_offset
                            : use.buffer_size;

        const uint64_t use_begin = use.buffer_offset;
        const uint64_t use_end   = use.buffer_offset + size;

        // 1. use 区间内尚未被覆盖的空洞（一维差集）
        ValueArray<uint64_t> gaps_begin;
        ValueArray<uint64_t> gaps_end;
        gaps_begin.Add(use_begin);
        gaps_end.Add(use_end);

        for(uint32_t i=0;i<state.seg_count;++i)
        {
            const Segment &seg = segments[state.seg_begin+i];

            const uint64_t s_begin = MaxU64(seg.offset,use_begin);
            const uint64_t s_end   = MinU64(seg.offset + seg.size,use_end);

            if(s_begin >= s_end)
                continue;

            ValueArray<uint64_t> nb;
            ValueArray<uint64_t> ne;

            for(int g=0;g<gaps_begin.GetCount();++g)
            {
                const uint64_t gb = gaps_begin[g];
                const uint64_t ge = gaps_end[g];

                if(s_end <= gb || s_begin >= ge)
                {
                    nb.Add(gb); ne.Add(ge);
                    continue;
                }

                if(gb < s_begin) { nb.Add(gb); ne.Add(s_begin); }
                if(s_end < ge)   { nb.Add(s_end); ne.Add(ge); }
            }

            gaps_begin.Clear();
            gaps_end.Clear();

            for(int g=0;g<nb.GetCount();++g) { gaps_begin.Add(nb[g]); gaps_end.Add(ne[g]); }
        }

        // 2. 已有段 + 空洞段一起参与迁移
        ValueArray<Segment> source;

        for(uint32_t i=0;i<state.seg_count;++i)
            source.Add(segments[state.seg_begin+i]);

        for(int g=0;g<gaps_begin.GetCount();++g)
        {
            bool has_writer = false;
            bool has_reader = false;
            ApplyInitialToSegment(state.initial.stage,state.initial.access,has_writer,has_reader);

            Segment created;
            created.offset = gaps_begin[g];
            created.size   = gaps_end[g] - gaps_begin[g];
            created.layout = VK_IMAGE_LAYOUT_UNDEFINED;
            created.writer_stage  = has_writer ? state.initial.stage : VK_PIPELINE_STAGE_2_NONE;
            created.writer_access = has_writer ? state.initial.access : VK_ACCESS_2_NONE;
            created.writer_use    = 0xFFFFFFFFu;
            created.reader_stage  = has_reader ? state.initial.stage : VK_PIPELINE_STAGE_2_NONE;
            created.reader_access = has_reader ? state.initial.access : VK_ACCESS_2_NONE;
            created.last_pass     = 0xFFFFFFFFu;
            source.Add(created);
        }

        ValueArray<Segment> next;

        for(int i=0;i<source.GetCount();++i)
        {
            const Segment seg = source[i];

            const uint64_t s_begin = seg.offset;
            const uint64_t s_end   = seg.offset + seg.size;
            const uint64_t o_begin = MaxU64(s_begin,use_begin);
            const uint64_t o_end   = MinU64(s_end,use_end);

            if(o_begin >= o_end)
            {
                next.Add(seg);
                continue;
            }

            if(s_begin < o_begin)
            {
                Segment keep = seg;
                keep.size = o_begin - s_begin;
                next.Add(keep);
            }

            if(o_end < s_end)
            {
                Segment keep = seg;
                keep.offset = o_end;
                keep.size   = s_end - o_end;
                next.Add(keep);
            }

            Segment overlap = seg;
            overlap.offset = o_begin;
            overlap.size   = o_end - o_begin;

            // R1：discard 不再抹除执行前沿——WAR/WAW 仍须针对已知重叠前驱生成。
            // Emit 端按 discard 仅清除读者可见性，保留前序写者的 WAW 内存依赖。

            const bool reads  = Reads(use.intent);
            const bool writes = Writes(use.intent);

            uint32_t reason = kSyncPlanReasonNone;

            if(reads && overlap.writer_stage != VK_PIPELINE_STAGE_2_NONE)
                reason |= kSyncPlanReasonRAW;
            if(writes && overlap.reader_stage != VK_PIPELINE_STAGE_2_NONE)
                reason |= kSyncPlanReasonWAR;
            if(writes && overlap.writer_stage != VK_PIPELINE_STAGE_2_NONE)
                reason |= kSyncPlanReasonWAW;

            if(reason != kSyncPlanReasonNone)
                EmitBufferBarrier(use_index,use,desc,overlap,reason);

            if(writes)
            {
                overlap.writer_stage  = use.stage;
                overlap.writer_access = use.access;
                overlap.writer_use    = use_index;
                overlap.reader_stage  = VK_PIPELINE_STAGE_2_NONE;
                overlap.reader_access = VK_ACCESS_2_NONE;
            }
            else
            {
                overlap.reader_stage  |= use.stage;
                overlap.reader_access |= use.access;
            }

            overlap.last_pass = use.pass_index;

            next.Add(overlap);
        }

        if(static_cast<uint32_t>(next.GetCount()) > kMaxRangeSegmentsPerResource)
        {
            state.disabled = true;
            state.seg_count = 0;
            DropBarriersFor(use.resource);
            return SyncPlanStatus::RangeFragmented;
        }

        ReplaceSegments(state,next);
        return SyncPlanStatus::Ok;
    }

    void SyncPlanBuilder::EmitImageBarrier(const uint32_t use_index,
                                           const SyncResourceUse &use,
                                           const SyncResourceDesc &desc,
                                           Segment &segment,
                                           const uint32_t reason)
    {
        const bool writes        = Writes(use.intent);
        const bool layout_change = segment.layout != use.layout;

        VkPipelineStageFlags2 src_stage  = segment.writer_stage;
        VkAccessFlags2        src_access = segment.writer_access;

        if(writes || layout_change)
        {
            src_stage  |= segment.reader_stage;
            src_access |= segment.reader_access;
        }

        // R1（修正）：discard 仅否定“保留旧内容供读取”，并不免除同步：
        //   WAR（前序读）只需执行顺序，读者可见性可清除；
        //   WAW（前序写）仍需内存可用操作，防止前序写入延迟落盘覆盖本次写入
        //     （Vulkan sync2：即便从 UNDEFINED 丢弃旧内容，WAW 的 srcAccessMask 仍须含前序写）。
        // 故保留前序 writer 的 access、仅去除 reader 可见性；srcStageMask 始终保留执行前沿。
        if(use.discard)
            src_access = segment.writer_access;

        VkImageMemoryBarrier2 barrier{};
        barrier.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        barrier.srcStageMask        = src_stage;
        barrier.srcAccessMask       = src_access;
        barrier.dstStageMask        = use.stage;
        barrier.dstAccessMask       = use.access;
        barrier.oldLayout           = segment.layout;
        barrier.newLayout           = use.layout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image               = reinterpret_cast<VkImage>(static_cast<uintptr_t>(desc.native));
        barrier.subresourceRange.aspectMask     = segment.aspect;
        barrier.subresourceRange.baseMipLevel   = segment.base_mip;
        barrier.subresourceRange.levelCount     = segment.level_count;
        barrier.subresourceRange.baseArrayLayer = segment.base_layer;
        barrier.subresourceRange.layerCount     = segment.layer_count;

        SyncPlanBarrier planned;
        planned.producer_use = segment.writer_use;
        planned.consumer_use = use_index;
        planned.reason       = reason;
        if(Conservative(src_stage,src_access))
            planned.reason |= kSyncPlanReasonConservative;
        planned.resource = use.resource;
        planned.is_image = true;
        planned.range    = barrier.subresourceRange;
        planned.image    = barrier;

        barriers.Add(planned);
    }

    void SyncPlanBuilder::EmitBufferBarrier(const uint32_t use_index,
                                            const SyncResourceUse &use,
                                            const SyncResourceDesc &desc,
                                            Segment &segment,
                                            const uint32_t reason)
    {
        const bool writes = Writes(use.intent);

        VkPipelineStageFlags2 src_stage  = segment.writer_stage;
        VkAccessFlags2        src_access = segment.writer_access;

        if(writes)
        {
            src_stage  |= segment.reader_stage;
            src_access |= segment.reader_access;
        }

        // R1（修正）：discard 保留前序写者的 WAW 内存依赖，仅去除读者可见性（见 EmitImageBarrier）。
        if(use.discard)
            src_access = segment.writer_access;

        VkBufferMemoryBarrier2 barrier{};
        barrier.sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
        barrier.srcStageMask        = src_stage;
        barrier.srcAccessMask       = src_access;
        barrier.dstStageMask        = use.stage;
        barrier.dstAccessMask       = use.access;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.buffer              = reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(desc.native));
        barrier.offset              = segment.offset;
        barrier.size                = segment.size;

        SyncPlanBarrier planned;
        planned.producer_use = segment.writer_use;
        planned.consumer_use = use_index;
        planned.reason       = reason;
        if(Conservative(src_stage,src_access))
            planned.reason |= kSyncPlanReasonConservative;
        planned.resource = use.resource;
        planned.is_image = false;
        planned.buffer   = barrier;

        barriers.Add(planned);
    }

    void SyncPlanBuilder::DropBarriersFor(const SyncResourceHandle handle)
    {
        ValueArray<SyncPlanBarrier> kept;

        for(int i=0;i<barriers.GetCount();++i)
        {
            const SyncPlanBarrier &barrier = barriers[i];

            if(barrier.resource.index == handle.index)
                continue;

            kept.Add(barrier);
        }

        barriers.Clear();

        for(int i=0;i<kept.GetCount();++i)
            barriers.Add(kept[i]);
    }

    SyncPlanStatus SyncPlanBuilder::Build()
    {
        barriers.Clear();
        failures.Clear();
        segments.Clear();

        for(int i=0;i<states.GetCount();++i)
        {
            states[i].seg_begin = 0;
            states[i].seg_count = 0;
            states[i].disabled  = false;
        }

        SyncPlanStatus first = SyncPlanStatus::Ok;

        for(uint32_t i=0;i<static_cast<uint32_t>(uses.GetCount());++i)
        {
            const SyncResourceUse &use = uses[i];

            const SyncResourceDesc *desc = registry ? registry->Get(use.resource) : nullptr;

            SyncPlanStatus status = SyncPlanStatus::Ok;
            uint32_t detail = 0;

            if(!desc)
            {
                status = SyncPlanStatus::StaleHandle;
            }
            else
            {
                status = ValidateUse(i,use,*desc,detail);

                if(status == SyncPlanStatus::Ok)
                    status = ApplyUse(i,use,*desc);
            }

            if(status != SyncPlanStatus::Ok)
            {
                SyncPlanFailure failure;
                failure.use_index = i;
                failure.status    = status;
                failure.detail    = detail;
                failures.Add(failure);

                if(first == SyncPlanStatus::Ok)
                    first = status;
            }

            if(static_cast<uint32_t>(barriers.GetCount()) >= kMaxSyncPlanBarriers)
            {
                SyncPlanFailure failure;
                failure.use_index = i;
                failure.status    = SyncPlanStatus::TooManyBarriers;
                failure.detail    = 0;
                failures.Add(failure);

                if(first == SyncPlanStatus::Ok)
                    first = SyncPlanStatus::TooManyBarriers;

                break;
            }
        }

        return first;
    }

    uint32_t SyncPlanBuilder::GetSegmentCount(const SyncResourceHandle handle) const
    {
        if(handle.index >= static_cast<uint32_t>(states.GetCount()))
            return 0;

        const ResourceState &state = states[handle.index];

        if(state.handle != handle)
            return 0;

        return state.seg_count;
    }

    void SyncPlanBuilder::Reset()
    {
        uses.Clear();
        states.Clear();
        segments.Clear();
        barriers.Clear();
        failures.Clear();
    }
}//namespace hgl::render::vulkan
