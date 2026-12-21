// E1 minimal real-raster two-layer owner prototype.
// Pass 1 rasterizes D32F + R32G32B32A32_UINT (nearest depth + owner).
// Pass 2 rasterizes the nearest depth whose owner differs from pass 1's owner,
// reading pass 1's owner image as a storage image. Results are compared with a
// CPU linear reference, including per-tap PCF owner selection.
#include <hgl/app/AppFramework.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/PhysicalDevice.h>
#include <hgl/ShaderCompilerAPI.h>
#include <hgl/type/ValueArray.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/time/Time.h>
#include <vulkan/vulkan.h>
#include <cmath>
#include <cstring>
#include <cstdint>
#include <cstddef>

using namespace hgl;
using namespace hgl::app;

namespace
{
    constexpr uint32_t kW = 64u;
    constexpr uint32_t kH = 64u;
    constexpr VkFormat kOwnerFormat = VK_FORMAT_R32G32B32A32_UINT;
    constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;

    struct CasterVertex
    {
        float x, y, depth, alpha;
        uint32_t owner_lo, owner_hi;
    };
    static_assert(sizeof(CasterVertex) == 24u);

    struct Caster
    {
        uint32_t x0, y0, x1, y1;
        float depth;
        float alpha;
        uint64_t owner;
    };

    struct RefPixel
    {
        uint64_t owner1 = 0u;
        float depth1 = 0.0f;
        uint64_t owner2 = 0u;
        float depth2 = 0.0f;
    };

    struct RawProbe
    {
        VkDevice dev = VK_NULL_HANDLE;
        VkPhysicalDevice phys = VK_NULL_HANDLE;
        VkQueue queue = VK_NULL_HANDLE;
        uint32_t family = 0u;

        VkCommandPool cmd_pool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;

        VkImage color1_img = VK_NULL_HANDLE;
        VkDeviceMemory color1_mem = VK_NULL_HANDLE;
        VkImageView color1_view = VK_NULL_HANDLE;
        VkImage depth1_img = VK_NULL_HANDLE;
        VkDeviceMemory depth1_mem = VK_NULL_HANDLE;
        VkImageView depth1_view = VK_NULL_HANDLE;

        VkImage color2_img = VK_NULL_HANDLE;
        VkDeviceMemory color2_mem = VK_NULL_HANDLE;
        VkImageView color2_view = VK_NULL_HANDLE;
        VkImage depth2_img = VK_NULL_HANDLE;
        VkDeviceMemory depth2_mem = VK_NULL_HANDLE;
        VkImageView depth2_view = VK_NULL_HANDLE;

        VkRenderPass pass1 = VK_NULL_HANDLE;
        VkRenderPass pass2 = VK_NULL_HANDLE;
        VkFramebuffer fb1 = VK_NULL_HANDLE;
        VkFramebuffer fb2 = VK_NULL_HANDLE;

        VkShaderModule vs = VK_NULL_HANDLE;
        VkShaderModule fs1 = VK_NULL_HANDLE;
        VkShaderModule fs2 = VK_NULL_HANDLE;
        VkPipelineLayout layout1 = VK_NULL_HANDLE;
        VkPipelineLayout layout2 = VK_NULL_HANDLE;
        VkPipeline pipe1 = VK_NULL_HANDLE;
        VkPipeline pipe2 = VK_NULL_HANDLE;

        VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
        VkDescriptorPool dpool = VK_NULL_HANDLE;
        VkDescriptorSet dset = VK_NULL_HANDLE;

        VkBuffer vbuf = VK_NULL_HANDLE;
        VkDeviceMemory vbuf_mem = VK_NULL_HANDLE;
        VkBuffer rbuf_c1 = VK_NULL_HANDLE;
        VkDeviceMemory rbuf_c1_mem = VK_NULL_HANDLE;
        VkBuffer rbuf_d1 = VK_NULL_HANDLE;
        VkDeviceMemory rbuf_d1_mem = VK_NULL_HANDLE;
        VkBuffer rbuf_c2 = VK_NULL_HANDLE;
        VkDeviceMemory rbuf_c2_mem = VK_NULL_HANDLE;
        VkBuffer rbuf_d2 = VK_NULL_HANDLE;
        VkDeviceMemory rbuf_d2_mem = VK_NULL_HANDLE;

        void *map_c1 = nullptr;
        void *map_d1 = nullptr;
        void *map_c2 = nullptr;
        void *map_d2 = nullptr;

