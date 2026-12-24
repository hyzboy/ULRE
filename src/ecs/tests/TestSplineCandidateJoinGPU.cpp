#include <hgl/ecs/support/spline/SplineCandidateChain.h>
#include <hgl/ecs/support/spline/SplineMeshBakeSystem.h>
#include <hgl/ecs/support/spline/SplineCollisionSystem.h>
#include <hgl/ecs/support/transform/TransformReadBinding.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/components/SplineMeshComponent.h>
#include <hgl/ecs/components/ModelCollisionProxyComponent.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/systems/tick/TransformSystem.h>
#include <hgl/app/AppFramework.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/RenderTargetManager.h>
#include <hgl/scene/render/RenderTargetDesc.h>
#include <hgl/scene/ssbo/SplineRows.h>
#include <hgl/mtl/ShaderBufferSources.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/PhysicalDevice.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/VKSubmitResult.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/render/vulkan/VKTextureReadback.h>
#include <hgl/render/vulkan/DeviceRuntimeState.h>
#include <hgl/render/vulkan/ResourceUseIndex.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/GPUBuffer.h>
#include <hgl/render/vulkan/buffer/ArenaRangePool.h>
#include <hgl/render/vulkan/buffer/SharedRangeLeaseManager.h>
#include <hgl/render/vulkan/buffer/BufferRangePool.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/ShaderCompilerAPI.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/time/Time.h>
#include <glm/gtc/matrix_transform.hpp>
#include <cstdint>
#include <cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::render::vulkan;
using namespace hgl::scene;
    using RenderQueue = hgl::render::vulkan::Queue;
using hgl::scene::ssbo::SplineCurveRow;
using hgl::scene::ssbo::SplineSectionRow;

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
            GLogError(u8"[SplineCandidateJoinGPU] FAIL: %s", what);
        }
        return ok;
    }

    bool WaitProven(RenderQueue &queue, const GpuSubmissionToken &token)
    {
        if (!token.IsValid())
            return false;
        for (int i = 0; i < 1000; ++i)
        {
            if (queue.IsSubmissionComplete(token))
                return true;
            SleepSecond(0.005);
        }
        return false;
    }

    bool DeclareCoverage(Device *device, const ResourceIdentity &identity)
    {
        if (!device || !IsUsableResourceIdentity(identity))
            return false;
        DeviceRuntimeState *attr = device->GetDevAttr();
        if (!attr)
            return false;
        ResourceUseIndexAccess access = attr->AcquireUseIndexForRetirement();
        ResourceUseIndex *index = access.Get();
        return index && index->DeclareFullCoverage(identity);
    }

    void DestroyOwnedBuffer(Device *device, Buffer *&buffer)
    {
        if (!buffer)
            return;
        if (device)
        {
            DeviceRuntimeState *attr = device->GetDevAttr();
            if (attr)
            {
                ResourceUseIndexAccess access = attr->AcquireUseIndexForRetirement();
                ResourceUseIndex *index = access.Get();
                if (index)
                    index->Forget(buffer->GetResourceIdentity());
            }
        }
        BufferLifecycleAccess::Destroy(buffer);
        buffer = nullptr;
    }

    Buffer *CreateTestBuffer(Device *device, const AnsiString &name, const VkDeviceSize size)
    {
        Buffer *buffer = device->CreateSSBO(name, size, nullptr,
            BufferAllocPolicy::CPUVisible, SharingMode::Exclusive, BufferUpdateClass::Default);
        if (!buffer || !DeclareCoverage(device, buffer->GetResourceIdentity()))
        {
            DestroyOwnedBuffer(device, buffer);
            return nullptr;
        }
        return buffer;
    }

    Entity *CreateTransformEntity(ECSContext *world, const char *name, const uint32_t index,
                                  const float x, TransformID &out_id)
    {
        Entity *entity = world->CreateEntity<Entity>(name);
        if (!entity)
        {
            out_id = INVALID_TRANSFORM_ID;
            return nullptr;
        }
        out_id = world->Spatial().CreateTransform(entity->GetEntityID(), Mobility::Static);
        TransformAccessor tf = world->Spatial().GetTransform(out_id);
        if (tf.IsValid())
            tf.SetLocalPosition(glm::vec3(x, 0.2f * static_cast<float>(index), 0.0f));
        return entity;
    }

    void FillCurve(SplineLocalCurveSnapshot &curve, const uint32_t id, const uint32_t sections)
    {
        curve = SplineLocalCurveSnapshot{};
        curve.valid = true;
        curve.drawable = true;
        curve.section_count = sections;
        if (!curve.sections.Resize(static_cast<int>(sections)))
            return;
        for (uint32_t i = 0u; i < sections; ++i)
        {
            curve::SplineMeshSection &s = curve.sections[static_cast<int>(i)];
            s = curve::SplineMeshSection{};
            s.start_position = math::Vector3f(static_cast<float>(id), static_cast<float>(i), 0.25f);
            s.end_position = math::Vector3f(static_cast<float>(id), static_cast<float>(i) + 0.5f, 0.75f);
            s.start_tangent = math::Vector3f(0.0f, 1.0f, 0.0f);
            s.end_tangent = math::Vector3f(0.0f, 1.0f, 0.0f);
            s.start_normal = math::Vector3f(1.0f, 0.0f, 0.0f);
            s.end_normal = math::Vector3f(1.0f, 0.0f, 0.0f);
            s.start_binormal = math::Vector3f(0.0f, 0.0f, 1.0f);
            s.end_binormal = math::Vector3f(0.0f, 0.0f, 1.0f);
            s.start_scale = math::Vector3f(1.0f, 1.0f, 1.0f);
            s.end_scale = math::Vector3f(1.0f, 1.0f, 1.0f);
            s.start_width = 1.0f;
            s.end_width = 1.0f;
        }
    }

    SplineInstanceBinding MakeBinding(const SplineLocalCurveSnapshot *curve, const float tx)
    {
        SplineInstanceBinding binding{};
        binding.valid = true;
        binding.curve = curve;
        binding.local_transform = glm::translate(glm::mat4(1.0f), glm::vec3(tx, 0.0f, 0.0f));
        binding.mapping.valid = true;
        binding.mapping.forward_axis = curve::SplineForwardAxis::Y;
        binding.mapping.range_start = 0.0f;
        binding.mapping.range_end = 1.0f;
        binding.mapping.source_bounds_min = math::Vector3f(-1.0f, -2.0f, -3.0f);
        binding.mapping.source_bounds_max = math::Vector3f(1.0f, 2.0f, 3.0f);
        binding.mapping.deform_params.forward_axis = curve::SplineForwardAxis::Y;
        binding.mapping.deform_params.local_axis_min = -2.0f;
        binding.mapping.deform_params.local_axis_max = 2.0f;
        return binding;
    }

    struct JoinPushConstants
    {
        uint64_t batch_addr;
        uint64_t curve_pool_addr;
        uint64_t section_pool_addr;
        uint64_t l2w_addr;
        uint64_t l2w_index_addr;
        uint32_t first_instance;
        uint32_t instance_count;
    };
    static_assert(sizeof(JoinPushConstants) == 48u, "join push constant ABI");

    struct JoinPipeline
    {
        VkDevice device = VK_NULL_HANDLE;
        VkShaderModule mesh = VK_NULL_HANDLE;
        VkShaderModule frag = VK_NULL_HANDLE;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VkPipeline pipeline = VK_NULL_HANDLE;

        void Destroy()
        {
            if (device == VK_NULL_HANDLE)
                return;
            if (pipeline) vkDestroyPipeline(device, pipeline, nullptr);
            if (layout) vkDestroyPipelineLayout(device, layout, nullptr);
            if (mesh) vkDestroyShaderModule(device, mesh, nullptr);
            if (frag) vkDestroyShaderModule(device, frag, nullptr);
            pipeline = VK_NULL_HANDLE;
            layout = VK_NULL_HANDLE;
            mesh = frag = VK_NULL_HANDLE;
        }
    };

    bool CompileModule(VkDevice dev, VkShaderStageFlagBits stage, const char *src, VkShaderModule &out)
    {
        AnsiString diag;
        hgl::render::SPVData *spv = hgl::render::CompileShader(
            static_cast<uint32_t>(stage), src, &diag);
        if (!spv || !spv->result || !spv->spv_data || spv->spv_length == 0u)
        {
            GLogError(u8"[SplineCandidateJoinGPU] shader compile failed: %s", diag.c_str());
            if (spv)
                hgl::render::FreeSPVData(spv);
            return false;
        }
        VkShaderModuleCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        ci.codeSize = static_cast<size_t>(spv->spv_length);
        ci.pCode = spv->spv_data;
        const VkResult r = vkCreateShaderModule(dev, &ci, nullptr, &out);
        hgl::render::FreeSPVData(spv);
        return Check(r == VK_SUCCESS, "vkCreateShaderModule");
    }

    const char *kMeshShader = R"GLSL(
