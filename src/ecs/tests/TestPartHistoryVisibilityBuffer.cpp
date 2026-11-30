#include <hgl/ecs/support/cull/PartHistoryVisibilityBuffer.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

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
            && offsetof(PartHistoryVisibilityHeader,overflow_words_per_entity)==24u,
              "GPU history header fields must retain their byte layout")
     || !Check(PartHistoryVisibilityLayout::Calculate(4096u,16384u,layout),
              "standard entity and template-part capacities must produce a layout")
     || !Check(layout.fast_word_count==8192u
            && layout.overflow_words_per_entity==512u
            && layout.overflow_word_count==2097152u
            && layout.fast_words_offset==32u
            && layout.overflow_words_offset==32800u
            && layout.generation_offset==8421408u
            && layout.total_bytes==8437792u,
               "per-entity fast/overflow bits and generations must have aligned non-overlapping ranges")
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
               "reused entity slots must not inherit history from another generation"))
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

    GLogInfo("[TestPartHistoryVisibilityBuffer] layout, generation, and ping-pong state contracts passed");
    return 0;
}
