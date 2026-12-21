// P2: real GPU shader per-tap owner-aware PCF through the engine bindless contract.
// Owner IDs are packed losslessly into RGBA32F (four 16-bit chunks); depth layers
// are R32F. The fragment shader includes the production shadow_owner_sampling.glsl
// helper and runs the actual per-tap resolution on the GPU; results are compared
// with a CPU reference for multiple receivers, dither phase and toroidal wrap.
#include <hgl/app/AppFramework.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/VKBindlessTextureManager.h>
#include <hgl/render/vulkan/VKTexture.h>
#include <hgl/render/vulkan/Format.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/ShaderCompilerAPI.h>
#include <hgl/mtl/ShaderCompilerProfileAPI.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/time/Time.h>
#include <vulkan/vulkan.h>
#include <cmath>
#include <cstring>
#include <cstdint>

using namespace hgl;
using namespace hgl::app;

namespace
{
    constexpr uint32_t kW = 16u;
    constexpr uint32_t kH = 16u;
    constexpr uint32_t kRows = 6u;
    constexpr uint32_t kOutH = kH * kRows;
    constexpr uint32_t kTaps = 16u;

    constexpr uint64_t kOwnerA = 0x8000002A00000005ull;
    constexpr uint64_t kOwnerB = 0x4000000000000007ull;
    constexpr uint64_t kOwnerC = 0xC000000000000123ull;

    struct PushData
    {
        uint32_t depth1_handle;
        uint32_t owner1_handle;
        uint32_t depth2_handle;
        uint32_t owner2_handle;
        uint32_t receivers[kRows * 2u];
        uint32_t modes[kRows];
        float ref_depth;
        uint32_t width;
        uint32_t height;
    };

    struct LayerData
    {
        float d1 = 0.0f;
        uint64_t o1 = 0u;
        float d2 = 0.0f;
        uint64_t o2 = 0u;
    };

    bool Check(VkResult r, const char *what)
    {
        if (r == VK_SUCCESS)
            return true;
        GLogError("[CardShadowGpuPcf] %s failed VkResult=%d", what, static_cast<int>(r));
        return false;
    }

    bool Check(bool ok, const char *what)
    {
        if (!ok)
            GLogError("[CardShadowGpuPcf] %s", what);
        return ok;
    }

    float PackChunk(uint32_t v)
    {
        return static_cast<float>(v & 0xFFFFu);
    }

    void PackOwner(uint64_t owner, float out[4])
    {
        const uint32_t lo = static_cast<uint32_t>(owner & 0xFFFFFFFFu);
        const uint32_t hi = static_cast<uint32_t>(owner >> 32u);
        out[0] = PackChunk(lo);
        out[1] = PackChunk(lo >> 16u);
        out[2] = PackChunk(hi);
        out[3] = PackChunk(hi >> 16u);
    }

    uint32_t HeapType(const VkPhysicalDeviceMemoryProperties &mp, uint32_t bits, VkMemoryPropertyFlags props)
    {
        for (uint32_t i = 0u; i < mp.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props)
                return i;
        return UINT32_MAX;
    }

