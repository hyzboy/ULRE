#include<hgl/render/vulkan/pipeline/VKPipelineResolver.h>
#include<hgl/render/vulkan/PhysicalDevice.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/sync/Mutex.h>
#include<hgl/util/hash/FNV1a.h>
#include<hgl/type/UnorderedMap.h>
#include<hgl/debug/DebugChannel.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<cstring>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::vulkan
{
    namespace
    {
        uint64_t HashBytes(const void *data, const size_t size)
        {
            hgl::hash::FNV1aHasher64 h;
            h.AppendBytes(data, size);
            return h;
        }

        uint64_t HashShaderStages(Device *device, const ShaderStageCreateInfoList *shader_stages)
        {
            if(!device || !shader_stages || shader_stages->IsEmpty())
                return 0;

            hgl::hash::FNV1aHasher64 h;

            const uint count = shader_stages->GetCount();
            const VkPipelineShaderStageCreateInfo *stages = shader_stages->GetData();
            h << count;

            for(uint i = 0; i < count; ++i)
            {
                // module 身份必须是 **SPIRV 内容 hash**，不能用 VkShaderModule 句柄值：
                // 句柄在 module 销毁后会被新建模块复用，两个不同的 shader 会算出同一个
                // key → 错误复用 pipeline（D2；与 resolvedRuntimePipelineMap 无 program
                // 键控同构）。句柄查不到内容 hash 时直接判键不完整（fail-fast：所有模块
                // 都经 Device::CreateShaderModule 创建并登记）。
                const uint64_t module_hash = device->GetShaderModuleHash(stages[i].module);
                if(module_hash == 0)
                {
                    MLogErrorF(Vulkan,"[PipelineResolver] shader module 0x{:x} (stage 0x{:x}) has no registered SPIRV hash -- not created via Device::CreateShaderModule? pipeline key cannot be built",
                              (unsigned long long)(uintptr_t)stages[i].module,
                              (unsigned)stages[i].stage);
                    return 0;
                }

                h << stages[i].stage
                  << module_hash;
                if(stages[i].pName)
                    h << stages[i].pName;
            }

            return h;
        }

        struct FinalPipelineCacheEntry
        {
            Device *device = nullptr;
            VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
            FinalPipelineKey key{};
            VkPipeline pipeline = VK_NULL_HANDLE;
            uint32_t references = 0;
            int next_in_lookup_bucket = -1;
            int next_in_pipeline_bucket = -1;
            bool active = false;

            bool operator == (const FinalPipelineCacheEntry &rhs) const
            {
                return device == rhs.device
                    && pipeline_layout == rhs.pipeline_layout
                    && key == rhs.key
                    && pipeline == rhs.pipeline
                    && references == rhs.references;
            }
        };

        ValueArray<FinalPipelineCacheEntry> g_pipeline_cache;
        ValueArray<int> g_pipeline_cache_free_indices;
        UnorderedMap<uint64_t, int> g_pipeline_cache_lookup_buckets;
        UnorderedMap<uint64_t, int> g_pipeline_cache_pipeline_buckets;

        uint64_t HashFinalPipelineCacheLookup(Device *device,
                                              VkPipelineLayout pipeline_layout,
                                              const FinalPipelineKey &key)
        {
            hgl::hash::FNV1aHasher64 h;
            h << (uintptr_t)device
              << (uintptr_t)pipeline_layout
              << key.shader_stages_hash
              << key.color_formats_hash
              << key.depth_stencil_format
              << key.color_attachment_count;
            return h;
        }

        uint64_t HashFinalPipelineInstanceLookup(Device *device, VkPipeline pipeline)
        {
            hgl::hash::FNV1aHasher64 h;
            h << (uintptr_t)device
              << (uintptr_t)pipeline;
            return h;
        }

        struct PipelineResolveStats
        {
            uint64_t requests = 0;
            uint64_t invalid_request = 0;
            uint64_t incomplete_key = 0;
            uint64_t final_cache_hit = 0;
            uint64_t final_cache_miss = 0;
            uint64_t materialize_success = 0;
            uint64_t materialize_failed = 0;
        };

        enum class ResolveError:uint8
        {
            None = 0,
            MissingDevice,
            MissingShaderStages,
            MissingPipelineLayout,
            MissingColorAttachmentConfig
        };

        PipelineResolveStats g_resolve_stats;
        Mutex g_resolver_mutex;

        const char *ResolveErrorText(const ResolveError error)
        {
            switch(error)
            {
            case ResolveError::MissingDevice: return "missing device";
            case ResolveError::MissingShaderStages: return "missing shader_stages";
            case ResolveError::MissingPipelineLayout: return "missing pipeline_layout";
            case ResolveError::MissingColorAttachmentConfig: return "missing frame_output color attachments";
            default: return "none";
            }
        }

        ResolveError ValidateResolveRequest(const FinalPipelineResolveRequest &request)
        {
            if(!request.device)
                return ResolveError::MissingDevice;

            if(!request.shader_stages || request.shader_stages->IsEmpty())
                return ResolveError::MissingShaderStages;

            if(request.pipeline_layout == VK_NULL_HANDLE)
                return ResolveError::MissingPipelineLayout;

            // depth-only 目标（如 shadow map）没有颜色附件，此时深度附件是唯一可写目标；
            // 两类附件都为空才是真正的配置缺失。
            if(request.frame_output.color_attachment_count == 0)
            {
                if(request.frame_output.depth_stencil_format == VK_FORMAT_UNDEFINED)
                    return ResolveError::MissingColorAttachmentConfig;
            }
            else
            if(!request.frame_output.color_formats)
                return ResolveError::MissingColorAttachmentConfig;

            return ResolveError::None;
        }

        void LogResolveStatsIfNeeded()
        {
            if((g_resolve_stats.requests % 64u) != 0u)
                return;

            if(!ULRE_DEBUG_ON(Pipeline))
                return;

            MLogInfoF(Vulkan,"[PipelineResolver] req={} invalid={} incomplete_key={} final_cache(h/m)={}/{} materialize(ok/fail)={}/{}",
                     (unsigned long long)g_resolve_stats.requests,
                     (unsigned long long)g_resolve_stats.invalid_request,
                     (unsigned long long)g_resolve_stats.incomplete_key,
                     (unsigned long long)g_resolve_stats.final_cache_hit,
                     (unsigned long long)g_resolve_stats.final_cache_miss,
                     (unsigned long long)g_resolve_stats.materialize_success,
                     (unsigned long long)g_resolve_stats.materialize_failed);
        }

        ValueArray<FinalPipelineCacheEntry> &GetFinalPipelineCache()
        {
            return g_pipeline_cache;
        }

        void UnlinkLookupBucket(const uint64_t lookup_hash, const int slot)
        {
            int head = -1;
            if(!g_pipeline_cache_lookup_buckets.TryGetValueByKey(lookup_hash, head))
                return;

            int prev = -1;
            int current = head;
            while(current >= 0 && current < g_pipeline_cache.GetCount())
            {
                if(current == slot)
                {
                    const int next = g_pipeline_cache[current].next_in_lookup_bucket;
                    if(prev < 0)
                    {
                        if(next < 0)
                            g_pipeline_cache_lookup_buckets.DeleteByKey(lookup_hash);
                        else
                            g_pipeline_cache_lookup_buckets.Update(lookup_hash, next);
                    }
                    else
                        g_pipeline_cache[prev].next_in_lookup_bucket = next;

                    g_pipeline_cache[slot].next_in_lookup_bucket = -1;
                    return;
                }

                prev = current;
                current = g_pipeline_cache[current].next_in_lookup_bucket;
            }
        }

        void UnlinkPipelineBucket(const uint64_t pipeline_hash, const int slot)
        {
            int head = -1;
            if(!g_pipeline_cache_pipeline_buckets.TryGetValueByKey(pipeline_hash, head))
                return;

            int prev = -1;
            int current = head;
            while(current >= 0 && current < g_pipeline_cache.GetCount())
            {
                if(current == slot)
                {
                    const int next = g_pipeline_cache[current].next_in_pipeline_bucket;
                    if(prev < 0)
                    {
                        if(next < 0)
                            g_pipeline_cache_pipeline_buckets.DeleteByKey(pipeline_hash);
                        else
                            g_pipeline_cache_pipeline_buckets.Update(pipeline_hash, next);
                    }
                    else
                        g_pipeline_cache[prev].next_in_pipeline_bucket = next;

                    g_pipeline_cache[slot].next_in_pipeline_bucket = -1;
                    return;
                }

                prev = current;
                current = g_pipeline_cache[current].next_in_pipeline_bucket;
            }
        }

        bool TryGetCachedFinalPipeline(
                                      const FinalPipelineResolveRequest &request,
                                      const FinalPipelineKey &key,
                                      VkPipeline &out_pipeline)
        {
            if(!request.device || request.pipeline_layout == VK_NULL_HANDLE)
                return false;

            const uint64_t lookup_hash = HashFinalPipelineCacheLookup(
                request.device, request.pipeline_layout, key);

            int current = -1;
            if(!g_pipeline_cache_lookup_buckets.TryGetValueByKey(lookup_hash, current))
                return false;

            while(current >= 0 && current < g_pipeline_cache.GetCount())
            {
                FinalPipelineCacheEntry &entry = g_pipeline_cache[current];
                if(entry.active
                   && entry.device == request.device
                   && entry.pipeline_layout == request.pipeline_layout
                   && entry.key == key
                   && entry.pipeline != VK_NULL_HANDLE)
                {
                    out_pipeline = entry.pipeline;
                    ++entry.references;
                    return true;
                }

                current = entry.next_in_lookup_bucket;
            }

            return false;
        }

        void CacheFinalPipeline(
                                const FinalPipelineResolveRequest &request,
                                const FinalPipelineKey &key,
                                VkPipeline pipeline)
        {
            if(!request.device || request.pipeline_layout == VK_NULL_HANDLE || pipeline == VK_NULL_HANDLE)
                return;

            int slot = -1;
            if(!g_pipeline_cache_free_indices.IsEmpty())
            {
                const int free_count = g_pipeline_cache_free_indices.GetCount();
                slot = g_pipeline_cache_free_indices[free_count - 1];
                g_pipeline_cache_free_indices.Delete(free_count - 1);
            }
            else
            {
                slot = g_pipeline_cache.Add(FinalPipelineCacheEntry{});
            }

            FinalPipelineCacheEntry &entry = g_pipeline_cache[slot];
            entry = FinalPipelineCacheEntry{};
            entry.device = request.device;
            entry.pipeline_layout = request.pipeline_layout;
            entry.key = key;
            entry.pipeline = pipeline;
            entry.references = 1;
            entry.active = true;

            const uint64_t lookup_hash = HashFinalPipelineCacheLookup(
                request.device, request.pipeline_layout, key);

            int lookup_head = -1;
            if(g_pipeline_cache_lookup_buckets.TryGetValueByKey(lookup_hash, lookup_head))
            {
                entry.next_in_lookup_bucket = lookup_head;
                g_pipeline_cache_lookup_buckets.Update(lookup_hash, slot);
            }
            else
            {
                entry.next_in_lookup_bucket = -1;
                g_pipeline_cache_lookup_buckets.Add(lookup_hash, slot);
            }

            const uint64_t pipeline_hash = HashFinalPipelineInstanceLookup(
                request.device, pipeline);

            int pipeline_head = -1;
            if(g_pipeline_cache_pipeline_buckets.TryGetValueByKey(pipeline_hash, pipeline_head))
            {
                entry.next_in_pipeline_bucket = pipeline_head;
                g_pipeline_cache_pipeline_buckets.Update(pipeline_hash, slot);
            }
            else
            {
                entry.next_in_pipeline_bucket = -1;
                g_pipeline_cache_pipeline_buckets.Add(pipeline_hash, slot);
            }
        }

    }

    bool PipelineResolver::BuildFinalPipelineKey(const FinalPipelineResolveRequest &request, FinalPipelineKey &out_key)
    {
        out_key = {};

        out_key.shader_stages_hash = HashShaderStages(request.device, request.shader_stages);

        out_key.color_attachment_count = request.frame_output.color_attachment_count;
        out_key.color_formats_hash = (request.frame_output.color_formats && request.frame_output.color_attachment_count > 0)
                                   ? HashBytes(request.frame_output.color_formats, sizeof(VkFormat) * request.frame_output.color_attachment_count)
                                   : 0;
        out_key.depth_stencil_format = request.frame_output.depth_stencil_format;

        return true;
    }

    bool PipelineResolver::HasCompleteFinalKey(const FinalPipelineKey &key)
    {
        if(key.shader_stages_hash == 0)
            return false;

        // 零颜色附件合法，但仅限 depth-only——帧输出至少要有一个可写目标
        if(key.color_attachment_count == 0 && key.depth_stencil_format == VK_FORMAT_UNDEFINED)
            return false;

        return true;
    }

    bool PipelineResolver::MaterializePipeline(const FinalPipelineResolveRequest &request, VkPipeline &out_pipeline)
    {
        out_pipeline = VK_NULL_HANDLE;

        if(!request.device || !request.shader_stages)
            return false;

        // ── pipeline 只保留 shader 部分 ──
        // 所有可变渲染状态（剔除/深度/混合/线框/线宽/alpha-to-coverage 等）由
        // VK_EXT_extended_dynamic_state 1/2/3 动态设置（渲染侧 vkCmdSet* 应用材质配置），
        // 创建时一律给 Vulkan 要求的合法默认值结构。

        // 空顶点输入（mesh shader 唯一顶点路径，顶点数据走 SSBO）
        VkPipelineVertexInputStateCreateInfo vertex_input_state{};
        vertex_input_state.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

        VkPipelineInputAssemblyStateCreateInfo input_assembly{};
        input_assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        input_assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;  // mesh shader 管线中无 VS 输入组装，此值被忽略

        // viewport/scissor 动态——创建时给占位值
        VkViewport viewport{0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
        VkRect2D scissor{{0, 0}, {1u, 1u}};

        VkPipelineViewportStateCreateInfo viewport_state{};
        viewport_state.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        viewport_state.viewportCount = 1;
        viewport_state.pViewports = &viewport;
        viewport_state.scissorCount = 1;
        viewport_state.pScissors = &scissor;

        VkPipelineRasterizationStateCreateInfo rasterization{};
        rasterization.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        rasterization.depthClampEnable = VK_FALSE;
        rasterization.rasterizerDiscardEnable = VK_FALSE;
        rasterization.polygonMode = VK_POLYGON_MODE_FILL;   // 动态（EDS2）
        rasterization.cullMode = VK_CULL_MODE_BACK_BIT;     // 动态（EDS1）
        rasterization.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        rasterization.depthBiasEnable = VK_FALSE;
        rasterization.lineWidth = 1.0f;                     // 动态

        VkPipelineMultisampleStateCreateInfo multisample{};
        multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        multisample.alphaToCoverageEnable = VK_FALSE;       // 本引擎不支持 A2C（恒 FALSE）

        VkPipelineDepthStencilStateCreateInfo depth_stencil{};
        depth_stencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        depth_stencil.depthTestEnable = VK_FALSE;           // 动态（EDS1）
        depth_stencil.depthWriteEnable = VK_FALSE;          // 动态（EDS1）
        depth_stencil.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;  // 动态（EDS1）
        depth_stencil.front.failOp = VK_STENCIL_OP_KEEP;
        depth_stencil.front.passOp = VK_STENCIL_OP_KEEP;
        depth_stencil.front.depthFailOp = VK_STENCIL_OP_KEEP;
        depth_stencil.front.compareOp = VK_COMPARE_OP_ALWAYS;
        depth_stencil.back = depth_stencil.front;

        VkPipelineColorBlendAttachmentState blend_attachment{};
        blend_attachment.blendEnable = VK_FALSE;            // 动态（EDS2）
        blend_attachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        blend_attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        blend_attachment.colorBlendOp = VK_BLEND_OP_ADD;
        blend_attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        blend_attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        blend_attachment.alphaBlendOp = VK_BLEND_OP_ADD;
        blend_attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
                                        | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;  // 动态（EDS2）

        VkPipelineColorBlendStateCreateInfo color_blend{};
        color_blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        color_blend.attachmentCount = 1;
        color_blend.pAttachments = &blend_attachment;

        // EDS 动态状态：pipeline 只留 shader，材质配置全部渲染侧 vkCmdSet* 应用
        //（VIEWPORT/SCISSOR/LINE_WIDTH 为 1.0 核心；其余 EDS 1/2/3 用 EXT 名——兼容任意 SDK 头）
        const VkDynamicState dynamic_states[] =
        {
            VK_DYNAMIC_STATE_VIEWPORT,
            VK_DYNAMIC_STATE_SCISSOR,
            VK_DYNAMIC_STATE_CULL_MODE_EXT,
            VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE_EXT,
            VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE_EXT,
            VK_DYNAMIC_STATE_DEPTH_COMPARE_OP_EXT,
            VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT,
            VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT,
            VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT,
            VK_DYNAMIC_STATE_BLEND_CONSTANTS,   // 1.0 核心（非 EDS2 引入，无 EXT 名）
            VK_DYNAMIC_STATE_POLYGON_MODE_EXT,
            VK_DYNAMIC_STATE_LINE_WIDTH,
        };

        VkPipelineDynamicStateCreateInfo dynamic_state{};
        dynamic_state.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        dynamic_state.dynamicStateCount = static_cast<uint32_t>(sizeof(dynamic_states) / sizeof(dynamic_states[0]));
        dynamic_state.pDynamicStates = dynamic_states;

        // Dynamic Rendering：renderPass=VK_NULL_HANDLE 时 pNext 必须含
        // VkPipelineRenderingCreateInfo（VUID-VkGraphicsPipelineCreateInfo-renderPass-06061）
        VkPipelineRenderingCreateInfo rendering_ci{};
        rendering_ci.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
        rendering_ci.colorAttachmentCount = request.frame_output.color_attachment_count;
        rendering_ci.pColorAttachmentFormats = request.frame_output.color_formats;
        rendering_ci.depthAttachmentFormat = request.frame_output.depth_stencil_format;
        // 只有深度格式确实带模板位时才声明模板附件。对 D16_UNORM / D32_SFLOAT 这类
        // 纯深度格式（shadow map 常用），stencilAttachmentFormat 必须为 UNDEFINED，
        // 否则与动态渲染时实际附件格式不符。
        rendering_ci.stencilAttachmentFormat = IsStencilFormat(request.frame_output.depth_stencil_format)
                                                   ? request.frame_output.depth_stencil_format
                                                   : VK_FORMAT_UNDEFINED;

        VkGraphicsPipelineCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        ci.stageCount = request.shader_stages->GetCount();
        ci.pStages = request.shader_stages->GetData();
        ci.pVertexInputState = &vertex_input_state;
        ci.pInputAssemblyState = &input_assembly;
        ci.pViewportState = &viewport_state;
        ci.pRasterizationState = &rasterization;
        ci.pMultisampleState = &multisample;
        ci.pDepthStencilState = &depth_stencil;
        ci.pColorBlendState = &color_blend;
        ci.pDynamicState = &dynamic_state;
        ci.layout = request.pipeline_layout;
        ci.renderPass = VK_NULL_HANDLE;   // Dynamic Rendering
        ci.subpass = 0;
        ci.pNext = &rendering_ci;

        if (request.device && request.device->IsDescriptorBufferActive())
            ci.flags |= VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;

        return vkCreateGraphicsPipelines(*request.device,
                                         request.pipeline_cache,
                                         1,
                                         &ci,
                                         nullptr,
                                         &out_pipeline) == VK_SUCCESS;
    }

    bool PipelineResolver::ResolveFinalPipeline(const FinalPipelineResolveRequest &request, FinalPipelineResolveResult &out_result)
    {
        MutexLock resolver_lock(&g_resolver_mutex);

        out_result = {};
        ++g_resolve_stats.requests;

        const ResolveError request_error = ValidateResolveRequest(request);
        if(request_error != ResolveError::None)
        {
            ++g_resolve_stats.invalid_request;

            MLogErrorF(Vulkan,"[PipelineResolver] Resolve failed: {}", ResolveErrorText(request_error));
            LogResolveStatsIfNeeded();
            return false;
        }

        BuildFinalPipelineKey(request, out_result.key);
        if(!HasCompleteFinalKey(out_result.key))
        {
            ++g_resolve_stats.incomplete_key;
            MLogErrorF(Vulkan,"[PipelineResolver] Resolve failed: incomplete FinalPipelineKey");
            LogResolveStatsIfNeeded();
            return false;
        }

        if(TryGetCachedFinalPipeline(request, out_result.key, out_result.pipeline))
        {
            ++g_resolve_stats.final_cache_hit;
            LogResolveStatsIfNeeded();
            return true;
        }

        ++g_resolve_stats.final_cache_miss;

        if(!MaterializePipeline(request, out_result.pipeline))
        {
            ++g_resolve_stats.materialize_failed;
            MLogErrorF(Vulkan,"[PipelineResolver] Materialize failed");
            LogResolveStatsIfNeeded();
            return false;
        }
        ++g_resolve_stats.materialize_success;
        CacheFinalPipeline(request, out_result.key, out_result.pipeline);
        LogResolveStatsIfNeeded();
        return true;
    }

    PipelineReleaseResult PipelineResolver::ReleaseFinalPipeline(Device *device, VkPipeline pipeline)
    {
        MutexLock resolver_lock(&g_resolver_mutex);

        if(!device || pipeline == VK_NULL_HANDLE)
            return PipelineReleaseResult::NotFound;

        ValueArray<FinalPipelineCacheEntry> &cache = GetFinalPipelineCache();

        const uint64_t pipeline_hash = HashFinalPipelineInstanceLookup(device, pipeline);
        int current = -1;
        if(!g_pipeline_cache_pipeline_buckets.TryGetValueByKey(pipeline_hash, current))
            return PipelineReleaseResult::NotFound;

        while(current >= 0 && current < cache.GetCount())
        {
            FinalPipelineCacheEntry &entry = cache[current];
            if(entry.active && entry.device == device && entry.pipeline == pipeline)
            {
                if(entry.references > 1)
                {
                    --entry.references;
                    return PipelineReleaseResult::StillReferenced;
                }

                const uint64_t lookup_hash = HashFinalPipelineCacheLookup(
                    device, entry.pipeline_layout, entry.key);

                device->UntrackObject(VK_OBJECT_TYPE_PIPELINE, (uint64_t)(uintptr_t)pipeline);
                vkDestroyPipeline(*device, pipeline, nullptr);

                UnlinkLookupBucket(lookup_hash, current);
                UnlinkPipelineBucket(pipeline_hash, current);

                entry = FinalPipelineCacheEntry{};
                g_pipeline_cache_free_indices.Add(current);
                return PipelineReleaseResult::Destroyed;
            }

            current = entry.next_in_pipeline_bucket;
        }

        return PipelineReleaseResult::NotFound;
    }

    void PipelineResolver::ClearCacheForDevice(Device *device)
    {
        MutexLock resolver_lock(&g_resolver_mutex);

        if(!device)
            return;

        ValueArray<FinalPipelineCacheEntry> &cache = GetFinalPipelineCache();

        int remaining = 0;
        const int count = cache.GetCount();
        for(int i = 0; i < count; ++i)
        {
            FinalPipelineCacheEntry &entry = cache[i];
            if(!entry.active)
                continue;

            if(entry.device != device)
            {
                ++remaining;
                continue;
            }

            const uint64_t lookup_hash = HashFinalPipelineCacheLookup(
                device, entry.pipeline_layout, entry.key);
            const uint64_t pipeline_hash = HashFinalPipelineInstanceLookup(
                device, entry.pipeline);

            if(entry.pipeline != VK_NULL_HANDLE)
            {
                MLogWarningF(Vulkan,"[PipelineResolver] Leaked VkPipeline 0x{:x} (references={}) on device {:p} being destroyed in ClearCacheForDevice",
                            (unsigned long long)(uintptr_t)entry.pipeline,
                            entry.references,
                            (void *)device);
                device->UntrackObject(VK_OBJECT_TYPE_PIPELINE, (uint64_t)(uintptr_t)entry.pipeline);
                vkDestroyPipeline(*device, entry.pipeline, nullptr);
            }

            UnlinkLookupBucket(lookup_hash, i);
            UnlinkPipelineBucket(pipeline_hash, i);

            entry = FinalPipelineCacheEntry{};
            g_pipeline_cache_free_indices.Add(i);
        }

        MLogInfoF(Vulkan,"[PipelineResolver] Cleared caches for device {:p}. Remaining: {}",
                 (void *)device,
                 remaining);
    }


}//namespace hgl::vulkan
