#include <hgl/scene/texture/TextureMipStreaming.h>
#include <hgl/asset/LoadedFileManager.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <cstring>

using namespace hgl;

namespace
{
    int g_failed = 0;
    void Check(bool ok, const char *what)
    {
        if (!ok)
        {
            GLogError(u8"TestTextureMipStreaming 失败: %s", what);
            ++g_failed;
        }
    }

    scene::TextureFileHeader MakeHeader(uint32 w, uint32 h, uint8 mips)
    {
        scene::TextureFileHeader header{};
        memcpy(header.id_str, "Texture\x1a", 7);
        header.version = 0;
        header.width = w;
        header.height = h;
        header.depth = 1;
        header.mipmaps = mips;
        header.pixel_format.channels = 4;
        header.pixel_format.colors[0] = 'R';
        header.pixel_format.colors[1] = 'G';
        header.pixel_format.colors[2] = 'B';
        header.pixel_format.colors[3] = 'A';
        header.pixel_format.bits[0] = header.pixel_format.bits[1] = 8;
        header.pixel_format.bits[2] = header.pixel_format.bits[3] = 8;
        return header;
    }

    struct RangeObservation
    {
        uint64 read_offset = ~0ull;
        int64 requested_size = 0;
        int read_calls = 0;
    };

    class TrackingRangeSource final : public io::AsyncFileByteSource
    {
    public:
        ValueArray<uint8> bytes;
        RangeObservation *observation = nullptr;
        bool supported = true;
        int64 GetSize() override { return bytes.GetCount(); }
        int64 Read(uint8 *buffer, int64 size) override
        {
            const int64 n = size < bytes.GetCount() ? size : bytes.GetCount();
            memcpy(buffer, bytes.GetData(), (size_t)n);
            return n;
        }
        bool SupportsRange() const override { return supported; }
        int64 ReadRange(uint64 offset, uint8 *buffer, int64 size) override
        {
            if (observation)
            {
                observation->read_offset = offset;
                observation->requested_size = size;
                ++observation->read_calls;
            }
            if (!supported || offset >= (uint64)bytes.GetCount())
                return -1;
            const int64 available = bytes.GetCount() - (int64)offset;
            const int64 n = size < available ? size : available;
            if (n <= 0) return -1;
            memcpy(buffer, bytes.GetData() + offset, (size_t)n);
            return n;
        }
    };

    struct Capture final : LoadedFileHandler
    {
        int loaded = 0;
        int failed = 0;
        int cancelled = 0;
        io::AsyncFileLoadError error = io::AsyncFileLoadError::None;
        uint64 got_bytes = 0;
        uint8 first = 0, last = 0;
        void OnFileLoaded(const FileLoadTicket &, LoadedFile *file) override
        {
            ++loaded;
            got_bytes = file->GetSize();
            if (file->GetData() && got_bytes)
            {
                first = file->GetData()[0];
                last = file->GetData()[got_bytes - 1];
            }
        }
        void OnFileFailed(const FileLoadTicket &, io::AsyncFileLoadError e) override { ++failed; error = e; }
        void OnFileCancelled(const FileLoadTicket &) override { ++cancelled; }
    };

    void PumpAll(LoadedFileManager &manager, Capture &capture)
    {
        for (int i = 0; i < 100000 && manager.GetPendingJobCount() > 0; ++i)
        {
            manager.Pump();
            manager.Collect();
        }
        (void)capture;
    }

