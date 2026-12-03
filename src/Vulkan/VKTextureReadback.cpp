#include<hgl/vk/VKTextureReadback.h>
#include<hgl/vk/VKDevice.h>
#include<hgl/vk/VKSubmissionTracker.h>
#include<hgl/vk/VKCommandBuffer.h>
#include<hgl/vk/VKFormat.h>
#include<hgl/vk/buffer/DeviceBuffer.h>
#include<hgl/vk/buffer/BufferMemory.h>
#include<hgl/log/Log.h>
#include<hgl/type/String.h>
#include<hgl/sync/Mutex.h>

namespace hgl::graph
{
    namespace
    {
        /// 转入/转出 TRANSFER_SRC 时所需的（源阶段/源访问）与（还原目的阶段/目的访问）
        struct BarrierStage
        {
            VkPipelineStageFlags2 src_stage;
            VkAccessFlags2        src_access;
            VkPipelineStageFlags2 dst_stage;
            VkAccessFlags2        dst_access;
        };

        /**
         * 依据"纹理当前布局 + 是否深度"推出 barrier 的两端。
         *
         * 源端必须与"谁最后写了这张图"匹配（布局是它的结果）；目的端是还原时的写入者。
         * 布局未知/附件布局按 aspect 归类，SHADER_READ_ONLY 按采样读，TRANSFER/GENERAL 按传输。
         */
        BarrierStage MakeBarrierStage(const VkImageLayout layout, const bool depth)
        {
            const VkPipelineStageFlags2 depth_stage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                                                      VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
            const VkAccessFlags2 depth_access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

            switch (layout)
            {
                case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
                case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
                    return { VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                             VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT };

                case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
                case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
                    return { VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT };

                case VK_IMAGE_LAYOUT_GENERAL:
                    return { VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT };

                // UNDEFINED / PRESENT_SRC / 各种附件布局：按"渲染刚写过"处理
                case VK_IMAGE_LAYOUT_UNDEFINED:
                case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
                case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
                case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
                case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL:
                case VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL:
                default:
                    if (depth)
                        return { VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                                 depth_stage, depth_access };

                    return { VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT };
            }
        }

        /// 该格式是否含模板位（决定 aspectMask 能否声明 STENCIL）
        bool HasStencil(const VkFormat format)
        {
            return format == VK_FORMAT_D16_UNORM_S8_UINT ||
                   format == VK_FORMAT_D24_UNORM_S8_UINT ||
                   format == VK_FORMAT_D32_SFLOAT_S8_UINT ||
                   format == VK_FORMAT_S8_UINT;
        }

