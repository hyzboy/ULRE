#include<hgl/log/LogModules.h>
#include<hgl/vk/VKSubmissionFaults.h>

#include<hgl/debug/DebugChannel.h>
#include<hgl/vk/VkContractAliases.h>

namespace hgl::vk{

namespace{

    hgl::atom<uint32_t> fault_mask{0u};
    hgl::atom<uint32_t> fault_shots[kSubmissionFaultBitCount]={};
    hgl::atom<uint32_t> fault_hits[kSubmissionFaultBitCount]={};
    hgl::atom<bool>     fault_config_valid{true};
    hgl::atom<bool>     fault_env_applied{false};

    struct FaultNameEntry
    {
        const char *name;
        uint32_t    bit;
    };

    const FaultNameEntry kFaultNames[]=
    {
        {"reserve-oom",         kSubmissionFaultReserveOOM},
        {"ring-full",           kSubmissionFaultRingFull},
        {"submit-fail",         kSubmissionFaultSubmitDriverFail},
        {"submit-unknown",      kSubmissionFaultSubmitUnknown},
        {"present-out-of-date", kSubmissionFaultPresentOutOfDate},
        {"present-fail",        kSubmissionFaultPresentFail},
        {"reset-fail",          kSubmissionFaultResetFail},
        {"quiesce-device-lost", kSubmissionFaultQuiesceDeviceLost},
        {"none",                0u},
    };

    constexpr int kFaultNameCount=sizeof(kFaultNames)/sizeof(kFaultNames[0]);