    bool CreateHostBuffer(VkDevice dev, const VkPhysicalDeviceMemoryProperties &mp, VkDeviceSize size,
                          VkBufferUsageFlags usage, VkBuffer &buf, VkDeviceMemory &mem, void **mapped)
    {
        VkBufferCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        ci.size = size;
        ci.usage = usage;
        ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (!Check(vkCreateBuffer(dev, &ci, nullptr, &buf), "vkCreateBuffer"))
            return false;
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(dev, buf, &req);
        const uint32_t type = HeapType(mp, req.memoryTypeBits,
                                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (type == UINT32_MAX)
            return false;
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = type;
        if (!Check(vkAllocateMemory(dev, &ai, nullptr, &mem), "vkAllocateMemory"))
            return false;
        if (!Check(vkBindBufferMemory(dev, buf, mem, 0u), "vkBindBufferMemory"))
            return false;
        if (mapped && !Check(vkMapMemory(dev, mem, 0u, size, 0u, mapped), "vkMapMemory"))
            return false;
        return true;
    }

    bool CompileModule(VkDevice dev, VkShaderStageFlagBits stage, const char *src, VkShaderModule &out)
    {
        AnsiString diag;
        ::hgl::render::SPVData *spv = ::hgl::render::CompileShader(static_cast<uint32_t>(stage), src, &diag);
        if (!spv || !spv->result || !spv->spv_data || spv->spv_length == 0u)
        {
            GLogError("[CardShadowGpuPcf] GLSL compile failed: %s", diag.c_str());
            if (spv) ::hgl::render::FreeSPVData(spv);
            return false;
        }
        VkShaderModuleCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        ci.codeSize = static_cast<size_t>(spv->spv_length);
        ci.pCode = spv->spv_data;
        const VkResult r = vkCreateShaderModule(dev, &ci, nullptr, &out);
        ::hgl::render::FreeSPVData(spv);
        return Check(r, "vkCreateShaderModule");
    }

    const float kPoissonDisk[32][2] = {
        { 0.000000f,  0.000000f }, { -0.978611f, -0.205718f }, { 0.733448f,  0.676034f },
        { 0.004679f, -0.997756f }, { 0.927512f, -0.349982f }, { -0.330630f,  0.941093f },
        { -0.839914f,  0.453569f }, { -0.482138f, -0.560177f }, { 0.385253f, -0.536410f },
        { 0.159607f,  0.559925f }, { 0.571619f,  0.115694f }, { -0.348539f,  0.358100f },
        { -0.035266f, -0.447095f }, { -0.482025f, -0.118002f }, { 0.289812f,  0.948986f },
        { 0.988193f,  0.026413f }, { 0.402792f, -0.912604f }, { -0.762932f,  0.103883f },
        { 0.737857f, -0.672531f }, { -0.652872f,  0.732887f }, { -0.345053f, -0.899931f },
        { 0.319079f, -0.148446f }, { 0.492496f,  0.443917f }, { -0.855182f, -0.515254f },
        { 0.900179f,  0.351873f }, { -0.145322f,  0.685199f }, { 0.647886f, -0.202118f },
        { 0.254332f,  0.223268f }, { -0.046856f,  0.340706f }, { -0.020054f,  0.942472f },
        { 0.436034f,  0.718961f }, { 0.140202f, -0.678706f }
    };

    float Fract(float v)
    {
        return v - std::floor(v);
    }

    float PoissonPhase(float x, float y)
    {
        const float noise = Fract(52.9829189f * Fract(0.06711056f * x + 0.00583715f * y));
        return noise * 6.28318530717958648f;
    }
}

int main()
{
    logger::InitLogger(OS_TEXT("TestCardShadowGpuPcf"));
    AppFramework app(OS_TEXT("TestCardShadowGpuPcf"));
    if (!app.Init(128, 128))
    {
        GLogWarning("[CardShadowGpuPcf] no Vulkan device or window; skipping");
        (void)app.Close();
        return 77;
    }

    bool ok = true;
    scene::GraphicsContext *gc = app.GetECSContext()
        ? app.GetECSContext()->Environment().GetGraphicsContext() : nullptr;
    scene::TextureManager *tm = gc ? gc->GetTextureManager() : nullptr;
    ::hgl::render::vulkan::BindlessTextureManager *bindless = gc ? gc->GetBindlessTextureManager() : nullptr;
    ::hgl::render::vulkan::Device *device = app.GetDevice();
    const VkDevice dev = device ? device->GetDevice() : VK_NULL_HANDLE;
    const VkQueue queue = device ? device->GetGraphicsQueue() : VK_NULL_HANDLE;
    ok = Check(tm != nullptr && bindless != nullptr && device != nullptr && dev && queue,
               "graphics context / texture manager / bindless manager unavailable") && ok;

    ValueArray<LayerData> layers;
    layers.Reserve(kW * kH);
    ValueArray<float> owner1_data, owner2_data, depth1_data, depth2_data;
    owner1_data.Reserve(static_cast<int>(kW * kH * 4u));
    owner2_data.Reserve(static_cast<int>(kW * kH * 4u));
    depth1_data.Reserve(static_cast<int>(kW * kH));
    depth2_data.Reserve(static_cast<int>(kW * kH));

    for (uint32_t y = 0u; y < kH; ++y)
    {
        for (uint32_t x = 0u; x < kW; ++x)
        {
            LayerData px;
            switch ((x + y) % 6u)
            {
                case 0u: px.d1 = 0.70f; px.o1 = kOwnerA; px.d2 = 0.40f; px.o2 = kOwnerB; break;
                case 1u: px.d1 = 0.60f; px.o1 = kOwnerB; px.d2 = 0.50f; px.o2 = kOwnerA; break;
                case 2u: break;
                case 3u: px.d1 = 0.80f; px.o1 = kOwnerA; px.d2 = 0.65f; px.o2 = kOwnerC; break;
                case 4u: px.d1 = 0.45f; px.o1 = kOwnerC; break;
                default: px.d1 = 0.55f; px.o1 = kOwnerB; px.d2 = 0.55f; px.o2 = kOwnerA; break;
            }
            layers.Add(px);
            float p1[4], p2[4];
            PackOwner(px.o1, p1);
            PackOwner(px.o2, p2);
            for (int i = 0; i < 4; ++i)
            {
                owner1_data.Add(p1[i]);
                owner2_data.Add(p2[i]);
            }
            depth1_data.Add(px.d1);
            depth2_data.Add(px.d2);
        }
    }

    auto MakeArray = [&](const AnsiString &name, const VkFormat fmt, ValueArray<float> &data,
                         uint32_t component_count, ::hgl::render::vulkan::Texture2DArray *&out_tex, uint32_t &out_handle) -> bool
    {
        out_tex = tm->CreateTexture2DArray(name, kW, kH, 1u, fmt, 1u);
        if (!out_tex)
            return false;
        ::hgl::render::vulkan::Buffer *upload = app.GetDevice()->CreateSSBO(
            name + ".Upload", static_cast<VkDeviceSize>(data.GetCount()) * sizeof(float),
            data.GetData(), ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive,
            ::hgl::render::vulkan::BufferUpdateClass::Default);
        if (!upload)
            return false;
        RectScope2ui scope;
        scope.Width = kW;
        scope.Height = kH;
        const bool uploaded = tm->ChangeTexture2DArray(out_tex, upload, scope, 0u, 1u);
        ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(upload);
        if (!uploaded)
            return false;
        out_tex->SetImageLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        out_handle = bindless->RegisterTexture(out_tex);
        (void)component_count;
        return out_handle != 0u;
    };

    ::hgl::render::vulkan::Texture2DArray *t_depth1 = nullptr;
    ::hgl::render::vulkan::Texture2DArray *t_owner1 = nullptr;
    ::hgl::render::vulkan::Texture2DArray *t_depth2 = nullptr;
    ::hgl::render::vulkan::Texture2DArray *t_owner2 = nullptr;
    uint32_t h_depth1 = 0u, h_owner1 = 0u, h_depth2 = 0u, h_owner2 = 0u;
    if (ok)
    {
        ok = Check(MakeArray("ShadowOwnerDepth1", PF_R32F, depth1_data, 1u, t_depth1, h_depth1), "depth1 creation") && ok;
        ok = Check(MakeArray("ShadowOwnerOwner1", PF_RGBA32F, owner1_data, 4u, t_owner1, h_owner1), "owner1 creation") && ok;
        ok = Check(MakeArray("ShadowOwnerDepth2", PF_R32F, depth2_data, 1u, t_depth2, h_depth2), "depth2 creation") && ok;
        ok = Check(MakeArray("ShadowOwnerOwner2", PF_RGBA32F, owner2_data, 4u, t_owner2, h_owner2), "owner2 creation") && ok;
    }

    ::hgl::render::vulkan::TextureCreateInfo *result_tci = nullptr;
    ::hgl::render::vulkan::Texture2D *result_tex = nullptr;
    if (ok)
    {
        // CreateTexture2D(TextureCreateInfo*) takes ownership and deletes tci.
        result_tci = new ::hgl::render::vulkan::TextureCreateInfo(PF_RGBA32F);
        result_tci->extent = { kW, kOutH, 1u };
        result_tci->usage = VkImageUsageFlags(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        result_tci->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        result_tci->tiling = ::hgl::render::vulkan::ImageTiling::Optimal;
        result_tci->image_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        result_tci->origin_mipmaps = 1u;
        result_tci->target_mipmaps = 1u;
        result_tex = tm->CreateTexture2D(result_tci);
        ok = Check(result_tex != nullptr, "result texture creation") && ok;
    }

    // Resolve shader includes from repository root; compile the actual module.
    if (ok)
    {
        const VkResult idle = device->WaitIdleResult();
        ok = Check(idle == VK_SUCCESS, "device wait idle before raw probe") && ok;
    }

    static const char *kVs = R"GLSL(
#version 450
void main()
{
    vec2 p = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)GLSL";

    static const char *kFs = R"GLSL(
#version 450
#include "module/provider/shadow/shadow_owner_sampling.glsl"
layout(push_constant) uniform P
{
    uint depth1_handle;
    uint owner1_handle;
    uint depth2_handle;
    uint owner2_handle;
    uint receivers[12];
    uint modes[6];
    float ref_depth;
    uint width;
    uint height;
} pc;
layout(location=0) out vec4 outColor;
void main()
{
    const ivec2 size = ivec2(pc.width, pc.height);
    const int row = min(int(gl_FragCoord.y) / size.y, 5);
    const ivec2 coord = ivec2(int(gl_FragCoord.x), int(gl_FragCoord.y) - row * size.y);
    const vec2 uv = (vec2(coord) + vec2(0.5)) / vec2(size);
    const uint row_u = uint(row);
    const uvec2 receiver = uvec2(pc.receivers[row_u * 2u], pc.receivers[row_u * 2u + 1u]);
    const uint mode = pc.modes[row_u];
    const bool wrap_uv = (mode == 2u);
    const float phase = (mode == 0u) ? 0.0f : ShadowPoissonPhase(vec2(coord));
    float unshadowed = 0.0f;
    const int status = EvalOwnerAwareShadowPCF(
        pc.depth1_handle, pc.owner1_handle, 0u,
        pc.depth2_handle, pc.owner2_handle, 0u,
        uv, vec2(1.0) / vec2(size), 1.5f, pc.ref_depth,
        wrap_uv, phase, receiver, unshadowed);
    outColor = vec4(unshadowed, float(status), 0.0, 1.0);
}
)GLSL";

    VkShaderModule vs = VK_NULL_HANDLE;
    VkShaderModule fs = VK_NULL_HANDLE;
    VkRenderPass pass = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkBuffer readback = VK_NULL_HANDLE;
    VkDeviceMemory readback_mem = VK_NULL_HANDLE;
    void *mapped = nullptr;
    VkPhysicalDeviceMemoryProperties mp{};
    if (ok)
    {
        vkGetPhysicalDeviceMemoryProperties(device->GetPhyDevice()->GetVulkanDevice(), &mp);
        ok = Check(CompileModule(dev, VK_SHADER_STAGE_VERTEX_BIT, kVs, vs), "vertex shader") && ok;
        ok = Check(CompileModule(dev, VK_SHADER_STAGE_FRAGMENT_BIT, kFs, fs), "owner sampling fragment shader") && ok;
    }

    if (ok)
    {
        VkAttachmentDescription att{};
        att.format = PF_RGBA32F;
        att.samples = VK_SAMPLE_COUNT_1_BIT;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        att.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        VkAttachmentReference ref{ 0u, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
        VkSubpassDescription sub{};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 1u;
        sub.pColorAttachments = &ref;
        VkRenderPassCreateInfo rpci{};
        rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        rpci.attachmentCount = 1u;
        rpci.pAttachments = &att;
        rpci.subpassCount = 1u;
        rpci.pSubpasses = &sub;
        ok = Check(vkCreateRenderPass(dev, &rpci, nullptr, &pass), "vkCreateRenderPass") && ok;
    }
    if (ok)
    {
        VkImageView view = result_tex->GetVulkanImageView();
        VkFramebufferCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fci.renderPass = pass;
        fci.attachmentCount = 1u;
        fci.pAttachments = &view;
        fci.width = kW;
        fci.height = kOutH;
        fci.layers = 1u;
        ok = Check(vkCreateFramebuffer(dev, &fci, nullptr, &fb), "vkCreateFramebuffer") && ok;
    }
    if (ok)
    {
        VkPushConstantRange range{ VK_SHADER_STAGE_FRAGMENT_BIT, 0u, sizeof(PushData) };
        layout = device->CreateGlobalPipelineLayout(bindless->GetLayout(), &range, 1u);
        ok = Check(layout != VK_NULL_HANDLE, "CreateGlobalPipelineLayout") && ok;
    }
    if (ok)
    {
        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vs;
        stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = fs;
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
        VkViewport viewport{ 0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kOutH), 0.0f, 1.0f };
        VkRect2D scissor{ { 0, 0 }, { kW, kOutH } };
        vp.pViewports = &viewport;
        vp.pScissors = &scissor;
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
        cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                             VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        VkPipelineColorBlendStateCreateInfo cb{};
        cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        cb.attachmentCount = 1u;
        cb.pAttachments = &cba;
        VkGraphicsPipelineCreateInfo pci{};
        pci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        if (bindless->IsDescriptorBufferMode())
            pci.flags |= VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;
        pci.stageCount = 2u;
        pci.pStages = stages;
        pci.pVertexInputState = &vi;
        pci.pInputAssemblyState = &ia;
        pci.pViewportState = &vp;
        pci.pRasterizationState = &rs;
        pci.pMultisampleState = &ms;
        pci.pColorBlendState = &cb;
        pci.layout = layout;
        pci.renderPass = pass;
        ok = Check(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1u, &pci, nullptr, &pipe), "vkCreateGraphicsPipelines") && ok;
    }
    if (ok)
    {
        VkCommandPoolCreateInfo cpci{};
        cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpci.queueFamilyIndex = device->GetGraphicsFamilyIndex();
        ok = Check(vkCreateCommandPool(dev, &cpci, nullptr, &pool), "vkCreateCommandPool") && ok;
        VkCommandBufferAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1u;
        ok = ok && Check(vkAllocateCommandBuffers(dev, &ai, &cmd), "vkAllocateCommandBuffers");
        VkFenceCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        ok = ok && Check(vkCreateFence(dev, &fci, nullptr, &fence), "vkCreateFence");
        ok = ok && CreateHostBuffer(dev, mp, static_cast<VkDeviceSize>(kW) * kOutH * 16u,
                                    VK_BUFFER_USAGE_TRANSFER_DST_BIT, readback, readback_mem, &mapped);
    }

