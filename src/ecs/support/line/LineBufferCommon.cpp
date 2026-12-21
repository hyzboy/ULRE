#include <hgl/ecs/support/line/LineBufferCommon.h>
#include <hgl/scene/geo/GeometryFactory.h>
#include <hgl/scene/geo/detail/GeometryFactoryInternal.h>
#include <hgl/scene/geo/VKGeometry.h>
#include <hgl/scene/geo/GeometryCreater.h>
#include <hgl/scene/geo/GeometryVertexFormat.h>
#include <hgl/scene/mesh/GeometryDataBuffer.h>
#include <hgl/scene/mesh/GeometryDrawRange.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/ResourceIdentity.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/debug/DebugChannel.h>



namespace hgl::ecs::detail
{
    int FlushRetiredLineBuffers(ValueArray<RetiredLineBuffer> &retired,
                                const uint64_t proven_completed,
                                const bool proof_all)
    {
        if (retired.GetCount() == 0)
            return 0;

        const uint64_t watermark = proof_all ? UINT64_MAX : proven_completed;

        int destroyed = 0;
        int kept = 0;

        for (int i = 0; i < retired.GetCount(); ++i)
        {
            RetiredLineBuffer entry = retired[i];

            // 顺序不可换：先撤视图/几何，再由几何析构归还 VertexAttribBuffer/IBO 的托管份额。
            // （几何析构不是物理释放 —— 份额归还后仍由 BufferManager 的证据门把关。）
            if (entry.ready_epoch > watermark)
            {
                retired[kept++] = entry;
                continue;
            }

            SAFE_CLEAR(entry.draw_range);
            SAFE_CLEAR(entry.data_buffer);
            hgl::scene::GeometryFactoryInternal::DestroyRef(entry.geometry);
            ++destroyed;
        }

        if (kept != retired.GetCount())
            retired.Delete(kept, retired.GetCount() - kept);

        return destroyed;
    }

    bool ComputeLineBufferTargetCapacity(uint64_t needed,
                                         uint32_t granule,
                                         uint32_t current_capacity,
                                         uint32_t &out_capacity)
    {
        const uint64_t g = granule ? granule : 1u;
        const uint64_t rounded_required = ((needed + g - 1u) / g) * g;
        uint64_t target = rounded_required;

        if (current_capacity)
        {
            const uint64_t doubled = static_cast<uint64_t>(current_capacity) * 2u;
            if (target < doubled)
                target = doubled;
        }

        target = ((target + g - 1u) / g) * g;
        if (target > kLineBufferMaxCapacity)
            target = rounded_required;

        if (target > kLineBufferMaxCapacity)
            return false;

        out_capacity = static_cast<uint32_t>(target);
        return true;
    }

    void LineBufferBackoff::Reset()
    {
        failed_capacity    = 0;
        retry_delay_frames = 0;
        last_failure_frame = 0;
    }

    bool LineBufferBackoff::ShouldSkip(uint32_t target_capacity, uint32_t frame_serial) const
    {
        return failed_capacity == target_capacity
            && retry_delay_frames > 0
            && static_cast<uint32_t>(frame_serial - last_failure_frame) < retry_delay_frames;
    }

    void LineBufferBackoff::RecordFailure(uint32_t target_capacity, uint32_t frame_serial)
    {
        if (failed_capacity != target_capacity)
        {
            failed_capacity    = target_capacity;
            retry_delay_frames = 1;
        }
        else if (retry_delay_frames < 60)
        {
            retry_delay_frames = retry_delay_frames > 30 ? 60 : retry_delay_frames * 2;
        }

        last_failure_frame = frame_serial;
    }

    bool LineBufferCandidate::Create(::hgl::render::vulkan::Device *dev,
                                     scene::BufferManager *bm,
                                     const scene::GeometryVertexFormat &format,
                                     const AnsiString &name,
                                     uint32_t capacity_lines,
                                     const char *log_tag)
    {
        geometry = scene::CreateGeometry(dev,
                                         format,
                                         name,
                                         capacity_lines * 2u,
                                         0,
                                         ::hgl::render::vulkan::IndexType::AUTO,
                                         bm,
                                         ::hgl::render::vulkan::BufferAllocPolicy::StagedUpload);
        if (!geometry)
        {
            MLogErrorF(ECSLine,"{} Failed to create replacement LineBuffer geometry (capacity={})", log_tag, capacity_lines);
            return false;
        }

        // 顶点输入统一为 SSBO：GeometryDataBuffer 槽位数 = Geometry 语义数
        const uint32_t semantic_count = geometry->GetGeometryVertexFormat().GetCount();

        data_buffer = new scene::GeometryDataBuffer(semantic_count,
                                                    geometry->GetIBO(),
                                                    geometry->GetGeometryBufferPool());
        if (!data_buffer || !data_buffer->Update(geometry))
        {
            MLogErrorF(ECSLine,"{} GeometryDataBuffer::Update failed (capacity={})", log_tag, capacity_lines);
            Discard();
            return false;
        }

        draw_range = new scene::GeometryDrawRange();
        if (!draw_range)
        {
            MLogErrorF(ECSLine,"{} Failed to create replacement LineBuffer draw range (capacity={})", log_tag, capacity_lines);
            Discard();
            return false;
        }

        draw_range->Set(geometry);
        draw_range->vertex_count = 0;
        return true;
    }

