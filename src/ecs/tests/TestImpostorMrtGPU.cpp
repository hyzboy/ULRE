#include<hgl/app/AppFramework.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/RenderTargetManager.h>
#include<hgl/scene/render/RenderTargetDesc.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKTexture.h>
#include <hgl/render/vulkan/VKTextureReadback.h>
#include<hgl/ShaderCompilerAPI.h>
#include<hgl/mtl/ShaderCompilerProfileAPI.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/ValueArray.h>
#include<cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::scene;
using namespace hgl::render::vulkan;

namespace
{
    constexpr uint32_t kW = 32u;
    constexpr uint32_t kH = 24u;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
            GLogError("[ImpostorMrtGPU] %s", what);
        return ok;
    }

    bool CompileModule(const VkDevice dev, const VkShaderStageFlagBits stage, const char *src, VkShaderModule &out)
    {
        AnsiString diag;
        ::hgl::render::SPVData *spv = ::hgl::render::CompileShader(static_cast<uint32_t>(stage), src, &diag);
        if (!spv || !spv->result || !spv->spv_data || spv->spv_length == 0u)
        {
            GLogError("[ImpostorMrtGPU] shader compile failed: %s", diag.c_str());
            if (spv) ::hgl::render::FreeSPVData(spv);
            return false;
        }
        VkShaderModuleCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        ci.codeSize = static_cast<size_t>(spv->spv_length);
        ci.pCode = spv->spv_data;
        const VkResult r = vkCreateShaderModule(dev, &ci, nullptr, &out);
        ::hgl::render::FreeSPVData(spv);
        return Check(r == VK_SUCCESS, "vkCreateShaderModule");
    }

    struct PushData
    {
        float color0[4];
        float color1[4];
        float depth;
    };

    struct ProbeResources
    {
        VkShaderModule vs = VK_NULL_HANDLE;
        VkShaderModule fs = VK_NULL_HANDLE;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VkPipeline pipeline = VK_NULL_HANDLE;

        void Destroy(VkDevice dev)
        {
            if (pipeline) vkDestroyPipeline(dev, pipeline, nullptr);
            if (layout) vkDestroyPipelineLayout(dev, layout, nullptr);
            if (vs) vkDestroyShaderModule(dev, vs, nullptr);
            if (fs) vkDestroyShaderModule(dev, fs, nullptr);
            pipeline = VK_NULL_HANDLE;
            layout = VK_NULL_HANDLE;
            vs = fs = VK_NULL_HANDLE;
        }
    };

    bool CreateProbeResources(VkDevice dev, const uint32_t color_count, const VkFormat *formats,
                              const VkFormat depth_format, ProbeResources &out)
    {
        static const char *kVs = R"GLSL(
#version 450
layout(push_constant) uniform PC { vec4 color0; vec4 color1; float depth; } pc;
layout(location=0) out vec4 v0;
layout(location=1) out vec4 v1;
void main()
{
    vec2 p = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2)) * 2.0 - 1.0;
    gl_Position = vec4(p, pc.depth, 1.0);
    v0 = pc.color0;
    v1 = pc.color1;
}
)GLSL";
        static const char *kFs = R"GLSL(