        void DestroyBuffer(VkBuffer &b, VkDeviceMemory &m)
        {
            if (b != VK_NULL_HANDLE) { vkDestroyBuffer(dev, b, nullptr); b = VK_NULL_HANDLE; }
            if (m != VK_NULL_HANDLE) { vkFreeMemory(dev, m, nullptr); m = VK_NULL_HANDLE; }
        }
        void DestroyImage(VkImage &img, VkDeviceMemory &mem, VkImageView &view)
        {
            if (view != VK_NULL_HANDLE) { vkDestroyImageView(dev, view, nullptr); view = VK_NULL_HANDLE; }
            if (img != VK_NULL_HANDLE) { vkDestroyImage(dev, img, nullptr); img = VK_NULL_HANDLE; }
            if (mem != VK_NULL_HANDLE) { vkFreeMemory(dev, mem, nullptr); mem = VK_NULL_HANDLE; }
        }
        void Cleanup()
        {
            if (dev != VK_NULL_HANDLE)
            {
                vkDeviceWaitIdle(dev);
                if (dpool) vkDestroyDescriptorPool(dev, dpool, nullptr);
                if (dset) dset = VK_NULL_HANDLE;
                if (dsl) vkDestroyDescriptorSetLayout(dev, dsl, nullptr);
                if (pipe1) vkDestroyPipeline(dev, pipe1, nullptr);
                if (pipe2) vkDestroyPipeline(dev, pipe2, nullptr);
                if (layout1) vkDestroyPipelineLayout(dev, layout1, nullptr);
                if (layout2) vkDestroyPipelineLayout(dev, layout2, nullptr);
                if (vs) vkDestroyShaderModule(dev, vs, nullptr);
                if (fs1) vkDestroyShaderModule(dev, fs1, nullptr);
                if (fs2) vkDestroyShaderModule(dev, fs2, nullptr);
                if (fb1) vkDestroyFramebuffer(dev, fb1, nullptr);
                if (fb2) vkDestroyFramebuffer(dev, fb2, nullptr);
                if (pass1) vkDestroyRenderPass(dev, pass1, nullptr);
                if (pass2) vkDestroyRenderPass(dev, pass2, nullptr);
                DestroyImage(color1_img, color1_mem, color1_view);
                DestroyImage(color2_img, color2_mem, color2_view);
                DestroyImage(depth1_img, depth1_mem, depth1_view);
                DestroyImage(depth2_img, depth2_mem, depth2_view);
                DestroyBuffer(vbuf, vbuf_mem);
                DestroyBuffer(rbuf_c1, rbuf_c1_mem);
                DestroyBuffer(rbuf_d1, rbuf_d1_mem);
                DestroyBuffer(rbuf_c2, rbuf_c2_mem);
                DestroyBuffer(rbuf_d2, rbuf_d2_mem);
                if (fence) vkDestroyFence(dev, fence, nullptr);
                if (cmd_pool) vkDestroyCommandPool(dev, cmd_pool, nullptr);
            }
        }
    };

    bool Check(VkResult r, const char *what)
    {
        if (r != VK_SUCCESS)
        {
            GLogError("[CardShadowRasterGPU] %s failed (VkResult=%d)", what, static_cast<int>(r));
            return false;
        }
        return true;
    }

    uint32_t FindMemoryType(const VkPhysicalDeviceMemoryProperties &mp, uint32_t bits, VkMemoryPropertyFlags props)
    {
        for (uint32_t i = 0u; i < mp.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props)
                return i;
        return UINT32_MAX;
    }

    // Helper impl uses cached memory properties.
    VkPhysicalDeviceMemoryProperties g_mp{};
    uint32_t g_graphics_family = 0u;

    bool CreateImageImpl(RawProbe &p, uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage,
                         VkImageAspectFlags aspect, VkImage &img, VkDeviceMemory &mem, VkImageView &view)
    {
        VkImageCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = fmt;
        ci.extent = { w, h, 1u };
        ci.mipLevels = 1u;
        ci.arrayLayers = 1u;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = usage;
        ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (!Check(vkCreateImage(p.dev, &ci, nullptr, &img), "vkCreateImage")) return false;

        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(p.dev, img, &req);
        uint32_t type = FindMemoryType(g_mp, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type == UINT32_MAX)
            type = FindMemoryType(g_mp, req.memoryTypeBits, 0u);
        if (type == UINT32_MAX) return false;

        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = type;
        if (!Check(vkAllocateMemory(p.dev, &ai, nullptr, &mem), "vkAllocateMemory(image)")) return false;
        if (!Check(vkBindImageMemory(p.dev, img, mem, 0u), "vkBindImageMemory")) return false;

        VkImageViewCreateInfo vi{};
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = img;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = fmt;
        vi.subresourceRange.aspectMask = aspect;
        vi.subresourceRange.baseMipLevel = 0u;
        vi.subresourceRange.levelCount = 1u;
        vi.subresourceRange.baseArrayLayer = 0u;
        vi.subresourceRange.layerCount = 1u;
        return Check(vkCreateImageView(p.dev, &vi, nullptr, &view), "vkCreateImageView");
    }