    bool IsSeparator(const char c)
    {
        return c==','||c=='|'||c==' '||c=='\t';
    }

}//anonymous namespace

int SubmissionFaults::BitIndex(const uint32_t bit)
{
    if(bit==0u||(bit&(bit-1u))!=0u)
        return -1;                      // 必须是单个位

    for(int i=0;i<kSubmissionFaultBitCount;++i)
    {
        if(bit==(1u<<i))
            return (bit&kSubmissionFaultKnownMask)!=0u?i:-1;
    }

    return -1;
}

void SubmissionFaults::Arm(const uint32_t mask,const uint32_t shots)
{
    const uint32_t known=mask&kSubmissionFaultKnownMask;
    const uint32_t budget=(shots==0u)?kSubmissionFaultUnlimitedShots:shots;

    for(int i=0;i<kSubmissionFaultBitCount;++i)
    {
        const uint32_t bit=1u<<i;

        fault_hits[i].store(0u,std::memory_order_relaxed);

        if((known&bit)!=0u)
            fault_shots[i].store(budget,std::memory_order_relaxed);
        else
            fault_shots[i].store(0u,std::memory_order_relaxed);
    }

    fault_mask.store(known,std::memory_order_release);
}

void SubmissionFaults::Clear()
{
    fault_mask.store(0u,std::memory_order_release);

    for(int i=0;i<kSubmissionFaultBitCount;++i)
    {
        fault_shots[i].store(0u,std::memory_order_relaxed);
        fault_hits[i].store(0u,std::memory_order_relaxed);
    }
}

uint32_t SubmissionFaults::Mask()
{
    return fault_mask.load(std::memory_order_acquire);
}

bool SubmissionFaults::Consume(const uint32_t bit)
{
    // 默认路径：一次 relaxed 读即返回，不触碰 shots/hits。
    if((fault_mask.load(std::memory_order_relaxed)&bit)==0u)
        return false;

    const int idx=BitIndex(bit);
    if(idx<0)
        return false;

    uint32_t remaining=fault_shots[idx].load(std::memory_order_relaxed);

    while(remaining!=kSubmissionFaultUnlimitedShots)
    {
        if(remaining==0u)
            return false;               // 次数耗尽：此后必须走健康路径

        if(fault_shots[idx].compare_exchange_weak(remaining,remaining-1u,
                                                  std::memory_order_acq_rel,
                                                  std::memory_order_relaxed))
            break;
    }

    fault_hits[idx].fetch_add(1u,std::memory_order_relaxed);
    return true;
}

uint32_t SubmissionFaults::Hits(const uint32_t bit)
{
    const int idx=BitIndex(bit);
    if(idx<0)
        return 0u;

    return fault_hits[idx].load(std::memory_order_relaxed);
}

uint32_t SubmissionFaults::TotalHits()
{
    uint32_t total=0u;

    for(int i=0;i<kSubmissionFaultBitCount;++i)
        total+=fault_hits[i].load(std::memory_order_relaxed);

    return total;
}

const char * SubmissionFaults::FaultName(const uint32_t bit)
{
    for(int i=0;i<kFaultNameCount;++i)
    {
        if(kFaultNames[i].bit==bit&&bit!=0u)
            return kFaultNames[i].name;
    }

    return "unknown";
}

bool SubmissionFaults::ParseFaultName(const AnsiString &name,uint32_t &out_bit)
{
    out_bit=0u;

    for(int i=0;i<kFaultNameCount;++i)
    {
        if(name==kFaultNames[i].name)
        {
            out_bit=kFaultNames[i].bit;
            return true;
        }
    }

    return false;
}

bool SubmissionFaults::ParseFaultList(const AnsiString &list,uint32_t &out_mask)
{
    out_mask=0u;

    // 空列表（AnsiString 为空时 c_str() 返回 nullptr）⇒ 合法且掩码 0，
    // 与 InitFromEnvironment 对「未配置」的处理一致；只有**非法名字**才拒绝。
    const char *cursor=list.c_str();
    if(!cursor)
        return true;

    while(*cursor!='\0')
    {
        while(IsSeparator(*cursor))
            ++cursor;

        const char *begin=cursor;
        while(*cursor!='\0'&&!IsSeparator(*cursor))
            ++cursor;

        if(cursor==begin)
            continue;

        const AnsiString name(begin,static_cast<int>(cursor-begin));
        uint32_t bit=0u;

        if(!ParseFaultName(name,bit))
        {
            out_mask=0u;
            return false;
        }

        out_mask|=bit;
    }

    return true;
}

bool SubmissionFaults::ConfigValid()
{
    return fault_config_valid.load(std::memory_order_acquire);
}

void SubmissionFaults::InitFromEnvironment()
{
    bool expected=false;
    if(!fault_env_applied.compare_exchange_strong(expected,true,
                                                  std::memory_order_acq_rel,
                                                  std::memory_order_relaxed))
        return;                         // 幂等：只应用一次

    const AnsiString env=hgl::debug::ConfigString("vksync","submit_faults","ULRE_SUBMIT_FAULTS","");
    if(env.IsEmpty())
        return;                         // 未配置 ⇒ 不动掩码（保留台架手工 Arm）

    const char *cursor=env.c_str();
    uint32_t armed=0u;

    while(*cursor!='\0')
    {
        while(IsSeparator(*cursor))
            ++cursor;

        const char *begin=cursor;
        while(*cursor!='\0'&&!IsSeparator(*cursor))
            ++cursor;

        if(cursor==begin)
            continue;

        // token 形如 name 或 name:shots
        const char *colon=begin;
        while(colon<cursor&&*colon!=':')
            ++colon;

        const AnsiString name(begin,static_cast<int>(colon-begin));
        uint32_t bit=0u;

        if(!ParseFaultName(name,bit))
        {
            fault_config_valid.store(false,std::memory_order_release);
            fault_mask.store(0u,std::memory_order_release);
            MLogError(Vulkan, u8"[SUBMIT-FAULT] 非法 submit_faults='%s'（期望 "
                      u8"reserve-oom|ring-full|submit-fail|submit-unknown|"
                      u8"present-out-of-date|present-fail|reset-fail|none，可带 :次数）",
                      env.c_str());
            return;
        }

        uint32_t shots=0u;
        if(colon<cursor)
        {
            const AnsiString count(colon+1,static_cast<int>(cursor-colon-1));
            if(!count.ToUint(shots))
            {
                fault_config_valid.store(false,std::memory_order_release);
                fault_mask.store(0u,std::memory_order_release);
                MLogError(Vulkan, u8"[SUBMIT-FAULT] 非法注入次数 submit_faults='%s'",env.c_str());
                return;
            }
        }

        if(bit!=0u)
        {
            Arm(bit,shots);
            armed|=bit;
        }
    }

    MLogInfo(Vulkan, u8"[SUBMIT-FAULT] submit_faults='%s' -> mask=0x%X",env.c_str(),armed);
}

}//namespace hgl::vk