    void LineBufferCandidate::Discard()
    {
        SAFE_CLEAR(data_buffer);
        SAFE_CLEAR(draw_range);
        hgl::scene::GeometryFactoryInternal::DestroyRef(geometry);
    }

    void LineBufferCandidate::Install(scene::Geometry *&out_geometry,
                                      scene::GeometryDataBuffer *&out_data_buffer,
                                      scene::GeometryDrawRange *&out_draw_range)
    {
        out_geometry    = geometry;
        out_data_buffer = data_buffer;
        out_draw_range  = draw_range;

        geometry    = nullptr;
        data_buffer = nullptr;
        draw_range  = nullptr;
    }

    bool RecordGeometryReadUses(::hgl::render::vulkan::RenderCmdBuffer *cmd, const scene::Geometry *geometry)
    {
        if (!cmd || !geometry)
            return true;

        const auto record_read = [cmd](const ::hgl::render::vulkan::ResourceIdentity &key, const char *label)
        {
            if (!::hgl::render::vulkan::IsUsableResourceIdentity(key))
            {
                MLogErrorF(ECSLine,"[LineBuffer] {} 无可用本体身份，放弃本次绘制（用途证据不可缺失）", label);
                return false;
            }

            ::hgl::render::vulkan::ResourceLease lease;
            const ::hgl::render::vulkan::FrameDiag diag =
                cmd->RecordResourceUse(key, ::hgl::render::vulkan::ResourceUsage::Read, lease);

            if (!diag.Ok() && diag.status != ::hgl::render::vulkan::FrameSubmitStatus::Already)
            {
                MLogErrorF(ECSLine,"[LineBuffer] {} 用途登记被拒({})，放弃本次绘制",
                          label,
                          diag.reason ? diag.reason : "unknown");
                return false;
            }

            return true;
        };

        const uint32_t vab_count = geometry->GetVertexAttribBufferCount();

        for (uint32_t i = 0; i < vab_count; ++i)
        {
            ::hgl::render::vulkan::VertexAttribBuffer *const vab = geometry->GetVertexAttribBuffer(static_cast<int>(i));

            if (!vab)
                continue;

            if (!record_read(vab->GetResourceIdentity(), "VAB"))
                return false;
        }

        // 索引缓冲同样由 shader 通过 mesh_draw_params.addr_index 按 BDA 读取；
        // 它不在 VertexAttribBuffer 列表中，漏登记会让索引缓冲在仍被使用时被回收复用。
        if (::hgl::render::vulkan::IndexBuffer *const ibo = geometry->GetIBO())
        {
            if (!record_read(ibo->GetResourceIdentity(), "IBO"))
                return false;
        }

        return true;
    }

    bool RecordBufferReadUse(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                             const ::hgl::render::vulkan::ResourceIdentity &identity,
                             const char *what)
    {
        if (!cmd)
            return false;

        if (!::hgl::render::vulkan::IsUsableResourceIdentity(identity))
        {
            MLogErrorF(ECSLine,"[LineBuffer] {} 无可用本体身份，放弃本次绘制",
                      what ? what : "buffer");
            return false;
        }

        ::hgl::render::vulkan::ResourceLease lease;
        const ::hgl::render::vulkan::FrameDiag diag =
            cmd->RecordResourceUse(identity, ::hgl::render::vulkan::ResourceUsage::Read, lease);

        if (!diag.Ok() && diag.status != ::hgl::render::vulkan::FrameSubmitStatus::Already)
        {
            MLogErrorF(ECSLine,"[LineBuffer] {} 用途登记被拒({})，放弃本次绘制",
                      what ? what : "buffer",
                      diag.reason ? diag.reason : "unknown");
            return false;
        }

        return true;
    }
}//namespace hgl::ecs::detail