    bool CreateHostBuffer(RawProbe &p, VkDeviceSize size, VkBufferUsageFlags usage,
                          VkBuffer &buf, VkDeviceMemory &mem, void **mapped)
    {
        VkBufferCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        ci.size = size;
        ci.usage = usage;
        ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (!Check(vkCreateBuffer(p.dev, &ci, nullptr, &buf), "vkCreateBuffer")) return false;

        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(p.dev, buf, &req);
        const uint32_t type = FindMemoryType(g_mp, req.memoryTypeBits,
                                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (type == UINT32_MAX) return false;
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = type;
        if (!Check(vkAllocateMemory(p.dev, &ai, nullptr, &mem), "vkAllocateMemory(buffer)")) return false;
        if (!Check(vkBindBufferMemory(p.dev, buf, mem, 0u), "vkBindBufferMemory")) return false;
        if (mapped)
        {
            if (!Check(vkMapMemory(p.dev, mem, 0u, size, 0u, mapped), "vkMapMemory")) return false;
        }
        return true;
    }

    bool CreateShaderModule(VkDevice dev, VkShaderStageFlagBits stage, const char *src, VkShaderModule &out)
    {
        AnsiString diag;
        ::hgl::render::SPVData *spv = ::hgl::render::CompileShader(static_cast<uint32_t>(stage), src, &diag);
        if (!spv || !spv->result || !spv->spv_data || spv->spv_length == 0u)
        {
            GLogError("[CardShadowRasterGPU] GLSL compile failed: %s", diag.c_str());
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

    bool CreateGraphicsPipeline(VkDevice dev, VkShaderModule vs, VkShaderModule fs,
                                VkPipelineLayout layout, VkRenderPass rp, VkPipeline &out)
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

        VkVertexInputBindingDescription bind{};
        bind.binding = 0u;
        bind.stride = sizeof(CasterVertex);
        bind.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
        VkVertexInputAttributeDescription attrs[5]{};
        attrs[0] = { 0u, 0u, VK_FORMAT_R32G32_SFLOAT, offsetof(CasterVertex, x) };
        attrs[1] = { 1u, 0u, VK_FORMAT_R32_SFLOAT, offsetof(CasterVertex, depth) };
        attrs[2] = { 2u, 0u, VK_FORMAT_R32_SFLOAT, offsetof(CasterVertex, alpha) };
        attrs[3] = { 3u, 0u, VK_FORMAT_R32_UINT, offsetof(CasterVertex, owner_lo) };
        attrs[4] = { 4u, 0u, VK_FORMAT_R32_UINT, offsetof(CasterVertex, owner_hi) };

        VkPipelineVertexInputStateCreateInfo vi{};
        vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        vi.vertexBindingDescriptionCount = 1u;
        vi.pVertexBindingDescriptions = &bind;
        vi.vertexAttributeDescriptionCount = 5u;
        vi.pVertexAttributeDescriptions = attrs;

        VkPipelineInputAssemblyStateCreateInfo ia{};
        ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        VkPipelineViewportStateCreateInfo vp{};
        vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        vp.viewportCount = 1u;
        vp.scissorCount = 1u;
        VkViewport viewport{ 0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH), 0.0f, 1.0f };
        VkRect2D scissor{ { 0, 0 }, { kW, kH } };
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

        VkPipelineDepthStencilStateCreateInfo ds{};
        ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        ds.depthTestEnable = VK_TRUE;
        ds.depthWriteEnable = VK_TRUE;
        ds.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
        ds.depthBoundsTestEnable = VK_FALSE;
        ds.stencilTestEnable = VK_FALSE;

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
        pci.stageCount = 2u;
        pci.pStages = stages;
        pci.pVertexInputState = &vi;
        pci.pInputAssemblyState = &ia;
        pci.pViewportState = &vp;
        pci.pRasterizationState = &rs;
        pci.pMultisampleState = &ms;
        pci.pDepthStencilState = &ds;
        pci.pColorBlendState = &cb;
        pci.layout = layout;
        pci.renderPass = rp;
        return Check(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1u, &pci, nullptr, &out),
                     "vkCreateGraphicsPipelines");
    }

