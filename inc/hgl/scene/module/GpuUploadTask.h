#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/render/vulkan/VK.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <hgl/sync/Atomic.h>
#include <hgl/render/vulkan/VKTexture.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/VKSemaphore.h>
#include <hgl/render/vulkan/VKFence.h>
#include<hgl/render/vulkan/VKFrameSubmission.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{



    enum class UploadPriority : uint8_t
    {
        Immediate = 0,      // 立即/关键路径（主UI、近身必须材质，可同步等待或首选调度）
        High      = 1,      // 高优先级（可视视锥内主贴图、Mip0）
        Normal    = 2,      // 普通优先级（通用材质、次级贴图）
        Low       = 3,      // 低优先级（预加载、远景、环境贴图）
        Count     = 4
    };

    enum class UploadTaskState : uint8_t
    {
        Queued,             // 在队列等待调度
        InFlight,           // 已提交至 GPU 传输或正在直写
        Completed,          // 上传完成，已就绪
        Cancelled,          // 调度前已被取消
        Discarded           // GPU 执行中被撤销，完成后直接丢弃
    };

    enum class UploadBackendType : uint8_t
    {
        Auto,               // 自动判定
        GpuTransferDma,     // 专用 Transfer 队列 DMA 传输
        GpuGraphicsDma      // Graphics 队列 DMA 传输（用于需 Blit 生成 Mipmap 等）
    };

    /**
     * GPU 上传任务的物理传输形态。
     * 所有发往显存的 DMA 传输在硬件上只有两种：
     *  - BufferToImage：vkCmdCopyBufferToImage（纹理 / Cubemap / 纹理数组）
     *  - BufferToBuffer：vkCmdCopyBuffer（VBO/IBO、SSBO 等任意原始字节块）
     */
    enum class GpuUploadKind : uint8_t
    {
        BufferToImage,      // Staging Buffer -> VkImage
        BufferToBuffer      // Staging Buffer -> Device-Local Buffer
    };

    /** BufferToBuffer 单段拷贝区域（源偏移为 Staging 缓冲内绝对偏移） */
    struct BufferCopyRegion
    {
        VkDeviceSize src_offset = 0;   // Staging 源缓冲内起始偏移
        VkDeviceSize dst_offset = 0;   // 目标缓冲内起始偏移
        VkDeviceSize size       = 0;   // 拷贝字节数

        bool operator==(const BufferCopyRegion &o) const
        {
            return src_offset == o.src_offset && dst_offset == o.dst_offset && size == o.size;
        }
    };

    /**
     * 通用 GPU 异步上传任务描述。
     * 纹理支路（BufferToImage）承载像素拷贝，缓冲支路（BufferToBuffer）
     * 承载几何 VBO/IBO、SSBO 等零拷贝直传任务。
     */
    struct GpuUploadTask
    {
        GpuUploadKind       kind             = GpuUploadKind::BufferToImage;

        uint64_t            task_id          = 0;
        uint32_t            owner_tag        = 0;   // 归属的流送系统（0 = 未标注；见 QuiesceOwner）
        UploadPriority      priority         = UploadPriority::Normal;
        UploadBackendType   backend          = UploadBackendType::Auto;
        UploadTaskState     state            = UploadTaskState::Queued;

        ::hgl::render::vulkan::Buffer *      staging_buffer   = nullptr;      // DMA 路径的暂存缓冲（非环形时由任务持有）
        VkDeviceSize        staging_bytes    = 0;
        bool                is_ring_staging  = false;        // 是否使用共享环形 Staging 缓冲
        bool                owns_staging     = true;         // 完成时是否由任务销毁 staging_buffer（共享 Staging 置 false）
        VkDeviceSize        ring_offset      = 0;            // 环形/直通缓冲内的起始偏移

        ::hgl::render::vulkan::Fence *             fence            = nullptr;      // 同步栅栏

        // ── BufferToImage 支路（纹理）──
        ::hgl::render::vulkan::Texture *           target_texture   = nullptr;
        /// true：任务拥有为本次上传新建的目标，取消/失败后的通用提取可走销毁；
        /// false：借用已共享的目标（Mip 细化、普通数组层），只能由管理侧在
        /// 全部消费者与任务结清后退休，队列/单任务不得销毁。
        bool                    owns_target_texture = true;
        ::hgl::render::vulkan::TextureCreateInfo * tci              = nullptr;      // 纹理创建参数与原始像素

        uint32_t            bindless_handle  = 0;            // 分配的 Bindless 槽位

        // 子资源上传寻址：2D=base 0/count 1；数组层=层号/count 1；Cube=0/count 6。
        // cube_mip_major 表示源缓冲按「每个 mip 连续 6 面」排布（.TexCube 文件布局）。
        uint32_t            target_base_layer = 0;
        uint32_t            target_layer_count = 1;
        bool                cube_mip_major   = false;

        bool                auto_mipmaps     = false;        // 是否需要 Blit 生成 Mipmap

        // 渐进 Mip 上传：只处理 [target_base_mip, target_base_mip+target_mip_count)。
        // target_mip_count==0 保持旧行为：从 0 开始上传全部 target_mipmaps。
        // source_extent/source_bytes 描述源缓冲中本次第一级；upload_region 非零时表示
        // 该级的完整宽度内的一段连续行/块行区域（像素已紧凑排布，无行填充）。
        uint32_t            target_base_mip = 0;
        uint32_t            target_mip_count = 0;
        VkExtent2D          source_extent{0,0};
        uint32_t            source_level_bytes = 0;
        VkExtent2D          upload_region{0,0};
        uint32_t            upload_offset_y = 0;
        bool                require_submission_proof = false;

        // ── BufferToBuffer 支路（几何/SSBO/原始字节）──
        ::hgl::render::vulkan::BufferOwner *       target_buffer    = nullptr;      // Device-Local 目标缓冲（BufferOwner 及其派生类；由资产方持有，任务不销毁）
        VkDeviceSize        dst_offset       = 0;            // 单段拷贝：目标偏移（copy_regions 为空时生效）
        VkDeviceSize        copy_size        = 0;            // 单段拷贝：字节数（0 = 取全部 staging_bytes）
        ValueArray<BufferCopyRegion> copy_regions;           // 多段区域；src_offset 为 Staging 内绝对偏移

        // ── R3 提交证据（BufferToBuffer 支路）──
        //
        // 真实凭据只在驱动成功那一瞬间由 `SubmitDetailed` 交出，原样保存；
        // 禁止事后用 `GetSubmitCount()` / 水位重新组装（那就是假 token）。
        ::hgl::render::vulkan::GpuSubmissionToken  submission_token;                // 本次提交的真实凭据
        ::hgl::render::vulkan::Queue *       submit_queue     = nullptr;      // 发起提交的 wrapper（队列所有，寿命长于任务）
        ::hgl::render::vulkan::TextureCmdBuffer *  submit_cmd_buf   = nullptr;      // 录制本次拷贝的命令单元（同上）
        ::hgl::render::vulkan::ResourceIdentity src_key;                         // 暂存源身份
        ::hgl::render::vulkan::ResourceIdentity dst_key;                         // 目标身份
        ::hgl::render::vulkan::ResourceLease       src_lease;                       // 源 Read 租约（值凭据，非资源租约）
        ::hgl::render::vulkan::ResourceLease       dst_lease;                       // 目标 Write 租约
        bool                uses_recorded    = false;        // 已在命令单元登记源/目标用途
        bool                completion_reported = false;     // 已把完成证明回报给用途集合（仅在回报成功后置位）
        bool                completion_report_logged = false; // 回报失败只记一次，避免每帧刷屏
        bool                submit_unknown   = false;        // 驱动可能已发出但结果不可判定 ⇒ 保守保活
        bool                unknown_notified = false;        // 不可判定任务的终态回调只发一次
        bool                settled          = false;        // 已完成终态结算（预算/回调/完成表各一次）

        // 拒绝期 staging 归属：true = staging 由调用方持有（入队返回 0 时调用方自行回收）。
        // 典型场景是 Direct-to-Staging 纹理装载 —— 它把调用方预分配的映射缓冲塞进
        // tci->buffer，并在 Enqueue 返回 0 时由调用方 delete。队列若在拒绝分支顺手
        // 删掉 tci->buffer，就成了双重释放。
        bool                staging_reclaimed_by_caller_on_reject = false;

        void (*on_complete)(GpuUploadTask *, void *) = nullptr;
        void *              user_data        = nullptr;

        GpuUploadTask() = default;
        ~GpuUploadTask()
        {
            if (staging_buffer)
            {
                if (!is_ring_staging && owns_staging)
                    ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(staging_buffer);
                staging_buffer = nullptr;
            }
            if (fence)
            {
                delete fence;
                fence = nullptr;
            }
            if (tci)
            {
                if (tci->buffer)
                {
                    ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(tci->buffer);
                    tci->buffer = nullptr;
                }
                delete tci;
                tci = nullptr;
            }
        }

        /** 解析缓冲支路的最终拷贝区域列表（单段字段归一化为 1 个 region） */
        const ValueArray<BufferCopyRegion> &ResolveCopyRegions()
        {
            if (copy_regions.IsEmpty())
            {
                BufferCopyRegion r;
                r.src_offset = ring_offset;
                r.dst_offset = dst_offset;
                r.size = (copy_size > 0) ? copy_size : staging_bytes;
                copy_regions.Add(r);
            }
            return copy_regions;
        }
    };
}
