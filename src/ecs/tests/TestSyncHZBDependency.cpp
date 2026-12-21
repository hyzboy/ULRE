#include<hgl/render/vulkan/SyncPlan.h>
#include<hgl/log/Log.h>
using namespace hgl::render;

namespace
{
    using namespace hgl::scene;
using namespace hgl::render::vulkan;

    constexpr VkPipelineStageFlags2 kCompute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    constexpr VkAccessFlags2 kShaderWrite = VK_ACCESS_2_SHADER_WRITE_BIT;
    constexpr VkAccessFlags2 kShaderRead  = VK_ACCESS_2_SHADER_READ_BIT;

    bool Check(const bool condition,const char *message)
    {
        if(condition)
            return true;

        GLogError("[TestSyncHZBDependency] %s",message);
        return false;
    }

    SyncResourceUse HzbUse(const SyncResourceHandle hzb,
                           const uint32_t pass,
                           const SyncAccessIntent intent,
                           const uint64_t offset,
                           const uint64_t size,
                           const bool discard)
    {
        SyncResourceUse use;
        use.resource      = hzb;
        use.pass_index    = pass;
        use.intent        = intent;
        use.stage         = kCompute;
        use.access        = intent==SyncAccessIntent::Read ? kShaderRead : kShaderWrite;
        use.buffer_offset = offset;
        use.buffer_size   = size;
        use.discard       = discard;
        return use;
    }

    struct Rig
    {
        SyncResourceRegistry registry;
        SyncPlanBuilder      planner;

        Rig() { planner.SetRegistry(&registry); }

        Rig(const Rig &) = delete;
        Rig &operator=(const Rig &) = delete;

        SyncResourceHandle Hzb(const uint64_t bytes = 4096)
        {
            return registry.RegisterBuffer(0xA000,bytes);
        }
    };
}//namespace

