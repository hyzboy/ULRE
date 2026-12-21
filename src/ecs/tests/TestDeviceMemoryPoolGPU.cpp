// TestDeviceMemoryPoolGPU.cpp —— DeviceMemoryPool 真机验收
//
// 覆盖：
//   1) 多块小 Buffer 共享同一物理 VkDeviceMemory Chunk，子分配偏移对齐且可真实 BindBuffer；
//   2) 全部释放后保留热 Chunk、超出水线回收、Shutdown 后台账归零；
//   3) HOST_VISIBLE Chunk 持久映射：Write/Map/Flush/InvalidateMapped/Unmap 语义正确；
//   4) 超大对齐/超大尺寸直通独占分配（OwnsMemory()==true）；
//   5) Buffer/Image 分桶隔离（bufferImageGranularity 规避）。
//
// 运行：`TestDeviceMemoryPoolGPU`，退出码 0 = 全部通过，77 = 无设备跳过。

#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/PhysicalDevice.h>
#include <hgl/render/vulkan/buffer/DeviceMemory.h>
#include <hgl/render/vulkan/buffer/DeviceMemoryPool.h>
#include <hgl/platform/Window.h>
#include <hgl/utf.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <cstdint>
#include <cstring>

using namespace hgl;
using namespace hgl::render::vulkan;

