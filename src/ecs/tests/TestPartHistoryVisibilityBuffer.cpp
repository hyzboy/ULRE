#include <hgl/ecs/support/cull/PartHistoryVisibilityBuffer.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

namespace
{
    bool Check(const bool condition,const char *message)
    {
        if(condition)
            return true;

        GLogError("[TestPartHistoryVisibilityBuffer] %s",message);
        return false;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestPartHistoryVisibilityBuffer"));

    using hgl::ecs::PartHistoryFrameState;
    using hgl::ecs::PartHistoryVisibilityHeader;
    using hgl::ecs::PartHistoryVisibilityBuffer;
    using hgl::ecs::PartHistoryVisibilityLayout;

    PartHistoryVisibilityLayout layout;
    if(!Check(sizeof(PartHistoryVisibilityHeader)==32u
            && offsetof(PartHistoryVisibilityHeader,entity_capacity)==0u
            && offsetof(PartHistoryVisibilityHeader,overflow_words_offset)==12u
            && offsetof(PartHistoryVisibilityHeader,generation_offset)==16u
            && offsetof(PartHistoryVisibilityHeader,overflow_words_per_entity)==24u
            && offsetof(PartHistoryVisibilityHeader,part_epoch_offset)==28u,
              "GPU history header fields must retain their byte layout")
     || !Check(PartHistoryVisibilityLayout::Calculate(4096u,16384u,layout),
              "standard entity and template-part capacities must produce a layout")
     || !Check(layout.fast_word_count==8192u
            && layout.overflow_words_per_entity==512u
            && layout.overflow_word_count==2097152u
            && layout.fast_words_offset==32u
            && layout.overflow_words_offset==32800u
            && layout.generation_offset==8421408u
            && layout.part_epoch_offset==8437792u
            && layout.total_bytes==8454176u,
               "per-entity fast/overflow bits, generations and epochs must have aligned non-overlapping ranges")
     || !Check(!PartHistoryVisibilityLayout::Calculate(0u,16384u,layout),
               "zero entity capacity must be rejected")
     || !Check(PartHistoryVisibilityBuffer::IsFastPartIndex(63u)
            && !PartHistoryVisibilityBuffer::IsFastPartIndex(64u)
            && PartHistoryVisibilityBuffer::FastWordIndex(5u,63u)==11u
            && PartHistoryVisibilityBuffer::FastBitMask(63u)==0x80000000u,
               "the per-entity 64-part fast path must address both words correctly")
     || !Check(PartHistoryVisibilityBuffer::OverflowWordIndex(7u,99u,512u)==3587u
            && PartHistoryVisibilityBuffer::OverflowBitMask(99u)==(1u<<3u),
               "overflow bits must be isolated by entity and use the stable part-row index")
     || !Check(PartHistoryVisibilityBuffer::GenerationMatches(7u,7u)
            && !PartHistoryVisibilityBuffer::GenerationMatches(7u,8u)
            && !PartHistoryVisibilityBuffer::GenerationMatches(0u,0u),
               "reused entity slots must not inherit history from another generation")
     // rh5-cull-history：epoch 锚定区分"同一实体的模板换代"与"行号被新注册复用"的 ABA。
     // 与 generation 不同，0 在这里是合法的 legacy/无模板上下文值 ⇒ 双侧同 0 必须放行；
     // 任何不等（含旧行 epoch=3、实体槽位复用后模板 epoch=4）都必须判失配。
     || !Check(PartHistoryVisibilityBuffer::PartEpochMatches(0u,0u)
            && PartHistoryVisibilityBuffer::PartEpochMatches(7u,7u)
            && !PartHistoryVisibilityBuffer::PartEpochMatches(7u,8u)
            && !PartHistoryVisibilityBuffer::PartEpochMatches(3u,0u)
            && !PartHistoryVisibilityBuffer::PartEpochMatches(0u,4u),
               "part epochs must match strictly, with zero as a valid legacy epoch value"))
        return 1;

    PartHistoryFrameState state;
    if(!Check(state.read_index==0u && state.GetWriteIndex()==1u && !state.valid,
              "cold history must start invalid with distinct read and write buffers")
     || !Check(!state.Commit(false,true)
            && state.read_index==0u && !state.valid,
               "failed frame submission must not publish the write buffer")
     || !Check(state.Commit(true,false)
            && state.read_index==0u && !state.valid,
               "a submitted frame without produced history must not make it valid")
     || !Check(state.Commit(true,true)
            && state.read_index==1u && state.GetWriteIndex()==0u && state.valid,
               "successful history production must atomically flip the ping-pong index")
     || !Check((state.Invalidate(), !state.valid && state.read_index==1u),
               "invalidation must clear validity without changing buffer ownership"))
        return 1;

    // ── 连续两帧交替：本帧写的块 == 上一帧读的块 ──────────────────────
    // U8 的 CPU 侧形态。帧 N 读 A 写 B；提交后 read=B/write=A；帧 N+1 读 B 写 A。
    // 两次翻转回到原点，且"被写的块"始终是"上一帧被读的块"，这就是 1 帧间隔的
    // WAR 窗口。**这只证明状态机交替正确，不证明 GPU 侧该 WAR 安全**——
    // R1 之后 discard 保留执行前沿：只要上一帧的读被正确记录，规划器会对
    // 已知前序读者发出 WAR（纯执行顺序）；U8 是否安全仍取决于跨帧状态
    // 发布是否与实际 queue submit 对齐（见 R2/R4）。
    {
        PartHistoryFrameState alternating;

        const uint32_t frame0_read = alternating.read_index;
        const uint32_t frame0_write = alternating.GetWriteIndex();
        if(!Check(frame0_read!=frame0_write,
                  "frame 0 must read and write different buffers"))
            return 2;
        if(!Check(alternating.Commit(true,true),
                  "frame 0 history commit must succeed"))
            return 3;

        const uint32_t frame1_read = alternating.read_index;
        const uint32_t frame1_write = alternating.GetWriteIndex();
        if(!Check(frame1_read==frame0_write && frame1_write==frame0_read,
                  "frame 1 must swap read and write onto the frame 0 buffers"))
            return 4;
        if(!Check(alternating.Commit(true,true),
                  "frame 1 history commit must succeed"))
            return 5;

        if(!Check(alternating.read_index==frame0_read
               && alternating.GetWriteIndex()==frame0_write,
                  "two alternating commits must return to the original ownership"))
            return 6;

        // 第三帧再验证一次：写的块 == 上一帧读的块（1 帧 WAR 窗口的具体含义）。
        const uint32_t frame2_write = alternating.GetWriteIndex();
        if(!Check(frame2_write==frame1_read,
                  "each frame must write the buffer the previous frame read"))
            return 7;
    }

    GLogInfo("[TestPartHistoryVisibilityBuffer] layout, generation, and ping-pong state contracts passed");
    return 0;
}
