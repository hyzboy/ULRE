#pragma once

#include <hgl/graph/module/GraphModule.h>
#include <hgl/vk/VKSampler.h>
#include <hgl/type/ObjectManager.h>

namespace hgl::graph{

using SamplerID = int;

GRAPH_MODULE_CLASS(SamplerManager)
{
private:
    AutoIdObjectManager<SamplerID, Sampler> rm_samplers; ///<采样器合集

    SamplerManager(GraphicsContext *);
    ~SamplerManager() = default;

    friend class GraphModuleManager;

public:
    SamplerID Add(Sampler *s) { return rm_samplers.Add(s); }
    Sampler *Get(const SamplerID &id) { return rm_samplers.Get(id); }

    /// 归还一次引用；引用计数归零即销毁并从注册表摘除。
    ///
    /// 保留计数语义（在飞持有者仍持引用时不会提前销毁），但**必须**在归零时
    /// 真正删除：此前的 `Release(s)` 走 `zero_clear=false` 分支，只减计数不删除，
    /// 采样器会一直留在表里被 `Get(id)` 重新解析——已交还的实例被复活，
    /// 且直到模块 `Release()` 才释放（等于永久泄漏一个 VkSampler）。
    void Release(Sampler *s)
    {
        if (!s)
            return;

        SamplerID id = -1;

        if (!rm_samplers.GetKeyByValue(s, &id, nullptr, false))
            return;

        rm_samplers.Release(id, true);
    }

    void Release() override
    {
        if (rm_samplers.GetCount() > 0)
            rm_samplers.Clear();
    }

    Sampler *CreateSampler(VkSamplerCreateInfo *sci = nullptr);
};

}//namespace hgl::graph
