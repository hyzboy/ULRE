// TestGeometryStagingUploadGPU.cpp —— c01-real-upload：IO→上传→GPU 生产链的完成证据
#include <hgl/scene/geo/GeometryFactory.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/scene/geo/detail/GeometryFactoryInternal.h>
//
// 本用例在**真实设备**上走生产装载器的 Direct-to-Staging 链路：
//
//   staging(host 可见, 已写入 minipack 字节)
//        → LoadGeometryFromStagingAsync（生产入口，GeometryStreamingSystem 使用的那一个）
//        → GpuUploadQueue::EnqueueBufferCopy（每 VertexAttribBuffer/IBO 一个 BufferToBuffer 子任务）
//        → 生产 Update/Quiesce 的完成证据判定
//        → GeometryLoadComplete（业务终态恰好一次）
//
// 冻结以下结论：
//   R1 正常链路：必须真的走 DMA（返回时不得已同步回调），终态恰好一次且成功，
//      落定后 staging 预算归零、几何 VertexAttribBuffer/IBO 内容与源字节逐字节一致（命令确实执行）；
//   R2 迟到/重复：终态之后再泵任意轮次不得二次回调，也不得残留证据占用；
//   R3 驱动提交失败：可能已部分入队 ⇒ 绝不提前终态，全部子任务落定后恰好一次失败终态，
//      半成品几何与 staging 一并回滚（不泄漏、不残留预算）；
//   R4 结果不可判定：Update 期间**不得**发业务终态（GPU 可能仍在读共享 staging），
//      只有设备级完成证明（Quiesce）之后才给唯一终态，并归还全部 staging。
//
// 诚实边界：IO 线程侧的「未终态/取消/直写」阶段契约由 TestStagingHandoffContract 覆盖；
// 本门禁只证明「字节已到 staging 之后的真实 GPU 完成链」，不依赖完整 C20 迁移。
// 全程开标准 validation（lunarg + khronos）：日志出现 Validation Error 即不通过。
//
// 运行：`TestGeometryStagingUploadGPU`，退出码 0 = 全部通过；无设备环境时 SKIP(77)。

#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/VKSubmitResult.h>
#include <hgl/render/vulkan/VKSubmissionFaults.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/DeviceMemory.h>
#include <hgl/scene/module/GpuUploadQueue.h>
#include <hgl/scene/module/GpuUploadTask.h>
#include <hgl/scene/geo/LoadGeometry.h>
#include <hgl/scene/geo/VKGeometry.h>
#include <hgl/scene/geo/VKGeometryData.h>
#include <hgl/math/geometry/BoundingVolumes.h>
#include <hgl/render/contracts/PrimitiveType.h>
#include <hgl/platform/Window.h>
#include <hgl/time/Time.h>
#include <hgl/utf.h>
#include <hgl/type/ValueArray.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <cfloat>
#include "TestVKValidationCount.h"
using namespace hgl::render;
using namespace hgl::render::vulkan;



namespace
{
    using namespace hgl;
    using namespace hgl::scene;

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

    constexpr uint32 kVertexCount  = 4;
    constexpr uint32 kIndexCount   = 6;
    constexpr uint32 kAttrStride   = 12;                             // V3F
    constexpr uint32 kAttrBytes    = kVertexCount * kAttrStride;      // 48
    constexpr uint32 kIndexBytes   = kIndexCount * sizeof(uint32);    // 24
    constexpr uint32 kOwnerTag     = 4242u;

    // ── minipack 组装：与生产解析器同一份格式（见 CCCore MiniPackInfoBlock）─────────
    //
    // 布局： "MiniPack" | u32 info_size | info block | data
    // info block： u32 version(=1) | u32 entries | u8 name_len[entries] |
    //              name\0 × entries | u32 offset[entries] | u32 length[entries]
    // offset/length 相对 data 起点。
    struct PackEntry
    {
        AnsiString  name;
        const void *data;
        uint32      length;
    };

    void PushU32(ValueArray<uint8> &out, const uint32 v)
    {
        out.Add(uint8(v & 0xFFu));
        out.Add(uint8((v >> 8) & 0xFFu));
        out.Add(uint8((v >> 16) & 0xFFu));
        out.Add(uint8((v >> 24) & 0xFFu));
    }