#version 450
layout(location=0) in vec4 v0;
layout(location=1) in vec4 v1;
layout(location=0) out vec4 o0;
layout(location=1) out vec4 o1;
void main() { o0 = v0; o1 = v1; }
)GLSL";
        if (!CompileModule(dev, VK_SHADER_STAGE_VERTEX_BIT, kVs, out.vs)
         || !CompileModule(dev, VK_SHADER_STAGE_FRAGMENT_BIT, kFs, out.fs))
            return false;

        VkPushConstantRange range{ VK_SHADER_STAGE_VERTEX_BIT, 0u, sizeof(PushData) };
        VkPipelineLayoutCreateInfo lci{};
        lci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        lci.pushConstantRangeCount = 1u;
        lci.pPushConstantRanges = &range;
        if (!Check(vkCreatePipelineLayout(dev, &lci, nullptr, &out.layout) == VK_SUCCESS, "vkCreatePipelineLayout"))
            return false;

        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = out.vs;
        stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = out.fs;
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

        VkPipelineDepthStencilStateCreateInfo ds{};
        ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        ds.depthTestEnable = VK_TRUE;
        ds.depthWriteEnable = VK_TRUE;
        ds.depthCompareOp = VK_COMPARE_OP_LESS;

        VkPipelineColorBlendAttachmentState cba[8]{};
        for (uint32_t i = 0u; i < color_count; ++i)
        {
            cba[i].blendEnable = VK_FALSE;
            cba[i].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                    VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        }
        VkPipelineColorBlendStateCreateInfo cb{};
        cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        cb.attachmentCount = color_count;
        cb.pAttachments = cba;

        const VkDynamicState dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
        VkPipelineDynamicStateCreateInfo dy{};
        dy.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        dy.dynamicStateCount = 2u;
        dy.pDynamicStates = dyn;

        VkPipelineRenderingCreateInfo rci{};
        rci.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
        rci.colorAttachmentCount = color_count;
        rci.pColorAttachmentFormats = formats;
        rci.depthAttachmentFormat = depth_format;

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
        pci.pDepthStencilState = &ds;
        pci.pColorBlendState = &cb;
        pci.pDynamicState = &dy;
        pci.layout = out.layout;
        pci.renderPass = VK_NULL_HANDLE;
        return Check(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1u, &pci, nullptr, &out.pipeline) == VK_SUCCESS,
                     "vkCreateGraphicsPipelines(dynamic rendering)");
    }

    bool RenderAndReadback(IRenderTarget *rt, VkDevice dev, const ProbeResources &res,
                           const float d0[4], const float d1[4], const float depth,
                           uint8_t &o0, uint8_t &o1, float &depth_out, const bool clear_first)
    {
        RenderCmdBuffer *cmd = rt->BeginRender();
        if (!Check(cmd != nullptr, "BeginRender"))
            return false;

        if (clear_first)
        {
            cmd->SetClearColor(0, Color4f(0.0f, 0.0f, 0.0f, 0.0f));
            cmd->SetClearColor(1, Color4f(0.0f, 0.0f, 0.0f, 0.0f));
        }
        RenderPassOptions opts;
        opts.bind_color = true;
        opts.bind_depth = true;
        opts.load_color = !clear_first;
        opts.load_depth = !clear_first;
        opts.clear_depth_value = 1.0f;
        if (!Check(cmd->BeginRendering(rt, &opts), "BeginRendering"))
            return false;

        PushData pc{};
        for (int i = 0; i < 4; ++i) { pc.color0[i] = d0[i]; pc.color1[i] = d1[i]; }
        pc.depth = depth;
        vkCmdBindPipeline(*cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, res.pipeline);
        vkCmdPushConstants(*cmd, res.layout, VK_SHADER_STAGE_VERTEX_BIT, 0u, sizeof(pc), &pc);
        vkCmdDraw(*cmd, 3u, 1u, 0u, 0u);
        cmd->EndRenderingPresent(rt);
        rt->EndRender();
        const SubmitResult sub = rt->SubmitDetailed();
        if (!Check(sub.IsSubmitted(), "SubmitDetailed"))
            return false;
        if (!Check(rt->WaitQueue(), "WaitQueue"))
            return false;

        ValueArray<uint8_t> p0, p1, pd;
        TextureReadbackInfo i0, i1, id;
        if (!Check(ReadbackColorTarget(rt, p0, 0u, &i0), "ReadbackColorTarget(0)")
         || !Check(ReadbackColorTarget(rt, p1, 1u, &i1), "ReadbackColorTarget(1)")
         || !Check(ReadbackDepthTarget(rt, pd, &id), "ReadbackDepthTarget"))
            return false;
        const uint32_t cx = kW / 2u, cy = kH / 2u;
        o0 = p0[(cy * i0.row_pitch) + cx * i0.pixel_size];
        o1 = p1[(cy * i1.row_pitch) + cx * i1.pixel_size];
        float depth_value = 0.0f;
        if (id.pixel_size == 4u)
            std::memcpy(&depth_value, pd.GetData() + cy * id.row_pitch + cx * id.pixel_size, 4u);
        depth_out = depth_value;
        return true;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestImpostorMrtGPU"));
    AppFramework app(OS_TEXT("TestImpostorMrtGPU"));
    if (!app.Init(64, 64))
    {
        GLogWarning("[ImpostorMrtGPU] no Vulkan device; skipping");
        (void)app.Close();
        return 77;
    }

    bool ok = true;
    scene::GraphicsContext *gc = app.GetECSContext() ? app.GetECSContext()->Environment().GetGraphicsContext() : nullptr;
    ::hgl::render::vulkan::Device *device = app.GetDevice();
    scene::RenderTargetManager *rtm = gc ? gc->GetRenderTargetManager() : nullptr;
    const VkDevice dev = device ? device->GetDevice() : VK_NULL_HANDLE;
    ok = Check(gc && device && rtm && dev, "graphics context/device unavailable") && ok;

    RenderTargetOwnership rt_owned;
    ProbeResources probe;
    if (ok)
    {
        RenderTargetDesc desc;
        desc.kind = RenderTargetKind::Offscreen;
        desc.name = "ImpostorMrtBaseline";
        desc.width = kW;
        desc.height = kH;
        desc.has_color = true;
        desc.has_depth = true;
        desc.depth_format = VK_FORMAT_D32_SFLOAT;
        desc.color_formats.Add(PF_RGBA8UN);
        desc.color_formats.Add(PF_RGBA8UN);
        desc.slot_count = 1u;
        rt_owned = rtm->Create(desc);
        ok = Check(rt_owned.get() != nullptr, "multi-color render target creation") && ok;
        if (ok)
        {
            IRenderTarget *rt = rt_owned.get();
            ok = Check(rt->GetColorCount() == 2u && rt->GetColorTexture(0) && rt->GetColorTexture(1)
                       && rt->hasDepth() && rt->GetDepthTexture(), "two colors and depth present") && ok;
            const VkFormat formats[2] = { rt->GetColorTexture(0)->GetFormat(), rt->GetColorTexture(1)->GetFormat() };
            ok = CreateProbeResources(dev, 2u, formats, VK_FORMAT_D32_SFLOAT, probe) && ok;
        }
    }

    if (ok)
    {
        IRenderTarget *rt = rt_owned.get();
        const float a[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
        const float b[4] = { 1.0f, 0.5f, 0.25f, 0.75f };
        uint8_t o0 = 0u, o1 = 0u;
        float dep = 0.0f;
        ok = RenderAndReadback(rt, dev, probe, a, b, 0.25f, o0, o1, dep, true) && ok;
        ok = Check(o0 == 64u || o0 == 63u, "color0 value") && ok;
        ok = Check(o1 >= 191u, "color1 value") && ok;
        ok = Check(dep > 0.24f && dep < 0.26f, "depth value") && ok;

        const float c[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
        const float d[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
        ok = RenderAndReadback(rt, dev, probe, c, d, 0.5f, o0, o1, dep, true) && ok;
        ok = Check(o0 <= 1u && o1 <= 1u && dep > 0.49f && dep < 0.51f, "second pass identity") && ok;
    }

    if (rt_owned.get())
    {
        const ::hgl::render::vulkan::DeviceCloseReport prepared = app.PrepareClose();
        ok = Check(prepared.status == DeviceCloseStatus::GatePrepared, "device quiescence before target release") && ok;
    }
    if (dev != VK_NULL_HANDLE)
        vkDeviceWaitIdle(dev);
    probe.Destroy(dev);
    rt_owned.reset();
    ok = Check(app.Close().IsTerminalSuccess(), "application close") && ok;
    GLogInfo(u8"[ImpostorMrtGPU] %s", ok ? u8"PASSED" : u8"FAILED");
    return ok ? 0 : 1;
}