    if (ok)
    {
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        ok = ok && Check(vkBeginCommandBuffer(cmd, &bi), "vkBeginCommandBuffer");
        VkClearValue clear{};
        clear.color.float32[0] = 0.0f;
        clear.color.float32[1] = 0.0f;
        clear.color.float32[2] = 0.0f;
        clear.color.float32[3] = 0.0f;
        VkRenderPassBeginInfo rbi{};
        rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rbi.renderPass = pass;
        rbi.framebuffer = fb;
        rbi.renderArea = { { 0, 0 }, { kW, kOutH } };
        rbi.clearValueCount = 1u;
        rbi.pClearValues = &clear;
        vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        bindless->BindToCmd(cmd, layout, 0u, VK_PIPELINE_BIND_POINT_GRAPHICS);

        PushData pc{};
        pc.depth1_handle = h_depth1;
        pc.owner1_handle = h_owner1;
        pc.depth2_handle = h_depth2;
        pc.owner2_handle = h_owner2;
        const uint64_t per_row_owner[kRows] = { kOwnerA, kOwnerB, kOwnerC, kOwnerB, kOwnerA, 0u };
        const uint32_t row_mode[kRows] = { 0u, 0u, 0u, 2u, 1u, 0u };
        for (uint32_t row = 0u; row < kRows; ++row)
        {
            pc.receivers[row * 2u] = static_cast<uint32_t>(per_row_owner[row] & 0xFFFFFFFFu);
            pc.receivers[row * 2u + 1u] = static_cast<uint32_t>(per_row_owner[row] >> 32u);
            pc.modes[row] = row_mode[row];
        }
        pc.ref_depth = 0.58f;
        pc.width = kW;
        pc.height = kH;
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0u, sizeof(PushData), &pc);
        vkCmdDraw(cmd, 3u, 1u, 0u, 0u);
        vkCmdEndRenderPass(cmd);