    void PushBytes(ValueArray<uint8> &out, const void *data, const uint32 bytes)
    {
        const uint8 *p = static_cast<const uint8 *>(data);
        for (uint32 i = 0; i < bytes; ++i)
            out.Add(p[i]);
    }

    bool BuildMinipack(ValueArray<uint8> &out, const PackEntry *entries, const int count)
    {
        if (!entries || count <= 0)
            return false;

        out.Clear();

        uint32 names_bytes = 0;
        uint32 data_bytes  = 0;

        for (int i = 0; i < count; ++i)
        {
            const uint32 n = static_cast<uint32>(entries[i].name.Length());
            if (n == 0 || n > 255u || !entries[i].data || entries[i].length == 0)
                return false;

            names_bytes += n + 1;
            data_bytes  += entries[i].length;
        }

        const uint32 info_size = 4u + 4u + static_cast<uint32>(count) + names_bytes
                               + static_cast<uint32>(count) * 4u * 2u;

        // data 内偏移在这里一次算定（与写入顺序严格一致）。
        ValueArray<uint32> offsets;
        uint32 running = 0;
        for (int i = 0; i < count; ++i)
        {
            offsets.Add(running);
            running += entries[i].length;
        }

        PushBytes(out, "MiniPack", 8);
        PushU32(out, info_size);
        PushU32(out, 1u);                       // info block version
        PushU32(out, static_cast<uint32>(count));

        for (int i = 0; i < count; ++i)
            out.Add(uint8(entries[i].name.Length()));

        for (int i = 0; i < count; ++i)
        {
            PushBytes(out, entries[i].name.c_str(), static_cast<uint32>(entries[i].name.Length()));
            out.Add(uint8(0));
        }

        for (int i = 0; i < count; ++i)
            PushU32(out, offsets[i]);

        for (int i = 0; i < count; ++i)
            PushU32(out, entries[i].length);

        for (int i = 0; i < count; ++i)
            PushBytes(out, entries[i].data, entries[i].length);

        return static_cast<uint32>(out.GetCount()) == 8u + 4u + info_size + data_bytes;
    }

    // 与 GeometryLoader.cpp 中的私有 GeometryHeader 同构（packed，版本 5）。
#pragma pack(push,1)
    struct TestGeometryHeader
    {
        uint16_t version;
        uint8_t  primitiveType;
        uint32_t vertexCount;
        uint8_t  indexStride;
        uint32_t indexCount;
        uint8_t  attributeCount;
        uint8_t  texCoordCount;
        uint8_t  flags;
    };

    struct TestClusterHeader
    {
        uint32_t magic;
        uint16_t format_version;
        uint16_t flags;
        uint32_t cluster_count;
        uint32_t group_count;
        uint32_t member_total;
        uint32_t leaf_count;
        uint32_t cluster_vertex_total;
        uint32_t cluster_triangle_total;
        uint32_t bvh_node_count;
        uint32_t bvh_root_count;
        uint16_t max_depth;
        uint16_t cluster_record_size;
        uint16_t group_record_size;
        uint16_t bounds_record_size;
        uint16_t max_cluster_vertices;
        uint16_t max_cluster_triangles;
        uint32_t reserved0[3];
    };
    static_assert(sizeof(TestClusterHeader) == 64, "v5 ClusterHeader must be 64 bytes");

    struct TestClusterMeta { uint32_t owner_group, refined_group, depth_flags, reserved; };
    struct TestClusterDescriptor { uint32_t vertex_offset, triangle_offset, bounds_index, packed_counts; };
    struct TestClusterBounds { float center_radius[4]; float cone_apex[3]; uint32_t cone_packed; };
    struct TestClusterGroup
    {
        float center_radius[4];
        float error_ext[4];
        int32_t depth;
        uint32_t member_first;
        uint32_t member_count;
        uint32_t flags;
    };
    static_assert(sizeof(TestClusterMeta) == 16, "v4 ClusterMetaRow must be 16 bytes");
    static_assert(sizeof(TestClusterDescriptor) == 16, "v4 MeshletDescriptorRow must be 16 bytes");
    static_assert(sizeof(TestClusterBounds) == 32, "v4 MeshletBoundsRow must be 32 bytes");
    static_assert(sizeof(TestClusterGroup) == 48, "v4 ClusterGroupRow must be 48 bytes");
#pragma pack(pop)

