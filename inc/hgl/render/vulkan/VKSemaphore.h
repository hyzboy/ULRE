#ifndef HGL_GRAPH_VULKAN_SEMAPHORE_INCLUDE
#define HGL_GRAPH_VULKAN_SEMAPHORE_INCLUDE

#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/VkContractAliases.h>
namespace hgl::render::vulkan{

/// 信号量类型。二进制信号量（WSI 的 acquire/present）value 恒 0；
/// timeline 信号量用 value 表达时点，允许跨帧、多等待方、重复信号（A1/A7 的车道排序）。
enum class SemaphoreType : uint8
{
    Binary   = 0,
    Timeline = 1,
};

class Semaphore
{
    VkDevice device;
    VkSemaphore sem;

    SemaphoreType   type;
    uint64_t        value;      ///< timeline：最近一次**提交成功**的信号值；binary：恒 0

private:

    friend class Device;

    Semaphore(VkDevice d,VkSemaphore s,SemaphoreType t=SemaphoreType::Binary,const uint64_t v=0)
    {
        device=d;
        sem=s;
        type=t;
        value=v;
    }

public:

    ~Semaphore();

    operator VkSemaphore(){return sem;}

    operator const VkSemaphore *()const{return &sem;}

    SemaphoreType GetType()     const{return type;}
    bool          IsTimeline()  const{return type==SemaphoreType::Timeline;}

    /// 最近一次**提交成功**的信号值（二进制恒 0）。等待方只应读它。
    uint64_t      GetValue()    const{return value;}

    /**
     * 预览下一次提交将 signal 的值，**不推进任何状态**（提交前调用）。
     *
     * 取号与发布必须分离：若提交前就推进 value，一次被硬阻塞/确定性未提交的调用
     * 会留下一个**永远不会被 signal 的等待值**，等待方（timeline 为 ≥ 语义）永久
     * pending —— 表现为挂死而非崩溃，且 vkQueueSubmit 返回 VK_SUCCESS、无 validation
     * 报错，极难定位。故本类不提供任何「会写状态的取号器」。
     */
    uint64_t      PeekNextValue() const{return value+1;}

    /// 仅在 queue submit **成功后**落地本次信号值（本类唯一的 value mutator）。
    void          CommitSignalValue(const uint64_t v){value=v;}

    /**
     * 读取 timeline 信号量的当前值（交给驱动判定，不用本对象缓存的值）。
     *
     * 为什么不能只读 `GetValue()`：那是「本进程最近一次**提交成功**时记下的值」，
     * 回答「我发出了什么」，不回答「GPU 已经到哪」。退休前置必须问后者。
     *
     * 二进制信号量没有可查询的计数（Vulkan 不提供），返回 `VK_ERROR_FEATURE_NOT_PRESENT`，
     * 调用方据此必须要求**外部完成证明**，不得当成「已收敛」。
     */
    VkResult GetCounterValue(uint64_t &out) const
    {
        out = 0;
        if(type!=SemaphoreType::Timeline)
            return VK_ERROR_FEATURE_NOT_PRESENT;

        return vkGetSemaphoreCounterValue(device,sem,&out);
    }
};//class Semaphore
}//namespace hgl::render::vulkan
#endif//HGL_GRAPH_VULKAN_SEMAPHORE_INCLUDE