#version 450
#extension GL_EXT_mesh_shader : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
struct SplineBatchHeader
{
    uint version;
    uint flags;
    uint forward_axis;
    uint instance_count;
    float local_axis_min;
    float local_axis_max;
    float range_start;
    float range_end;
};
struct SplineBatchInstanceRow
{
    uint curve_row;
    uint flags;
    uint reserved0;
    uint reserved1;
    float local_to_batch[16];
};
struct SplineCurveRow
{
    uint section_offset;
    uint section_count;
    uint flags;
    uint reserved;
};
struct SplineSectionRow
{
    float start_position[3];
    float end_position[3];
    float start_tangent[3];
    float end_tangent[3];
    float start_normal[3];
    float end_normal[3];
    float start_binormal[3];
    float end_binormal[3];
    float start_scale[3];
    float end_scale[3];
    float start_width;
    float end_width;
};
layout(buffer_reference, scalar, buffer_reference_align=16) buffer SplineBatchHeaderRef { SplineBatchHeader h; };
layout(buffer_reference, scalar, buffer_reference_align=16) buffer SplineBatchInstanceTableRef { SplineBatchInstanceRow rows[]; };
layout(buffer_reference, scalar, buffer_reference_align=16) buffer SplineCurvePoolRef { SplineCurveRow rows[]; };
layout(buffer_reference, scalar, buffer_reference_align=16) buffer SplineSectionPoolRef { SplineSectionRow rows[]; };
layout(buffer_reference, scalar, buffer_reference_align=16) buffer SplineL2WRef { mat4 rows[]; };
layout(buffer_reference, scalar, buffer_reference_align=16) buffer SplineL2WIndexRef { uint rows[]; };
layout(push_constant, scalar) uniform PC
{
    uint64_t batch_addr;
    uint64_t curve_pool_addr;
    uint64_t section_pool_addr;
    uint64_t l2w_addr;
    uint64_t l2w_index_addr;
    uint first_instance;
    uint instance_count;
} pc;
layout(local_size_x=1, local_size_y=1, local_size_z=1) in;
layout(triangles, max_vertices=3, max_primitives=1) out;
void main()
{
    // AMDVLK loses the device if a mesh shader contains a SetMeshOutputsEXT(0,0)
    // early-return path; dispatch bounds are guaranteed by the indirect command.
    const uint local_instance = gl_WorkGroupID.y;
    SplineBatchHeader h = SplineBatchHeaderRef(pc.batch_addr).h;
    const uint safe_instance = min(local_instance, h.instance_count - 1u);
    SplineBatchInstanceRow row =
        SplineBatchInstanceTableRef(pc.batch_addr + 32ul).rows[safe_instance];
    SplineCurveRow curve = SplineCurvePoolRef(pc.curve_pool_addr).rows[row.curve_row];
    SplineSectionRow s =
        SplineSectionPoolRef(pc.section_pool_addr).rows[curve.section_offset];
    const vec3 local_point = vec3(
        0.5 * (s.start_position[0] + s.end_position[0]) + row.local_to_batch[12],
        0.5 * (s.start_position[1] + s.end_position[1]) + row.local_to_batch[13],
        0.5 * (s.start_position[2] + s.end_position[2]) + row.local_to_batch[14]);
    const uint global_instance = min(pc.first_instance + local_instance,
                                     pc.first_instance + pc.instance_count - 1u);
    const uint l2w_index = SplineL2WIndexRef(pc.l2w_index_addr).rows[global_instance];
    const vec3 world_point =
        (SplineL2WRef(pc.l2w_addr).rows[l2w_index] * vec4(local_point, 1.0)).xyz;
    const vec2 c = clamp(world_point.xy * 0.12, vec2(-0.75), vec2(0.75));
    gl_MeshVerticesEXT[0].gl_Position = vec4(c + vec2(0.0, 0.18), 0.0, 1.0);
    gl_MeshVerticesEXT[1].gl_Position = vec4(c + vec2(-0.16, -0.12), 0.0, 1.0);
    gl_MeshVerticesEXT[2].gl_Position = vec4(c + vec2(0.16, -0.12), 0.0, 1.0);
    gl_PrimitiveTriangleIndicesEXT[0] = uvec3(0u, 1u, 2u);
    SetMeshOutputsEXT(3u, 1u);
}
)GLSL";

    const char *kFragShader = R"GLSL(