    void TestLayoutAndPlan()
    {
        const auto header = MakeHeader(4096, 4096, 13);
        scene::TextureMipLayout layout;
        scene::TextureMipError error = scene::TextureMipError::None;
        Check(scene::BuildTextureMipLayout(header, VK_FORMAT_R8G8B8A8_UNORM, layout, &error),
              "4K RGBA8 完整链布局成功");
        Check(layout.payload_bytes == 89478488ull && layout.levels.GetCount() == 13,
              "4K 完整链字节精确");
        Check(!scene::ValidateTextureMipLayout(layout, 100, &error) && error == scene::TextureMipError::TruncatedSource,
              "截断源明确报错");

        scene::TextureMipPlan plan;
        Check(scene::PlanTextureMipAllocation(layout, 1024, 64, 1, plan, &error),
              "4K 源按画质分配 1K");
        Check(plan.allocated_width == 1024 && plan.allocated_height == 1024
              && plan.allocated_mipmaps == 11 && plan.base_source_mip == 2,
              "1K 图像分配固定且源映射正确");
        Check(plan.allocated_bytes == 5592408ull, "1K 链仅分配裁剪后的范围");
        Check(plan.initial_tail_mip == 4 && plan.initial_payload_bytes == 21848ull,
              "首次覆盖 64..1 的低清尾部");
        Check(layout.levels[plan.base_source_mip + plan.initial_tail_mip].width == 64,
              "尾部起点按实际尺寸而非固定源 Mip 编号");

        scene::TextureMipChunk chunk;
        Check(scene::PlanTextureMipChunk(layout, plan, 0, 0, 4096, 1024 * 1024, chunk, &error),
              "1M 预算可拆分 1024 Mip");
        Check(chunk.payload_bytes == 1024 * 1024 && chunk.height == 256,
              "超大级别按合法行区域严格受限");
        Check(chunk.source_offset == layout.levels[2].file_offset,
              "裁剪后的级别从真实源偏移读取");
        Check(scene::PlanTextureMipChunk(layout, plan, 0, 256, 4096, 1024 * 1024, chunk, &error)
              && chunk.y == 256 && chunk.payload_bytes == 1024 * 1024,
              "后续区域偏移连续");
        Check(!scene::PlanTextureMipChunk(layout, plan, 0, 0, 4096, 1023, chunk, &error)
              && error == scene::TextureMipError::InvalidBudget,
              "单行也超过硬预算时不绕过硬上限");

        const auto single = MakeHeader(2048, 2048, 1);
        scene::TextureMipLayout single_layout;
        Check(!scene::BuildTextureMipLayout(single, VK_FORMAT_R8G8B8A8_UNORM, single_layout, &error)
              && error == scene::TextureMipError::MissingRequiredMipChain,
              "要求 Mip 的分类缺少链直接报错，不生成兜底");
        const auto partial = MakeHeader(2048, 2048, 3);
        Check(!scene::BuildTextureMipLayout(partial, VK_FORMAT_R8G8B8A8_UNORM, single_layout, &error)
              && error == scene::TextureMipError::MissingRequiredMipChain,
              "部分链仍不合法");
        Check(!scene::PlanTextureMipAllocation(layout, 0, 64, 1, plan, &error)
              && error == scene::TextureMipError::InvalidQualityLimit,
              "无效画质上限报错");

        const uint32 demand = scene::EstimateTextureDemandDimension(4.0f, 20.0f, 1.0f, 1080, 1.0f, 1024);
        Check(demand >= 128 && demand <= 1024, "屏幕占用估算落在分配上限内");

        auto make_bc = [](uint32 w, uint32 h, VkFormat format, uint32 block_bytes)
        {
            scene::TextureMipLayout bl;
            bl.source_width = w; bl.source_height = h; bl.source_mipmaps = 0;
            bl.faces = 1; bl.format = format; bl.pixel_bits = block_bytes * 2;
            uint32 mw = w, mh = h;
            while (true) { ++bl.source_mipmaps; if (mw == 1 && mh == 1) break; if (mw > 1) mw >>= 1; if (mh > 1) mh >>= 1; }
            bl.required_mipmaps = bl.source_mipmaps;
            uint64 off = scene::TextureFileHeaderLength;
            mw = w; mh = h;
            for (uint32 i = 0; i < bl.source_mipmaps; ++i)
            {
                const uint64 face = (uint64)((mw + 3u) / 4u) * ((mh + 3u) / 4u) * block_bytes;
                scene::TextureMipLevel ml; ml.width = mw; ml.height = mh;
                ml.face_bytes = face; ml.stored_bytes = face; ml.file_offset = off;
                bl.levels.Add(ml); off += face; bl.payload_bytes += face;
                if (mw > 1) mw >>= 1; if (mh > 1) mh >>= 1;
            }
            return bl;
        };
        scene::TextureMipError bc_error = scene::TextureMipError::None;
        const scene::TextureMipLayout bc7 = make_bc(1024, 1024, PF_BC7UN, 16);
        Check(scene::ValidateTextureMipLayout(bc7, 0, &bc_error), "BC7 手动权威链合法");
        scene::TextureMipPlan bc7_plan;
        Check(scene::PlanTextureMipAllocation(bc7, 1024, 64, 1, bc7_plan, &bc_error), "BC7 固定分配 1024");
        scene::TextureMipChunk bc7a{}, bc7b{};
        Check(scene::PlanTextureMipChunk(bc7, bc7_plan, 0, 0, 1024, 65536, bc7a, &bc_error),
              "BC7 1M 预算分解首块");
        Check(bc7a.y == 0 && bc7a.height == 64 && bc7a.payload_bytes == 65536
              && bc7a.source_offset == bc7.levels[0].file_offset, "BC7 64 像素行为 64KiB");
        Check(scene::PlanTextureMipChunk(bc7, bc7_plan, 0, 64, 1024, 65536, bc7b, &bc_error)
              && bc7b.y == 64 && bc7b.height == 64 && bc7b.payload_bytes == 65536
              && bc7b.source_offset == bc7a.source_offset + 65536, "BC7 后续块按块行推进字节偏移");
        Check(!scene::PlanTextureMipChunk(bc7, bc7_plan, 0, 1, 1024, 65536, bc7a, &bc_error)
              && bc_error == scene::TextureMipError::InvalidChunk, "BC7 起始偏移必须按 4 像素块行对齐");
        Check(!scene::PlanTextureMipChunk(bc7, bc7_plan, 0, 0, 1024, 4095, bc7a, &bc_error)
              && bc_error == scene::TextureMipError::InvalidBudget, "BC7 不足一个块行预算直接报错");
        const scene::TextureMipLayout bc5 = make_bc(13, 5, PF_BC5UN, 16);
        scene::TextureMipPlan bc5_plan;
        Check(scene::PlanTextureMipAllocation(bc5, 13, 13, 1, bc5_plan, &bc_error), "BC5 非方形链合法");
        scene::TextureMipChunk bc5a{}, bc5b{};
        Check(scene::PlanTextureMipChunk(bc5, bc5_plan, 0, 0, 5, 64, bc5a, &bc_error)
              && bc5a.height == 4 && bc5a.payload_bytes == 64
              && bc5a.source_offset == bc5.levels[0].file_offset, "BC5 非 4 倍数宽覆盖两个块列");
        Check(scene::PlanTextureMipChunk(bc5, bc5_plan, 0, 4, 5, 64, bc5b, &bc_error)
              && bc5b.y == 4 && bc5b.height == 1 && bc5b.payload_bytes == 64
              && bc5b.source_offset == bc5a.source_offset + 64, "BC5 最后不足四行作为一个块行");
        const scene::TextureMipLayout rgba_cube = [&]()
        {
            scene::TextureMipLayout cl;
            cl.source_width = 16; cl.source_height = 16; cl.source_mipmaps = 5;
            cl.required_mipmaps = 5; cl.faces = 6; cl.format = VK_FORMAT_R8G8B8A8_UNORM; cl.pixel_bits = 32;
            uint64 off = scene::TextureFileHeaderLength; uint32 dim = 16;
            for (uint32 i = 0; i < 5; ++i)
            {
                uint64 face = (uint64)dim * dim * 4; if (face < 8) face = 8;
                scene::TextureMipLevel ml; ml.width = dim; ml.height = dim;
                ml.face_bytes = face; ml.stored_bytes = face * 6; ml.file_offset = off;
                cl.levels.Add(ml); off += face * 6; cl.payload_bytes += face * 6; dim >>= 1;
            }
            return cl;
        }();
        scene::TextureMipPlan rgba_cube_plan;
        scene::TextureMipChunk cube_region{};
        Check(scene::PlanTextureMipAllocation(rgba_cube, 16, 16, 1, rgba_cube_plan, &bc_error)
              && scene::PlanTextureMipChunk(rgba_cube, rgba_cube_plan, 0, 1, 16, 64 * 2, cube_region, &bc_error, 2)
              && cube_region.y == 1 && cube_region.height == 2 && cube_region.face == 2
              && cube_region.source_offset == rgba_cube.levels[0].file_offset + 2 * rgba_cube.levels[0].face_bytes + 64,
              "RGBA8 Cube 像素行分块不套用 BC 四行对齐");
    }

