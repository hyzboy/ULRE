#pragma once

/**
 * BufferLifecycleAccess —— GPU 缓冲销毁入口的**引擎内部**适配层。
 *
 * `BufferOwner` / `Buffer` / `IndexBuffer` / `VertexAttribBuffer` /
 * `IndirectCommandBuffer<T>` / `GPUBuffer` / `StagedBuffer` / `ReBarBuffer`
 * 的析构函数已收为 `protected`：业务层不能再 `delete` 一个受管缓冲。
 *
 * 引擎内部仍有三类合法销毁点：
 *   · 工厂失败回滚（`Device::AdmitBufferPayload`、上传队列取消）；
 *   · 未进 `BufferManager` 的 staging / readback 缓冲（由创建方独占回收）；
 *   · 关闭期已证明静默的整表拆除。
 *
 * 这些点统一经本结构体访问：
 *   · 生产代码只允许引擎内部包含；
 *   · `example/**` 与 `src/Tools` 运行期宿主禁止包含 —— 由
 *     `scripts/ci/scan-example-lifecycle.ps1` 的 `buffer_internal_header_include` 规则强制。
 *
 * 注意：本入口只解决**访问控制**，不替代退休仲裁。受管缓冲的释放路径仍是
 * `BufferManager` 的句柄退休入口；这里只服务于「从未进入托管表」的独占载荷。
 */

#include <hgl/render/vulkan/buffer/BufferOwner.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    struct BufferLifecycleAccess
    {
        template<typename T>
        static void Destroy(T *payload)
        {
            delete payload;
        }

        /// 供 placement-new 存储（如测试 slab）显式析构基类子对象。
        static void DestroyPlacement(BufferOwner *payload)
        {
            if (payload)
                payload->~BufferOwner();
        }
    };

    /**
     * 引擎内部的独占缓冲 RAII（替代 `AutoDelete<Buffer>`）。
     *
     * 只用于「从未进入 BufferManager、由创建方独占」的 staging / readback /
     * 内部池载荷；受管缓冲的释放仍走句柄退休入口。
     */
    template<typename T = BufferOwner>
    class BufferAutoDelete
    {
        T *payload = nullptr;

    public:

        BufferAutoDelete() = default;
        explicit BufferAutoDelete(T *p) : payload(p) {}
        ~BufferAutoDelete() { BufferLifecycleAccess::Destroy(payload); }

        BufferAutoDelete(const BufferAutoDelete &) = delete;
        BufferAutoDelete &operator=(const BufferAutoDelete &) = delete;

        void operator=(T *p)
        {
            if (payload)
                BufferLifecycleAccess::Destroy(payload);
            payload = p;
        }

        T *operator->() const { return payload; }
        operator T *() { return payload; }
        operator const T *() const { return payload; }
        const bool operator!() const { return !payload; }

        T *Finish()
        {
            T *result = payload;
            payload = nullptr;
            return result;
        }
    };
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