    /**
     * 一份可 DMA 直通的几何源数据。
     *
     * 属性格式与 `GeometryVertexFormat` 精确一致（不做任何转换）⇒ 生产装载器
     * 必走 DMA 分支；只要它回退到同步解析，用例第一项就会失败。
     */
    struct GeometrySource
    {
        float    positions[kVertexCount * 3];
        float    normals[kVertexCount * 3];
        uint32   indices[kIndexCount];
        uint8    attribute_meta[20];

        ValueArray<uint8> bytes;

        void Fill()
        {
            for (uint32 i = 0; i < kVertexCount; ++i)
            {
                positions[i * 3 + 0] = float(i) + 0.25f;
                positions[i * 3 + 1] = float(i) * 2.0f + 1.5f;
                positions[i * 3 + 2] = -float(i) * 0.5f - 3.0f;

                normals[i * 3 + 0] = 0.0f;
                normals[i * 3 + 1] = 1.0f;
                normals[i * 3 + 2] = float(i) * 0.125f;
            }

            for (uint32 i = 0; i < kIndexCount; ++i)
                indices[i] = (i * 3u + 1u) % kVertexCount;

            attribute_meta[0] = uint8(VK_FORMAT_R32G32B32_SFLOAT);
            attribute_meta[1] = uint8(VK_FORMAT_R32G32B32_SFLOAT);
            attribute_meta[2] = 8;      // "POSITION"
            attribute_meta[3] = 6;      // "NORMAL"
            memcpy(attribute_meta + 4, "POSITION", 8);
            attribute_meta[12] = 0;
            memcpy(attribute_meta + 13, "NORMAL", 6);
            attribute_meta[19] = 0;
        }

