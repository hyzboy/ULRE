#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/VKTexture.h>
#include <hgl/render/vulkan/VKTextureCreateInfo.h>
#include <hgl/render/vulkan/VKImageView.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/GPUBuffer.h>
#include <hgl/render/vulkan/buffer/DeviceMemory.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/scene/module/GpuUploadQueue.h>
#include <hgl/platform/Window.h>
#include <hgl/time/Time.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <cstring>

using namespace hgl;
using namespace hgl::render;
using namespace hgl::render::vulkan;
using namespace hgl::scene;

namespace
{
    int g_checks = 0;
    int g_failed = 0;

    bool Check(bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestTextureMipUploadGPU 失败: %s", what);
        }
        return ok;
    }

    uint32 DimAt(uint32 v, uint32 mip)
    {
        v >>= mip;
        return v ? v : 1u;
    }

    uint32 FaceStorageBytes(uint32 w, uint32 h)
    {
        uint64 n = (uint64)w * h * 4;
        return (uint32)(n < 8 ? 8 : n);
    }

    uint8 PixelByte(uint32 seed, uint32 mip, uint32 layer, uint32 x, uint32 y, uint32 c)
    {
        return (uint8)((seed * 29u + mip * 47u + layer * 73u + x * 11u + y * 17u + c * 53u + 19u) & 255u);
    }

    void FillLevel(uint8 *dst, uint32 seed, uint32 mip, uint32 layer, uint32 w, uint32 h)
    {
        const uint32 tight = w * h * 4;
        for (uint32 y = 0; y < h; ++y)
            for (uint32 x = 0; x < w; ++x)
                for (uint32 c = 0; c < 4; ++c)
                    dst[(y * w + x) * 4 + c] = PixelByte(seed, mip, layer, x, y, c);
        const uint32 stored = FaceStorageBytes(w, h);
        for (uint32 i = tight; i < stored; ++i)
            dst[i] = 0xA5;
    }

    class RawTexture final : public Texture
    {
        VkDevice device_ = VK_NULL_HANDLE;
        VkImage image_ = VK_NULL_HANDLE;
    public:
        RawTexture(VkDevice device, VkImage image, TextureData *data)
            : Texture(nullptr, 0, data), device_(device), image_(image) {}
        ~RawTexture() override
        {
            if (data)
                data->image = VK_NULL_HANDLE;
            if (image_)
                vkDestroyImage(device_, image_, nullptr);
        }
    };

    struct Done
    {
        int calls = 0;
        UploadTaskState state = UploadTaskState::Queued;
        GpuSubmissionToken token;
        UploadBackendType backend = UploadBackendType::Auto;
    };

    void OnDone(GpuUploadTask *task, void *user)
    {
        Done *d = static_cast<Done *>(user);
        if (!d || !task) return;
        ++d->calls;
        d->state = task->state;
        d->token = task->submission_token;
        d->backend = task->backend;
    }

    struct Fixture
    {
        Window *win = nullptr;
        Instance *inst = nullptr;
        Device *device = nullptr;
        Queue *obs_queue = nullptr;
        GpuUploadQueue *upload = nullptr;

        bool Setup()
        {
            InitNativeWindowSystem();
            win = CreateRenderWindow(OS_TEXT("TestTextureMipUploadGPU"));
            if (!win || !win->Create(64, 64))
                return false;
            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation = true;
            InitVulkanInstanceProperties();
            inst = CreateInstance(U8_TEXT("TestTextureMipUploadGPU"), nullptr, &cili);
            if (!inst) return false;
            device = CreateRenderDevice(inst, win, nullptr);
            if (!device) return false;
            obs_queue = device->CreateQueue(ObjectNameBuilder("TextureMipUploadObsQueue"), 4);
            upload = new GpuUploadQueue(device);
            return obs_queue && upload;
        }

        void Teardown()
        {
            if (upload)
            {
                upload->Close();
                delete upload;
                upload = nullptr;
            }
            if (device)
            {
                const VkResult idle = device->WaitIdleResult();
                if (idle != VK_SUCCESS && idle != VK_ERROR_DEVICE_LOST)
                    GLogWarning(u8"TestTextureMipUploadGPU teardown WaitIdle result=%d", (int)idle);
            }
            if (obs_queue) delete obs_queue;
            if (device)
            {
                const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
                if (!report.IsTerminalSuccess())
                    GLogError(u8"TestTextureMipUploadGPU 设备关闭未达终态");
                delete device;
            }
            if (inst) delete inst;
            if (win) delete win;
        }
    };

    RawTexture *CreateTexture(Fixture &f, VkImageViewType view_type, uint32 w, uint32 h,
                              uint32 layers, uint32 mips,
                              VkFormat format = VK_FORMAT_R8G8B8A8_UNORM)
    {
        const VkDevice dev = f.device->GetDevice();
        VkImageCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = format;
        ici.extent = {w, h, 1};
        ici.mipLevels = mips;
        ici.arrayLayers = layers;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        if (view_type == VK_IMAGE_VIEW_TYPE_CUBE)
            ici.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        const uint32 graph = f.device->GetGraphicsFamilyIndex();
        const uint32 trans = f.device->GetTransferFamilyIndex();
        uint32 families[2] = {graph, trans};
        if (trans != VK_QUEUE_FAMILY_IGNORED && trans != graph)
        {
            ici.sharingMode = VK_SHARING_MODE_CONCURRENT;
            ici.queueFamilyIndexCount = 2;
            ici.pQueueFamilyIndices = families;
        }
        else
            ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VkImage image = VK_NULL_HANDLE;
        if (vkCreateImage(dev, &ici, nullptr, &image) != VK_SUCCESS)
            return nullptr;
        DeviceMemory *memory = f.device->CreateMemory(image, MemoryPropertyFlagBits::eDeviceLocal,
                                                       ObjectNameBuilder("TextureMipUploadRaw"));
        if (!memory)
        {
            vkDestroyImage(dev, image, nullptr);
            return nullptr;
        }
        VkExtent3D ext = {w, h, layers};
        ImageView *view = nullptr;
        if (view_type == VK_IMAGE_VIEW_TYPE_CUBE)
            view = CreateImageViewCube(dev, format, VkExtent3D{w, h, 1}, mips, VK_IMAGE_ASPECT_COLOR_BIT, image);
        else if (view_type == VK_IMAGE_VIEW_TYPE_2D_ARRAY)
            view = CreateImageView2DArray(dev, format, ext, mips, VK_IMAGE_ASPECT_COLOR_BIT, image);
        else
            view = CreateImageView2D(dev, format, VkExtent3D{w, h, 1}, mips, VK_IMAGE_ASPECT_COLOR_BIT, image);
        if (!view)
        {
            vkDestroyImage(dev, image, nullptr);
            delete memory;
            return nullptr;
        }
        TextureCreateInfo tci;
        tci.image = image;
        tci.memory = memory;
        tci.image_view = view;
        tci.owns_image = false;
        tci.extent = ext;
        tci.format = format;
        tci.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        tci.target_mipmaps = mips;
        tci.origin_mipmaps = mips;
        tci.image_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        tci.usage = ImageUsageFlags(VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
        return new RawTexture(dev, image, new TextureData(&tci));
    }

    uint64 EnqueueMipRange(Fixture &f, RawTexture *tex, const uint8 *payload, uint64 bytes,
                           uint32 base_mip, uint32 mip_count, uint32 src_w, uint32 src_h,
                           uint32 first_face_bytes, uint32 base_layer, uint32 layer_count,
                           uint32 offset_y, uint32 region_w, uint32 region_h,
                           UploadBackendType backend, Done &done)
    {
        Buffer *staging = static_cast<Buffer *>(f.device->CreateBuffer(
            ObjectNameBuilder("TextureMipUploadSrc"), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            bytes, bytes, payload, BufferAllocPolicy::CPUVisible));
        if (!staging)
            return 0;
        TextureCreateInfo *tci = new TextureCreateInfo(tex->GetFormat(), U8String(U8_TEXT("MipTestRange")));
        tci->buffer = staging;
        tci->total_bytes = bytes;
        tci->data_offset = 0;
        tci->extent = {src_w, src_h, 1};
        tci->target_mipmaps = tex->GetMipLevel();
        tci->origin_mipmaps = tex->GetMipLevel();
        tci->mipmap_zero_total_bytes = first_face_bytes;
        GpuUploadTask *task = new GpuUploadTask();
        task->priority = UploadPriority::Normal;
        task->backend = backend;
        task->target_texture = tex;
        task->tci = tci;
        task->target_base_mip = base_mip;
        task->target_mip_count = mip_count;
        task->source_extent = {src_w, src_h};
        task->source_level_bytes = first_face_bytes;
        task->require_submission_proof = true;
        task->target_base_layer = base_layer;
        task->target_layer_count = layer_count;
        task->upload_offset_y = offset_y;
        task->upload_region = {region_w, region_h};
        task->staging_bytes = bytes;
        task->on_complete = OnDone;
        task->user_data = &done;
        const uint64 id = f.upload->Enqueue(task);
        if (!id) delete task;
        return id;
    }

    bool WaitDone(Fixture &f, Done &done)
    {
        for (int i = 0; i < 4000 && done.calls == 0; ++i)
        {
            f.upload->Update();
            if (done.calls == 0) SleepSecond(0.001);
        }
        ValueArray<GpuUploadTask *> completed;
        f.upload->ExtractCompletedTasks(completed);
        for (int i = 0; i < completed.GetCount(); ++i)
            delete completed[i];
        const bool ok = done.calls == 1 && done.state == UploadTaskState::Completed && done.token.IsValid();
        if (!ok)
            GLogError(u8"WaitDone 未完成 calls=%d state=%d token=%d", done.calls, (int)done.state, done.token.IsValid() ? 1 : 0);
        return ok;
    }

    uint64 TightBytes(VkFormat format, uint32 w, uint32 h)
    {
        if (format == VK_FORMAT_BC7_UNORM_BLOCK || format == VK_FORMAT_BC7_SRGB_BLOCK)
            return (uint64)((w + 3u) / 4u) * ((h + 3u) / 4u) * 16u;
        return (uint64)w * h * 4;
    }

    bool ReadSubresource(Fixture &f, RawTexture *tex, uint32 mip, uint32 layer,
                         uint32 w, uint32 h, ValueArray<uint8> &out)
    {
        const uint64 bytes = TightBytes(tex->GetFormat(), w, h);
        out.Resize((int)bytes);
        Buffer *read = static_cast<Buffer *>(f.device->CreateBuffer(
            ObjectNameBuilder("TextureMipUploadRead"), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            bytes, bytes, nullptr, BufferAllocPolicy::Readback));
        if (!read) return false;
        TextureCmdBuffer *cmd = f.device->CreateTextureCommandBuffer(ObjectNameBuilder("TextureMipUploadReadCmd"));
        bool ok = cmd && cmd->Begin();
        if (ok)
        {
            VkImageSubresourceRange range{};
            range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            range.baseMipLevel = mip;
            range.levelCount = 1;
            range.baseArrayLayer = layer;
            range.layerCount = 1;
            const VkImageLayout old = tex->GetSubresourceLayout(mip, layer);
            cmd->ImageMemoryBarrier2(tex->GetImage(), VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                VK_ACCESS_2_TRANSFER_READ_BIT, old, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, range);
            VkBufferImageCopy reg{};
            reg.bufferOffset = 0;
            reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            reg.imageSubresource.mipLevel = mip;
            reg.imageSubresource.baseArrayLayer = layer;
            reg.imageSubresource.layerCount = 1;
            reg.imageExtent = {w, h, 1};
            cmd->CopyImageToBuffer(tex->GetImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   read->GetBuffer(), 1, &reg);
            cmd->ImageMemoryBarrier2(tex->GetImage(), VK_PIPELINE_STAGE_2_COPY_BIT,
                VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_ACCESS_2_SHADER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, old, range);
            ok = cmd->End();
        }
        if (ok)
        {
            ok = f.obs_queue->Submit(cmd, nullptr, 0, nullptr, 0) && f.obs_queue->WaitLastSubmitFence();
        }
        if (ok)
        {
            void *mapped = read->GetGPUBuffer()->Map(0, bytes);
            if (mapped && read->GetMemory() && read->GetMemory()->InvalidateMapped())
                memcpy(out.GetData(), mapped, (size_t)bytes);
            else
                ok = false;
            if (mapped) read->GetGPUBuffer()->Unmap();
        }
        if (cmd) delete cmd;
        BufferLifecycleAccess::Destroy(read);
        return ok;
    }

    bool ExpectSubresource(Fixture &f, RawTexture *tex, uint32 mip, uint32 layer,
                           uint32 seed, uint32 w, uint32 h, const char *label)
    {
        ValueArray<uint8> got;
        if (!Check(ReadSubresource(f, tex, mip, layer, w, h, got), label))
            return false;
        ValueArray<uint8> expect;
        expect.Resize((int)(w * h * 4));
        FillLevel(expect.GetData(), seed, mip, layer, w, h);
        const bool equal = memcmp(got.GetData(), expect.GetData(), w * h * 4) == 0;
        if (!equal)
        {
            uint32 diff = 0;
            while (diff < w * h * 4 && got[diff] == expect[diff]) ++diff;
            GLogError(u8"内容不匹配 label=%s mip=%u layer=%u size=%ux%u first_diff=%u got=%u expect=%u",
                      label, mip, layer, w, h, diff, diff < w * h * 4 ? got[diff] : 0,
                      diff < w * h * 4 ? expect[diff] : 0);
        }
        return Check(equal, label);
    }

    bool Test2D(Fixture &f, UploadBackendType backend, const char *tag)
    {
        RawTexture *tex = CreateTexture(f, VK_IMAGE_VIEW_TYPE_2D, 64, 64, 1, 7);
        if (!Check(tex != nullptr, tag)) return false;
        const uint32 seed = 3;
        ValueArray<uint8> tail;
        for (uint32 m = 4; m < 7; ++m)
        {
            const uint32 w = DimAt(64, m), h = DimAt(64, m);
            const int at = tail.GetCount();
            tail.Resize(at + FaceStorageBytes(w, h));
            FillLevel(tail.GetData() + at, seed, m, 0, w, h);
        }
        Done d;
        uint64 id = EnqueueMipRange(f, tex, tail.GetData(), tail.GetCount(), 4, 3, 4, 4,
                                    FaceStorageBytes(4, 4), 0, 1, 0, 0, 0, backend, d);
        bool ok = Check(id != 0 && WaitDone(f, d), tag)
            && ExpectSubresource(f, tex, 4, 0, seed, 4, 4, tag)
            && ExpectSubresource(f, tex, 5, 0, seed, 2, 2, tag)
            && ExpectSubresource(f, tex, 6, 0, seed, 1, 1, tag);
        for (uint32 chunk = 0; chunk < 4; ++chunk)
        {
            uint8 rows[16 * 64 * 4];
            uint8 full[64 * 64 * 4];
            FillLevel(full, seed, 0, 0, 64, 64);
            memcpy(rows, full + chunk * 16 * 64 * 4, sizeof(rows));
            Done c;
            id = EnqueueMipRange(f, tex, rows, sizeof(rows), 0, 1, 64, 64,
                                 FaceStorageBytes(64, 64), 0, 1, chunk * 16, 64, 16, backend, c);
            ok = Check(id != 0 && WaitDone(f, c), tag) && ok;
        }
        ok = ExpectSubresource(f, tex, 0, 0, seed, 64, 64, tag) && ok;
        ok = ExpectSubresource(f, tex, 6, 0, seed, 1, 1, tag) && ok;
        delete tex;
        return ok;
    }

    bool ExpectBCRaw(Fixture &f, RawTexture *tex, uint32 mip, uint32 w, uint32 h,
                     const uint8 *expected, const char *label)
    {
        ValueArray<uint8> got;
        const uint32 bytes = (uint32)TightBytes(tex->GetFormat(), w, h);
        if (!Check(ReadSubresource(f, tex, mip, 0, w, h, got), label)) return false;
        return Check(memcmp(got.GetData(), expected, bytes) == 0, label);
    }

    bool TestBC7(Fixture &f)
    {
        const VkFormat format = VK_FORMAT_BC7_UNORM_BLOCK;
        RawTexture *tex = CreateTexture(f, VK_IMAGE_VIEW_TYPE_2D, 8, 8, 1, 4, format);
        if (!Check(tex != nullptr, "BC7 raw texture")) return false;
        uint8 tail[3 * 16];
        for (uint32 i = 0; i < sizeof(tail); ++i) tail[i] = (uint8)(0x31u + i * 7u);
        Done d;
        uint64 id = EnqueueMipRange(f, tex, tail, sizeof(tail), 1, 3, 4, 4, 16, 0, 1, 0, 0, 0,
                                    UploadBackendType::GpuGraphicsDma, d);
        bool ok = Check(id != 0 && WaitDone(f, d), "BC7 多级低清尾部上传");
        ok = ExpectBCRaw(f, tex, 1, 4, 4, tail, "BC7 mip1 原始块内容") && ok;
        ok = ExpectBCRaw(f, tex, 2, 2, 2, tail + 16, "BC7 mip2 原始块内容") && ok;
        ok = ExpectBCRaw(f, tex, 3, 1, 1, tail + 32, "BC7 mip3 原始块内容") && ok;

        uint8 blocks[64];
        for (uint32 i = 0; i < sizeof(blocks); ++i) blocks[i] = (uint8)(0x91u + i * 3u);
        for (uint32 chunk = 0; chunk < 2; ++chunk)
        {
            Done c;
            id = EnqueueMipRange(f, tex, blocks + chunk * 32, 32, 0, 1, 8, 8, 64, 0, 1,
                                 chunk * 4, 8, 4, UploadBackendType::GpuGraphicsDma, c);
            ok = Check(id != 0 && WaitDone(f, c), "BC7 按块行分块上传") && ok;
        }
        ok = ExpectBCRaw(f, tex, 0, 8, 8, blocks, "BC7 两个块行区域合并后完整读回") && ok;
        ok = ExpectBCRaw(f, tex, 3, 1, 1, tail + 32, "BC7 分块细化后最小级未被破坏") && ok;
        delete tex;

        RawTexture *wide = CreateTexture(f, VK_IMAGE_VIEW_TYPE_2D, 16, 16, 1, 4, format);
        if (!Check(wide != nullptr, "BC7 16x16 raw texture")) return false;
        uint8 rows[4 * 64];
        for (uint32 i = 0; i < sizeof(rows); ++i)
            rows[i] = (uint8)(0x53u + i * 5u);
        for (uint32 chunk = 0; chunk < 4; ++chunk)
        {
            Done c;
            const uint64 cid = EnqueueMipRange(f, wide, rows + chunk * 64, 64, 0, 1, 16, 16,
                256, 0, 1, chunk * 4, 16, 4, UploadBackendType::GpuGraphicsDma, c);
            ok = Check(cid != 0 && WaitDone(f, c), "BC7 四个块行区域分次上传") && ok;
        }
        ok = ExpectBCRaw(f, wide, 0, 16, 16, rows, "BC7 四块行合并后逐字节一致") && ok;
        delete wide;
        return ok;
    }

    bool TestCubeChunked(Fixture &f, UploadBackendType backend, const char *tag)
    {
        RawTexture *tex = CreateTexture(f, VK_IMAGE_VIEW_TYPE_CUBE, 64, 64, 6, 2);
        if (!Check(tex != nullptr, tag)) return false;
        const uint32 seed = 21;
        const uint32 face = 2;
        bool ok = true;
        uint8 full[64 * 64 * 4];
        FillLevel(full, seed, 0, face, 64, 64);
        for (uint32 chunk = 0; chunk < 4; ++chunk)
        {
            Done c;
            const uint64 id = EnqueueMipRange(f, tex, full + chunk * 16 * 64 * 4,
                16 * 64 * 4, 0, 1, 64, 64, FaceStorageBytes(64, 64), face, 1,
                chunk * 16, 64, 16, backend, c);
            ok = Check(id != 0 && WaitDone(f, c), tag) && ok;
        }
        ok = ExpectSubresource(f, tex, 0, face, seed, 64, 64, tag) && ok;
        delete tex;
        return ok;
    }

    bool TestArrayChunked(Fixture &f, UploadBackendType backend, const char *tag)
    {
        RawTexture *tex = CreateTexture(f, VK_IMAGE_VIEW_TYPE_2D_ARRAY, 64, 64, 3, 2);
        if (!Check(tex != nullptr, tag)) return false;
        const uint32 seed = 27;
        const uint32 layer = 1;
        bool ok = true;
        uint8 full[64 * 64 * 4];
        FillLevel(full, seed, 0, layer, 64, 64);
        for (uint32 chunk = 0; chunk < 4; ++chunk)
        {
            Done c;
            const uint64 id = EnqueueMipRange(f, tex, full + chunk * 16 * 64 * 4,
                16 * 64 * 4, 0, 1, 64, 64, FaceStorageBytes(64, 64), layer, 1,
                chunk * 16, 64, 16, backend, c);
            ok = Check(id != 0 && WaitDone(f, c), tag) && ok;
        }
        ok = ExpectSubresource(f, tex, 0, layer, seed, 64, 64, tag) && ok;
        delete tex;
        return ok;
    }

    bool TestCube(Fixture &f)
    {
        RawTexture *tex = CreateTexture(f, VK_IMAGE_VIEW_TYPE_CUBE, 16, 16, 6, 5);
        if (!Check(tex != nullptr, "Cube raw texture")) return false;
        const uint32 seed = 9;
        ValueArray<uint8> tail;
        for (uint32 m = 3; m < 5; ++m)
        {
            const uint32 w = DimAt(16, m), h = DimAt(16, m);
            for (uint32 face = 0; face < 6; ++face)
            {
                const int at = tail.GetCount();
                tail.Resize(at + FaceStorageBytes(w, h));
                FillLevel(tail.GetData() + at, seed, m, face, w, h);
            }
        }
        Done d;
        uint64 id = EnqueueMipRange(f, tex, tail.GetData(), tail.GetCount(), 3, 2, 2, 2,
                                    FaceStorageBytes(2, 2), 0, 6, 0, 0, 0, UploadBackendType::GpuGraphicsDma, d);
        bool ok = Check(id != 0 && WaitDone(f, d), "Cube 六面多 Mip 尾部");
        for (uint32 face = 0; face < 6; ++face)
        {
            ok = ExpectSubresource(f, tex, 3, face, seed, 2, 2, "Cube mip3 各面内容") && ok;
            ok = ExpectSubresource(f, tex, 4, face, seed, 1, 1, "Cube mip4 最小面按每面8字节源步进") && ok;
        }
        delete tex;
        return ok;
    }

    bool TestArray(Fixture &f)
    {
        RawTexture *tex = CreateTexture(f, VK_IMAGE_VIEW_TYPE_2D_ARRAY, 16, 16, 2, 5);
        if (!Check(tex != nullptr, "Array raw texture")) return false;
        const uint32 seed = 14;
        bool ok = true;
        for (uint32 layer = 0; layer < 2; ++layer)
        {
            ValueArray<uint8> tail;
            for (uint32 m = 3; m < 5; ++m)
            {
                const uint32 w = DimAt(16, m), h = DimAt(16, m);
                const int at = tail.GetCount();
                tail.Resize(at + FaceStorageBytes(w, h));
                FillLevel(tail.GetData() + at, seed, m, layer, w, h);
            }
            Done d;
            uint64 id = EnqueueMipRange(f, tex, tail.GetData(), tail.GetCount(), 3, 2, 2, 2,
                                        FaceStorageBytes(2, 2), layer, 1, 0, 0, 0,
                                        UploadBackendType::GpuGraphicsDma, d);
            ok = Check(id != 0 && WaitDone(f, d), "Array 逐层多 Mip 尾部") && ok;
            for (uint32 m = 3; m < 5; ++m)
                ok = ExpectSubresource(f, tex, m, layer, seed, DimAt(16, m), DimAt(16, m), "Array 各层尾部内容") && ok;
        }
        delete tex;
        return ok;
    }
}