    void TestRangeIO()
    {
        LoadedFileManager manager;
        Check(manager.Start(1), "范围 IO worker 启动");
        ValueArray<uint8> raw;
        for (int i = 0; i < 4096; ++i) raw.Add((uint8)(i * 7 + 3));

        Capture handler;
        RangeObservation observation;
        TrackingRangeSource *source = new TrackingRangeSource;
        source->observation = &observation;
        for (int i = 0; i < raw.GetCount(); ++i) source->bytes.Add(raw[i]);
        const FileLoadId id = manager.SubmitRange(OS_TEXT("synthetic.tex"), 1024, 128, &handler,
                                                  io::AsyncFilePriority::Normal, source, nullptr, 128);
        Check(id != 0, "范围请求被接受");
        PumpAll(manager, handler);
        Check(handler.loaded == 1 && handler.got_bytes == 128, "范围仅交付请求长度");
        Check(handler.first == raw[1024] && handler.last == raw[1151], "范围字节精确");
        Check(observation.read_calls == 1 && observation.read_offset == 1024
              && observation.requested_size == 128,
              "IO worker 只访问目标偏移、次数与请求长度精确");

        Capture bad;
        const FileLoadId out_of_bounds = manager.SubmitRange(OS_TEXT("synthetic.tex"), 4000, 256, &bad,
                                                             io::AsyncFilePriority::Normal, new TrackingRangeSource, nullptr, 256);
        Check(out_of_bounds != 0, "越界请求进入失败回调");
        PumpAll(manager, bad);
        Check(bad.failed == 1 && bad.error == io::AsyncFileLoadError::RangeOutOfBounds && bad.loaded == 0,
              "越界范围明确失败，不截短交付");

        Capture unsupported;
        TrackingRangeSource *plain = new TrackingRangeSource;
        plain->supported = false;
        for (int i = 0; i < 64; ++i) plain->bytes.Add((uint8)i);
        manager.SubmitRange(OS_TEXT("plain.tex"), 8, 16, &unsupported,
                            io::AsyncFilePriority::Normal, plain, nullptr, 16);
        PumpAll(manager, unsupported);
        Check(unsupported.failed == 1 && unsupported.error == io::AsyncFileLoadError::UnsupportedRange,
              "不支持范围的来源明确报错，不整读兜底");

        ValueArray<uint8> dest;
        dest.Resize(32);
        Capture direct;
        TrackingRangeSource *direct_source = new TrackingRangeSource;
        for (int i = 0; i < 64; ++i) direct_source->bytes.Add((uint8)(i + 1));
        const FileLoadId did = manager.SubmitRangeDirect(OS_TEXT("direct.tex"), 16, 32, dest.GetData(), dest.GetCount(),
                                                         &direct, io::AsyncFilePriority::Normal, direct_source, nullptr, 32);
        Check(did != 0, "直读范围被接受");
        PumpAll(manager, direct);
        Check(direct.loaded == 1 && dest[0] == 17 && dest[31] == 48, "直读范围写入调用方缓冲");
        manager.Stop(thread::ShutdownMode::Drain);
        manager.Pump();
        manager.Collect();
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestTextureMipStreaming"));
    TestLayoutAndPlan();
    TestRangeIO();
    if (g_failed)
    {
        GLogError(u8"TestTextureMipStreaming: %d 项失败", g_failed);
        return 1;
    }
    GLogInfo(u8"TestTextureMipStreaming: 全部通过");
    return 0;
}
