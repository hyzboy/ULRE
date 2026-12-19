#pragma once

#include <hgl/scene/SceneIncludes.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>

namespace hgl::scene
{
    /// 普通数组的逐层状态，由 TextureManager 的生产数组操作唯一写入。
    /// 独立 CPU TextureArrayLoadManager 已移除：它没有任务凭据、材质引用
    /// 或共享图像所有权，不能代表真实 GPU 生命周期。
    enum class TextureArrayLayerState : uint8
    {
        Queued = 0,
        Reading,
        UploadPending,
        GpuPending,
        Ready,
        Failed,
        Cancelled,
    };
}