int main()
{
    using namespace hgl::scene;
using namespace hgl::render::vulkan;

    // ── 1. 首帧：整链重写，discard ⇒ 无历史前驱，不发屏障 ────────────────
    {
        Rig r;
        const SyncResourceHandle hzb = r.Hzb();

        // R1：discard 不再绕过来源校验——真新建须声明"无历史"初态。
        r.planner.SetInitialBufferState(hzb,VK_PIPELINE_STAGE_2_NONE,VK_ACCESS_2_NONE);

        r.planner.AddUse(HzbUse(hzb,2,SyncAccessIntent::Write,0,0,true));

        if(!Check(r.planner.Build()==SyncPlanStatus::Ok,"first build must plan"))
            return 1;
        // discard 的整 buffer 写在空 buffer 上没有前驱，因此不发任何屏障。
        if(!Check(r.planner.GetBarriers().GetCount()==0,
                  "a discard build on a fresh buffer waits on nothing"))
            return 2;
    }

    // ── 2. 同帧：HZBearly 写 → MainLateCull 读 ⇒ RAW COMPUTE→COMPUTE ─────
    {
        Rig r;
        const SyncResourceHandle hzb = r.Hzb();

        r.planner.SetInitialBufferState(hzb,VK_PIPELINE_STAGE_2_NONE,VK_ACCESS_2_NONE);
        r.planner.AddUse(HzbUse(hzb,2,SyncAccessIntent::Write,0,0,true));
        r.planner.AddUse(HzbUse(hzb,4,SyncAccessIntent::Read,0,0,false));

        if(!Check(r.planner.Build()==SyncPlanStatus::Ok,"same-frame pair must plan"))
            return 6;

        const hgl::ValueArray<SyncPlanBarrier> &bs = r.planner.GetBarriers();
        if(!Check(bs.GetCount()==1,"discard write emits nothing; the read emits RAW"))
            return 7;

        const SyncPlanBarrier &raw = bs[0];
        if(!Check((raw.reason&kSyncPlanReasonRAW)!=0,"same-frame edge must be RAW"))
            return 8;
        if(!Check(raw.buffer.srcStageMask==kCompute
               && raw.buffer.srcAccessMask==kShaderWrite,
                  "RAW must source from the HZB write"))
            return 9;
        if(!Check(raw.buffer.dstStageMask==kCompute
               && raw.buffer.dstAccessMask==kShaderRead,
                  "RAW must target the cull read"))
            return 10;
        if(!Check(raw.buffer.offset==0 && raw.buffer.size==4096,
                  "RAW must cover the whole HZB buffer"))
            return 11;
    }

    // ── 3. 跨帧：上帧 HZBFinal 写 → 本帧 MainEarlyCull 读 ⇒ RAW ──────────
    //    与 SetupScheduledCull 的读声明 + 帧末收尾回写组合出的形状一致。
    {
        Rig r;
        const SyncResourceHandle hzb = r.Hzb();

        // 帧末回写：上帧以 compute 写结束。
        r.planner.SetInitialBufferState(hzb,kCompute,kShaderWrite);

        // 本帧顺序：早剔除读 → 早构建写（非 discard，需等读者）→ 晚剔除读
        r.planner.AddUse(HzbUse(hzb,0,SyncAccessIntent::Read,0,0,false));
        r.planner.AddUse(HzbUse(hzb,2,SyncAccessIntent::Write,0,0,false));
        r.planner.AddUse(HzbUse(hzb,4,SyncAccessIntent::Read,0,0,false));

        if(!Check(r.planner.Build()==SyncPlanStatus::Ok,"cross-frame sequence must plan"))
            return 12;

        const hgl::ValueArray<SyncPlanBarrier> &bs = r.planner.GetBarriers();
        if(!Check(bs.GetCount()==3,"RAW, WAR, RAW"))
            return 13;

        if(!Check((bs[0].reason&kSyncPlanReasonRAW)!=0,"cross-frame read must be RAW"))
            return 14;
        if(!Check(bs[0].buffer.srcAccessMask==kShaderWrite
               && bs[0].buffer.dstAccessMask==kShaderRead,
                  "cross-frame RAW must carry read visibility"))
            return 15;

        if(!Check((bs[1].reason&kSyncPlanReasonWAR)!=0,
                  "the new build must wait for this frame's reader (WAR)"))
            return 16;
        if(!Check((bs[1].buffer.srcStageMask&kCompute)!=0,
                  "WAR must source from the compute reader"))
            return 17;

        if(!Check((bs[2].reason&kSyncPlanReasonRAW)!=0
               && (bs[2].reason&kSyncPlanReasonWAW)==0,
                  "late cull must be RAW against the fresh build, not WAW"))
            return 18;
    }

    // ── 4. 逐 mip 内层依赖不得被 pass 间边吞并 ─────────────────────────
    //    规划器只表达整 buffer 的 pass 间边；逐 mip 由录制内的具名 barrier 保留。
    //    R1 后 discard 保留初态写前沿：本例共两条 pass 间边（discard WAW + RAW），
    //    每条都覆盖整 buffer，证明声明未被按 mip 拆碎。
    {
        Rig r;
        const SyncResourceHandle hzb = r.Hzb();

        r.planner.SetInitialBufferState(hzb,kCompute,kShaderWrite);
        r.planner.AddUse(HzbUse(hzb,2,SyncAccessIntent::Write,0,0,true));
        r.planner.AddUse(HzbUse(hzb,4,SyncAccessIntent::Read,0,0,false));

        if(!Check(r.planner.Build()==SyncPlanStatus::Ok,"whole-buffer plan must build"))
            return 19;
        if(!Check(r.planner.GetBarriers().GetCount()==2,
                  "R1: discard keeps the prior writer (WAW) and the pass-edge RAW follows"))
            return 20;
        if(!Check(r.planner.GetBarriers()[1].buffer.size==4096,
                  "the pass edge covers the whole buffer, not a single mip"))
            return 21;
    }

    // ── 5. 读者之间不发 WAR/WAW；每个读者各自取写者可见性（不继承） ────
    {
        Rig r;
        const SyncResourceHandle hzb = r.Hzb();

        r.planner.SetInitialBufferState(hzb,kCompute,kShaderWrite);
        r.planner.AddUse(HzbUse(hzb,0,SyncAccessIntent::Read,0,0,false));
        r.planner.AddUse(HzbUse(hzb,4,SyncAccessIntent::Read,0,0,false));

        if(!Check(r.planner.Build()==SyncPlanStatus::Ok,"two readers must plan"))
            return 22;

        const hgl::ValueArray<SyncPlanBarrier> &bs = r.planner.GetBarriers();
        if(!Check(bs.GetCount()==2,"each reader takes its own RAW from the writer"))
            return 23;

        for(int i=0;i<bs.GetCount();++i)
        {
            if(!Check((bs[i].reason&kSyncPlanReasonRAW)!=0
                   && (bs[i].reason&(kSyncPlanReasonWAR|kSyncPlanReasonWAW))==0,
                      "reader-to-reader edges must not appear as WAR/WAW"))
                return 24;
        }
    }

    // ── 6. 部分区间：只在重叠处产生依赖 ─────────────────────────────────
    {
        Rig r;
        const SyncResourceHandle hzb = r.Hzb(4096);

        // 初态无写者/读者：只考察两个区间是否相互序列化。
        r.planner.SetInitialBufferState(hzb,VK_PIPELINE_STAGE_2_NONE,VK_ACCESS_2_NONE);
        r.planner.AddUse(HzbUse(hzb,0,SyncAccessIntent::Read,0,512,false));
        r.planner.AddUse(HzbUse(hzb,2,SyncAccessIntent::Write,1024,512,true));

        if(!Check(r.planner.Build()==SyncPlanStatus::Ok,"disjoint ranges must plan"))
            return 25;
        if(!Check(r.planner.GetBarriers().GetCount()==0,
                  "non-overlapping HZB ranges must not serialize"))
            return 26;
    }

    GLogInfo("[TestSyncHZBDependency] PASS");
    return 0;
}