        /**
         * 单纹理读回的几何/格式描述（`ReadbackTexture` 与批量读回共用同一份推导，避免两套口径）。
         *
         * @param tex          待读回纹理
         * @param out_info     填好的描述（`valid=true` 时才可用）
         * @param out_aspect   barrier 用的 aspectMask（深度格式已剔除非法 STENCIL 位）
         * @param out_copy     VkBufferImageCopy 用的 aspectMask
         * @return 可描述返回 true；尺寸未知/格式无字节数/仅模板时为 false
         */
        bool DescribeReadback(Texture *tex, TextureReadbackInfo &out_info,
                              VkImageAspectFlags &out_aspect, VkImageAspectFlags &out_copy)
        {
            out_info = TextureReadbackInfo{};
            out_aspect = 0;
            out_copy = 0;
            if (!tex) return false;

            const VkExtent3D *extent = tex->GetExtent();
            const VkFormat format = tex->GetFormat();
            if (extent == nullptr || extent->width == 0 || extent->height == 0)
                return false;

            // aspect 优先取纹理自身的（ImageView 上已按格式判定）；缺省时按格式归类
            VkImageAspectFlags aspect = tex->GetAspect();
            if (aspect == 0)
                aspect = (format == VK_FORMAT_D16_UNORM || format == VK_FORMAT_D32_SFLOAT ||
                          HasStencil(format))
                             ? VK_IMAGE_ASPECT_DEPTH_BIT
                             : VK_IMAGE_ASPECT_COLOR_BIT;

            // D16/D32 这类纯深度格式不能声明 STENCIL 位（与 EndRenderingPresent 的规则一致）
            if (!HasStencil(format))
                aspect &= ~VK_IMAGE_ASPECT_STENCIL_BIT;

            const bool is_depth = (aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0;
            const VkImageAspectFlags copy_aspect =
                is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            if (is_depth && !(aspect & VK_IMAGE_ASPECT_DEPTH_BIT))
            {
                GLogError(u8"[Readback] Stencil-only readback is not supported");
                return false;
            }
            if (is_depth && HasStencil(format))
                aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;

            uint32_t pixel_size = GetStrideByFormat(format);
            if (is_depth)
            {
                switch (format)
                {
                    case VK_FORMAT_D16_UNORM:
                    case VK_FORMAT_D16_UNORM_S8_UINT: pixel_size = 2; break;
                    case VK_FORMAT_X8_D24_UNORM_PACK32:
                    case VK_FORMAT_D24_UNORM_S8_UINT:
                    case VK_FORMAT_D32_SFLOAT:
                    case VK_FORMAT_D32_SFLOAT_S8_UINT: pixel_size = 4; break;
                    default: pixel_size = 0; break;
                }
            }
            if (pixel_size == 0)
            {
                GLogError(u8"[Readback] Unsupported format %d", static_cast<int>(format));
                return false;
            }

            out_info.width = extent->width;
            out_info.height = extent->height;
            out_info.pixel_size = pixel_size;
            out_info.row_pitch = extent->width * pixel_size;
            out_info.format = format;
            out_info.is_depth = is_depth;
            out_info.valid = true;
            out_aspect = aspect;
            out_copy = copy_aspect;
            return true;
        }

        /// 批次提交后 GPU 仍可能引用、因而不能立即销毁的资源（有界退休队列）
        struct RetiredReadback
        {
            VulkanDevice      *device = nullptr;
            VkFence            fence   = nullptr;
            TextureCmdBuffer  *cmd     = nullptr;
            DeviceBuffer      *staging = nullptr;
        };

        constexpr uint32_t kMaxRetiredReadbacks = 8;
        constexpr uint64_t kReadbackOffsetAlign = 256;

        /// 退休队列状态：上限固定，永不增长；仅在渲染线程与调用线程之间由 lock 保护
        struct RetirementState
        {
            hgl::Mutex      lock;
            RetiredReadback entries[kMaxRetiredReadbacks];
            uint32_t        count = 0;
        };

        RetirementState &Retirement()
        {
            static RetirementState state;
            return state;
        }
    }//namespace