int main()
{
    logger::InitLogger(OS_TEXT("TestTextureMipUploadGPU"));
    Fixture f;
    if (!f.Setup())
    {
        GLogWarning(u8"TestTextureMipUploadGPU: 无可用窗口/Vulkan 设备，跳过");
        f.Teardown();
        return 77;
    }
    bool ok = Test2D(f, UploadBackendType::GpuGraphicsDma, "Graphics 多 Mip 与分块读回");
    if (f.device->GetTransferFamilyIndex() != VK_QUEUE_FAMILY_IGNORED)
        ok = Test2D(f, UploadBackendType::GpuTransferDma, "Transfer 多 Mip 与分块读回") && ok;
    else
        GLogWarning(u8"TestTextureMipUploadGPU: 当前设备无专用 Transfer 队列，Transfer 路径未验证");
    ok = TestBC7(f) && ok;
    ok = TestCube(f) && ok;
    ok = TestArray(f) && ok;
    ok = TestCubeChunked(f, UploadBackendType::GpuGraphicsDma, "Cube Graphics 同一面子资源四块读回") && ok;
    ok = TestArrayChunked(f, UploadBackendType::GpuGraphicsDma, "Array Graphics 同层子资源四块读回") && ok;
    if (f.device->GetTransferFamilyIndex() != VK_QUEUE_FAMILY_IGNORED)
    {
        ok = TestCubeChunked(f, UploadBackendType::GpuTransferDma, "Cube Transfer 同一面子资源四块读回") && ok;
        ok = TestArrayChunked(f, UploadBackendType::GpuTransferDma, "Array Transfer 同层子资源四块读回") && ok;
    }
    f.Teardown();
    if (!ok || g_failed)
    {
        GLogError(u8"TestTextureMipUploadGPU: failed=%d checks=%d", g_failed, g_checks);
        return 1;
    }
    GLogInfo(u8"TestTextureMipUploadGPU: 全部通过 checks=%d", g_checks);
    return 0;
}