        VkBufferImageCopy region{};
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.layerCount = 1u;
        region.imageExtent = { kW, kOutH, 1u };
        vkCmdCopyImageToBuffer(cmd, result_tex->GetImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               readback, 1u, &region);
        ok = ok && Check(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
        if (ok)
        {
            VkSubmitInfo si{};
            si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si.commandBufferCount = 1u;
            si.pCommandBuffers = &cmd;
            ok = Check(vkQueueSubmit(queue, 1u, &si, fence), "vkQueueSubmit") && ok;
            if (ok)
                ok = Check(vkWaitForFences(dev, 1u, &fence, VK_TRUE, 1000000000ull), "vkWaitForFences") && ok;
        }
    }

    uint32_t tappedOwnSkips = 0u;
    uint32_t naiveDifferences = 0u;
    if (ok)
    {
        const float *gpu = static_cast<const float *>(mapped);
        uint32_t mismatches = 0u;
        // Compare per row against CPU reference.
        const uint64_t per_row_receiver[kRows] = { kOwnerA, kOwnerB, kOwnerC, kOwnerB, kOwnerA, 0u };
        const uint32_t per_row_mode[kRows] = { 0u, 0u, 0u, 2u, 1u, 0u };
        const float ref_depth = 0.58f;
        const float texel = 1.0f / static_cast<float>(kW);
        for (uint32_t row = 0u; row < kRows; ++row)
        {
            const uint64_t receiver = per_row_receiver[row];
            const uint32_t mode = per_row_mode[row];
            for (uint32_t y = 0u; y < kH; ++y)
            {
                for (uint32_t x = 0u; x < kW; ++x)
                {
                    const float phase = (mode == 0u) ? 0.0f : PoissonPhase(static_cast<float>(x), static_cast<float>(y));
                    const float c = std::cos(phase);
                    const float s = std::sin(phase);
                    const float uvx = (static_cast<float>(x) + 0.5f) / static_cast<float>(kW);
                    const float uvy = (static_cast<float>(y) + 0.5f) / static_cast<float>(kH);
                    uint32_t lit = 0u;
                    uint32_t naive = 0u;
                    for (uint32_t i = 0u; i < kTaps; ++i)
                    {
                        const float px = kPoissonDisk[i][0] * c - kPoissonDisk[i][1] * s;
                        const float py = kPoissonDisk[i][0] * s + kPoissonDisk[i][1] * c;
                        float tx = uvx + px * texel * 1.5f;
                        float ty = uvy + py * texel * 1.5f;
                        if (mode == 2u)
                        {
                            tx = Fract(tx);
                            ty = Fract(ty);
                        }
                        else
                        {
                            tx = tx < 0.0f ? 0.0f : (tx > 1.0f ? 1.0f : tx);
                            ty = ty < 0.0f ? 0.0f : (ty > 1.0f ? 1.0f : ty);
                        }
                        int ix = static_cast<int>(std::floor(tx * static_cast<float>(kW)));
                        int iy = static_cast<int>(std::floor(ty * static_cast<float>(kH)));
                        ix = ix < 0 ? 0 : (ix >= static_cast<int>(kW) ? static_cast<int>(kW) - 1 : ix);
                        iy = iy < 0 ? 0 : (iy >= static_cast<int>(kH) ? static_cast<int>(kH) - 1 : iy);
                        const LayerData &lp = layers[static_cast<int>(iy * kW + ix)];
                        float resolved = 0.0f;
                        int status = 0;
                        const bool ne = lp.d1 == 0.0f && lp.o1 == 0u;
                        const bool se = lp.d2 == 0.0f && lp.o2 == 0u;
                        if (ne)
                            status = 0;
                        else if (receiver == 0u || lp.o1 != receiver)
                        {
                            resolved = lp.d1;
                            status = 1;
                        }
                        else if (!se)
                        {
                            resolved = lp.d2;
                            status = 1;
                        }
                        if (!(status == 1 && resolved > ref_depth))
                            ++lit;
                        if (!(lp.d1 > ref_depth))
                            ++naive;
                        if (receiver != 0u && lp.d1 > 0.0f && lp.o1 == receiver)
                            ++tappedOwnSkips;
                    }
                    if (naive != lit)
                        ++naiveDifferences;
                    const float expected = static_cast<float>(lit) / static_cast<float>(kTaps);
                    const uint32_t out_index = (row * kH + y) * kW + x;
                    const float gpu_unshadowed = gpu[out_index * 4u + 0u];
                    const float gpu_status = gpu[out_index * 4u + 1u];
                    if (std::fabs(gpu_unshadowed - expected) > 1.0e-4f || gpu_status != 1.0f)
                    {
                        if (mismatches < 8u)
                            GLogError("[CardShadowGpuPcf] mismatch row=%u px=(%u,%u) gpu=(%f,%f) cpu=%f lit=%u",
                                      row, x, y, gpu_unshadowed, gpu_status, expected, lit);
                        ++mismatches;
                    }
                }
            }
        }
        if (mismatches)
            ok = false;
        else
            GLogInfo("[CardShadowGpuPcf] %u pixels matched CPU per-tap reference across %u receivers/modes",
                     kW * kOutH, kRows);
        if (tappedOwnSkips == 0u || naiveDifferences == 0u)
        {
            GLogError("[CardShadowGpuPcf] owner exclusion had no observable effect (skips=%u diffs=%u)",
                      tappedOwnSkips, naiveDifferences);
            ok = false;
        }
        else
            GLogInfo("[CardShadowGpuPcf] own-skip taps=%u, pixels differing from single-layer naive=%u",
                     tappedOwnSkips, naiveDifferences);
    }

    if (dev != VK_NULL_HANDLE)
        vkDeviceWaitIdle(dev);
    if (pipe) vkDestroyPipeline(dev, pipe, nullptr);
    if (layout) vkDestroyPipelineLayout(dev, layout, nullptr);
    if (fb) vkDestroyFramebuffer(dev, fb, nullptr);
    if (pass) vkDestroyRenderPass(dev, pass, nullptr);
    if (vs) vkDestroyShaderModule(dev, vs, nullptr);
    if (fs) vkDestroyShaderModule(dev, fs, nullptr);
    if (fence) vkDestroyFence(dev, fence, nullptr);
    if (pool) vkDestroyCommandPool(dev, pool, nullptr);
    if (readback) vkDestroyBuffer(dev, readback, nullptr);
    if (readback_mem) vkFreeMemory(dev, readback_mem, nullptr);

    ok = app.Close().IsTerminalSuccess() && ok;
    GLogInfo(u8"[CardShadowGpuPcf] %s", ok ? u8"PASSED" : u8"FAILED");
    return ok ? 0 : 1;
}