#version 450
layout(location=0) out vec4 out_color;
void main()
{
    out_color = vec4(1.0, 0.25, 0.0, 1.0);
}
)GLSL";

    bool CreateJoinPipeline(Device *device, const VkFormat color_format, JoinPipeline &out)
    {
        const VkDevice dev = device->GetDevice();
        out.device = dev;
        if (!CompileModule(dev, VK_SHADER_STAGE_MESH_BIT_EXT, kMeshShader, out.mesh)
            || !CompileModule(dev, VK_SHADER_STAGE_FRAGMENT_BIT, kFragShader, out.frag))
            return false;

        VkPushConstantRange range{};
        range.stageFlags = VK_SHADER_STAGE_MESH_BIT_EXT;
        range.offset = 0u;
        range.size = sizeof(JoinPushConstants);
        VkPipelineLayoutCreateInfo lci{};
        lci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        lci.pushConstantRangeCount = 1u;
        lci.pPushConstantRanges = &range;
        if (!Check(vkCreatePipelineLayout(dev, &lci, nullptr, &out.layout) == VK_SUCCESS,
                   "vkCreatePipelineLayout"))
            return false;

        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_MESH_BIT_EXT;
        stages[0].module = out.mesh;
        stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = out.frag;
        stages[1].pName = "main";

        VkPipelineVertexInputStateCreateInfo vi{};
        vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        VkPipelineInputAssemblyStateCreateInfo ia{};
        ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp{};
        vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        vp.viewportCount = 1u;
        vp.scissorCount = 1u;
        VkPipelineRasterizationStateCreateInfo rs{};
        rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms{};
        ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState cba{};
        cba.blendEnable = VK_FALSE;
        cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
                           | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        VkPipelineColorBlendStateCreateInfo cb{};
        cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        cb.attachmentCount = 1u;
        cb.pAttachments = &cba;
        const VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
        VkPipelineDynamicStateCreateInfo dy{};
        dy.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        dy.dynamicStateCount = 2u;
        dy.pDynamicStates = dyn;
        VkPipelineRenderingCreateInfo rci{};
        rci.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
        rci.colorAttachmentCount = 1u;
        rci.pColorAttachmentFormats = &color_format;

        VkGraphicsPipelineCreateInfo pci{};
        pci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        pci.pNext = &rci;
        pci.stageCount = 2u;
        pci.pStages = stages;
        pci.pVertexInputState = &vi;
        pci.pInputAssemblyState = &ia;
        pci.pViewportState = &vp;
        pci.pRasterizationState = &rs;
        pci.pMultisampleState = &ms;
        pci.pColorBlendState = &cb;
        pci.pDynamicState = &dy;
        pci.layout = out.layout;
        pci.renderPass = VK_NULL_HANDLE;
        return Check(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1u, &pci, nullptr, &out.pipeline)
                         == VK_SUCCESS,
                     "vkCreateGraphicsPipelines(mesh dynamic rendering)");
    }

    struct RealDrawSink final : SplineBatchDrawSink
    {
        JoinPipeline *pipeline = nullptr;
        int calls = 0;
        SplineBatchDrawExecutable last{};
        bool reject = false;

        bool EmitIndirectDraw(const SplineBatchDrawExecutable &executable) override
        {
            ++calls;
            last = executable;
            if (reject || !pipeline || !pipeline->pipeline || !pipeline->layout
                || !executable.cmd || !executable.task_buffer || !executable.draw_count_buffer)
                return false;
            const VkCommandBuffer raw_cmd = static_cast<VkCommandBuffer>(*executable.cmd);
            JoinPushConstants pc{};
            pc.batch_addr = executable.batch_table_address;
            pc.curve_pool_addr = executable.curve_pool_base_address;
            pc.section_pool_addr = executable.section_pool_base_address;
            pc.l2w_addr = executable.l2w_address;
            pc.l2w_index_addr = executable.l2w_index_address;
            pc.first_instance = executable.first_instance;
            pc.instance_count = executable.instance_count;
            vkCmdBindPipeline(raw_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline->pipeline);
            vkCmdPushConstants(raw_cmd, pipeline->layout, VK_SHADER_STAGE_MESH_BIT_EXT,
                               0u, sizeof(pc), &pc);
            executable.cmd->DrawMeshTasksIndirectCount(
                executable.task_buffer->GetGPUBuffer()->GetVkDeviceBuffer(), 0u,
                executable.draw_count_buffer->GetGPUBuffer()->GetVkDeviceBuffer(), 0u, 1u);
            return true;
        }
    };

    struct CollisionRetrySink final : System, public ICollisionProxySink
    {
        bool fail = true;
        int calls = 0;
        CollisionProxyApplyResult last = CollisionProxyApplyResult::Applied;

        CollisionRetrySink() : System("SjoinCollisionRetrySink") {}

        CollisionProxyApplyResult OnCollisionProxyUpdated(Entity * /*entity*/) override
        {
            ++calls;
            last = fail ? CollisionProxyApplyResult::BodyCreationFailed
                        : CollisionProxyApplyResult::Applied;
            return last;
        }
    };

    bool RenderAndCheck(IRenderTarget *rt,
                        Device *device,
                        RenderQueue &queue,
                        RenderCmdBuffer *cmd,
                        ECSContext &world,
                        SplineCandidateVersion *version,
                        const SplineBatchDrawPassBinding &pass,
                        RealDrawSink &sink,
                        SplineBatchDrawExecutable &out_exec,
                        uint32_t &out_nonblack,
                        const char *label)
    {
        RenderPassOptions opts;
        opts.bind_color = true;
        opts.bind_depth = false;
        opts.load_color = false;
        if (!cmd->Begin())
        {
            GLogError(u8"[SjoinStep] Begin failed: %s", label);
            return false;
        }
        cmd->SetClearColor(0, Color4f(0.0f, 0.0f, 0.0f, 1.0f));
        if (!cmd->BeginRendering(rt, &opts))
        {
            GLogError(u8"[SjoinStep] BeginRendering failed: %s", label);
            cmd->End();
            return false;
        }
        const char *reason = nullptr;
        const int calls_before = sink.calls;
        const bool recorded = version->RecordPass(world, cmd, pass, sink, &out_exec, &reason);
        if (!recorded || sink.calls != calls_before + 1 || !reason
            || std::strcmp(reason, "ok") != 0)
        {
            GLogError(u8"[SjoinStep] RecordPass failed: %s reason=%s calls=%d->%d",
                      label, reason ? reason : "null", calls_before, sink.calls);
            cmd->EndRenderingPresent(rt);
            cmd->End();
            return false;
        }
        cmd->EndRenderingPresent(rt);
        if (!cmd->End())
        {
            GLogError(u8"[SjoinStep] End failed: %s", label);
            return false;
        }
        const SubmitResult sub = queue.SubmitDetailed(cmd, nullptr, 0, nullptr, 0);
        if (!sub.IsSubmitted())
        {
            GLogError(u8"[SjoinStep] Submit failed: %s", label);
            return false;
        }
        if (!WaitProven(queue, sub.token))
        {
            GLogError(u8"[SjoinStep] Wait failed: %s", label);
            return false;
        }
        const bool reset_ok = cmd->Begin() && cmd->End()
            && cmd->RequestUseDiscard("sjoin-reset").Ok()
            && cmd->ConfirmUseDiscard("sjoin-reset").Ok();
        if (!reset_ok)
            GLogError(u8"[SjoinStep] reset failed: %s", label);

        ValueArray<uint8_t> pixels;
        TextureReadbackInfo info{};
        if (!ReadbackColorTarget(rt, pixels, 0u, &info)
            || !info.valid || info.width != 64u || info.height != 64u
            || info.pixel_size < 3u || pixels.GetCount() < info.row_pitch * info.height)
        {
            GLogError(u8"[SjoinStep] readback failed: %s", label);
            return false;
        }
        uint32_t nonblack = 0u;
        for (uint32_t y = 0u; y < info.height; ++y)
        {
            const uint8_t *row = pixels.GetData() + static_cast<size_t>(y) * info.row_pitch;
            for (uint32_t x = 0u; x < info.width; ++x)
            {
                const uint8_t *px = row + static_cast<size_t>(x) * info.pixel_size;
                if (px[0] > 8u || px[1] > 8u || px[2] > 8u)
                    ++nonblack;
            }
        }
        out_nonblack = nonblack;
        return Check(nonblack > 0u, label);
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestSplineCandidateJoinGPU"));
    GLogInfo(u8"=== sc-sjoin: candidate publish/revoke + real indirect draw + independent collision ===");

    AppFramework app(OS_TEXT("TestSplineCandidateJoinGPU"));
    if (!app.Init(64, 64))
    {
        GLogWarning(u8"无可用 Vulkan 设备，跳过 candidate join 真机验收");
        (void)app.Close();
        return 77;
    }

    Device *device = app.GetDevice();
    ECSContext *world = app.GetECSContext();
    GraphicsContext *gc = world ? world->Environment().GetGraphicsContext() : nullptr;
    RenderTargetManager *rtm = gc ? gc->GetRenderTargetManager() : nullptr;
    if (!Check(device && world && gc && rtm, "device/world/graphics context available"))
    {
        (void)app.Close();
        return 1;
    }

    RenderTargetOwnership rt_owned;
    JoinPipeline join_pipeline;
    RenderTargetDesc rt_desc;
    rt_desc.kind = RenderTargetKind::Offscreen;
    rt_desc.name = "SjoinCandidateTarget";
    rt_desc.width = 64u;
    rt_desc.height = 64u;
    rt_desc.has_color = true;
    rt_desc.has_depth = false;
    rt_desc.color_formats.Add(PF_RGBA8UN);
    rt_desc.slot_count = 1u;
    rt_owned = rtm->Create(rt_desc);
    if (!Check(rt_owned.get() != nullptr, "offscreen target created"))
        return 1;
    IRenderTarget *rt = rt_owned.get();
    if (!Check(CreateJoinPipeline(device, rt->GetColorTexture(0)->GetFormat(), join_pipeline),
               "mesh candidate pipeline created"))
        return 1;

    RenderQueue *queue = device->CreateQueue(ObjectNameBuilder("SjoinQueue"), 16);
    RenderCmdBuffer *cmd = device->CreateRenderCommandBuffer(ObjectNameBuilder("SjoinCmd"));
    RenderCmdBuffer *cmd_inflight = device->CreateRenderCommandBuffer(ObjectNameBuilder("SjoinInflightCmd"));
    RenderCmdBuffer *cmd_fail = device->CreateRenderCommandBuffer(ObjectNameBuilder("SjoinFailCmd"));
    if (!Check(queue && cmd && cmd_inflight && cmd_fail, "queue and command buffers created"))
        return 1;

    auto tf_sys = world->GetSystem<TransformSystem>();
    if (!tf_sys)
        tf_sys = world->RegisterSystem<TransformSystem>();
    if (!Check(tf_sys != nullptr, "TransformSystem available"))
        return 1;

    TransformID batch_ids[4]{};
    for (uint32_t i = 0u; i < 4u; ++i)
    {
        if (!Check(CreateTransformEntity(world, "SjoinBatchTransform", i,
                                         static_cast<float>(i) * 1.5f, batch_ids[i]) != nullptr
                   && batch_ids[i] != INVALID_TRANSFORM_ID, "batch transform entity created"))
            return 1;
    }
    TransformID single_id = INVALID_TRANSFORM_ID;
    if (!Check(CreateTransformEntity(world, "SjoinSingleTransform", 0u, 2.0f, single_id) != nullptr
               && single_id != INVALID_TRANSFORM_ID, "single transform entity created"))
        return 1;
    tf_sys->SubmitTransformUpdates();
    world->SetFrameIndex(0u);
    tf_sys->Update(0.0f);
    tf_sys->SubmitTransformUpdates();

    BufferRangePool index_pool;
    BufferRangePoolConfig index_cfg;
    index_cfg.initial_block_bytes = 4096u;
    index_cfg.max_total_bytes = 64u * 1024u;
    index_cfg.max_ranges = 64u;
    if (!Check(index_pool.Init(device, index_cfg, "SjoinTransformIndexPool"),
               "transform index pool initialized"))
        return 1;

    TransformReadBinding batch_binding;
    TransformReadBinding single_binding;
    AnsiString binding_reason;
    if (!Check(ResolveTransformReadBinding(*world, index_pool, batch_ids, 4u, 2u, false,
                                          batch_binding, binding_reason)
               && batch_binding.IsValid()
               && batch_binding.GetFirstInstance() == 2u
               && batch_binding.GetInstanceCount() == 4u,
               "batch transform binding resolves nonzero first_instance=2"))
        return 1;
    if (!Check(ResolveTransformReadBinding(*world, index_pool, &single_id, 1u, 0u, false,
                                          single_binding, binding_reason)
               && single_binding.IsValid()
               && single_binding.GetInstanceCount() == 1u,
               "single transform binding resolves"))
        return 1;

    SharedRangeProofConfig proof_cfg;
    proof_cfg.max_ranges = 128u;
    SharedRangeProofRegistry proof;
    ArenaRangePool curve_pool;
    ArenaRangePool section_pool;
    SharedRangeLeaseManager manager;
    if (!Check(proof.Init(device, proof_cfg, "SjoinProof"), "proof registry initialized")
        || !Check(curve_pool.Create(device, "SjoinCurvePool", sizeof(SplineCurveRow), 64u, 9401u, 1u, true),
                  "curve pool created")
        || !Check(section_pool.Create(device, "SjoinSectionPool", sizeof(SplineSectionRow), 512u, 9402u, 1u, true),
                  "section pool created")
        || !Check(manager.Init(device, &proof), "lease manager initialized")
        || !Check(manager.RegisterPool(&curve_pool, "SjoinCurvePool")
                  && manager.RegisterPool(&section_pool, "SjoinSectionPool"),
                  "pools registered"))
        return 1;

    SplineCandidateWorld world_a;
    SplineCandidateWorld world_b;
    if (!Check(world_a.Init(device, &manager, &curve_pool, &section_pool)
               && world_b.Init(device, &manager, &curve_pool, &section_pool),
               "two candidate worlds initialized"))
        return 1;

    SplineLocalCurveSnapshot curve_a, curve_b, curve_c, curve_d, curve_x, curve_y;
    FillCurve(curve_a, 1u, 16u);
    FillCurve(curve_b, 2u, 32u);
    FillCurve(curve_c, 3u, 48u);
    FillCurve(curve_d, 4u, 48u);
    FillCurve(curve_x, 5u, 8u);
    FillCurve(curve_y, 6u, 8u);

    SplineLocalCacheSnapshot abac_snapshot;
    abac_snapshot.valid = true;
    abac_snapshot.drawable = true;
    abac_snapshot.section_count = 16u;
    abac_snapshot.instance_count = 4u;
    abac_snapshot.bindings.Add(MakeBinding(&curve_a, 0.0f));
    abac_snapshot.bindings.Add(MakeBinding(&curve_b, 1.0f));
    abac_snapshot.bindings.Add(MakeBinding(&curve_a, 2.0f));
    abac_snapshot.bindings.Add(MakeBinding(&curve_c, 3.0f));

    SplineLocalCacheSnapshot single_a_snapshot;
    single_a_snapshot.valid = true;
    single_a_snapshot.drawable = true;
    single_a_snapshot.section_count = 16u;
    single_a_snapshot.instance_count = 1u;
    single_a_snapshot.bindings.Add(MakeBinding(&curve_a, 0.0f));

    Buffer *vertex_buffer = CreateTestBuffer(device, "SjoinSourceVertex", 256u);
    Buffer *index_buffer = CreateTestBuffer(device, "SjoinSourceIndex", 1024u);
    Buffer *program_buffer = CreateTestBuffer(device, "SjoinProgramToken", 16u);
    Buffer *mesh_params = CreateTestBuffer(device, "SjoinMeshDrawParams", 64u);
    Buffer *material_rows = CreateTestBuffer(device, "SjoinMaterialRows",
        sizeof(hgl::mtl::MaterialInstanceAddresses) * 8u);
    Buffer *material_data = CreateTestBuffer(device, "SjoinMaterialData", 64u);
    Buffer *material_texture_rows = CreateTestBuffer(device, "SjoinMaterialTextureRows", 36u);
    if (!Check(vertex_buffer && index_buffer && program_buffer && mesh_params
               && material_rows && material_data && material_texture_rows,
               "fixture buffers created"))
        return 1;
    const uint64_t material_texture_address = device->GetBufferDeviceAddressAligned16(
        material_texture_rows->GetGPUBuffer()->GetVkDeviceBuffer());

    const VkPhysicalDeviceMeshShaderPropertiesEXT &mesh_props =
        device->GetPhyDevice()->GetMeshShaderProperties();
    SplineBatchDrawPassProgram color_program{};
    color_program.program_key = 0x101u;
    color_program.mesh_workgroup_size[0] = 1u;
    color_program.mesh_workgroup_size[1] = 1u;
    color_program.mesh_workgroup_size[2] = 1u;
    SplineBatchDrawPassProgram shadow_program = color_program;
    shadow_program.program_key = 0x202u;
    (void)mesh_props;

    SplineBatchDrawSourceContract source{};
    source.geometry_id = 0x111u;
    source.geometry_generation = 0x222u;
    source.vertex_buffer = vertex_buffer;
    source.index_buffer = index_buffer;
    source.vertex_count = 6u;
    source.vertex_stride = 32u;
    source.index_first = 1u;
    source.index_count = 4u;
    source.topology = 1u;
    source.vertex_layout = 2u;
    source.material_key = 0x303u;
    source.range_start = 0.0f;
    source.range_end = 1.0f;
    source.forward_axis = curve::SplineForwardAxis::Y;
    source.bounds_min = math::Vector3f(-1.0f, -2.0f, -3.0f);
    source.bounds_max = math::Vector3f(1.0f, 2.0f, 3.0f);
    source.passes[kSplineBatchDrawPassColor] = color_program;
    source.passes[kSplineBatchDrawPassShadow] = shadow_program;

    SplineBatchDrawPassBinding batch_pass{};
    batch_pass.pass_index = kSplineBatchDrawPassColor;
    batch_pass.frame_slot = 0u;
    batch_pass.geometry_id = source.geometry_id;
    batch_pass.geometry_generation = source.geometry_generation;
    batch_pass.topology = source.topology;
    batch_pass.vertex_layout = source.vertex_layout;
    batch_pass.material_key = source.material_key;
    batch_pass.program = color_program;
    batch_pass.first_instance = batch_binding.GetFirstInstance();
    batch_pass.transform_binding = &batch_binding;
    batch_pass.mesh_draw_params = mesh_params;
    batch_pass.material_instance_rows = material_rows;
    batch_pass.material_data = material_data;
    batch_pass.material_texture_rows = material_texture_rows;
    batch_pass.material_row_base = 0u;
    batch_pass.material_row_count = 4u;
    batch_pass.texture_reference_base_addr = material_texture_address;
    batch_pass.program_identity = program_buffer->GetResourceIdentity();

    SplineBatchDrawPassBinding single_pass = batch_pass;
    single_pass.first_instance = single_binding.GetFirstInstance();
    single_pass.transform_binding = &single_binding;
    single_pass.material_row_count = 1u;

    Entity *batch_owner = world->CreateEntity<Entity>("SjoinBatchOwner");
    Entity *single_owner = world->CreateEntity<Entity>("SjoinSingleOwner");
    Entity *world_b_owner = world->CreateEntity<Entity>("SjoinWorldBOwner");
    if (!Check(batch_owner && single_owner && world_b_owner, "owner entities created"))
        return 1;

    hgl::SharedPtr<SplineCandidateVersion> batch_version;
    const char *reason = nullptr;
    if (!Check(world_a.Publish(batch_owner->GetEntityID(), 1u, 1u, abac_snapshot, source,
                               batch_version, nullptr, &reason),
               "world A publishes A/B/A/C batch"))
        return 1;
    Check(batch_version && batch_version->candidate.instance_count == 4u
          && batch_version->candidate.unique_curve_count == 3u
          && batch_version->candidate.total_section_count == 96u
          && curve_pool.GetActiveCount() == 3u && section_pool.GetActiveCount() == 96u,
          "A/B/A/C yields 4 instances/3 curves/96 sections");
    const uint32_t curve_rows_before_single = curve_pool.GetActiveCount();
    const uint32_t section_rows_before_single = section_pool.GetActiveCount();

    hgl::SharedPtr<SplineCandidateVersion> single_version;
    if (!Check(world_a.Publish(single_owner->GetEntityID(), 1u, 1u, single_a_snapshot, source,
                               single_version, nullptr, &reason),
               "world A publishes shared single A"))
        return 1;
    Check(curve_pool.GetActiveCount() == curve_rows_before_single
          && section_pool.GetActiveCount() == section_rows_before_single,
          "single A shares resident curve rows without new pool writes");

    hgl::SharedPtr<SplineCandidateVersion> world_b_version;
    if (!Check(world_b.Publish(world_b_owner->GetEntityID(), 1u, 1u, abac_snapshot, source,
                               world_b_version, nullptr, &reason),
               "world B publishes same curves under separate residency"))
        return 1;
    Check(curve_pool.GetActiveCount() == curve_rows_before_single + 3u
          && section_pool.GetActiveCount() == section_rows_before_single + 96u,
          "second world allocates its own resident curve/section rows");

    RealDrawSink sink;
    sink.pipeline = &join_pipeline;
    SplineBatchDrawExecutable exec{};
    uint32_t nonblack = 0u;
    Check(RenderAndCheck(rt, device, *queue, cmd, *world, batch_version.get(), batch_pass, sink,
                         exec, nonblack, "real indirect mesh draw from A/B/A/C candidate"),
          "world A batch indirect draw renders nonzero pixels");
    Check(exec.first_instance == 2u && exec.instance_count == 4u
          && exec.group_count_x == 1u && exec.group_count_y == 4u,
          "real draw uses nonzero first_instance and source-index groups");
    Check(RenderAndCheck(rt, device, *queue, cmd, *world, single_version.get(), single_pass, sink,
                         exec, nonblack, "second view renders shared single A"),
          "single A second view renders nonzero pixels");
    Check(world_b_version && world_b_version->draw.IsPrepared()
          && RenderAndCheck(rt, device, *queue, cmd, *world, world_b_version.get(), batch_pass, sink,
                            exec, nonblack, "second world renders its own candidate"),
          "second world candidate independently draws nonzero pixels");

    // Host transform slot change: new frame binding draws; stale binding rejects.
    TransformAccessor moved = world->Spatial().GetTransform(single_id);
    if (moved.IsValid())
        moved.SetLocalPosition(glm::vec3(4.0f, 1.0f, 0.0f));
    tf_sys->SubmitTransformUpdates();
    world->SetFrameIndex(1u);
    tf_sys->Update(0.0f);
    tf_sys->SubmitTransformUpdates();
    TransformReadBinding moved_binding;
    if (!Check(ResolveTransformReadBinding(*world, index_pool, &single_id, 1u, 0u, false,
                                          moved_binding, binding_reason)
               && moved_binding.IsValid(),
               "moved frame transform binding resolves"))
        return 1;
    SplineBatchDrawPassBinding moved_pass = single_pass;
    moved_pass.transform_binding = &moved_binding;
    hgl::SharedPtr<SplineCandidateVersion> single_v2;
    hgl::SharedPtr<SplineCandidateVersion> single_old;
    if (!Check(world_a.Publish(single_owner->GetEntityID(), 1u, 2u, single_a_snapshot, source,
                               single_v2, &single_old, &reason),
               "single A republishes new revision after host move"))
        return 1;
    Check(curve_pool.GetActiveCount() == curve_rows_before_single + 3u
          && section_pool.GetActiveCount() == section_rows_before_single + 96u,
          "host move and same-content revision reuse resident rows");
    if (!Check(cmd->Begin(), "stale binding command begins"))
        return 1;
    {
        RealDrawSink stale_sink;
        stale_sink.pipeline = &join_pipeline;
        SplineBatchDrawExecutable stale_exec{};
        const bool stale_ok = single_v2->RecordPass(*world, cmd, single_pass, stale_sink,
                                                    &stale_exec, &reason);
        Check(!stale_ok && stale_sink.calls == 0 && reason
              && std::strcmp(reason, "l2w-bind-failed") == 0,
              "stale transform binding is rejected before draw");
    }
    Check(cmd->End() && cmd->RequestUseDiscard("sjoin-stale").Ok()
          && cmd->ConfirmUseDiscard("sjoin-stale").Ok(),
          "stale binding command converges");
    Check(RenderAndCheck(rt, device, *queue, cmd, *world, single_v2.get(), moved_pass, sink,
                         exec, nonblack, "moved frame renders with new binding"),
          "moved host transform renders nonzero pixels");
    if (single_old)
    {
        Check(single_old->Shutdown(true), "previous single version shuts down after completion");
        single_old = nullptr;
    }

    // In-flight version change with a unique old curve X: rows stay until token+reset+shutdown.
    SplineLocalCacheSnapshot x_snapshot;
    x_snapshot.valid = true;
    x_snapshot.drawable = true;
    x_snapshot.section_count = 8u;
    x_snapshot.instance_count = 1u;
    x_snapshot.bindings.Add(MakeBinding(&curve_x, 0.0f));
    SplineLocalCacheSnapshot d_snapshot = x_snapshot;
    d_snapshot.section_count = 48u;
    d_snapshot.bindings[0] = MakeBinding(&curve_d, 0.0f);
    Entity *inflight_owner = world->CreateEntity<Entity>("SjoinInflightOwner");
    if (!Check(inflight_owner != nullptr, "in-flight owner entity created"))
        return 1;
    const uint32_t curve_before_x = curve_pool.GetActiveCount();
    const uint32_t section_before_x = section_pool.GetActiveCount();
    hgl::SharedPtr<SplineCandidateVersion> ver_x;
    if (!Check(world_a.Publish(inflight_owner->GetEntityID(), 1u, 1u, x_snapshot, source,
                               ver_x, nullptr, &reason),
               "in-flight version X publishes"))
        return 1;
    Check(curve_pool.GetActiveCount() == curve_before_x + 1u
          && section_pool.GetActiveCount() == section_before_x + 8u,
          "new curve X uploads one curve row and eight sections");
    RenderPassOptions opts;
    opts.bind_color = true;
    opts.bind_depth = false;
    opts.load_color = false;
    if (!Check(cmd_inflight->Begin(), "in-flight command begins"))
        return 1;
    cmd_inflight->SetClearColor(0, Color4f(0.0f, 0.0f, 0.0f, 1.0f));
    if (!Check(cmd_inflight->BeginRendering(rt, &opts), "in-flight dynamic rendering begins"))
        return 1;
    RealDrawSink inflight_sink;
    inflight_sink.pipeline = &join_pipeline;
    SplineBatchDrawExecutable inflight_exec{};
    if (!Check(ver_x->RecordPass(*world, cmd_inflight, moved_pass, inflight_sink,
                                 &inflight_exec, &reason),
               "in-flight version X records real draw"))
    {
        GLogError(u8"[SjoinStep] in-flight RecordPass rejected: %s",
                  reason ? reason : "null");
        return 1;
    }
    cmd_inflight->EndRenderingPresent(rt);
    if (!Check(cmd_inflight->End(), "in-flight command ends"))
        return 1;
    const SubmitResult inflight_submit = queue->SubmitDetailed(cmd_inflight, nullptr, 0, nullptr, 0);
    if (!Check(inflight_submit.IsSubmitted(), "in-flight X submission succeeds"))
        return 1;

    hgl::SharedPtr<SplineCandidateVersion> ver_d;
    hgl::SharedPtr<SplineCandidateVersion> ver_x_previous;
    if (!Check(world_a.Publish(inflight_owner->GetEntityID(), 1u, 2u, d_snapshot, source,
                               ver_d, &ver_x_previous, &reason),
               "version D publishes while X draw is in flight"))
        return 1;
    Check(ver_x_previous == ver_x, "publication returns previous in-flight version");
    uint64_t published_revision = 0u;
    uint64_t published_mount = 0u;
    Check(ver_d && ver_d->revision == 2u
          && world_a.GetPublishedRevision(inflight_owner->GetEntityID(),
                                          published_revision, published_mount)
          && published_revision == 2u && published_mount == 1u,
          "version D becomes current");
    if (!Check(WaitProven(*queue, inflight_submit.token), "in-flight X token proven complete"))
        return 1;
    Check(ver_x->Shutdown(true), "old in-flight version releases after token completion");
    ver_x = nullptr;
    ver_x_previous = nullptr;
    proof.Collect();
    Check(manager.ReclaimConverged() == 0u
          && curve_pool.GetActiveCount() == curve_before_x + 2u,
          "completed but unreset command still holds old X lease rows");
    Check(cmd_inflight->Begin() && cmd_inflight->End()
          && cmd_inflight->RequestUseDiscard("sjoin-inflight-reset").Ok()
          && cmd_inflight->ConfirmUseDiscard("sjoin-inflight-reset").Ok(),
          "in-flight command reset/discard converges uses");
    proof.Collect();
    const uint32_t reclaimed_x = manager.ReclaimConverged();
    Check(reclaimed_x >= 9u && curve_pool.GetActiveCount() == curve_before_x + 1u
          && section_pool.GetActiveCount() == section_before_x + 48u,
          "old X curve and sections reclaim after token+reset+shutdown");

    // Stale/mount generation handling and resource failure leave current version intact.
    {
        hgl::SharedPtr<SplineCandidateVersion> stale_out;
        Check(!world_a.Publish(batch_owner->GetEntityID(), 1u, 1u, abac_snapshot, source,
                               stale_out, nullptr, &reason)
              && reason && std::strcmp(reason, "stale-revision") == 0,
              "stale revision is rejected");
        hgl::SharedPtr<SplineCandidateVersion> batch_mount2;
        hgl::SharedPtr<SplineCandidateVersion> batch_previous;
        Check(world_a.Publish(batch_owner->GetEntityID(), 2u, 1u, abac_snapshot, source,
                              batch_mount2, &batch_previous, &reason),
              "newer mount generation publishes");
        Check(!world_a.Publish(batch_owner->GetEntityID(), 1u, 2u, abac_snapshot, source,
                               stale_out, nullptr, &reason)
              && reason && std::strcmp(reason, "stale-mount-generation") == 0,
              "old mount generation is rejected");
        hgl::SharedPtr<SplineCandidateVersion> revoked;
        Check(!world_a.Revoke(batch_owner->GetEntityID(), 1u, revoked, &reason)
              && reason && std::strcmp(reason, "stale-mount-generation") == 0,
              "revoke with stale mount generation is rejected");
        Check(world_a.Revoke(batch_owner->GetEntityID(), 2u, revoked, &reason)
              && revoked == batch_mount2,
              "revoke returns matching current version");
        Check(!world_a.FindCurrent(batch_owner->GetEntityID()),
              "revoked entity has no current version");
        if (batch_previous)
            Check(batch_previous->Shutdown(true), "old batch version shuts down");
        Check(batch_mount2->Shutdown(true), "revoked batch version shuts down");
        batch_version = nullptr;
        batch_previous = nullptr;
        batch_mount2 = nullptr;
        proof.Collect();
        manager.ReclaimConverged();
        Check(curve_pool.GetActiveCount() == 5u && section_pool.GetActiveCount() == 160u,
              "revoked world-A batch B/C rows reclaim while shared A and world B remain");
    }
    {
        SplineLocalCacheSnapshot y_snapshot;
        y_snapshot.valid = true;
        y_snapshot.drawable = true;
        y_snapshot.section_count = 8u;
        y_snapshot.instance_count = 1u;
        y_snapshot.bindings.Add(MakeBinding(&curve_y, 0.0f));
        SplineBatchDrawSourceContract bad_source = source;
        bad_source.index_first = 254u;
        bad_source.index_count = 4u;
        const hgl::SharedPtr<SplineCandidateVersion> before =
            world_a.FindCurrent(single_owner->GetEntityID());
        const uint32_t curve_before_fail = curve_pool.GetActiveCount();
        const uint32_t section_before_fail = section_pool.GetActiveCount();
        hgl::SharedPtr<SplineCandidateVersion> failed_out;
        Check(!world_a.Publish(single_owner->GetEntityID(), 1u, 3u, y_snapshot, bad_source,
                               failed_out, nullptr, &reason)
              && reason && std::strcmp(reason, "source-index-range-invalid") == 0,
              "resource contract failure rejects publish");
        uint64_t failed_rev = 0u;
        uint64_t failed_mount = 0u;
        Check(world_a.FindCurrent(single_owner->GetEntityID()) == before
              && before->revision == 2u
              && world_a.GetPublishedRevision(single_owner->GetEntityID(),
                                              failed_rev, failed_mount)
              && failed_rev == 2u && failed_mount == 1u,
              "failed publish preserves old current version and revision");
        proof.Collect();
        const uint32_t fail_reclaimed = manager.ReclaimConverged();
        Check(curve_pool.GetActiveCount() == curve_before_fail
              && section_pool.GetActiveCount() == section_before_fail,
              "failed publish curve leases return to baseline after proof collect");
        if (curve_pool.GetActiveCount() != curve_before_fail
            || section_pool.GetActiveCount() != section_before_fail)
            GLogError(u8"[SjoinFailDiag] reclaimed=%u curve=%u->%u section=%u->%u",
                      fail_reclaimed, curve_before_fail, curve_pool.GetActiveCount(),
                      section_before_fail, section_pool.GetActiveCount());
    }

    // Independent collision consumption with partial backend failure injection.
    {
        auto bake = world->RegisterSystem<SplineMeshBakeSystem>();
        if (bake)
            bake->SetWorld(world);
        auto sink_holder = world->RegisterSystem<CollisionRetrySink>();
        CollisionRetrySink *collision_sink = sink_holder.get();
        if (!Check(bake != nullptr && collision_sink != nullptr,
                   "bake and collision sink systems registered"))
            return 1;

        Entity *entity = world->CreateEntity<Entity>("SjoinCollisionOwner");
        auto *proxy = entity ? entity->AddComponent<ModelCollisionProxyComponent>() : nullptr;
        if (proxy)
            proxy->AddBox(math::Vector3f(0.0f), math::Vector3f(0.25f));
        auto *component = entity ? entity->AddComponent<SplineMeshComponent>() : nullptr;
        if (!Check(entity && proxy && component, "collision entity/components created"))
            return 1;
        math::Vector3f points[2] = { math::Vector3f(0.0f), math::Vector3f(0.0f, 2.0f, 0.0f) };
        component->curve = curve::MakePolylineCurve(points, 2u, false);
        component->section_count = 4u;
        component->SetSourceBounds(math::Vector3f(-1.0f, -2.0f, -3.0f),
                                   math::Vector3f(1.0f, 2.0f, 3.0f));
        collision_sink->fail = true;
        bake->Update(0.016f);
        Check(collision_sink->calls == 1
              && collision_sink->last == CollisionProxyApplyResult::BodyCreationFailed
              && component->collision_revision == 0u && bake->GetCollisionSegmentCount() == 0u
              && proxy->GetBodyCount() == 5u,
              "partial collision failure keeps revision unpublished and CPU candidate");
        const SplineLocalCacheSnapshot *local = bake->GetLocalSnapshot(entity->GetEntityID());
        if (!Check(local != nullptr && local->valid && local->instance_count == 1u,
                   "bake local snapshot available for candidate publish"))
            return 1;
        hgl::SharedPtr<SplineCandidateVersion> collision_render;
        if (!Check(world_a.Publish(entity->GetEntityID(), component->mount_generation, 1u,
                                   *local, source, collision_render, nullptr, &reason),
                   "render publish succeeds independently of collision failure"))
            return 1;
        collision_sink->fail = false;
        bake->Update(0.016f);
        const uint64_t collision_rev = component->collision_revision;
        Check(collision_sink->calls == 2
              && collision_sink->last == CollisionProxyApplyResult::Applied
              && collision_rev != 0u && bake->GetCollisionSegmentCount() == 4u,
              "collision retry publishes revision and segments");
        uint64_t collision_render_rev = 0u;
        uint64_t collision_render_mount = 0u;
        Check(world_a.GetPublishedRevision(entity->GetEntityID(),
                                           collision_render_rev, collision_render_mount)
              && collision_render_rev == 1u
              && collision_render_mount == component->mount_generation,
              "render publication remains published alongside collision revision");
        collision_sink->fail = true;
        component->enable_collision = false;
        bake->Update(0.016f);
        Check(component->collision_revision == collision_rev && proxy->GetBodyCount() == 1u,
              "failed collision removal keeps old revision and foreign body");
        collision_sink->fail = false;
        bake->Update(0.016f);
        Check(component->collision_revision == 0u && proxy->GetBodyCount() == 1u
              && bake->GetCollisionSegmentCount() == 0u,
              "collision removal succeeds on retry and keeps foreign body");
        Check(collision_render->Shutdown(true), "collision entity render version shuts down");
    }

    Check(single_v2 && single_v2->Shutdown(true), "current single version shuts down");
    single_v2 = nullptr;
    single_version = nullptr;
    Check(world_b_version && world_b_version->Shutdown(true), "world B version shuts down");
    world_b_version = nullptr;
    if (ver_d)
        Check(ver_d->Shutdown(true), "current D version shuts down");
    ver_d = nullptr;
    Check(world_a.ReleaseAll(true) && world_b.ReleaseAll(true),
          "candidate worlds release published records");

    batch_binding = TransformReadBinding{};
    single_binding = TransformReadBinding{};
    moved_binding = TransformReadBinding{};
    index_pool.BeginClose();
    Check(index_pool.Shutdown(true), "transform index pool shutdown");
    index_pool.Release();

    proof.Collect();
    manager.ReclaimConverged();
    Check(curve_pool.GetActiveCount() == 0u && section_pool.GetActiveCount() == 0u,
          "all candidate lease ranges reclaim after shutdown");
    manager.BeginClose();
    proof.Collect();
    Check(proof.Shutdown(true), "shared range proof terminal shutdown");
    manager.Finalize(false);
    Check(manager.GetOutstandingCount() == 0u, "lease manager drained");
    curve_pool.Reset();
    section_pool.Reset();

    DestroyOwnedBuffer(device, vertex_buffer);
    DestroyOwnedBuffer(device, index_buffer);
    DestroyOwnedBuffer(device, program_buffer);
    DestroyOwnedBuffer(device, mesh_params);
    DestroyOwnedBuffer(device, material_rows);
    DestroyOwnedBuffer(device, material_data);
    DestroyOwnedBuffer(device, material_texture_rows);

    delete cmd_fail;
    delete cmd_inflight;
    delete cmd;
    delete queue;
    if (join_pipeline.device != VK_NULL_HANDLE)
    {
        vkDeviceWaitIdle(join_pipeline.device);
        join_pipeline.Destroy();
    }
    rt_owned.reset();
    const DeviceCloseReport close_report = app.Close();
    Check(close_report.IsTerminalSuccess(), "device close terminal success");

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestSplineCandidateJoinGPU: %d checks passed ===", g_checks);
        return 0;
    }
    GLogError(u8"=== TestSplineCandidateJoinGPU: %d checks, %d failed ===", g_checks, g_failed);
    return 1;
}