    bool CreateRenderPass(VkDevice dev, VkFormat colorFmt, VkImageLayout colorFinal,
                          VkRenderPass &out)
    {
        VkAttachmentDescription atts[2]{};
        atts[0].format = colorFmt;
        atts[0].samples = VK_SAMPLE_COUNT_1_BIT;
        atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        atts[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        atts[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        atts[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        atts[0].finalLayout = colorFinal;
        atts[1].format = kDepthFormat;
        atts[1].samples = VK_SAMPLE_COUNT_1_BIT;
        atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        atts[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        atts[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        atts[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        atts[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        atts[1].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

        VkAttachmentReference colorRef{ 0u, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
        VkAttachmentReference depthRef{ 1u, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
        VkSubpassDescription sub{};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 1u;
        sub.pColorAttachments = &colorRef;
        sub.pDepthStencilAttachment = &depthRef;

        VkRenderPassCreateInfo rp{};
        rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        rp.attachmentCount = 2u;
        rp.pAttachments = atts;
        rp.subpassCount = 1u;
        rp.pSubpasses = &sub;
        return Check(vkCreateRenderPass(dev, &rp, nullptr, &out), "vkCreateRenderPass");
    }

    bool CreateFramebuffer(VkDevice dev, VkRenderPass rp, VkImageView color, VkImageView depth, VkFramebuffer &out)
    {
        VkImageView views[2] = { color, depth };
        VkFramebufferCreateInfo fb{};
        fb.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fb.renderPass = rp;
        fb.attachmentCount = 2u;
        fb.pAttachments = views;
        fb.width = kW;
        fb.height = kH;
        fb.layers = 1u;
        return Check(vkCreateFramebuffer(dev, &fb, nullptr, &out), "vkCreateFramebuffer");
    }

    void AppendQuad(ValueArray<CasterVertex> &verts, const Caster &c)
    {
        const float x0 = 2.0f * static_cast<float>(c.x0) / static_cast<float>(kW) - 1.0f;
        const float x1 = 2.0f * static_cast<float>(c.x1) / static_cast<float>(kW) - 1.0f;
        const float y0 = 2.0f * static_cast<float>(c.y0) / static_cast<float>(kH) - 1.0f;
        const float y1 = 2.0f * static_cast<float>(c.y1) / static_cast<float>(kH) - 1.0f;
        const uint32_t lo = static_cast<uint32_t>(c.owner & 0xFFFFFFFFu);
        const uint32_t hi = static_cast<uint32_t>(c.owner >> 32u);
        const CasterVertex v[6] = {
            { x0, y0, c.depth, c.alpha, lo, hi },
            { x1, y0, c.depth, c.alpha, lo, hi },
            { x0, y1, c.depth, c.alpha, lo, hi },
            { x0, y1, c.depth, c.alpha, lo, hi },
            { x1, y0, c.depth, c.alpha, lo, hi },
            { x1, y1, c.depth, c.alpha, lo, hi },
        };
        for (int i = 0; i < 6; ++i)
            verts.Add(v[i]);
    }
}

int main()
{
    logger::InitLogger(OS_TEXT("TestCardShadowRasterGPU"));
    AppFramework app(OS_TEXT("TestCardShadowRasterGPU"));
    if (!app.Init(128, 128))
    {
        GLogWarning("[CardShadowRasterGPU] no Vulkan device or window; skipping");
        (void)app.Close();
        return 77;
    }

    bool ok = true;
    RawProbe p{};
    p.dev = app.GetDevice() ? app.GetDevice()->GetDevice() : VK_NULL_HANDLE;
    p.phys = app.GetDevice() ? app.GetDevice()->GetPhyDevice()->GetVulkanDevice() : VK_NULL_HANDLE;
    p.queue = app.GetDevice() ? app.GetDevice()->GetGraphicsQueue() : VK_NULL_HANDLE;
    p.family = app.GetDevice() ? app.GetDevice()->GetGraphicsFamilyIndex() : 0u;
    ok = ok && p.dev && p.phys && p.queue;
    if (ok)
    {
        vkGetPhysicalDeviceMemoryProperties(p.phys, &g_mp);
        g_graphics_family = p.family;
    }
    else
        GLogError("[CardShadowRasterGPU] device handles unavailable");

    // Casters are rasterized in listed order. Equal-depth fragments follow
    // primitive order: the later draw overwrites the first-layer owner.
    ValueArray<Caster> casters;
    casters.Add({ 0u, 0u, 64u, 64u, 0.35f, 1.0f, 0x1001u });       // A1 background own
    casters.Add({ 0u, 0u, 64u, 64u, 0.55f, 1.0f, 0x2002u });       // B1
    casters.Add({ 0u, 0u, 32u, 64u, 0.72f, 1.0f, 0x1001u });       // A2 same owner nearer
    casters.Add({ 0u, 0u, 32u, 32u, 0.81f, 1.0f, 0x3003u });       // C1
    casters.Add({ 16u, 16u, 56u, 48u, 0.64f, 1.0f, 0x4004u });     // D1
    casters.Add({ 8u, 8u, 24u, 24u, 0.98f, 0.25f, 0x5005u });      // discarded alpha
    casters.Add({ 40u, 4u, 60u, 20u, 0.62f, 0.75f, 0x6006u });     // accepted alpha
    casters.Add({ 32u, 40u, 56u, 60u, 0.70f, 1.0f, 0x7007u });     // equal-depth pair
    casters.Add({ 32u, 40u, 56u, 60u, 0.70f, 1.0f, 0x8008u });

    ValueArray<RefPixel> cpu;
    cpu.Reserve(kW * kH);
    for (uint32_t i = 0u; i < kW * kH; ++i)
        cpu.Add(RefPixel{});

    for (int c = 0; c < casters.GetCount(); ++c)
    {
        const Caster &cs = casters[c];
        for (uint32_t y = cs.y0; y < cs.y1; ++y)
            for (uint32_t x = cs.x0; x < cs.x1; ++x)
            {
                if (cs.alpha < 0.5f) continue;
                RefPixel &px = cpu[static_cast<int>(y * kW + x)];
                if (cs.depth >= px.depth1) { px.depth1 = cs.depth; px.owner1 = cs.owner; }
            }
    }
    for (int c = 0; c < casters.GetCount(); ++c)
    {
        const Caster &cs = casters[c];
        for (uint32_t y = cs.y0; y < cs.y1; ++y)
            for (uint32_t x = cs.x0; x < cs.x1; ++x)
            {
                if (cs.alpha < 0.5f) continue;
                RefPixel &px = cpu[static_cast<int>(y * kW + x)];
                if (cs.owner == px.owner1) continue;
                if (cs.depth >= px.depth2) { px.depth2 = cs.depth; px.owner2 = cs.owner; }
            }
    }

    ValueArray<CasterVertex> verts;
    verts.Reserve(casters.GetCount() * 6);
    for (int c = 0; c < casters.GetCount(); ++c)
        AppendQuad(verts, casters[c]);

    static const char *kVs = R"GLSL(
#version 450
layout(location=0) in vec2 inPos;
layout(location=1) in float inDepth;
layout(location=2) in float inAlpha;
layout(location=3) in uint inOwnerLo;
layout(location=4) in uint inOwnerHi;
layout(location=0) flat out uint vOwnerLo;
layout(location=1) flat out uint vOwnerHi;
layout(location=2) flat out float vAlpha;
void main(){ gl_Position=vec4(inPos,inDepth,1.0); vOwnerLo=inOwnerLo; vOwnerHi=inOwnerHi; vAlpha=inAlpha; }
)GLSL";
    static const char *kFs1 = R"GLSL(
#version 450
layout(location=0) flat in uint vOwnerLo;
layout(location=1) flat in uint vOwnerHi;
layout(location=2) flat in float vAlpha;
layout(location=0) out uvec4 outOwner;
void main(){ if(vAlpha<0.5) discard; outOwner=uvec4(vOwnerLo,vOwnerHi,0u,0u); }
)GLSL";
    static const char *kFs2 = R"GLSL(
#version 450
layout(location=0) flat in uint vOwnerLo;
layout(location=1) flat in uint vOwnerHi;
layout(location=2) flat in float vAlpha;
layout(rgba32ui,set=0,binding=0) readonly uniform uimage2D firstOwnerImage;
layout(location=0) out uvec4 outOwner;
void main(){
    if(vAlpha<0.5) discard;
    uvec4 first=imageLoad(firstOwnerImage, ivec2(gl_FragCoord.xy));
    if((first.x!=0u || first.y!=0u) && first.x==vOwnerLo && first.y==vOwnerHi) discard;
    outOwner=uvec4(vOwnerLo,vOwnerHi,0u,0u);
}
)GLSL";

    if (ok)
    {
        VkCommandPoolCreateInfo cpci{};
        cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpci.queueFamilyIndex = p.family;
        ok = ok && Check(vkCreateCommandPool(p.dev, &cpci, nullptr, &p.cmd_pool), "vkCreateCommandPool");
        VkCommandBufferAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = p.cmd_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1u;
        ok = ok && Check(vkAllocateCommandBuffers(p.dev, &ai, &p.cmd), "vkAllocateCommandBuffers");
        VkFenceCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fci.flags = 0u;
        ok = ok && Check(vkCreateFence(p.dev, &fci, nullptr, &p.fence), "vkCreateFence");

        const VkImageUsageFlags color1_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                              VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        const VkImageUsageFlags color2_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        const VkImageUsageFlags depth_usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ok = ok && CreateImageImpl(p, kW, kH, kOwnerFormat, color1_usage, VK_IMAGE_ASPECT_COLOR_BIT,
                                   p.color1_img, p.color1_mem, p.color1_view);
        ok = ok && CreateImageImpl(p, kW, kH, kDepthFormat, depth_usage, VK_IMAGE_ASPECT_DEPTH_BIT,
                                   p.depth1_img, p.depth1_mem, p.depth1_view);
        ok = ok && CreateImageImpl(p, kW, kH, kOwnerFormat, color2_usage, VK_IMAGE_ASPECT_COLOR_BIT,
                                   p.color2_img, p.color2_mem, p.color2_view);
        ok = ok && CreateImageImpl(p, kW, kH, kDepthFormat, depth_usage, VK_IMAGE_ASPECT_DEPTH_BIT,
                                   p.depth2_img, p.depth2_mem, p.depth2_view);

        ok = ok && CreateRenderPass(p.dev, kOwnerFormat, VK_IMAGE_LAYOUT_GENERAL, p.pass1);
        ok = ok && CreateRenderPass(p.dev, kOwnerFormat, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, p.pass2);
        ok = ok && CreateFramebuffer(p.dev, p.pass1, p.color1_view, p.depth1_view, p.fb1);
        ok = ok && CreateFramebuffer(p.dev, p.pass2, p.color2_view, p.depth2_view, p.fb2);

        ok = ok && CreateShaderModule(p.dev, VK_SHADER_STAGE_VERTEX_BIT, kVs, p.vs);
        ok = ok && CreateShaderModule(p.dev, VK_SHADER_STAGE_FRAGMENT_BIT, kFs1, p.fs1);
        ok = ok && CreateShaderModule(p.dev, VK_SHADER_STAGE_FRAGMENT_BIT, kFs2, p.fs2);

        VkPipelineLayoutCreateInfo pl1{};
        pl1.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        ok = ok && Check(vkCreatePipelineLayout(p.dev, &pl1, nullptr, &p.layout1), "vkCreatePipelineLayout(1)");

        VkDescriptorSetLayoutBinding binding{};
        binding.binding = 0u;
        binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        binding.descriptorCount = 1u;
        binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        VkDescriptorSetLayoutCreateInfo dsl{};
        dsl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dsl.bindingCount = 1u;
        dsl.pBindings = &binding;
        ok = ok && Check(vkCreateDescriptorSetLayout(p.dev, &dsl, nullptr, &p.dsl), "vkCreateDescriptorSetLayout");

        VkPipelineLayoutCreateInfo pl2{};
        pl2.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pl2.setLayoutCount = 1u;
        pl2.pSetLayouts = &p.dsl;
        ok = ok && Check(vkCreatePipelineLayout(p.dev, &pl2, nullptr, &p.layout2), "vkCreatePipelineLayout(2)");

        ok = ok && CreateGraphicsPipeline(p.dev, p.vs, p.fs1, p.layout1, p.pass1, p.pipe1);
        ok = ok && CreateGraphicsPipeline(p.dev, p.vs, p.fs2, p.layout2, p.pass2, p.pipe2);

        VkDescriptorPoolSize poolSize{ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u };
        VkDescriptorPoolCreateInfo dpi{};
        dpi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpi.maxSets = 1u;
        dpi.poolSizeCount = 1u;
        dpi.pPoolSizes = &poolSize;
        ok = ok && Check(vkCreateDescriptorPool(p.dev, &dpi, nullptr, &p.dpool), "vkCreateDescriptorPool");
        VkDescriptorSetAllocateInfo dsai{};
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = p.dpool;
        dsai.descriptorSetCount = 1u;
        dsai.pSetLayouts = &p.dsl;
        ok = ok && Check(vkAllocateDescriptorSets(p.dev, &dsai, &p.dset), "vkAllocateDescriptorSets");

        VkDescriptorImageInfo imageInfo{};
        imageInfo.imageView = p.color1_view;
        imageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        VkWriteDescriptorSet write{};
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = p.dset;
        write.dstBinding = 0u;
        write.descriptorCount = 1u;
        write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        write.pImageInfo = &imageInfo;
        vkUpdateDescriptorSets(p.dev, 1u, &write, 0u, nullptr);

        const VkDeviceSize vbytes = static_cast<VkDeviceSize>(verts.GetCount()) * sizeof(CasterVertex);
        void *vmap = nullptr;
        ok = ok && CreateHostBuffer(p, vbytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, p.vbuf, p.vbuf_mem, &vmap);
        if (ok && vmap)
        {
            memcpy(vmap, verts.GetData(), static_cast<size_t>(vbytes));
            vkUnmapMemory(p.dev, p.vbuf_mem);
        }

        const VkDeviceSize colorBytes = static_cast<VkDeviceSize>(kW) * kH * 16u;
        const VkDeviceSize depthBytes = static_cast<VkDeviceSize>(kW) * kH * 4u;
        ok = ok && CreateHostBuffer(p, colorBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, p.rbuf_c1, p.rbuf_c1_mem, &p.map_c1);
        ok = ok && CreateHostBuffer(p, depthBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, p.rbuf_d1, p.rbuf_d1_mem, &p.map_d1);
        ok = ok && CreateHostBuffer(p, colorBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, p.rbuf_c2, p.rbuf_c2_mem, &p.map_c2);
        ok = ok && CreateHostBuffer(p, depthBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, p.rbuf_d2, p.rbuf_d2_mem, &p.map_d2);
    }

    double submit_ms = 0.0;
    if (ok)
    {
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        ok = ok && Check(vkBeginCommandBuffer(p.cmd, &bi), "vkBeginCommandBuffer");

        VkClearValue clearColor{};
        clearColor.color.uint32[0] = 0u; clearColor.color.uint32[1] = 0u;
        clearColor.color.uint32[2] = 0u; clearColor.color.uint32[3] = 0u;
        VkClearValue clearDepth{};
        clearDepth.depthStencil.depth = 0.0f;
        clearDepth.depthStencil.stencil = 0u;
        VkClearValue clears[2] = { clearColor, clearDepth };
        VkRenderPassBeginInfo rbi{};
        rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rbi.renderArea = { { 0, 0 }, { kW, kH } };
        rbi.clearValueCount = 2u;
        rbi.pClearValues = clears;

        // Pass 1: nearest depth + owner.
        rbi.renderPass = p.pass1;
        rbi.framebuffer = p.fb1;
        vkCmdBeginRenderPass(p.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(p.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.pipe1);
        VkDeviceSize off = 0u;
        vkCmdBindVertexBuffers(p.cmd, 0u, 1u, &p.vbuf, &off);
        vkCmdDraw(p.cmd, static_cast<uint32_t>(verts.GetCount()), 1u, 0u, 0u);
        vkCmdEndRenderPass(p.cmd);

        // Make pass 1 color visible to pass 2 fragment shader as storage image.
        VkImageMemoryBarrier b1{};
        b1.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b1.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        b1.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b1.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        b1.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b1.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b1.image = p.color1_img;
        b1.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u };
        vkCmdPipelineBarrier(p.cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0u, 0u, nullptr, 0u, nullptr, 1u, &b1);

        // Pass 2: nearest depth excluding pass 1's owner.
        rbi.renderPass = p.pass2;
        rbi.framebuffer = p.fb2;
        vkCmdBeginRenderPass(p.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(p.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.pipe2);
        vkCmdBindDescriptorSets(p.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.layout2, 0u, 1u, &p.dset, 0u, nullptr);
        vkCmdBindVertexBuffers(p.cmd, 0u, 1u, &p.vbuf, &off);
        vkCmdDraw(p.cmd, static_cast<uint32_t>(verts.GetCount()), 1u, 0u, 0u);
        vkCmdEndRenderPass(p.cmd);

        // Transition for transfer readback.
        VkImageMemoryBarrier copyBarriers[4]{};
        for (int i = 0; i < 4; ++i)
        {
            copyBarriers[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            copyBarriers[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            copyBarriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            copyBarriers[i].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            copyBarriers[i].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            copyBarriers[i].subresourceRange.levelCount = 1u;
            copyBarriers[i].subresourceRange.layerCount = 1u;
        }
        copyBarriers[0].image = p.color1_img;
        copyBarriers[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        copyBarriers[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        copyBarriers[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        copyBarriers[1].image = p.depth1_img;
        copyBarriers[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        copyBarriers[1].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        copyBarriers[1].subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        copyBarriers[2].image = p.color2_img;
        copyBarriers[2].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        copyBarriers[2].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        copyBarriers[2].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        copyBarriers[3].image = p.depth2_img;
        copyBarriers[3].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        copyBarriers[3].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        copyBarriers[3].subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        vkCmdPipelineBarrier(p.cmd,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u, nullptr, 4u, copyBarriers);

        VkBufferImageCopy region{};
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.layerCount = 1u;
        region.imageExtent = { kW, kH, 1u };
        vkCmdCopyImageToBuffer(p.cmd, p.color1_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, p.rbuf_c1, 1u, &region);
        vkCmdCopyImageToBuffer(p.cmd, p.color2_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, p.rbuf_c2, 1u, &region);
        VkBufferImageCopy depthRegion{};
        depthRegion.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        depthRegion.imageSubresource.layerCount = 1u;
        depthRegion.imageExtent = { kW, kH, 1u };
        vkCmdCopyImageToBuffer(p.cmd, p.depth1_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, p.rbuf_d1, 1u, &depthRegion);
        vkCmdCopyImageToBuffer(p.cmd, p.depth2_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, p.rbuf_d2, 1u, &depthRegion);

        ok = ok && Check(vkEndCommandBuffer(p.cmd), "vkEndCommandBuffer");

        if (ok)
        {
            VkSubmitInfo si{};
            si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si.commandBufferCount = 1u;
            si.pCommandBuffers = &p.cmd;
            const double t0 = GetTimeSec();
            ok = ok && Check(vkQueueSubmit(p.queue, 1u, &si, p.fence), "vkQueueSubmit");
            if (ok)
                ok = ok && Check(vkWaitForFences(p.dev, 1u, &p.fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
            submit_ms = (GetTimeSec() - t0) * 1000.0;
            if (ok)
            {
                const VkMappedMemoryRange ranges[4] = {
                    { VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, p.rbuf_c1_mem, 0u, VK_WHOLE_SIZE },
                    { VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, p.rbuf_d1_mem, 0u, VK_WHOLE_SIZE },
                    { VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, p.rbuf_c2_mem, 0u, VK_WHOLE_SIZE },
                    { VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, p.rbuf_d2_mem, 0u, VK_WHOLE_SIZE },
                };
                vkInvalidateMappedMemoryRanges(p.dev, 4u, ranges);
            }
        }
    }

    // Compare GPU rasterized layers against CPU linear reference.
    if (ok)
    {
        const uint32_t *c1 = static_cast<const uint32_t *>(p.map_c1);
        const uint32_t *c2 = static_cast<const uint32_t *>(p.map_c2);
        const float *d1 = static_cast<const float *>(p.map_d1);
        const float *d2 = static_cast<const float *>(p.map_d2);
        uint32_t mismatches = 0u;
        for (uint32_t i = 0u; i < kW * kH; ++i)
        {
            const RefPixel &r = cpu[static_cast<int>(i)];
            const uint64_t gOwner1 = (uint64_t(c1[i * 4u + 1u]) << 32u) | c1[i * 4u];
            const uint64_t gOwner2 = (uint64_t(c2[i * 4u + 1u]) << 32u) | c2[i * 4u];
            const float gDepth1 = d1[i];
            const float gDepth2 = d2[i];
            const bool ownerBad = gOwner1 != r.owner1 || gOwner2 != r.owner2;
            const bool depthBad = std::fabs(gDepth1 - r.depth1) > 1.0e-4f ||
                                  std::fabs(gDepth2 - r.depth2) > 1.0e-4f;
            if (ownerBad || depthBad)
            {
                if (mismatches < 8u)
                    GLogError("[CardShadowRasterGPU] layer mismatch pixel=(%u,%u) gpu=(%llx,%f,%llx,%f) cpu=(%llx,%f,%llx,%f)",
                              i % kW, i / kW,
                              static_cast<unsigned long long>(gOwner1), gDepth1,
                              static_cast<unsigned long long>(gOwner2), gDepth2,
                              static_cast<unsigned long long>(r.owner1), r.depth1,
                              static_cast<unsigned long long>(r.owner2), r.depth2);
                ++mismatches;
            }
        }
        if (mismatches)
            ok = false;
        else
            GLogInfo("[CardShadowRasterGPU] %u pixels matched CPU two-layer reference", kW * kH);
    }

    // Per-tap PCF resolution using GPU readback layers vs CPU layers.
    if (ok)
    {
        const uint32_t *c1 = static_cast<const uint32_t *>(p.map_c1);
        const uint32_t *c2 = static_cast<const uint32_t *>(p.map_c2);
        const float *d1 = static_cast<const float *>(p.map_d1);
        const float *d2 = static_cast<const float *>(p.map_d2);
        const uint64_t receivers[4] = { 0x1001u, 0x2002u, 0x3003u, 0x9999u };
        const float refDepth = 0.68f;
        uint32_t ownSkipTaps = 0u;
        uint32_t naiveDifferenceTaps = 0u;
        for (int ri = 0; ri < 4; ++ri)
        {
            const uint64_t receiver = receivers[ri];
            uint32_t shadowGpu = 0u;
            uint32_t shadowCpu = 0u;
            uint32_t totalPixels = 0u;
            for (int py = 34; py < 61; ++py)
            {
                for (int px = 4; px < 41; ++px)
                {
                    uint32_t litGpu = 0u;
                    uint32_t litCpu = 0u;
                    for (int dy = -1; dy <= 1; ++dy)
                    {
                        for (int dx = -1; dx <= 1; ++dx)
                        {
                            int tx = px + dx < 0 ? 0 : (px + dx >= static_cast<int>(kW) ? static_cast<int>(kW) - 1 : px + dx);
                            int ty = py + dy < 0 ? 0 : (py + dy >= static_cast<int>(kH) ? static_cast<int>(kH) - 1 : py + dy);
                            const uint32_t ti = static_cast<uint32_t>(ty) * kW + static_cast<uint32_t>(tx);
                            const uint64_t g1 = (uint64_t(c1[ti * 4u + 1u]) << 32u) | c1[ti * 4u];
                            const uint64_t g2 = (uint64_t(c2[ti * 4u + 1u]) << 32u) | c2[ti * 4u];
                            const float gd = (g1 != 0u && g1 == receiver) ? d2[ti] : d1[ti];
                            if (gd > 0.0f && gd >= refDepth) ++litGpu;

                            const RefPixel &rp = cpu[static_cast<int>(ti)];
                            const float cd = (rp.owner1 != 0u && rp.owner1 == receiver) ? rp.depth2 : rp.depth1;
                            if (cd > 0.0f && cd >= refDepth) ++litCpu;

                            if (g1 != 0u && g1 == receiver)
                            {
                                ++ownSkipTaps;
                                const bool resolvedShadow = gd > 0.0f && gd >= refDepth;
                                const bool naiveShadow = d1[ti] > 0.0f && d1[ti] >= refDepth;
                                if (resolvedShadow != naiveShadow)
                                    ++naiveDifferenceTaps;
                            }
                        }
                    }
                    if (litGpu != litCpu)
                    {
                        ok = false;
                        GLogError("[CardShadowRasterGPU] PCF mismatch receiver=%llx pixel=(%d,%d) gpu=%u cpu=%u",
                                  static_cast<unsigned long long>(receiver), px, py, litGpu, litCpu);
                        break;
                    }
                    if (litGpu > 0u)
                        ++shadowGpu;
                    if (litCpu > 0u)
                        ++shadowCpu;
                    ++totalPixels;
                }
                if (!ok) break;
            }
            if (ok)
                GLogInfo("[CardShadowRasterGPU] receiver=%llx PCF shadowed=%u/%u",
                         static_cast<unsigned long long>(receiver), shadowGpu, totalPixels);
        }
        if (ok)
            GLogInfo("[CardShadowRasterGPU] per-tap owner skips=%u, results differing from single-layer naive=%u",
                     ownSkipTaps, naiveDifferenceTaps);
        if (ok && (ownSkipTaps == 0u || naiveDifferenceTaps == 0u))
        {
            GLogError("[CardShadowRasterGPU] per-tap owner exclusion did not change any tap result");
            ok = false;
        }
    }

    GLogInfo("[CardShadowRasterGPU] budget: 4 attachments (%ux%u D32F+RGBA32UI x2) = %u bytes, 2 render passes + %d draw calls, submit+wait=%.3f ms",
             kW, kH, static_cast<unsigned>(2u * (kW * kH * 4u + kW * kH * 16u)),
             casters.GetCount() * 2, submit_ms);

    p.Cleanup();
    ok = app.Close().IsTerminalSuccess() && ok;
    GLogInfo(u8"[CardShadowRasterGPU] %s", ok ? u8"PASSED" : u8"FAILED");
    return ok ? 0 : 1;
}