        bool Build()
        {
            Fill();

            TestGeometryHeader header{};
            header.version        = 5;
            header.primitiveType  = uint8(PrimitiveType::Triangles);
            header.vertexCount    = kVertexCount;
            header.indexStride    = 4;
            header.indexCount     = kIndexCount;
            header.attributeCount = 2;
            header.texCoordCount  = 0;
            header.flags          = 1;   // has cluster DAG

            // 单个叶 cluster 的合法 v5 Standard GPU-Native 数据：验证异步 DMA 路径同样承载 Cluster DAG。
            TestClusterHeader cluster_header{};
            cluster_header.magic                  = 0x444F4C43u;
            cluster_header.format_version         = 3u;
            cluster_header.flags                  = 0u;
            cluster_header.cluster_count          = 1u;
            cluster_header.group_count            = 1u;
            cluster_header.member_total           = 1u;
            cluster_header.leaf_count             = 1u;
            cluster_header.cluster_vertex_total   = 4u;
            cluster_header.cluster_triangle_total = 2u;
            cluster_header.max_depth              = 0u;
            cluster_header.cluster_record_size    = 16u;
            cluster_header.group_record_size      = 48u;
            cluster_header.bounds_record_size     = 32u;
            cluster_header.max_cluster_vertices   = 64u;
            cluster_header.max_cluster_triangles  = 124u;

            TestClusterMeta cluster_meta{};
            cluster_meta.owner_group   = 0u;
            cluster_meta.refined_group = 0xFFFFFFFFu;
            cluster_meta.depth_flags   = (1u << 8u);   // depth=0, leaf flag

            TestClusterDescriptor cluster_descriptor{};
            cluster_descriptor.vertex_offset   = 0u;
            cluster_descriptor.triangle_offset = 0u;
            cluster_descriptor.bounds_index    = 0u;
            cluster_descriptor.packed_counts   = 4u | (2u << 8u);

            TestClusterBounds cluster_bounds{};
            cluster_bounds.center_radius[3] = 1.0f;

            TestClusterGroup cluster_group{};
            cluster_group.center_radius[3] = 1.0f;
            cluster_group.error_ext[0]     = FLT_MAX;
            cluster_group.depth            = 0;
            cluster_group.member_first     = 0u;
            cluster_group.member_count     = 1u;
            cluster_group.flags            = 1u;      // terminal
            const uint32_t cluster_members[1]  = { 0u };
            const uint32_t cluster_vertices[4] = { 0u, 1u, 2u, 3u };
            const uint32_t cluster_triangles[2] = {
                0u | (1u << 8u) | (2u << 16u),
                1u | (2u << 8u) | (3u << 16u)
            };

            math::BoundingVolumesData bounds{};
            bounds.aabbMin[0] = -1.0f; bounds.aabbMin[1] = -1.0f; bounds.aabbMin[2] = -4.0f;
            bounds.aabbMax[0] =  4.0f; bounds.aabbMax[1] =  8.0f; bounds.aabbMax[2] =  1.0f;
            bounds.obbCenter[0] = 1.5f; bounds.obbCenter[1] = 3.5f; bounds.obbCenter[2] = -1.5f;
            bounds.obbAxisX[0] = 1.0f;
            bounds.obbAxisY[1] = 1.0f;
            bounds.obbAxisZ[2] = 1.0f;
            bounds.obbHalfSize[0] = 2.5f; bounds.obbHalfSize[1] = 4.5f; bounds.obbHalfSize[2] = 2.5f;
            bounds.sphereCenter[0] = 1.5f; bounds.sphereCenter[1] = 3.5f; bounds.sphereCenter[2] = -1.5f;
            bounds.sphereRadius    = 6.0f;

            PackEntry entries[14] = {
                { AnsiString("GeometryHeader"), &header,         uint32(sizeof(header)) },
                { AnsiString("BoundingVolumes"), &bounds,        uint32(sizeof(bounds)) },
                { AnsiString("AttributeMeta"),   attribute_meta, uint32(sizeof(attribute_meta)) },
                { AnsiString("POSITION"),        positions,      uint32(sizeof(positions)) },
                { AnsiString("NORMAL"),          normals,        uint32(sizeof(normals)) },
                { AnsiString("indices"),         indices,        uint32(sizeof(indices)) },
                { AnsiString("cluster_header"), &cluster_header, uint32(sizeof(cluster_header)) },
                { AnsiString("cluster_metas"), &cluster_meta, uint32(sizeof(cluster_meta)) },
                { AnsiString("cluster_descriptors"), &cluster_descriptor, uint32(sizeof(cluster_descriptor)) },
                { AnsiString("cluster_bounds"), &cluster_bounds, uint32(sizeof(cluster_bounds)) },
                { AnsiString("cluster_groups"), &cluster_group, uint32(sizeof(cluster_group)) },
                { AnsiString("cluster_members"), cluster_members, uint32(sizeof(cluster_members)) },
                { AnsiString("cluster_vertices"), cluster_vertices, uint32(sizeof(cluster_vertices)) },
                { AnsiString("cluster_triangles"), cluster_triangles, uint32(sizeof(cluster_triangles)) },
            };

            return BuildMinipack(bytes, entries, 14);
        }
    };

    GeometryVertexFormat MakeVertexFormat()
    {
        GeometryVertexFormat gvf;
        gvf.Add(VertexSemantic::Position, VK_FORMAT_R32G32B32_SFLOAT);
        gvf.Add(VertexSemantic::Normal,   VK_FORMAT_R32G32B32_SFLOAT);
        return gvf;
    }

    /// 业务终态观测点。所有权在回调里转交，必须当场取走指针再核对。
    struct LoadProbe
    {
        int      calls    = 0;
        bool     success  = false;
        Geometry *geometry = nullptr;
        void    *last_user = nullptr;
    };

    void OnLoadDone(Geometry *geometry, bool success, void *user_data)
    {
        LoadProbe *p = static_cast<LoadProbe *>(user_data);
        if (!p)
            return;

        ++p->calls;
        p->success   = success;
        p->geometry  = geometry;
        p->last_user = user_data;
    }