    bool ReadbackTexture(VulkanDevice *device, Texture *tex,
                         hgl::ValueArray<uint8_t> &out_pixels,
                         TextureReadbackInfo *out_info)
    {
        if (out_info)
            *out_info = TextureReadbackInfo{};

        out_pixels.Clear();

        if (!device || !tex)
            return false;
        if (!(tex->GetUsage() & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        {
            GLogError(u8"[Readback] Image does not support transfer-source usage");
            return false;
        }

        const VkImage image = tex->GetImage();
        if (image == VK_NULL_HANDLE)
            return false;

        TextureReadbackInfo desc;
        VkImageAspectFlags aspect = 0;
        VkImageAspectFlags copy_aspect = 0;
        if (!DescribeReadback(tex, desc, aspect, copy_aspect))
            return false;

        const uint32_t width = desc.width;
        const uint32_t height = desc.height;
        const bool is_depth = desc.is_depth;
        const VkDeviceSize bytes = VkDeviceSize(desc.row_pitch) * VkDeviceSize(height);
        const VkImageLayout cur_layout = tex->GetImageLayout();
        const BarrierStage stage = MakeBarrierStage(cur_layout, is_depth);
        const VkImageSubresourceRange range{aspect, 0, 1, 0, 1};

        // 读回在帧外进行：先把图形队列排空，避免与在途帧竞争同一张图（内容也会更确定）。
        // R1-4：本路径以自持临时 fence 证明完成，不进 tracker 记录（显式记为「未追踪」），
        // 但必须与 tracker 管理的提交共用同一物理 VkQueue 同步域。
        SubmissionTracker *tracker=device->GetSubmissionTracker();
        const VkQueue graphics_queue=device->GetGraphicsQueue();

        VkResult queue_wait_result=RunRawQueueOp(tracker,graphics_queue,
            [graphics_queue](){ return vkQueueWaitIdle(graphics_queue); });
        if(queue_wait_result!=VK_SUCCESS)
        {
            GLogError("[TextureReadback] vkQueueWaitIdle failed result=%d",
                      static_cast<int>(queue_wait_result));
            return false;
        }

        DeviceBuffer *staging = device->CreateBuffer(
            ObjectNameBuilder(AnsiString("TextureReadback:Staging")),
            VK_BUFFER_USAGE_TRANSFER_DST_BIT, bytes, bytes, nullptr,
            BufferAllocPolicy::Readback, SharingMode::Exclusive);
        if (!staging)
            return false;

        TextureCmdBuffer *cmd = device->CreateTextureCommandBuffer(
            ObjectNameBuilder(AnsiString("TextureReadback:Cmd")));
        if (!cmd)
        {
            delete staging;
            return false;
        }

        bool ok = cmd->Begin();

        if (ok)
        {
            cmd->ImageMemoryBarrier2(image,
                                     stage.src_stage, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                     stage.src_access, VK_ACCESS_2_TRANSFER_READ_BIT,
                                     cur_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                     range);

            VkBufferImageCopy region{};
            region.imageSubresource = {copy_aspect, 0, 0, 1};
            region.imageExtent = {width, height, 1};

            cmd->CopyImageToBuffer(image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   staging->GetBuffer(), 1, &region);

            cmd->ImageMemoryBarrier2(image,
                                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, stage.dst_stage,
                                     VK_ACCESS_2_TRANSFER_READ_BIT, stage.dst_access,
                                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, cur_layout,
                                     range);

            ok = cmd->End();
        }

        if (ok)
        {
            const VkCommandBuffer raw_cmd = *cmd;

            VkFenceCreateInfo fi{};
            fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;

            VkFence fence = VK_NULL_HANDLE;

            if (vkCreateFence(device->GetDevice(), &fi, nullptr, &fence) != VK_SUCCESS)
            {
                GLogError("[TextureReadback] vkCreateFence failed cmd=%p", (void*)raw_cmd);
                ok = false;
            }
            else
            {
                VkSubmitInfo si{};
                si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                si.commandBufferCount = 1;
                si.pCommandBuffers = &raw_cmd;

                VkResult submit_result=RunRawQueueOp(tracker,graphics_queue,
                    [graphics_queue,&si,&fence](){ return vkQueueSubmit(graphics_queue,1,&si,fence); });
                if(submit_result!=VK_SUCCESS)
                {
                    GLogError("[TextureReadback] vkQueueSubmit failed result=%d cmd=%p fence=%p",
                              static_cast<int>(submit_result),(void*)raw_cmd,(void*)fence);
                    ok=false;
                }

                if (ok)
                {
                    VkResult wait_result=vkWaitForFences(device->GetDevice(), 1, &fence, VK_TRUE, UINT64_MAX);
                    if(wait_result!=VK_SUCCESS)
                    {
                        GLogError("[TextureReadback] vkWaitForFences failed result=%d cmd=%p fence=%p",
                                  static_cast<int>(wait_result),(void*)raw_cmd,(void*)fence);
                        ok=false;
                    }
                }

                vkDestroyFence(device->GetDevice(), fence, nullptr);
            }
        }

        if (ok)
        {
            const void *mapped = staging->GetGPUBuffer()->Map(0, bytes);

            if (mapped)
            {
                DeviceMemory *memory=staging->GetMemory();
                if(memory && memory->InvalidateMapped())
                {
                    const uint8_t *first = static_cast<const uint8_t *>(mapped);
                    out_pixels.Resize(static_cast<int>(bytes));
                    if (bytes > 0)
                        memcpy(out_pixels.GetData(), first, static_cast<size_t>(bytes));
                }
                else
                {
                    if(!memory)
                        GLogError(u8"[TextureReadback] Staging memory is unavailable");
                    ok=false;
                }
                staging->GetGPUBuffer()->Unmap();
            }
            else
            {
                ok = false;
            }
        }

        delete cmd;
        delete staging;

        if (ok && out_info)
            *out_info = desc;

        return ok;
    }

    bool ReadbackColorTarget(IRenderTarget *rt, hgl::ValueArray<uint8_t> &out_pixels,
                             uint32_t color_index, TextureReadbackInfo *out_info)
    {
        if (!rt)
            return false;

        // 交换链颜色图（可呈现图）只在帧内「acquire 之后、Present 之前」可被访问：窗口外提交
        // 布局转换/拷贝会触发 `vkQueueSubmit(): ... presentable VkImage ..., but the image has
        // not been acquired`（真 VUID）。这里直接拒绝，把「帧外读回交换链颜色图」从可用能力里
        // 去掉——需要它就在 SwapchainRenderTarget::SetInFrameReadbackHook() 的回调里调用本函数。
        if (!rt->IsColorReadbackWindowOpen())
        {
            GLogError(u8"[Readback] 颜色附件不在读回窗口内（交换链图仅在本帧提交后、present 前可访问）"
                      u8"——请用 SwapchainRenderTarget::SetInFrameReadbackHook() 在帧内读回");
            out_pixels.Clear();

            if (out_info)
                *out_info = TextureReadbackInfo{};

            return false;
        }

        return ReadbackTexture(rt->GetDevice(), rt->GetColorTexture(static_cast<int>(color_index)),
                               out_pixels, out_info);
    }

    bool ReadbackDepthTarget(IRenderTarget *rt, hgl::ValueArray<uint8_t> &out_pixels,
                             TextureReadbackInfo *out_info)
    {
        if (!rt)
            return false;

        return ReadbackTexture(rt->GetDevice(), rt->GetDepthTexture(), out_pixels, out_info);
    }

    bool ReadbackTextureBatch(VulkanDevice *device, TextureBatchReadbackItem *items, uint32_t count,
                              hgl::ValueArray<uint8_t> &out_pixels, uint64_t max_total_bytes,
                              uint64_t timeout_ms, const char **out_error)
    {
        constexpr uint32_t kMaxBatchItems=16;

        // 全有或全无：任一项失败时整批不落数据，调用方按项 error 报告，不产生半成品附件
        auto reject=[&](const char *reason)->bool
        {
            out_pixels.Clear();
            for(uint32_t i=0;i<count;++i)
            {
                items[i].offset=0;
                items[i].byte_count=0;
                items[i].info=TextureReadbackInfo{};
                items[i].error=reason;
            }
            if(out_error) *out_error=reason;
            return false;
        };

        // GPU 仍可能引用时把整条资源挂到有界退休队列，不在此处无限等待、也不销毁在途资源
        auto retire=[&](VkFence fence,TextureCmdBuffer *cmd,DeviceBuffer *staging)
        {
            hgl::MutexLock lock(&Retirement().lock);
            if(Retirement().count<kMaxRetiredReadbacks)
            {
                RetiredReadback &slot=Retirement().entries[Retirement().count++];
                slot.device=device;
                slot.fence=fence;
                slot.cmd=cmd;
                slot.staging=staging;
                return;
            }
            if(fence!=nullptr) vkDestroyFence(device->GetDevice(),fence,nullptr);
            delete cmd;
            delete staging;
        };

        for(uint32_t i=0;i<count;++i)
        {
            items[i].offset=0;
            items[i].byte_count=0;
            items[i].info=TextureReadbackInfo{};
            items[i].error=nullptr;
        }
        out_pixels.Clear();
        if(out_error) *out_error=nullptr;

        if(!items||count==0) return reject(count==0?"empty_batch":"readback_unavailable");
        if(count>kMaxBatchItems) return reject("batch_too_large");
        if(!device) return reject("readback_unavailable");
        if(GetPendingReadbackRetirementCount()>=kMaxRetiredReadbacks)
            return reject("readback_backpressure");

        // ── 描述阶段：与单纹理读回同一份几何口径 ──────────────────────────────
        VkImageAspectFlags aspects[kMaxBatchItems];
        VkImageAspectFlags copy_aspects[kMaxBatchItems];
        uint64_t total=0;
        for(uint32_t i=0;i<count;++i)
        {
            Texture *tex=items[i].texture;
            if(!tex||tex->GetImage()==VK_NULL_HANDLE)
                return reject("attachment_unavailable");
            if(!(tex->GetUsage()&VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
                return reject("transfer_src_unavailable");
            if(!DescribeReadback(tex,items[i].info,aspects[i],copy_aspects[i]))
                return reject("readback_unsupported");

            items[i].offset=total;
            items[i].byte_count=uint64_t(items[i].info.row_pitch)*items[i].info.height;
            total+=items[i].byte_count;
            if(total>max_total_bytes) return reject("capture_size_limit");
            // VkBufferImageCopy.bufferOffset 必须按 texel 对齐；统一按 256 取整，兼容最严格实现
            total=(total+(kReadbackOffsetAlign-1))&~(kReadbackOffsetAlign-1);
            if(total>max_total_bytes) return reject("capture_size_limit");
        }
        if(total==0) return reject("capture_size_limit");

        DeviceBuffer *staging=device->CreateBuffer(
            ObjectNameBuilder(AnsiString("TextureReadback:BatchStaging")),
            VK_BUFFER_USAGE_TRANSFER_DST_BIT,VkDeviceSize(total),VkDeviceSize(total),nullptr,
            BufferAllocPolicy::Readback,SharingMode::Exclusive);
        if(!staging) return reject("staging_alloc_failed");

        TextureCmdBuffer *cmd=device->CreateTextureCommandBuffer(
            ObjectNameBuilder(AnsiString("TextureReadback:BatchCmd")));
        if(!cmd)
        {
            delete staging;
            return reject("cmd_alloc_failed");
        }

        bool ok=cmd->Begin();
        if(ok)
        {
            for(uint32_t i=0;i<count&&ok;++i)
            {
                Texture *tex=items[i].texture;
                const VkImage image=tex->GetImage();
                const VkImageLayout cur_layout=tex->GetImageLayout();
                const BarrierStage stage=MakeBarrierStage(cur_layout,items[i].info.is_depth);
                const VkImageSubresourceRange range{aspects[i],0,1,0,1};

                cmd->ImageMemoryBarrier2(image,
                                         stage.src_stage,VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                         stage.src_access,VK_ACCESS_2_TRANSFER_READ_BIT,
                                         cur_layout,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,range);

                VkBufferImageCopy region{};
                region.bufferOffset=static_cast<VkDeviceSize>(items[i].offset);
                region.imageSubresource={copy_aspects[i],0,0,1};
                region.imageExtent={items[i].info.width,items[i].info.height,1};
                cmd->CopyImageToBuffer(image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                       staging->GetBuffer(),1,&region);

                cmd->ImageMemoryBarrier2(image,
                                         VK_PIPELINE_STAGE_2_TRANSFER_BIT,stage.dst_stage,
                                         VK_ACCESS_2_TRANSFER_READ_BIT,stage.dst_access,
                                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,cur_layout,range);
            }
            ok=cmd->End()&&ok;
        }

        VkFence fence=nullptr;
        if(ok)
        {
            VkFenceCreateInfo fi{};
            fi.sType=VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
            if(vkCreateFence(device->GetDevice(),&fi,nullptr,&fence)!=VK_SUCCESS)
            {
                fence=nullptr;
                ok=false;
            }
        }

        bool submitted=false;
        if(ok)
        {
            const VkCommandBuffer raw_cmd=*cmd;
            VkSubmitInfo si{};
            si.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si.commandBufferCount=1;
            si.pCommandBuffers=&raw_cmd;
            // 与帧提交同队列：提交顺序即执行顺序，因此不需要 vkQueueWaitIdle。
            // R1-4：批量路径由自持 fence + RetirePendingReadbacks 有界等待证明完成，
            // 不进 tracker 记录（显式记为「未追踪」），但共用同一物理 VkQueue 同步域。
            SubmissionTracker *tracker=device->GetSubmissionTracker();
            const VkQueue graphics_queue=device->GetGraphicsQueue();
            const VkResult submit=RunRawQueueOp(tracker,graphics_queue,
                [graphics_queue,&si,&fence](){ return vkQueueSubmit(graphics_queue,1,&si,fence); });
            if(submit!=VK_SUCCESS)
            {
                GLogError(u8"[Readback] 批量提交失败 result=%d",static_cast<int>(submit));
                ok=false;
            }
            else submitted=true;
        }

        if(!submitted)
        {
            if(fence) vkDestroyFence(device->GetDevice(),fence,nullptr);
            delete cmd;
            delete staging;
            return reject(ok?"readback_submit_failed":"readback_record_failed");
        }

        const uint64_t ns=(timeout_ms>0?timeout_ms:kTextureBatchReadbackTimeoutMs)*1000000ull;
        const VkResult wait=vkWaitForFences(device->GetDevice(),1,&fence,VK_TRUE,ns);
        if(wait!=VK_SUCCESS)
        {
            retire(fence,cmd,staging);
            return reject(wait==VK_TIMEOUT?"readback_timeout":
                          wait==VK_ERROR_DEVICE_LOST?"device_lost":"readback_wait_failed");
        }

        vkDestroyFence(device->GetDevice(),fence,nullptr);
        delete cmd;

        const void *mapped=staging->GetGPUBuffer()->Map(0,VkDeviceSize(total));
        DeviceMemory *memory=staging->GetMemory();
        bool copied=false;
        if(mapped&&memory&&memory->InvalidateMapped())
        {
            out_pixels.Resize(static_cast<int>(total));
            memcpy(out_pixels.GetData(),mapped,static_cast<size_t>(total));
            copied=true;
        }
        if(mapped) staging->GetGPUBuffer()->Unmap();
        delete staging;

        if(!copied)
        {
            out_pixels.Clear();
            return reject("readback_map_failed");
        }
        return true;
    }

    uint32_t RetirePendingReadbacks()
    {
        hgl::MutexLock lock(&Retirement().lock);
        RetirementState &state=Retirement();
        uint32_t released=0;
        for(uint32_t i=0;i<state.count;)
        {
            const RetiredReadback &entry=state.entries[i];
            const VkResult status=vkGetFenceStatus(entry.device->GetDevice(),entry.fence);
            if(status==VK_SUCCESS||status==VK_ERROR_DEVICE_LOST)
            {
                vkDestroyFence(entry.device->GetDevice(),entry.fence,nullptr);
                delete entry.cmd;
                delete entry.staging;
                --state.count;
                if(i<state.count) state.entries[i]=state.entries[state.count];
                ++released;
                continue;
            }
            ++i;
        }
        return released;
    }

    uint32_t GetPendingReadbackRetirementCount()
    {
        hgl::MutexLock lock(&Retirement().lock);
        return Retirement().count;
    }
}//namespace hgl::graph