namespace
{
    int g_checks = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"[FAIL] %s", what);
        }
        return ok;
    }

    struct Fixture
    {
        Window   *win    = nullptr;
        Instance *inst   = nullptr;
        Device   *device = nullptr;

        bool Setup()
        {
            InitNativeWindowSystem();

            win = CreateRenderWindow(OS_TEXT("TestDeviceMemoryPoolGPU"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation         = true;

            InitVulkanInstanceProperties();

            inst = CreateInstance(U8_TEXT("TestDeviceMemoryPoolGPU"), nullptr, &cili);
            if (!inst)
                return false;

            device = CreateRenderDevice(inst, win, nullptr);
            return device != nullptr;
        }

        void Teardown()
        {
            if (device)
            {
                const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
                if (!report.IsTerminalSuccess())
                    GLogError(u8"[CLOSE] 设备关闭未终态成功：%s", report.ToString().c_str());
                Check(report.IsTerminalSuccess(), "设备关闭必须终态成功");
                Check(device->GetTrackedObjectCount() == 0,
                      "设备关闭后显存池 Chunk 台账必须随设备归零");
                delete device;
                device = nullptr;
            }

            if (inst) { delete inst; inst = nullptr; }
            if (win)  { delete win;  win  = nullptr; }
        }
    };

    VkBuffer CreateTestBuffer(Device *device, VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryRequirements &req)
    {
        DeviceRuntimeState *attr = device->GetDevAttr();
        VkBufferCreateInfo info{};
        info.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        info.size        = size;
        info.usage       = usage;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

        VkBuffer buffer = VK_NULL_HANDLE;
        if (vkCreateBuffer(attr->device, &info, nullptr, &buffer) != VK_SUCCESS)
            return VK_NULL_HANDLE;

        req = {};
        vkGetBufferMemoryRequirements(attr->device, buffer, &req);
        return buffer;
    }

    VkImage CreateTestImage(Device *device, VkMemoryRequirements &req)
    {
        DeviceRuntimeState *attr = device->GetDevAttr();
        VkImageCreateInfo info{};
        info.sType         = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        info.imageType     = VK_IMAGE_TYPE_2D;
        info.format        = VK_FORMAT_R8G8B8A8_UNORM;
        info.extent        = {16, 16, 1};
        info.mipLevels     = 1;
        info.arrayLayers   = 1;
        info.samples       = VK_SAMPLE_COUNT_1_BIT;
        info.tiling        = VK_IMAGE_TILING_OPTIMAL;
        info.usage         = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        info.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        VkImage image = VK_NULL_HANDLE;
        if (vkCreateImage(attr->device, &info, nullptr, &image) != VK_SUCCESS)
            return VK_NULL_HANDLE;

        req = {};
        vkGetImageMemoryRequirements(attr->device, image, &req);
        return image;
    }

    void TestChunkSharingAndRecycle(Fixture &f)
    {
        Device *device = f.device;
        DeviceRuntimeState *attr = device->GetDevAttr();

        const size_t tracked_baseline = device->GetTrackedObjectCount();

        {
            DeviceMemoryPool pool(device);

            constexpr int kCount = 48;
            VkBuffer buffers[kCount]{};
            DeviceMemory *mems[kCount]{};

            VkDeviceMemory shared_handle = VK_NULL_HANDLE;
            bool same_handle = true;
            bool aligned_ok  = true;

            for (int i = 0; i < kCount; ++i)
            {
                VkMemoryRequirements req{};
                buffers[i] = CreateTestBuffer(device, 1024, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, req);
                if (!Check(buffers[i] != VK_NULL_HANDLE, "测试 Buffer 必须创建成功"))
                    return;

                const int index = attr->GetMemoryType(req.memoryTypeBits, MemoryPropertyFlagBits::eDeviceLocal);
                if (!Check(index >= 0, "必须找到 DEVICE_LOCAL 内存类型"))
                    return;

                mems[i] = pool.Allocate(req, static_cast<uint32_t>(index),
                                        MemoryPropertyFlagBits::eDeviceLocal,
                                        0, DeviceMemoryPool::Kind::Buffer,
                                        ObjectNameBuilder("PoolTest.Buffer"));
                if (!Check(mems[i] != nullptr, "池分配必须成功"))
                    return;

                Check(!mems[i]->OwnsMemory(), "池内子分配不得独占底层 VkDeviceMemory");
                if ((mems[i]->GetMemoryOffset() % req.alignment) != 0)
                    aligned_ok = false;
                Check(mems[i]->GetSize() == req.size, "子分配逻辑大小必须等于请求大小");
                Check(mems[i]->BindBuffer(buffers[i]), "子分配必须可真实绑定 VkBuffer");

                const VkDeviceMemory handle = static_cast<VkDeviceMemory>(*mems[i]);
                if (i == 0)
                    shared_handle = handle;
                else if (handle != shared_handle)
                    same_handle = false;
            }

            const DeviceMemoryPoolStats stats = pool.GetStats();
            Check(same_handle, "多块小 Buffer 必须共享同一物理 VkDeviceMemory Chunk");
            Check(aligned_ok, "所有子分配偏移必须满足 req.alignment 对齐");
            Check(stats.chunk_alloc_count == 1, "48 块小 Buffer 只应发起 1 次 Chunk vkAllocateMemory");
            Check(stats.dedicated_alloc_count == 0, "小 Buffer 不得走独占分配");
            Check(stats.live_sub_allocations == static_cast<uint32_t>(kCount), "存活子分配计数必须准确");
            Check(stats.live_chunks == 1, "至少存在 1 个存活 Chunk");

            for (int i = 0; i < kCount / 2; ++i)
            {
                delete mems[i];
                mems[i] = nullptr;
                vkDestroyBuffer(attr->device, buffers[i], nullptr);
                buffers[i] = VK_NULL_HANDLE;
            }

            const DeviceMemoryPoolStats half = pool.GetStats();
            Check(half.live_sub_allocations == static_cast<uint32_t>(kCount / 2),
                  "释放一半后存活子分配计数必须减半");

            for (int i = kCount / 2; i < kCount; ++i)
            {
                delete mems[i];
                mems[i] = nullptr;
                vkDestroyBuffer(attr->device, buffers[i], nullptr);
                buffers[i] = VK_NULL_HANDLE;
            }

            const DeviceMemoryPoolStats empty = pool.GetStats();
            Check(empty.live_sub_allocations == 0, "全部释放后存活子分配必须为 0");
            Check(empty.idle_chunks == 1, "应保留 1 个热空闲 Chunk（kFreeChunkKeep）");
            Check(empty.live_chunks == 1, "热空闲 Chunk 仍存活");

            // 复用热 Chunk：不得新增 Chunk 分配。
            VkMemoryRequirements req2{};
            VkBuffer buf2 = CreateTestBuffer(device, 2048, VK_BUFFER_USAGE_TRANSFER_DST_BIT, req2);
            const int index2 = attr->GetMemoryType(req2.memoryTypeBits, MemoryPropertyFlagBits::eDeviceLocal);
            DeviceMemory *mem2 = pool.Allocate(req2, static_cast<uint32_t>(index2),
                                               MemoryPropertyFlagBits::eDeviceLocal,
                                               0, DeviceMemoryPool::Kind::Buffer,
                                               ObjectNameBuilder("PoolTest.Reuse"));
            Check(mem2 != nullptr, "热 Chunk 复用分配必须成功");
            Check(pool.GetStats().chunk_alloc_count == 1, "复用热 Chunk 不得新增 vkAllocateMemory");

            if (mem2)
                delete mem2;
            if (buf2 != VK_NULL_HANDLE)
                vkDestroyBuffer(attr->device, buf2, nullptr);

            pool.Shutdown();
            const DeviceMemoryPoolStats after_shutdown = pool.GetStats();
            Check(after_shutdown.live_chunks == 0, "Shutdown 后不得残留 Chunk");
            Check(device->GetTrackedObjectCount() == tracked_baseline,
                  "Shutdown 后 DeviceMemoryPool 台账必须归零");
        }

        Check(device->GetTrackedObjectCount() == tracked_baseline,
              "池析构后跟踪对象数必须回到基线");
    }

    void TestHostVisiblePersistentMapping(Fixture &f)
    {
        Device *device = f.device;
        DeviceRuntimeState *attr = device->GetDevAttr();

        {
            DeviceMemoryPool pool(device);

            VkMemoryRequirements req{};
            VkBuffer buffer = CreateTestBuffer(device, 4096, VK_BUFFER_USAGE_TRANSFER_DST_BIT, req);
            if (!Check(buffer != VK_NULL_HANDLE, "HostVisible 测试 Buffer 必须创建成功"))
                return;

            const MemoryPropertyFlags props = MemoryPropertyFlagBits::eHostVisible | MemoryPropertyFlagBits::eHostCoherent;
            const int index = attr->GetMemoryType(req.memoryTypeBits, props);
            if (!Check(index >= 0, "必须找到 HOST_VISIBLE|HOST_COHERENT 内存类型"))
                return;

            DeviceMemory *mem = pool.Allocate(req, static_cast<uint32_t>(index), props,
                                              0, DeviceMemoryPool::Kind::Buffer,
                                              ObjectNameBuilder("PoolTest.HostVisible"));
            if (!Check(mem != nullptr, "HostVisible 池分配必须成功"))
                return;

            Check(mem->IsPersistentMapped(), "HOST_VISIBLE Chunk 必须使用持久映射");
            Check(mem->GetPersistentBase() != nullptr, "持久映射基址不得为空");
            Check(mem->BindBuffer(buffer), "HostVisible 子分配必须可绑定 VkBuffer");

            uint32_t pattern[1024];
            for (uint32_t i = 0; i < 1024; ++i)
                pattern[i] = 0x5A000000u ^ (i * 2654435761u);

            Check(mem->Write(pattern, 0, sizeof(pattern)), "持久映射 Write 必须成功");

            void *mapped = mem->Map(0, sizeof(pattern));
            Check(mapped != nullptr, "持久映射 Map 必须返回有效指针");
            if (mapped)
                Check(std::memcmp(mapped, pattern, sizeof(pattern)) == 0, "Write 内容必须可直接从持久映射读回");

            Check(mem->InvalidateMapped(), "持久映射 InvalidateMapped 必须成功");
            mem->Flush(0, sizeof(pattern));
            mem->Unmap();

            void *mapped_again = mem->Map(0, sizeof(pattern));
            Check(mapped_again == mapped, "Unmap 后再次 Map 必须返回同一持久映射地址（不重复 vkMapMemory）");
            if (mapped_again)
                mem->InvalidateMapped();
            mem->Unmap();

            delete mem;
            vkDestroyBuffer(attr->device, buffer, nullptr);

            pool.Shutdown();
        }
    }

    void TestDedicatedAndAlignment(Fixture &f)
    {
        Device *device = f.device;
        DeviceRuntimeState *attr = device->GetDevAttr();

        const size_t tracked_baseline = device->GetTrackedObjectCount();

        {
            DeviceMemoryPool pool(device);

            VkMemoryRequirements real_req{};
            VkBuffer real_buf = CreateTestBuffer(device, 1024, VK_BUFFER_USAGE_TRANSFER_DST_BIT, real_req);
            if (!Check(real_buf != VK_NULL_HANDLE, "对齐测试基础 Buffer 必须创建成功"))
                return;

            // 1) 超大对齐（<= kMaxPoolAlignment）仍走池化，但偏移必须满足对齐。
            VkMemoryRequirements aligned_req = real_req;
            aligned_req.size = 4096;
            aligned_req.alignment = 65536;

            const int index = attr->GetMemoryType(aligned_req.memoryTypeBits, MemoryPropertyFlagBits::eDeviceLocal);
            DeviceMemory *aligned_mem = pool.Allocate(aligned_req, static_cast<uint32_t>(index),
                                                      MemoryPropertyFlagBits::eDeviceLocal,
                                                      0, DeviceMemoryPool::Kind::Buffer,
                                                      ObjectNameBuilder("PoolTest.Align64K"));
            if (Check(aligned_mem != nullptr, "64K 对齐分配必须成功"))
            {
                Check(!aligned_mem->OwnsMemory(), "<=kMaxPoolAlignment 对齐仍应走池化");
                Check((aligned_mem->GetMemoryOffset() % aligned_req.alignment) == 0,
                      "子分配偏移必须满足 64K 对齐");
                delete aligned_mem;
            }

            // 2) 对齐超过池上限：直通独占分配。
            VkMemoryRequirements huge_align_req = real_req;
            huge_align_req.size = 4096;
            huge_align_req.alignment = DeviceMemoryPool::kMaxPoolAlignment * 2;

            DeviceMemory *dedicated_align = pool.Allocate(huge_align_req, static_cast<uint32_t>(index),
                                                          MemoryPropertyFlagBits::eDeviceLocal,
                                                          0, DeviceMemoryPool::Kind::Buffer,
                                                          ObjectNameBuilder("PoolTest.HugeAlign"));
            if (Check(dedicated_align != nullptr, "超大对齐独占分配必须成功"))
            {
                Check(dedicated_align->OwnsMemory(), "超大对齐必须直通独占 VkDeviceMemory");
                delete dedicated_align;
            }

            // 3) 尺寸超过池上限：直通独占分配。
            VkMemoryRequirements huge_size_req = real_req;
            huge_size_req.size = DeviceMemoryPool::kMaxPoolAllocSize + DeviceMemoryPool::kBlockSize;

            DeviceMemory *dedicated_size = pool.Allocate(huge_size_req, static_cast<uint32_t>(index),
                                                         MemoryPropertyFlagBits::eDeviceLocal,
                                                         0, DeviceMemoryPool::Kind::Buffer,
                                                         ObjectNameBuilder("PoolTest.HugeSize"));
            if (Check(dedicated_size != nullptr, "超大尺寸独占分配必须成功"))
            {
                Check(dedicated_size->OwnsMemory(), "超大尺寸必须直通独占 VkDeviceMemory");
                delete dedicated_size;
            }

            const DeviceMemoryPoolStats stats = pool.GetStats();
            Check(stats.dedicated_alloc_count == 2, "两次直通独占分配必须分别计数");

            // 4) Buffer / Image 分桶隔离，且 Image 子分配可真实 BindImage。
            VkMemoryRequirements image_req{};
            VkImage image = CreateTestImage(device, image_req);
            if (!Check(image != VK_NULL_HANDLE, "测试 Image 必须创建成功"))
                return;

            const int image_index = attr->GetMemoryType(image_req.memoryTypeBits, MemoryPropertyFlagBits::eDeviceLocal);
            DeviceMemory *image_mem = pool.Allocate(image_req, static_cast<uint32_t>(image_index),
                                                    MemoryPropertyFlagBits::eDeviceLocal,
                                                    0, DeviceMemoryPool::Kind::Image,
                                                    ObjectNameBuilder("PoolTest.Image"));
            if (Check(image_mem != nullptr, "Image 池分配必须成功"))
            {
                Check(!image_mem->OwnsMemory(), "Image 子分配必须走池化");
                Check(image_mem->BindImage(image), "Image 子分配必须可真实绑定 VkImage");
                Check(pool.GetStats().bucket_count >= 2, "Buffer 与 Image 必须落在不同分桶");
                delete image_mem;
            }

            VkMemoryRequirements buf_req{};
            VkBuffer buf = CreateTestBuffer(device, 1024, VK_BUFFER_USAGE_TRANSFER_DST_BIT, buf_req);
            const int buf_index = attr->GetMemoryType(buf_req.memoryTypeBits, MemoryPropertyFlagBits::eDeviceLocal);
            DeviceMemory *buf_mem = pool.Allocate(buf_req, static_cast<uint32_t>(buf_index),
                                                  MemoryPropertyFlagBits::eDeviceLocal,
                                                  0, DeviceMemoryPool::Kind::Buffer,
                                                  ObjectNameBuilder("PoolTest.BufferBucket"));
            Check(buf_mem != nullptr, "Buffer 分桶分配必须成功");
            if (buf_mem)
                delete buf_mem;

            vkDestroyImage(attr->device, image, nullptr);
            vkDestroyBuffer(attr->device, buf, nullptr);
            vkDestroyBuffer(attr->device, real_buf, nullptr);

            pool.Shutdown();
        }

        Check(device->GetTrackedObjectCount() == tracked_baseline,
              "分桶/直通测试后跟踪对象数必须回到基线");
    }
    void TestDeviceCreateMemoryRouting(Fixture &f)
    {
        Device *device = f.device;
        DeviceRuntimeState *attr = device->GetDevAttr();
        DeviceMemoryPool *pool = device->GetMemoryPool();

        if (!Check(pool != nullptr, "Device 必须持有设备级 DeviceMemoryPool"))
            return;

        const DeviceMemoryPoolStats base = pool->GetStats();

        VkMemoryRequirements req1{}, req2{}, req_image{};
        VkBuffer buf1 = CreateTestBuffer(device, 1024, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, req1);
        VkBuffer buf2 = CreateTestBuffer(device, 1024, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, req2);
        VkImage  image = CreateTestImage(device, req_image);

        if (!Check(buf1 != VK_NULL_HANDLE && buf2 != VK_NULL_HANDLE && image != VK_NULL_HANDLE,
                   "路由测试资源必须创建成功"))
            return;

        DeviceMemory *m1 = device->CreateMemory(req1, MemoryPropertyFlagBits::eDeviceLocal, 0u,
                                                ObjectNameBuilder("PoolTest.DeviceRoute.Buf1"));
        DeviceMemory *m2 = device->CreateMemory(req2, MemoryPropertyFlagBits::eDeviceLocal, 0u,
                                                ObjectNameBuilder("PoolTest.DeviceRoute.Buf2"));

        if (Check(m1 != nullptr && m2 != nullptr, "Device::CreateMemory Buffer 路径必须成功"))
        {
            Check(!m1->OwnsMemory() && !m2->OwnsMemory(), "小 Buffer 经 Device 创建必须走池化子分配");
            Check(static_cast<VkDeviceMemory>(*m1) == static_cast<VkDeviceMemory>(*m2),
                  "Device::CreateMemory Buffer 路径必须共享同一物理 Chunk");
            Check(m1->BindBuffer(buf1) && m2->BindBuffer(buf2), "池化 Buffer 内存必须可绑定");
        }

        DeviceMemory *mimg = device->CreateMemory(image, MemoryPropertyFlagBits::eDeviceLocal,
                                                  ObjectNameBuilder("PoolTest.DeviceRoute.Image"));
        if (Check(mimg != nullptr, "Device::CreateMemory(VkImage) 路径必须成功"))
        {
            const DeviceMemoryPoolStats after_image = pool->GetStats();
            const bool routed_to_pool =
                (mimg->OwnsMemory()
                     ? after_image.dedicated_alloc_count > base.dedicated_alloc_count
                     : after_image.live_sub_allocations >= base.live_sub_allocations + 3);
            Check(routed_to_pool, "Device::CreateMemory(VkImage) 必须路由到 DeviceMemoryPool（池化或直通独占）");
            delete mimg;
        }

        delete m1;
        delete m2;
        vkDestroyBuffer(attr->device, buf1, nullptr);
        vkDestroyBuffer(attr->device, buf2, nullptr);
        vkDestroyImage(attr->device, image, nullptr);

        Check(pool->GetStats().live_sub_allocations == base.live_sub_allocations,
              "Device 路由释放后存活子分配必须回到基线");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestDeviceMemoryPoolGPU"));

    Fixture f;
    if (!f.Setup())
    {
        GLogWarning(u8"无可用 Vulkan 设备/窗口，跳过真机验收");
        f.Teardown();
        return 77;
    }

    TestChunkSharingAndRecycle(f);
    TestHostVisiblePersistentMapping(f);
    TestDedicatedAndAlignment(f);
    TestDeviceCreateMemoryRouting(f);

    f.Teardown();

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestDeviceMemoryPoolGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestDeviceMemoryPoolGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