    struct Fixture
    {
        Window         *win   = nullptr;
        Instance *inst  = nullptr;

        // 必须写全限定名：LoadGeometry.h 在 hgl 命名空间留下一份同名前置声明，
        // 未加限定时会解析到那个不完整类型（与生产装载函数参数不兼容）。
        hgl::render::vulkan::Device *device = nullptr;

        Queue    *obs_queue = nullptr;
        RenderCmdBuffer *obs_cmd  = nullptr;

        vk_validation_test::ValidationCountOut *validation = nullptr;
        uint32_t                                validation_errors = 0;

        bool Setup()
        {
            InitNativeWindowSystem();
            win = CreateRenderWindow(OS_TEXT("TestGeometryStagingUploadGPU"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation         = true;

            InitVulkanInstanceProperties();

            validation = new vk_validation_test::ValidationCountOut;

            inst = CreateInstance(U8_TEXT("TestGeometryStagingUploadGPU"), validation, &cili);
            if (!inst)
            {
                delete validation;
                validation = nullptr;
                return false;
            }

            device = CreateRenderDevice(inst, win, nullptr);
            if (!device)
                return false;

            obs_queue = device->CreateQueue(ObjectNameBuilder("GeoStagingObsQueue"), 4);
            obs_cmd   = device->CreateRenderCommandBuffer(ObjectNameBuilder("GeoStagingObsCmd"));

            return obs_queue != nullptr && obs_cmd != nullptr;
        }

        void Teardown()
        {
            SubmissionFaults::Clear();

            if (device)
                device->WaitIdle();

            if (obs_cmd)   { delete obs_cmd;   obs_cmd   = nullptr; }
            if (obs_queue) { delete obs_queue; obs_queue = nullptr; }

            if (device)
            {
                const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
                Check(report.IsTerminalSuccess(), "设备关闭必须终态成功（几何/staging 已全部归还）");
                Check(device->GetTrackedObjectCount() == 0,
                      "设备关闭后不得残留被跟踪对象（整链零泄漏）");
                if (!report.IsTerminalSuccess())
                    GLogError(u8"[CLOSE] %s", report.ToString().c_str());
                delete device;
                device = nullptr;
            }

            if (validation)
                validation_errors = validation->TotalErrors();

            if (inst) { delete inst; inst = nullptr; }

            if (win)  { delete win;  win  = nullptr; }
        }
    };

    template<typename Pred>
    int Drive(GpuUploadQueue &upload, Pred pred, const int max_iters = 4000)
    {
        for (int i = 0; i < max_iters; ++i)
        {
            upload.Update();
            if (pred())
                return i;
            SleepSecond(0.001);
        }
        return -1;
    }

    bool WaitProven(Queue &queue, const GpuSubmissionToken &token)
    {
        if (!token.IsValid())
            return false;

        for (int i = 0; i < 500; ++i)
        {
            if (queue.IsSubmissionComplete(token))
                return true;
            SleepSecond(0.01);
        }
        return false;
    }

    /// 观测通道：设备侧缓冲 → host 可见，走生产 Queue 提交并证明完成，再逐字节比对。
    bool VerifyDeviceBuffer(Fixture &f, BufferOwner *src, const void *expect,
                            const VkDeviceSize bytes, const char *tag)
    {
        if (!Check(src != nullptr, "待核对缓冲必须存在"))
            return false;

        Buffer *readback = f.device->CreateBuffer(ObjectNameBuilder("GeoStagingReadback"),
                                                        VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                        bytes, bytes, nullptr,
                                                        BufferAllocPolicy::Readback);
        if (!Check(readback != nullptr, "读回缓冲必须创建成功"))
            return false;

        bool ok = false;

        const VkCommandBuffer cb = VkCommandBuffer(*f.obs_cmd);

        if (Check(f.obs_cmd->Begin(), "观测命令缓冲必须可开始录制"))
        {
            VkBufferCopy region{};
            region.size = bytes;
            vkCmdCopyBuffer(cb, src->GetBuffer(), readback->GetBuffer(), 1, &region);

            if (Check(f.obs_cmd->End(), "观测命令缓冲必须可结束录制"))
            {
                const SubmitResult sub = f.obs_queue->SubmitDetailed(f.obs_cmd, nullptr, 0, nullptr, 0);

                if (Check(sub.IsSubmitted(), "观测 copy 提交必须成功")
                    && Check(WaitProven(*f.obs_queue, sub.token), "观测 token 必须可证明完成"))
                {
                    DeviceMemory *mem = readback->GetMemory();
                    void *mapped = mem ? mem->Map(0, bytes) : nullptr;

                    if (Check(mapped != nullptr, "读回缓冲必须可映射"))
                    {
                        mem->InvalidateMapped();

                        ok = Check(memcmp(mapped, expect, static_cast<size_t>(bytes)) == 0, tag);

                        if (!ok)
                            GLogError(u8"[FAIL] %s 内容与源 staging 不一致", tag);

                        mem->Unmap();
                    }
                }
            }
        }

        BufferLifecycleAccess::Destroy(readback);
        return ok;
    }

    /// 正常链路：真实 DMA、终态恰好一次、内容落位、预算归零、可重复泵。
    ///
    /// 内容核对只落在 IBO 上：device-local VertexAttribBuffer 的能力位刻意不含 TRANSFER_SRC
    /// （内容只由 BufferToBuffer DMA 写入，见 VertexAttribBuffer.h），拿它当
    /// copy 源会被验证层判违规。顶点侧的「命令真的执行」由 lane 信号值与提交
    /// 计数间接证明；索引侧做逐字节比对。
    bool RunNormalChain(Fixture &f, const GeometrySource &src)
    {
        GeometryVertexFormat gvf = MakeVertexFormat();

        bool contents_ok = false;

        {
            GpuUploadQueue upload(f.device);
            LoadProbe      probe;

            Buffer *staging = f.device->CreateBuffer(ObjectNameBuilder("GeoStagingSrc"),
                                                           VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                                           src.bytes.GetCount(),
                                                           src.bytes.GetCount(),
                                                           src.bytes.GetData(),
                                                           BufferAllocPolicy::CPUVisible);
            if (!Check(staging != nullptr, "staging 缓冲必须创建成功"))
                return false;

            void *map_ptr = staging->Map(0, staging->GetSize());
            if (!Check(map_ptr != nullptr, "staging 必须可映射"))
            {
                staging->Unmap();
                BufferLifecycleAccess::Destroy(staging);
                return false;
            }

            LoadGeometryFromStagingAsync(f.device, gvf, &upload, staging, map_ptr,
                                         static_cast<uint32>(staging->GetSize()),
                                         OS_TEXT("TestGeometryStagingUploadGPU"),
                                         OnLoadDone, &probe, kOwnerTag);

            // 回退路径会在返回前同步回调；这里回调了就等于没走 DMA。
            if (!Check(probe.calls == 0, "属性格式精确一致时必须走 DMA 分支（不得同步回退）"))
                return false;

            if (!Check(Drive(upload, [&probe] { return probe.calls > 0; }) >= 0,
                       "Direct-to-Staging 装载必须在生产 Update 驱动下收敛"))
                return false;

            Check(probe.calls == 1, "装载终态必须恰好回调一次");
            Check(probe.success, "正常链路必须报告成功");
            Check(probe.last_user == &probe, "回调上下文必须是发起方数据");
            Check(upload.GetCurrentStagingMemory() == 0, "落定后 staging 预算必须归零");

            // 2 个 VertexAttribBuffer + 1 个 IBO ⇒ 生产队列必须真的发出三次 DMA，且车道信号推进。
            Check(upload.GetUploadLaneValue() >= 3u,
                  "三个子任务必须各产生一次真实提交（车道信号必须推进）");

            Geometry *geometry = probe.geometry;
            if (!Check(geometry != nullptr, "成功终态必须交出几何"))
                return false;

            for (int i = 0; i < 10; ++i)
                upload.Update();

            Check(probe.calls == 1, "终态之后的重复泵不得再次回调（迟到/重复必须幂等）");
            Check(upload.GetCurrentStagingMemory() == 0, "重复泵不得重新占用 staging 预算");

            Check(geometry->GetVertexAttribBufferCount() == 2, "几何必须建出两个顶点属性缓冲");
            Check(geometry->GetIndexCount() == kIndexCount, "几何索引数必须与源一致");
            Check(geometry->GetVertexAttribBuffer(VertexSemantic::Position) != nullptr,
                  "必须建出 POSITION 顶点缓冲");
            Check(geometry->GetVertexAttribBuffer(VertexSemantic::Normal) != nullptr,
                  "必须建出 NORMAL 顶点缓冲");
            Check(geometry->GetClusterData().IsValid()
                  && geometry->GetClusterData().metas.GetCount() == 1
                  && geometry->GetClusterData().leaf_ids.GetCount() == 1,
                  "v5 Cluster DAG 必须在 DMA 路径中完整挂接到几何");

            contents_ok = VerifyDeviceBuffer(f, geometry->GetIBO(), src.indices, kIndexBytes,
                                             "indices 必须被生产上传真的写入设备侧");

            hgl::scene::GeometryFactoryInternal::Destroy(geometry);
        }

        // 注：不在此断言「设备被跟踪对象数回到基线」。队列首次提交会惰性分配
        // fence 槽/车道信号量/环形 staging，并**由跟踪器保活到设备销毁**（非泄漏），
        // 因此逐用例的绝对计数不成立。整链零泄漏由 Teardown 的
        // 「设备关闭后 GetTrackedObjectCount()==0」判定。这里只证明本用例的
        // 归属：staging 预算归零 + 几何已由本作用域释放。

        return contents_ok;
    }

    /// 确定未提交（提交预留失败）：走 discard 协议 ⇒ 该子任务诚实失败，
    /// 其余子任务照常落定，作业只有一次失败终态，staging/半成品几何全部回滚。
    bool RunNotSubmittedChain(Fixture &f, const GeometrySource &src)
    {
        GeometryVertexFormat gvf = MakeVertexFormat();

        {
            GpuUploadQueue upload(f.device);
            LoadProbe      probe;

            Buffer *staging = f.device->CreateBuffer(ObjectNameBuilder("GeoStagingFailSrc"),
                                                           VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                                           src.bytes.GetCount(),
                                                           src.bytes.GetCount(),
                                                           src.bytes.GetData(),
                                                           BufferAllocPolicy::CPUVisible);
            if (!Check(staging != nullptr, "未提交链 staging 缓冲必须创建成功"))
                return false;

            void *map_ptr = staging->Map(0, staging->GetSize());
            if (!Check(map_ptr != nullptr, "未提交链 staging 必须可映射"))
            {
                staging->Unmap();
                BufferLifecycleAccess::Destroy(staging);
                return false;
            }

            SubmissionFaults::Arm(kSubmissionFaultReserveOOM, 1);

            LoadGeometryFromStagingAsync(f.device, gvf, &upload, staging, map_ptr,
                                         static_cast<uint32>(staging->GetSize()),
                                         OS_TEXT("TestGeometryStagingUploadGPU:not-submitted"),
                                         OnLoadDone, &probe, kOwnerTag);

            if (!Check(probe.calls == 0, "未提交链也必须走 DMA 分支（不得同步回退）"))
                return false;

            if (!Check(Drive(upload, [&probe] { return probe.calls > 0; }) >= 0,
                       "确定未提交后必须收敛出唯一终态"))
                return false;

            // Hits 必须在 Clear 之前读取：Clear 会同时清零计数。
            Check(SubmissionFaults::Hits(kSubmissionFaultReserveOOM) == 1u,
                  "注入必须真的命中生产预留失败分支");

            SubmissionFaults::Clear();

            Check(probe.calls == 1, "未提交链的终态必须恰好一次（多子任务汇合不得多次）");
            Check(!probe.success, "未提交链必须如实报告失败");
            Check(probe.geometry == nullptr, "失败终态不得交出半成品几何");

            for (int i = 0; i < 10; ++i)
                upload.Update();

            Check(probe.calls == 1, "失败终态之后的重复泵不得再次回调");
            Check(upload.GetCurrentStagingMemory() == 0, "未提交链必须把 staging 预算全部归还");
        }

        // 零泄漏由关闭期统一判定（惰性设备对象保活到设备销毁，逐用例绝对计数不成立）。
        return true;
    }

    /// 结果不可判定：Update 期间不得发终态；只有设备级完成证明之后才给唯一终态。
    bool RunUndecidableChain(Fixture &f, const GeometrySource &src)
    {
        GeometryVertexFormat gvf = MakeVertexFormat();

        {
            GpuUploadQueue upload(f.device);
            LoadProbe      probe;

            Buffer *staging = f.device->CreateBuffer(ObjectNameBuilder("GeoStagingUnkSrc"),
                                                           VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                                           src.bytes.GetCount(),
                                                           src.bytes.GetCount(),
                                                           src.bytes.GetData(),
                                                           BufferAllocPolicy::CPUVisible);
            if (!Check(staging != nullptr, "不可判定链 staging 缓冲必须创建成功"))
                return false;

            void *map_ptr = staging->Map(0, staging->GetSize());
            if (!Check(map_ptr != nullptr, "不可判定链 staging 必须可映射"))
            {
                staging->Unmap();
                BufferLifecycleAccess::Destroy(staging);
                return false;
            }

            SubmissionFaults::Arm(kSubmissionFaultSubmitUnknown, 1);

            LoadGeometryFromStagingAsync(f.device, gvf, &upload, staging, map_ptr,
                                         static_cast<uint32>(staging->GetSize()),
                                         OS_TEXT("TestGeometryStagingUploadGPU:unknown"),
                                         OnLoadDone, &probe, kOwnerTag);

            if (!Check(probe.calls == 0, "不可判定链也必须走 DMA 分支（不得同步回退）"))
                return false;

            for (int i = 0; i < 40; ++i)
                upload.Update();

            // 同前：Hits 必须在 Clear 之前读取。
            Check(SubmissionFaults::Hits(kSubmissionFaultSubmitUnknown) == 1u,
                  "注入必须真的命中生产不可判定分支");

            SubmissionFaults::Clear();

            Check(probe.calls == 0,
                  "不可判定期间绝不得发业务终态（GPU 可能仍在读共享 staging）");
            Check(upload.GetCurrentStagingMemory() > 0,
                  "不可判定期间 staging 预算必须保持占用（源不得被判为可回收）");

            const GpuUploadQueue::QuiesceOutcome outcome = upload.Quiesce();

            Check(outcome == GpuUploadQueue::QuiesceOutcome::Quiesced,
                  "设备级完成证明必须给出 Quiesced");
            Check(probe.calls == 1, "完成证明之后终态必须恰好一次");
            Check(!probe.success, "不可判定链必须诚实报告失败");
            Check(probe.geometry == nullptr, "不可判定链失败终态不得交出几何");
            Check(upload.GetCurrentStagingMemory() == 0, "完成证明之后 staging 预算必须归零");

            for (int i = 0; i < 10; ++i)
                upload.Update();

            Check(probe.calls == 1, "重复泵/重复静默不得重复终态");
        }

        // 零泄漏由关闭期统一判定（惰性设备对象保活到设备销毁，逐用例绝对计数不成立）。
        return true;
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestGeometryStagingUploadGPU"));

    Fixture f;
    if (!f.Setup())
    {
        GLogWarning(u8"无可用 Vulkan 设备/窗口，跳过真机验收");
        f.Teardown();
        return 77;   // 环境缺失：CTest SKIP，绝不计通过
    }

    GeometrySource src;
    if (!Check(src.Build(), "测试几何 minipack 必须组装成功"))
    {
        f.Teardown();
        return 1;
    }

    Check(RunNormalChain(f, src), "R1 正常 Direct-to-Staging 链路必须闭环");
    Check(RunNotSubmittedChain(f, src), "R3 确定未提交必须一次性回滚");
    Check(RunUndecidableChain(f, src), "R4 结果不可判定必须保活到完成证明");

    f.Teardown();

    Check(f.validation_errors == 0u,
          "0 Validation Error：验证层全程（含关闭路径）不得报任何错误");

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestGeometryStagingUploadGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestGeometryStagingUploadGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
