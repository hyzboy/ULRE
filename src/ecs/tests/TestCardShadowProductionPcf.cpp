// P2B: real GPU execution of production shadow_pcf.glsl::GetShadowFactor.
// Synthetic valid textures feed legacy, full partition, secondary-layer,
// malformed-texel, partial-handle and equal-depth cases through EvalCascadePCF.
#include <hgl/app/AppFramework.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/ubo/ShadowInfo.h>
#include <hgl/scene/ubo/WorldAddresses.h>
#include <hgl/mtl/ShaderBufferSources.h>
#include <hgl/graph/CameraInfo.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/VKBindlessTextureManager.h>
#include <hgl/render/vulkan/VKTexture.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/Format.h>
#include <hgl/ShaderCompilerAPI.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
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
    constexpr uint32_t kRows = 7u;
    constexpr float kDarkness = 0.12f;
    constexpr uint64_t kOwnerA = 0x8000002A00000005ull;
    constexpr uint64_t kOwnerB = 0x4000000000000007ull;
    constexpr uint64_t kOwnerC = 0xC000000000000123ull;

    bool Check(VkResult r, const char *what)
    {
        if (r == VK_SUCCESS)
            return true;
        GLogError("[CardShadowProductionPcf] %s failed VkResult=%d", what, static_cast<int>(r));
        return false;
    }

    bool Check(bool ok, const char *what)
    {
        if (!ok)
            GLogError("[CardShadowProductionPcf] %s", what);
        return ok;
    }

    void PackOwner(uint64_t owner, float out[4])
    {
        const uint32_t lo = static_cast<uint32_t>(owner & 0xFFFFFFFFu);
        const uint32_t hi = static_cast<uint32_t>(owner >> 32u);
        out[0] = static_cast<float>(lo & 0xFFFFu);
        out[1] = static_cast<float>((lo >> 16u) & 0xFFFFu);
        out[2] = static_cast<float>(hi & 0xFFFFu);
        out[3] = static_cast<float>((hi >> 16u) & 0xFFFFu);
    }

    uint32_t HeapType(const VkPhysicalDeviceMemoryProperties &mp, uint32_t bits, VkMemoryPropertyFlags props)
    {
        for (uint32_t i = 0u; i < mp.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props)
                return i;
        return UINT32_MAX;
    }

    struct HostBuffer
    {
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        void *mapped = nullptr;
        uint64_t address = 0u;
        VkDeviceSize size = 0u;
    };

    bool CreateBdaBuffer(VkDevice dev, const VkPhysicalDeviceMemoryProperties &mp,
                         VkDeviceSize size, HostBuffer &out, VkDeviceSize address_align = 16u)
    {
        const VkDeviceSize alloc = size + address_align;
        VkBufferCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        ci.size = alloc;
        ci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (!Check(vkCreateBuffer(dev, &ci, nullptr, &out.buf), "vkCreateBuffer"))
            return false;
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(dev, out.buf, &req);
        const uint32_t type = HeapType(mp, req.memoryTypeBits,
                                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                     | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (type == UINT32_MAX)
            return false;
        VkMemoryAllocateFlagsInfo flags{};
        flags.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
        flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.pNext = &flags;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = type;
        if (!Check(vkAllocateMemory(dev, &ai, nullptr, &out.mem), "vkAllocateMemory"))
            return false;
        if (!Check(vkBindBufferMemory(dev, out.buf, out.mem, 0u), "vkBindBufferMemory"))
            return false;
        void *base = nullptr;
        if (!Check(vkMapMemory(dev, out.mem, 0u, VK_WHOLE_SIZE, 0u, &base), "vkMapMemory"))
            return false;
        VkBufferDeviceAddressInfo bda{};
        bda.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        bda.buffer = out.buf;
        const VkDeviceAddress raw = vkGetBufferDeviceAddress(dev, &bda);
        const VkDeviceAddress aligned = (raw + address_align - 1u) & ~(address_align - 1u);
        out.address = static_cast<uint64_t>(aligned);
        out.mapped = static_cast<uint8_t *>(base) + (aligned - raw);
        out.size = size;
        return true;
    }

    bool CreateReadbackBuffer(VkDevice dev, const VkPhysicalDeviceMemoryProperties &mp,
                              VkDeviceSize size, VkBuffer &buf, VkDeviceMemory &mem, void **out_map)
    {
        VkBufferCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        ci.size = size;
        ci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (!Check(vkCreateBuffer(dev, &ci, nullptr, &buf), "vkCreateBuffer(readback)"))
            return false;
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(dev, buf, &req);
        const uint32_t type = HeapType(mp, req.memoryTypeBits,
                                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                     | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (type == UINT32_MAX)
            return false;
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = type;
        if (!Check(vkAllocateMemory(dev, &ai, nullptr, &mem), "vkAllocateMemory(readback)"))
            return false;
        if (!Check(vkBindBufferMemory(dev, buf, mem, 0u), "vkBindBufferMemory(readback)"))
            return false;
        return Check(vkMapMemory(dev, mem, 0u, size, 0u, out_map), "vkMapMemory(readback)");
    }

    void DestroyHostBuffer(VkDevice dev, HostBuffer &b)
    {
        if (b.buf) vkDestroyBuffer(dev, b.buf, nullptr);
        if (b.mem) vkFreeMemory(dev, b.mem, nullptr);
        b = {};
    }

    bool CompileModule(VkDevice dev, VkShaderStageFlagBits stage, const char *src, VkShaderModule &out)
    {
        AnsiString diag;
        ::hgl::render::SPVData *spv = ::hgl::render::CompileShader(static_cast<uint32_t>(stage), src, &diag);
        if (!spv || !spv->result || !spv->spv_data || spv->spv_length == 0u)
        {
            GLogError("[CardShadowProductionPcf] GLSL compile failed: %s", diag.c_str());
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

    struct PassConfig
    {
        uint32_t ordinary_depth = 0u;
        uint32_t card_depth1 = 0u;
        uint32_t card_owner1 = 0u;
        uint32_t card_depth2 = 0u;
        uint32_t card_owner2 = 0u;
        const char *name = "";
    };

    const char *kVs = R"GLSL(
#version 450
void main()
{
    vec2 p = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)GLSL";

    const char *kFs = R"GLSL(
#version 450
#include "domain/root_bindings.glsl"
#include "contract/sampler_presets.glsl"
#include "module/descriptor/ubo/scene_ubo.glsl"
#include "module/provider/shadow/shadow_pcf.glsl"
layout(location=0) out vec4 outColor;
void main()
{
    SurfaceInput si;
    si.worldPos = vec3(0.0, 0.0, 0.8);
    si.worldNormal = vec3(0.0, 0.0, 0.0);
    si.uv0 = vec2(0.0);
    si.uv1 = vec2(0.0);
    si.vertexColor = vec4(1.0);
    si.viewDir = vec3(0.0, 0.0, 1.0);
    si.screenPos = gl_FragCoord.xy;
    si.luminance = 1.0;
    si.styleID = 0u;
    const uint row = min(uint(gl_FragCoord.y), 6u);
    outColor = vec4(GetShadowFactor(si, row), 0.0, 0.0, 1.0);
}
)GLSL";
}

int main()
{
    logger::InitLogger(OS_TEXT("TestCardShadowProductionPcf"));
    AppFramework app(OS_TEXT("TestCardShadowProductionPcf"));
    if (!app.Init(128, 128))
    {
        GLogWarning("[CardShadowProductionPcf] no Vulkan device or window; skipping");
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
    ok = Check(tm && bindless && device && dev && queue, "graphics context unavailable") && ok;

    VkPhysicalDeviceMemoryProperties mp{};
    if (ok)
        vkGetPhysicalDeviceMemoryProperties(device->GetPhyDevice()->GetVulkanDevice(), &mp);

    auto make_array = [&](const AnsiString &name, VkFormat fmt, const ValueArray<float> &values,
                          uint32_t components) -> uint32_t
    {
        ::hgl::render::vulkan::Texture2DArray *tex = tm->CreateTexture2DArray(name, kW, kH, 1u, fmt, 1u);
        if (!tex)
            return 0u;
        const VkDeviceSize bytes = VkDeviceSize(values.GetCount()) * sizeof(float);
        ::hgl::render::vulkan::Buffer *upload = device->CreateSSBO(name + ".Upload", bytes,
                                                const_cast<float *>(values.GetData()),
                                                ::hgl::render::vulkan::BufferAllocPolicy::Auto,
                                                ::hgl::render::vulkan::SharingMode::Exclusive,
                                                ::hgl::render::vulkan::BufferUpdateClass::Default);
        if (!upload)
            return 0u;
        RectScope2ui scope;
        scope.Width = kW;
        scope.Height = kH;
        const bool uploaded = tm->ChangeTexture2DArray(tex, upload, scope, 0u, 1u);
        ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(upload);
        if (!uploaded)
            return 0u;
        tex->SetImageLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        (void)components;
        return bindless->RegisterTexture(tex);
    };

    ValueArray<float> depth_zero, depth_nine, depth_eight, depth_five, depth_four, depth_085;
    ValueArray<float> owner_a, owner_b, owner_zero;
    depth_zero.Reserve(kW * kH); depth_nine.Reserve(kW * kH);
    depth_eight.Reserve(kW * kH); depth_five.Reserve(kW * kH);
    depth_four.Reserve(kW * kH); depth_085.Reserve(kW * kH);
    owner_a.Reserve(kW * kH * 4u); owner_b.Reserve(kW * kH * 4u); owner_zero.Reserve(kW * kH * 4u);
    float pa[4], pb[4];
    PackOwner(kOwnerA, pa);
    PackOwner(kOwnerB, pb);
    for (uint32_t i = 0u; i < kW * kH; ++i)
    {
        depth_zero.Add(0.0f);
        depth_nine.Add(0.9f);
        depth_eight.Add(0.8f);
        depth_five.Add(0.5f);
        depth_four.Add(0.4f);
        depth_085.Add(0.85f);
        for (int c = 0; c < 4; ++c)
        {
            owner_a.Add(pa[c]);
            owner_b.Add(pb[c]);
            owner_zero.Add(0.0f);
        }
    }

    uint32_t h_ord_zero = 0u, h_ord_nine = 0u;
    uint32_t h_d1_09 = 0u, h_d2_04 = 0u, h_d2_085 = 0u, h_d1_08 = 0u, h_d_malformed = 0u;
    uint32_t h_owner_a = 0u, h_owner_b = 0u, h_owner_zero = 0u;
    if (ok)
    {
        h_ord_zero = make_array("ProdOrdZero", PF_D32F, depth_zero, 1u);
        h_ord_nine = make_array("ProdOrdNine", PF_D32F, depth_nine, 1u);
        h_d1_09 = make_array("ProdCardD109", PF_R32F, depth_nine, 1u);
        h_d2_04 = make_array("ProdCardD204", PF_R32F, depth_four, 1u);
        h_d2_085 = make_array("ProdCardD2085", PF_R32F, depth_085, 1u);
        h_d1_08 = make_array("ProdCardD108", PF_R32F, depth_eight, 1u);
        h_d_malformed = make_array("ProdCardDMalformed", PF_R32F, depth_five, 1u);
        h_owner_a = make_array("ProdOwnerA", PF_RGBA32F, owner_a, 4u);
        h_owner_b = make_array("ProdOwnerB", PF_RGBA32F, owner_b, 4u);
        h_owner_zero = make_array("ProdOwnerZero", PF_RGBA32F, owner_zero, 4u);
        ok = Check(h_ord_zero && h_ord_nine && h_d1_09 && h_d2_04 && h_d2_085
                && h_d1_08 && h_d_malformed && h_owner_a && h_owner_b && h_owner_zero,
                   "probe texture creation/upload failed") && ok;
    }

    struct MaterialRows
    {
        ::hgl::mtl::MaterialInstanceAddresses rows[kRows];
    };
    MaterialRows material{};
    const uint64_t receivers[kRows] = { kOwnerA, kOwnerA, kOwnerB, 0u, kOwnerC, kOwnerA, kOwnerA };
    const uint32_t flags[kRows] = {
        ::hgl::mtl::kMaterialShadowFlagExcludeSelf,
        0u,
        ::hgl::mtl::kMaterialShadowFlagExcludeSelf,
        ::hgl::mtl::kMaterialShadowFlagExcludeSelf,
        ::hgl::mtl::kMaterialShadowFlagExcludeSelf,
        ::hgl::mtl::kMaterialShadowFlagExcludeSelf | ::hgl::mtl::kMaterialShadowFlagNoReceive,
        ::hgl::mtl::kMaterialShadowFlagExcludeSelf
    };
    for (uint32_t r = 0u; r < kRows; ++r)
    {
        material.rows[r].shadow_flags = flags[r];
        material.rows[r].shadow_bias_multiplier = 1.0f;
        material.rows[r].shadow_owner_lo = static_cast<uint32_t>(receivers[r] & 0xFFFFFFFFu);
        material.rows[r].shadow_owner_hi = static_cast<uint32_t>(receivers[r] >> 32u);
    }

    HostBuffer world_buf, shadow_buf, camera_buf, rows_buf;
    if (ok)
    {
        ok = Check(CreateBdaBuffer(dev, mp, sizeof(scene::WorldAddresses), world_buf, 16u), "world buffer") && ok;
        ok = Check(CreateBdaBuffer(dev, mp, sizeof(scene::ShadowInfo), shadow_buf, 16u), "shadow buffer") && ok;
        ok = Check(CreateBdaBuffer(dev, mp, sizeof(::hgl::graph::CameraInfo), camera_buf, 64u), "camera buffer") && ok;
        ok = Check(CreateBdaBuffer(dev, mp, sizeof(MaterialRows), rows_buf, 8u), "rows buffer") && ok;
    }
    if (ok)
    {
        memset(camera_buf.mapped, 0, sizeof(::hgl::graph::CameraInfo));
        ::hgl::graph::CameraInfo *cam = static_cast<::hgl::graph::CameraInfo *>(camera_buf.mapped);
        cam->camera_world_pos = math::Vector3f(0.0f, 0.0f, 0.0f);
        cam->view_line = math::Vector3f(0.0f, 0.0f, 1.0f);
        memcpy(rows_buf.mapped, &material, sizeof(material));
    }

    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    VkRenderPass pass = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkBuffer readback = VK_NULL_HANDLE;
    VkDeviceMemory readback_mem = VK_NULL_HANDLE;
    void *mapped = nullptr;
    if (ok)
    {
        ok = Check(CompileModule(dev, VK_SHADER_STAGE_VERTEX_BIT, kVs, vs), "vertex shader") && ok;
        ok = Check(CompileModule(dev, VK_SHADER_STAGE_FRAGMENT_BIT, kFs, fs), "production pcf shader") && ok;
    }
    if (ok)
    {
        VkAttachmentDescription att{};
        att.format = PF_RGBA32F;
        att.samples = VK_SAMPLE_COUNT_1_BIT;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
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
        VkPushConstantRange range{ VK_SHADER_STAGE_FRAGMENT_BIT, 0u, sizeof(::hgl::mtl::RootAddresses) };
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
        VkViewport viewport{ 0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kRows), 0.0f, 1.0f };
        VkRect2D scissor{ { 0, 0 }, { kW, kRows } };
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
        cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
                           | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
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
        ok = ok && Check(CreateReadbackBuffer(dev, mp, VkDeviceSize(kW) * kRows * 16u,
                                              readback, readback_mem, &mapped), "readback buffer") && ok;
    }

    ::hgl::render::vulkan::Texture2D *result_tex = nullptr;
    VkFramebuffer fb = VK_NULL_HANDLE;
    if (ok)
    {
        ::hgl::render::vulkan::TextureCreateInfo *tci = new ::hgl::render::vulkan::TextureCreateInfo(PF_RGBA32F);
        tci->extent = { kW, kRows, 1u };
        tci->usage = VkImageUsageFlags(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        tci->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        tci->tiling = ::hgl::render::vulkan::ImageTiling::Optimal;
        tci->image_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        tci->origin_mipmaps = 1u;
        tci->target_mipmaps = 1u;
        result_tex = tm->CreateTexture2D(tci);
        ok = Check(result_tex != nullptr, "result texture creation") && ok;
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
        fci.height = kRows;
        fci.layers = 1u;
        ok = Check(vkCreateFramebuffer(dev, &fci, nullptr, &fb), "vkCreateFramebuffer") && ok;
    }

    constexpr uint32_t kPassCount = 7u;
    PassConfig passes[kPassCount]{};
    // Expected lit flags: true = lit (factor 1.0), false = occluded (factor darkness).
    bool expected_lit[kPassCount][kRows]{};
    if (ok)
    {
        passes[0] = { h_ord_nine, 0, 0, 0, 0, "legacy-occluded" };
        for (uint32_t r = 0u; r < kRows; ++r) expected_lit[0][r] = (r == 5u);

        passes[1] = { h_ord_zero, h_d1_09, h_owner_a, h_d2_04, h_owner_b, "partition-own-skip" };
        const bool e1[kRows] = { true, false, false, false, false, true, true };
        memcpy(expected_lit[1], e1, sizeof(e1));

        passes[2] = { h_ord_zero, h_d1_09, h_owner_a, h_d2_085, h_owner_b, "partition-secondary" };
        const bool e2[kRows] = { false, false, false, false, false, true, false };
        memcpy(expected_lit[2], e2, sizeof(e2));

        passes[3] = { h_ord_zero, h_d_malformed, h_owner_zero, h_d2_04, h_owner_zero, "partition-malformed" };
        const bool e3[kRows] = { false, false, false, false, false, true, false };
        memcpy(expected_lit[3], e3, sizeof(e3));

        passes[4] = { h_ord_zero, h_d1_09, h_owner_a, 0u, h_owner_b, "partition-partial" };
        const bool e4[kRows] = { false, false, false, false, false, true, false };
        memcpy(expected_lit[4], e4, sizeof(e4));

        passes[5] = { h_ord_zero, h_d1_08, h_owner_a, h_d2_04, h_owner_b, "partition-equal-depth" };
        const bool e5[kRows] = { true, true, true, true, true, true, true };
        memcpy(expected_lit[5], e5, sizeof(e5));

        passes[6] = { h_ord_zero, 0, 0, 0, 0, "legacy-lit" };
        const bool e6[kRows] = { true, true, true, true, true, true, true };
        memcpy(expected_lit[6], e6, sizeof(e6));
    }

    for (uint32_t p = 0u; ok && p < kPassCount; ++p)
    {
        scene::ShadowInfo info{};
        info.shadow_tex.x = passes[p].ordinary_depth;
        info.csm_params.x = 1u;
        auto &c0 = info.cascades[0];
        c0.shadow_vp = math::Matrix4f(1.0f);
        c0.shadow_params = math::Vector4f(0.0f, 1.5f, kDarkness, 0.0f);
        c0.shadow_map_size = math::Vector2f(static_cast<float>(kW), static_cast<float>(kH));
        c0.inv_shadow_map_size = math::Vector2f(1.0f / static_cast<float>(kW),
                                                1.0f / static_cast<float>(kH));
        c0.shadow_tex = math::Vector4u(passes[p].ordinary_depth, 0u, 0u, 0u);
        c0.cascade_params = math::Vector4f(0.0f, 100.0f, 0.0f, 0.0f);
        c0.cache_offset = math::Vector4u(0u);
        c0.card_depth_tex = math::Vector4u(passes[p].card_depth1, passes[p].card_depth2, 0u, 0u);
        c0.card_owner_tex = math::Vector4u(passes[p].card_owner1, passes[p].card_owner2, 0u, 0u);
        memcpy(shadow_buf.mapped, &info, sizeof(info));

        scene::WorldAddresses world{};
        world.addr_camera_info = camera_buf.address;
        world.addr_shadow = shadow_buf.address;
        memcpy(world_buf.mapped, &world, sizeof(world));

        ::hgl::mtl::RootAddresses root{};
        root.addr_world_addresses = world_buf.address;
        root.addr_mtl_data_addrs = rows_buf.address;
        root.camera_row = 0u;

        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        ok = ok && Check(vkBeginCommandBuffer(cmd, &bi), "vkBeginCommandBuffer");
        VkClearValue clear{};
        clear.color.float32[3] = 1.0f;
        VkRenderPassBeginInfo rbi{};
        rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rbi.renderPass = pass;
        rbi.framebuffer = fb;
        rbi.renderArea = { { 0, 0 }, { kW, kRows } };
        rbi.clearValueCount = 1u;
        rbi.pClearValues = &clear;
        vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        bindless->BindToCmd(cmd, layout, 0u, VK_PIPELINE_BIND_POINT_GRAPHICS);
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0u, sizeof(root), &root);
        vkCmdDraw(cmd, 3u, 1u, 0u, 0u);
        vkCmdEndRenderPass(cmd);

        VkBufferImageCopy region{};
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.layerCount = 1u;
        region.imageExtent = { kW, kRows, 1u };
        vkCmdCopyImageToBuffer(cmd, result_tex->GetImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               readback, 1u, &region);
        ok = ok && Check(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
        if (ok)
        {
            VkSubmitInfo si{};
            si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si.commandBufferCount = 1u;
            si.pCommandBuffers = &cmd;
            if (p > 0u)
                ok = ok && Check(vkResetFences(dev, 1u, &fence), "vkResetFences");
            ok = ok && Check(vkQueueSubmit(queue, 1u, &si, fence), "vkQueueSubmit");
            if (ok)
                ok = ok && Check(vkWaitForFences(dev, 1u, &fence, VK_TRUE, 1000000000ull), "vkWaitForFences");
            if (ok)
                ok = ok && Check(vkResetCommandBuffer(cmd, 0u), "vkResetCommandBuffer");
        }
        if (!ok)
            break;

        const float *gpu = static_cast<const float *>(mapped);
        uint32_t mismatches = 0u;
        for (uint32_t y = 0u; y < kRows; ++y)
        {
            const float expected = expected_lit[p][y] ? 1.0f
                                                      : kDarkness + (1.0f - kDarkness) * 0.0f;
            const float actual = gpu[y * kW * 4u];
            if (std::fabs(actual - expected) > 1.0e-3f)
            {
                if (mismatches < 8u)
                    GLogError("[CardShadowProductionPcf] %s row=%u actual=%f expected=%f",
                              passes[p].name, y, actual, expected);
                ++mismatches;
            }
        }
        if (mismatches)
            ok = false;
        else
            GLogInfo("[CardShadowProductionPcf] %s: %u rows matched", passes[p].name, kRows);
    }

    if (dev != VK_NULL_HANDLE)
        vkDeviceWaitIdle(dev);
    if (fence) vkDestroyFence(dev, fence, nullptr);
    if (pool) vkDestroyCommandPool(dev, pool, nullptr);
    if (readback) vkDestroyBuffer(dev, readback, nullptr);
    if (readback_mem) vkFreeMemory(dev, readback_mem, nullptr);
    if (fb) vkDestroyFramebuffer(dev, fb, nullptr);
    if (pipe) vkDestroyPipeline(dev, pipe, nullptr);
    if (layout) vkDestroyPipelineLayout(dev, layout, nullptr);
    if (pass) vkDestroyRenderPass(dev, pass, nullptr);
    if (vs) vkDestroyShaderModule(dev, vs, nullptr);
    if (fs) vkDestroyShaderModule(dev, fs, nullptr);
    DestroyHostBuffer(dev, world_buf);
    DestroyHostBuffer(dev, shadow_buf);
    DestroyHostBuffer(dev, camera_buf);
    DestroyHostBuffer(dev, rows_buf);
    ok = app.Close().IsTerminalSuccess() && ok;
    GLogInfo(u8"[CardShadowProductionPcf] %s", ok ? u8"PASSED" : u8"FAILED");
    return ok ? 0 : 1;
}
