#include<hgl/log/LogModules.h>
#include<hgl/ecs/support/text/TextRenderPipeline.h>
#include <hgl/vk/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/graph/contracts/DescriptorSetTypeDef.h>
#include<hgl/ecs/core/Context.h>
#include<hgl/ecs/components/TextComponent.h>
#include<hgl/ecs/components/Transform2DComponent.h>
#include<cmath>
#include<hgl/ecs/systems/render/buffer/RenderSceneUBOSystem.h>
#include<hgl/scene/render/RenderContext.h>
#include<hgl/scene/core/GraphicsContext.h>
#include<hgl/scene/ubo/GlobalAddresses.h>
#include<hgl/scene/font/TileFont.h>
#include<hgl/scene/font/FontSource.h>
#include<hgl/scene/font/TextLayoutEngine.h>
#include<hgl/scene/font/TextCharSSBO.h>
#include<hgl/scene/font/CharQuadConfig.h>
#include<hgl/color/Color4ub.h>
#include<hgl/scene/geo/GeometryCreater.h>   // FloatToHalf
#include<hgl/scene/module/TextureManager.h>
#include<hgl/vk/Device.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/mtl/MaterialResolver.h>
#include<hgl/mtl/ScenePassProfileResolver.h>
#include<hgl/vk/VKShaderProgram.h>
#include<hgl/vk/pipeline/VKPipeline.h>
#include<hgl/scene/module/ShaderProgramManager.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/module/SSBOBufferRegistry.h>
#include<hgl/ecs/support/lifecycle/PipelineUseGate.h>
#include<hgl/scene/RootAddressPush.h>
#include<hgl/vk/VKRenderPass.h>
#include<hgl/scene/tile/TileData.h>
#include<hgl/vk/Format.h>
#include<hgl/vk/buffer/Buffer.h>
#include<hgl/vk/CommandBuffer.h>
#include<hgl/vk/VKBindlessTextureManager.h>
#include<hgl/vk/VKRenderTarget.h>   // MakeAttachmentResourceIdentity：纹理用途登记与附件同一身份规则

#include<hgl/mtl/ShaderBufferSources.h>
#include<hgl/common/RenderOptions.h>
#include<hgl/type/String.h>
#include<hgl/type/MemoryUtil.h>
#include<hgl/type/AlignUtil.h>
#include<hgl/debug/DebugChannel.h>
#include<cmath>
#include<algorithm>

#include<hgl/mtl/MtlIncludes.h>



namespace hgl::ecs
{
    namespace
    {
        scene::TileFont* CreateTileFont(scene::RenderContext* rc,
                                        scene::FontSource* fs,
                                        int limit_count,
                                        const VkExtent2D* extent)
        {
            if (!rc || !fs)
                return nullptr;

            auto* gc = rc->GetGraphicsContext();
            if (!gc)
                return nullptr;

            const uint32_t height = fs->IsSDFEnabled()
                ? hgl_align_pow2(fs->GetCharHeight() + 2 + 2 * scene::TEXT_SDF_SPREAD, 4)   //SDF tile 需要四周额外 spread 空间
                : hgl_align_pow2(fs->GetCharHeight() + 2, 4);

            if (limit_count <= 0)
            {
                VkExtent2D ext{1024, 1024};
                if (extent)
                    ext = *extent;

                limit_count = (ext.width / height) * (ext.height / height);
                if (limit_count <= 0)
                    limit_count = 1024;
            }

            auto tm = gc->GetTextureManager();
            if (!tm)
                return nullptr;

            auto* td = tm->CreateTileData(UPF_R8, height, height, limit_count);
            if (!td)
                return nullptr;

            return new scene::TileFont(td, fs);
        }
    }

    void TextRenderPipeline::Shutdown()
    {
        if (!render_context && world)
            render_context = world->Environment().GetRenderContext();

        // L3-4c：资源表非空时必须有完成证明（静默已证明）或设备丢失才能拆。
        // `Shutdown` 失败时保留资源并置推迟标志，宿主可在关闭的可重试阶段再来。
        if (resources_by_font.empty())
        {
            teardown_deferred_ = false;
            teardown_pending_layers_ = 0;
            return;
        }

        auto* graphics_context = render_context ? render_context->GetGraphicsContext() : nullptr;
        auto* device = graphics_context ? graphics_context->GetDevice() : nullptr;

        const bool proven = device
                         && (device->IsQuiesceProven() || device->IsDeviceLost());

        if (!proven && !TeardownResources(false))
        {
            teardown_deferred_ = true;
            teardown_pending_layers_ = static_cast<uint32_t>(resources_by_font.size());

            MLogErrorF(ECSText,"[TextRenderPipeline] teardown deferred: GPU completion not proven (layers={} retained; not destroying live GPU buffers)",
                      teardown_pending_layers_);
            return;
        }

        TeardownResources(true);

        teardown_deferred_ = false;
        teardown_pending_layers_ = 0;
    }

    TextRenderPipeline::~TextRenderPipeline()
    {
        Shutdown();

        if (teardown_deferred_)
        {
            // L3-4c：析构不能把「未证明完成」变成静默释放。这里是 leak-and-report：
            // 资源随对象消失，但必须留下可被验收抓到的记录（设备余额同样会显示残留）。
            MLogErrorF(ECSText,"[TextRenderPipeline] destructor: {} font layer(s) still hold GPU resources (teardown deferred; leak reported, not silently dropped)",
                      teardown_pending_layers_);
            return;
        }
    }

    bool TextRenderPipeline::TeardownResources(bool force)
    {
        if (!render_context && world)
            render_context = world->Environment().GetRenderContext();

        auto* graphics_context = render_context ? render_context->GetGraphicsContext() : nullptr;
        auto* material_manager = graphics_context ? graphics_context->GetMaterialManager() : nullptr;
        auto* buffer_manager = graphics_context ? graphics_context->GetBufferManager() : nullptr;
        auto* texture_registry =
            graphics_context
                ? graphics_context->GetSSBOBufferRegistry()
                : nullptr;
        const uint64_t texture_retire_epoch =
            scene::MaterialTextureConfigurationRetireEpoch(
                world ? world->Environment().GetGraphicsSubmitSerial() : 0u);

        if (!force && !resources_by_font.empty())
            return false;

        for (auto& pair : resources_by_font)
        {
            auto& res = pair.second;

            // L3-4b：被替换下来的旧 SSBO 在析构阶段一律释放（关闭序列保证设备静默
            // 或已丢失）；先放它们，再放当前在用的三表。
            for (int i = 0; i < res.retired_ssbo.GetCount(); ++i)
                hgl::vk::BufferLifecycleAccess::Destroy(res.retired_ssbo[i].buffer);

            res.retired_ssbo.Clear();

            hgl::vk::BufferLifecycleAccess::Destroy(res.mesh_draw_params); res.mesh_draw_params=nullptr;

            // 每字体独立描述符集（多 FontSource 互不覆盖）

            // 三表：先释放视图（其 Unmap 需要 buffer 存活），再释放 L1 vk::Buffer
            res.char_info_view.reset();
            res.char_style_view.reset();
            res.char_instance_view.reset();
            hgl::vk::BufferLifecycleAccess::Destroy(res.char_info_buffer); res.char_info_buffer=nullptr;
            hgl::vk::BufferLifecycleAccess::Destroy(res.char_style_buffer); res.char_style_buffer=nullptr;
            hgl::vk::BufferLifecycleAccess::Destroy(res.char_instance_buffer); res.char_instance_buffer=nullptr;

            if (res.material && material_manager)
            {
                material_manager->Release(res.material);
                res.material = nullptr;
            }


            if (res.texture_configuration.IsValid())
            {
                if (texture_registry
                 && texture_registry->IsMaterialTextureConfigurationValid(
                        res.texture_configuration))
                {
                    texture_registry->RetireMaterialTextureConfiguration(
                        res.texture_configuration,
                        texture_retire_epoch);
                }
                else if (texture_registry)
                {
                    MLogWarningF(ECSText,"[TextRenderPipeline] vk::Texture configuration was already invalid during font teardown");
                }
                else
                {
                    MLogWarningF(ECSText,"[TextRenderPipeline] vk::Texture configuration registry unavailable during font teardown");
                }
                res.texture_configuration = {};
            }

            if (res.material_instance_addresses_buffer && buffer_manager)
            {
                buffer_manager->ReleaseByHandle(res.material_instance_addresses_buffer->GetHandle(), res.material_instance_addresses_buffer->GetBufferKind(), "text-pipeline");
                res.material_instance_addresses_buffer = nullptr;
            }

            if (res.tile_font)
            {
                // c50-font：图集贴图的 bindless 槽**必须先注销**，再丢壳体。
                //
                // 此前这里只 delete TileFont，句柄就永久留在 vk::BindlessTextureManager 的
                // 槽表里（直到设备销毁）：`tex_cache_` 里那条 unique_id → handle 的映射
                // 再没人摘除，槽也不会进退休表。图集本体归 `TextureManager` 所有、
                // 不会被这里销毁，所以注销后槽仍可被下一次装载重新分配。
                if (res.bindless_atlas_handle != 0 && res.tile_font->GetTexture())
                {
                    if (auto *bindless = graphics_context
                            ? graphics_context->GetBindlessTextureManager()
                            : nullptr)
                    {
                        bindless->UnregisterTexture(
                            res.tile_font->GetTexture()->GetUniqueID(),
                            texture_retire_epoch);
                    }
                }

                res.bindless_atlas_handle = 0;

                // b4b：壳体归注册表；这里只提交注销请求（顺序：bindless → 壳体）。
                if (graphics_context)
                {
                    if (auto *font_registry = graphics_context->GetFontSourceRegistry())
                        font_registry->ReleaseTileFont(res.font_handle);
                }

                res.tile_font = nullptr;
            }
        }
        resources_by_font.clear();
        return true;
    }

    const AnsiString TextRenderPipeline::kName{ "Text" };

    const AnsiString& TextRenderPipeline::GetName() const
    {
        return kName;
    }

    ECSContext* TextRenderPipeline::GetWorld() const
    {
        return world;
    }

    bool TextRenderPipeline::PrepareFrame()
    {
        if (!world)
            return false;

        // 键用世界内帧序列号（`RenderFrameCache::frame_serial`，每次 BeginFrame 自增），
        // **不能**用 `ECSContext::Runner().GetFrameIndex()` —— 那是驱动相机的帧槽号，
        // 离屏 pass 恒为固定槽（永不推进）⇒ 同槽的后续帧会被误判为"本帧已准备"。
        const uint32_t frame_index = world->Runner().FrameCache().frame_serial;
        if (prepared_frame_index == frame_index)
            return true;

        frame_texts.Clear();
        frame_inputs.clear();

        world->GetComponents<TextComponent>(frame_texts);

        if (!PrepareFrameResources(frame_graphics_context,
                                   frame_material_manager,
                                   frame_render_pass,
                                   frame_device,
                                   frame_render_target))
            return false;

        prepared_frame_index = frame_index;
        return true;
    }

    void TextRenderPipeline::RunCollect()
    {
        if (!PrepareFrame())
            return;
        frame_inputs.clear();
        BuildInputs(frame_texts, frame_inputs);
    }

    void TextRenderPipeline::RunBuild()
    {
        if (!PrepareFrame())
            return;
        ProcessInputs(frame_inputs,
                      frame_render_pass,
                      frame_device);
    }

    void TextRenderPipeline::RunSync()
    {
        if (!PrepareFrame())
            return;

        // 只清除"本帧已被布局完整消费"的批次内组件脏位；
        // 资源创建失败/布局中止(Begin 失败)的批次保留脏位 ⇒ 下一帧 should_layout 自动重试，
        // 不会把尚未渲染消费的修改悄悄抹掉。
        for (auto &pair : frame_inputs)
        {
            BatchInput &input = pair.second;
            if (!input.processed)
                continue;

            for (TextComponent *text_comp : input.texts)
            {
                if (text_comp)
                    text_comp->ClearAllChanges();
            }
        }

        // 空文本/无字体源的组件不进任何批次：其变更永远不影响排版，直接清掉防脏位堆积
        for (TextComponent *text_comp : frame_texts)
        {
            if (text_comp && (text_comp->GetText().IsEmpty() || !text_comp->GetFontSource()))
                text_comp->ClearAllChanges();
        }
    }

    namespace
    {
        /// L3-4a / c24a-texture-use-reg：Text 用途登记的**唯一**写入口。
        ///
        /// 缓冲与纹理两种来源都收敛到这里：`vk::ResourceUseSet` 只有一处被直写，
        /// 新增来源（纹理图集）因此不会出现第二份「判空/身份/被拒」语义。
        bool RecordTextResourceUse(vk::RenderCmdBuffer *cmd,
                                   const vk::ResourceIdentity &key,
                                   const char *what)
        {
            if (!cmd)
                return false;

            if (!vk::IsUsableResourceIdentity(key))
            {
                MLogErrorF(ECSText,"[TextRenderPipeline] {} 无可用本体身份，放弃本次绘制", what);
                return false;
            }

            vk::ResourceLease lease;
            const vk::FrameDiag diag =
                cmd->RecordResourceUse(key, vk::ResourceUsage::Read, lease);

            if (!diag.Ok() && diag.status != vk::FrameSubmitStatus::Already)
            {
                MLogErrorF(ECSText,"[TextRenderPipeline] {} 用途登记被拒({})，放弃本次绘制",
                          what, diag.reason ? diag.reason : "unknown");
                return false;
            }

            return true;
        }

        /// L3-4a：登记一张 Text 自有缓冲的 Read 用途。
        /// 缓冲尚未创建（本批不含该资源）⇒ 跳过；有缓冲但无本体身份/登记被拒 ⇒ 失败。
        bool RecordTextBufferUse(vk::RenderCmdBuffer *cmd, vk::Buffer *buffer,
                                 const char *what)
        {
            if (!cmd || !buffer)
                return true;

            return RecordTextResourceUse(cmd, buffer->GetResourceIdentity(), what);
        }

        /// c24a-texture-use-reg：登记一张被采样的纹理的 Read 用途。
        /// 纹理缺失（本批不含该资源）⇒ 跳过；有纹理但无本体身份/登记被拒 ⇒ 失败。
        bool RecordTextTextureUse(vk::RenderCmdBuffer *cmd, vk::Texture2D *texture,
                                  const char *what)
        {
            if (!cmd || !texture)
                return true;

            return RecordTextResourceUse(cmd, vk::MakeAttachmentResourceIdentity(texture), what);
        }

        bool RecordTextDrawUses(vk::RenderCmdBuffer *cmd,
                                vk::Buffer *mesh_draw_params,
                                vk::Buffer *material_instance_addresses,
                                vk::Buffer *char_info,
                                vk::Buffer *char_style,
                                vk::Buffer *char_instance,
                                vk::Texture2D *atlas_texture)
        {
            return RecordTextBufferUse(cmd, mesh_draw_params, "Text:mesh_draw_params")
                && RecordTextBufferUse(cmd, material_instance_addresses,
                                       "Text:material_instance_addresses")
                && RecordTextBufferUse(cmd, char_info, "Text:char_info")
                && RecordTextBufferUse(cmd, char_style, "Text:char_style")
                && RecordTextBufferUse(cmd, char_instance, "Text:char_instance")
                && RecordTextTextureUse(cmd, atlas_texture, "Text:font_atlas");
        }
    }//namespace

    namespace
    {
        /**
         * L3-4b：原子替换一张 Text SSBO。
         *
         * 先建候选（SSBO + 映射视图）并校验；只有两者都可用才切换：
         * 旧视图先析构（其 Unmap 需要旧 buffer 仍存活），旧 buffer 交给待销毁表，
         * 由 `FlushRetiredSSBOs` 在静默证明后释放。任何一步失败都不触碰当前资源，
         * 下一帧仍会因容量不足重试。
         */
        /// 三表原子发布：候选先各自创建/映射，全部成功后才统一提交切换。
        template<typename T>
        struct TextSSBOCandidate
        {
            vk::Buffer *buffer = nullptr;
            std::unique_ptr<vk::ArrayView<T>> view;
        };

        template<typename T>
        void DiscardTextSSBOCandidate(TextSSBOCandidate<T> &candidate)
        {
            candidate.view.reset();          // 先解除映射，再销毁候选 buffer
            if (candidate.buffer)
                hgl::vk::BufferLifecycleAccess::Destroy(candidate.buffer);
            candidate.buffer = nullptr;
        }

        template<typename T>
        bool PrepareTextSSBO(vk::Device *device,
                             const char *name,
                             const size_t element_count,
                             TextSSBOCandidate<T> &out_candidate)
        {
            DiscardTextSSBOCandidate(out_candidate);
            if (!device || element_count == 0)
                return false;

            const VkDeviceSize bytes =
                static_cast<VkDeviceSize>(element_count) * sizeof(T);

            vk::Buffer *candidate = device->CreateSSBO(name, bytes);
            if (!candidate)
            {
                MLogErrorF(ECSText,"[TextRenderPipeline] {} 扩容失败：SSBO 创建失败（bytes={}）",
                          name, static_cast<unsigned long long>(bytes));
                return false;
            }

            out_candidate.buffer = candidate;
            out_candidate.view.reset(
                vk::ArrayView<T>::Create(candidate, static_cast<uint32_t>(element_count)));

            if (!out_candidate.view || !out_candidate.view->IsValid())
            {
                MLogErrorF(ECSText,"[TextRenderPipeline] {} 扩容失败：映射视图无效", name);
                DiscardTextSSBOCandidate(out_candidate);
                return false;
            }
            return true;
        }

        template<typename T>
        void CommitTextSSBO(TextSSBOCandidate<T> &candidate,
                            vk::Buffer *&slot_buffer,
                            std::unique_ptr<vk::ArrayView<T>> &slot_view,
                            ValueArray<TextRenderPipeline::RetiredTextSSBO> &retired,
                            const uint64_t ready_epoch)
        {
            // 旧视图先死（Unmap 需要旧 buffer 存活），旧 buffer 连同退休阈值进入待销毁表。
            slot_view.reset();
            if (slot_buffer)
                retired.Add({ slot_buffer, ready_epoch });
            slot_buffer = candidate.buffer;
            slot_view = std::move(candidate.view);
            candidate.buffer = nullptr;
        }
    }//namespace

    void TextRenderPipeline::FlushRetiredSSBOs(vk::Device *device)
    {
        if (!device)
            return;

        // 两条放行证据，取并集：
        //   1. 无凭据路径（关闭/丢设备）：静默已证明或设备已丢失 ⇒ 全部放行；
        //   2. 运行期主路径：条目的 `ready_epoch` 已被**已证明完成**水位线越过。
        //
        // 口径（R3-G）：水位来自主图形队列的连续前缀证明，**不是**帧计数，
        // 也不是「已成功提交」计数本身（后者只用于排期，不用于回收）。
        const bool proof_all = device->IsQuiesceProven() || device->IsDeviceLost();

        const uint64_t proven_completed = proof_all
            ? UINT64_MAX
            : (world ? world->Environment().GetProvenCompletedSerial() : 0ull);

        for (auto &pair : resources_by_font)
        {
            auto &res = pair.second;

            int kept = 0;

            for (int i = 0; i < res.retired_ssbo.GetCount(); ++i)
            {
                const RetiredTextSSBO &entry = res.retired_ssbo[i];

                // `proven_completed == 0`（无凭据）时，任何有限阈值都不会被判到期，
                // 只有 `ready_epoch == UINT64_MAX` 的条目会一直挂到静默/丢设备。
                if (entry.buffer && entry.ready_epoch <= proven_completed)
                {
                    hgl::vk::BufferLifecycleAccess::Destroy(entry.buffer);
                    continue;
                }

                res.retired_ssbo[kept++] = entry;
            }

            if (kept != res.retired_ssbo.GetCount())
                res.retired_ssbo.Delete(kept, res.retired_ssbo.GetCount() - kept);
        }
    }

    bool TextRenderPipeline::GetResourceStats(const hgl::FontAggregateHandle font_handle,
                                               const ::hgl::mtl::RenderLayer layer,
                                               TextResourceStats &out) const
    {
        out = TextResourceStats{};
        const auto it = resources_by_font.find(TextLayerKey{font_handle, layer});
        if (it == resources_by_font.end())
            return false;

        const RenderResources &res = it->second;
        out.draw_char_count = res.last_draw_char_count;
        out.char_info_capacity = (res.char_info_view && res.char_info_view->IsValid())
            ? static_cast<uint32_t>(res.char_info_view->GetCount()) : 0u;
        out.char_style_capacity = (res.char_style_view && res.char_style_view->IsValid())
            ? static_cast<uint32_t>(res.char_style_view->GetCount()) : 0u;
        out.char_instance_capacity = (res.char_instance_view && res.char_instance_view->IsValid())
            ? static_cast<uint32_t>(res.char_instance_view->GetCount()) : 0u;
        out.retired_ssbo_count = static_cast<uint32_t>(res.retired_ssbo.GetCount());
        return true;
    }

    void TextRenderPipeline::Render(vk::RenderCmdBuffer* cmd)
    {
        RenderLayer(cmd, ::hgl::mtl::RenderLayer::UI2D);
    }

    void TextRenderPipeline::RenderLayer(vk::RenderCmdBuffer* cmd, ::hgl::mtl::RenderLayer layer)
    {
        if (!cmd)
            return;

        if (world && world->Runner().PassScope().IsCardShadowLayerPass())
            return;

        // 深度专用 pass（CSM 级联等：vk::RenderPass 颜色附件数 0）里不得绘制文字。
        // 文字片元着色器静态写 outColor ⇒ Vulkan 硬性要求 VkRenderingInfo 有对应颜色附件
        // （VUID-interface 的 "writes to outColor but no pColorAttachment"）；即便管线
        // 正是为该 pass 建的也不合法（`MakeAlpha2DConfig()` 的 alpha blend 不让
        // `strip_fragment_shader` 生效）。文字属 UI 层，本就与阴影贴图无关 ⇒ 整段跳过。
        if (vk::RenderPass* active_pass = ResolveActiveRenderPass())
        {
            if (active_pass->GetColorCount() == 0)
                return;
        }

        const bool text_trace = ULRE_DEBUG_ON(Text);

        for (auto &pair : resources_by_font)
        {
            if (pair.first.layer != layer)
                continue;

            auto &res = pair.second;

            if (text_trace)
                MLogInfoF(ECSText, "[TextTrace] font draw: chars={} pipeline={:p} material={:p}",
                          res.last_draw_char_count,
                          (void *)res.pipeline, (void *)res.material);

            if (res.last_draw_char_count == 0)
                continue;

            // ── GPU path: CharQuad mesh shader generates quads ──────────
            if (!res.pipeline || !res.material)
                continue;

            // C03：先登记管线本体 Read 用途，失败即放弃本次绘制。
            if (!detail::RecordPipelineReadUse(cmd, res.pipeline_handle, "text-pipeline"))
                continue;

            cmd->BindPipeline(res.pipeline);

            // EDS 1/2/3：pipeline 只保留 shader 部分——文字材质状态（alpha blend）渲染侧动态应用。
            // 状态取自建管线时留存的那份配置（管线对象上已不存渲染状态）。
            cmd->ApplyPipelineState(res.pipeline_config);

            // RootAddresses push constant：每字体一次（draw 前）。mesh shader 经
            // pc_root.addr_batch_mesh_draw_params 解引用参数表 row 0；文本三表地址和
            // mtl_data_addrs 行表均经 pc_root 传入。文本 shader 的 MTL_TEX(0)
            // 从该地址表取得当前字体图集的独立引用行。
            // 相机行号（槽号 * 槽总数 + 本帧槽），着色器用它索引 cameras[]
            const uint32_t active_cam_row = world ? world->GetActiveCameraRow() : 0;

            // 全局地址表基址 = 本次 push 的根入口（render_context 在本函数后段才赋值，
            // 故先取已有值，缺失时回退到 world 的 RenderContext）
            scene::RenderContext *addr_rc = render_context;
            if (!addr_rc && world)
                addr_rc = world->Environment().GetRenderContext();
            scene::GraphicsContext *addr_gc = addr_rc ? addr_rc->GetGraphicsContext() : nullptr;
            // 表按帧槽多份：用本批次所属帧槽（= active_cam_row 的低位）取本槽表地址。
            const uint64_t addr_global_addresses =
                addr_gc ? addr_gc->GetGlobalAddressesAddress() : 0;

            // L3-4a：Text 的每张表都经 BDA push 给 shader，必须先登记 Read 用途。
            // 任一登记失败 ⇒ 放弃本字体层本帧的 draw，绝不发出依赖未登记用途的工作。
            if (!RecordTextDrawUses(cmd,
                                    res.mesh_draw_params,
                                    res.material_instance_addresses_buffer,
                                    res.char_info_buffer,
                                    res.char_style_buffer,
                                    res.char_instance_buffer,
                                    res.tile_font ? res.tile_font->GetTileData()->GetTexture() : nullptr))
            {
                MLogErrorF(ECSText,"[TextRenderPipeline] 字体层用途登记失败，跳过本次绘制（chars={}）",
                          res.last_draw_char_count);
                continue;
            }

            scene::PushRootAddresses(
                cmd,
                frame_device,
                res.material->GetPipelineLayout(),
                addr_global_addresses,
                world ? world->GPUResources().GetWorldAddressesAddress() : 0,
                res.mesh_draw_params ? res.mesh_draw_params->GetGPUBuffer() : nullptr,
                nullptr, nullptr,
                res.material_instance_addresses_buffer
                    ? res.material_instance_addresses_buffer->GetGPUBuffer()
                    : nullptr,
                res.texture_pool_base,
                res.char_info_buffer     ? res.char_info_buffer->GetGPUBuffer() : nullptr,
                res.char_style_buffer    ? res.char_style_buffer->GetGPUBuffer() : nullptr,
                res.char_instance_buffer ? res.char_instance_buffer->GetGPUBuffer() : nullptr,
                active_cam_row);

            // 文本三表/mesh_draw_params/mtl_data_addrs 已全走 pc_root（BDA）——
            // 无 PerObject descriptor 可绑（A5-2）；Scene/Bindless 全局集下方绑定

            // 全局集（Scene/Bindless）绑定：每 cmd 首绑一次（守卫），重复调用跳过。
            if (auto* gc = render_context ? render_context->GetGraphicsContext() : nullptr)
                gc->BindGlobalDescriptorSets(cmd, res.material->GetPipelineLayout());

            // CharQuad dispatch：每工作组 TEXT_CHARQUAD_MAX_INVOCATIONS 字符。
            // 本处固定按该常量算组数——它不回读 shader 的 local_size_x，因此
            // 生成侧必须**锁死**同一数值（MaterialProgramAssembler::ResolveMeshStageMode
            // 拒绝任何更小的 group size），否则尾部字符会整段漏画且无报错。
            const uint32_t char_count = res.last_draw_char_count;
            const uint32_t group_count = (char_count + ::hgl::mtl::TEXT_CHARQUAD_MAX_INVOCATIONS - 1u)
                                        / ::hgl::mtl::TEXT_CHARQUAD_MAX_INVOCATIONS;
            cmd->DrawMeshTasks(group_count);
        }
    }

    TextRenderPipeline::RenderResources* TextRenderPipeline::GetOrCreateResources(const TextLayerKey& key,
                                                                                  uint32_t estimate_chars)
    {
        if (!key.font_handle.IsValid())
            return nullptr;

        if (!render_context && world)
            render_context = world->Environment().GetRenderContext();

        auto* graphics_context = render_context ? render_context->GetGraphicsContext() : nullptr;
        if (!graphics_context && world)
            graphics_context = world->Environment().GetGraphicsContext();

        if (!render_context || !graphics_context)
            return nullptr;

        // b4b：聚合体由注册表唯一拥有。这里取一份**函数内**借用用于建壳体；
        // 一旦壳体被注册表接管，它自己会持有一份借用，确保聚合体不会先于壳体回收。
        scene::FontSourceRegistry* font_registry = graphics_context->GetFontSourceRegistry();
        if (!font_registry)
            return nullptr;

        scene::FontAggregateBorrow font_borrow = font_registry->Borrow(key.font_handle);
        scene::FontSource* font_source = font_borrow ? font_borrow.Get() : nullptr;

        if (!font_source)
        {
            MLogWarningF(ECSText,"[TextRenderPipeline] 字体聚合体解析失败（身份已失效），跳过该图层");
            return nullptr;
        }

        if (auto it = resources_by_font.find(key); it != resources_by_font.end())
        {
            return &it->second;
        }

        RenderResources resources;
        scene::ShaderProgramManager* material_manager = nullptr;
        scene::BufferManager* buffer_manager = nullptr;

        struct BuildGuard
        {
            scene::ShaderProgramManager* material_manager = nullptr;
            vk::ShaderProgram* material = nullptr;
            scene::BufferManager* buffer_manager = nullptr;
            scene::SSBOBufferRegistry* texture_registry = nullptr;
            scene::MaterialTextureConfigurationAllocation
                texture_configuration;
            uint64_t texture_retire_epoch = 0;
            vk::Buffer* material_instance_addresses_buffer =
                nullptr;
            /// b4b：壳体在建好之后、被注册表接管之前由本守卫负责回滚销毁。
            scene::FontSourceRegistry* font_registry = nullptr;
            scene::TileFont* tile_font = nullptr;
            bool committed = false;

            ~BuildGuard()
            {
                if (committed)
                    return;

                if (tile_font && font_registry)
                    font_registry->DestroyUnadoptedTileFont(tile_font);

                tile_font = nullptr;

                if (texture_configuration.IsValid()
                 && texture_registry
                 && texture_registry->IsMaterialTextureConfigurationValid(
                        texture_configuration))
                {
                    texture_registry->RetireMaterialTextureConfiguration(
                        texture_configuration,
                        texture_retire_epoch);
                }

                if (material_instance_addresses_buffer && buffer_manager)
                {
                    buffer_manager->ReleaseByHandle(material_instance_addresses_buffer->GetHandle(), material_instance_addresses_buffer->GetBufferKind(), "text-pipeline");
                }


                if (material && material_manager)
                    material_manager->Release(material);
            }
        } guard;

        const int limit_count = static_cast<int>((estimate_chars > 0) ? estimate_chars : 256);
        VkExtent2D extent{1024, 1024};
        if (world)
        {
            auto* target = world->Environment().GetRenderTarget();
            if (target)
                extent = target->GetExtent();
        }

        guard.font_registry = font_registry;
        guard.tile_font = CreateTileFont(render_context, font_source, limit_count, &extent);
        if (!guard.tile_font)
        {
            return nullptr;
        }
        ::hgl::mtl::MaterialRecipe recipe{};
        // SDF 与原始位图走不同解码路径：**领域相同（Text2D）**，差别只在采样器预设与
        // 编译宏 —— 即「同一领域的两种表面形态」，由配方覆盖项表达（整表替换契约预设）。
        recipe.domain = ::hgl::mtl::MaterialDomain::Text2D;
        if (!font_source->IsSDFEnabled())
        {
            // 位图形态：最近邻采样、无 SDF 解码宏。
            recipe.has_sampler_names = true;
            recipe.sampler_names = { "Nearest" };
            recipe.has_compile_defines = true;
            recipe.compile_defines.clear();
        }
        recipe.render_state_overrides.pipeline_config = ::hgl::mtl::MakeSolid2DConfig();

        material_manager = graphics_context->GetMaterialManager();
        if (!material_manager)
            return nullptr;

        guard.material_manager = material_manager;

        {
            ::hgl::mtl::MaterialBuildRequest mtl_request{};
            mtl_request.recipe = recipe;
            mtl_request.primitive_type = graph::PrimitiveType::Triangles;
            // CharQuad mode: no geometry_vertex_format needed (self-declares SSBOs)
            ::hgl::mtl::PassProfileValidationDiagnostic template_diagnostic{};
            if (!::hgl::mtl::ResolveScenePassProfileRequest(
                    ::hgl::mtl::PassProfileID::ForwardUnlit,
                    graph::ShaderStage::Fragment,
                    ::hgl::mtl::MakeForwardUnlitProfile(),
                    mtl_request.render_template_request, template_diagnostic))
                return nullptr;
            guard.material = material_manager->AcquireShaderProgram(mtl_request);
        }
        if (!guard.material)
        {
            return nullptr;
        }

        buffer_manager = graphics_context->GetBufferManager();
        if (!buffer_manager)
        {
            return nullptr;
        }

        guard.buffer_manager = buffer_manager;

        // 注意：不向 RenderSceneUBOSystem 注册——text 渲染完全自足：
        // Scene(0)/Bindless(1) 全局集由 Render 每帧自绑；行表/材质数据全走 pc_root
        //（BDA）——无 per-material 描述符、无 domain 解析（A6 终态两集）。

        // 将字库图集注册进全局 bindless 纹理池，并写入文本材质自己的
        // MaterialTextureReferencePool 行。CharQuad 固定使用 dataIndex 0。
        auto *bindless_mgr = render_context->GetManager<vk::BindlessTextureManager>();
        if (!bindless_mgr || !bindless_mgr->IsValid())
        {
            return nullptr;
        }

        const uint32_t atlas_handle = bindless_mgr->RegisterTexture(guard.tile_font->GetTexture());
        if (atlas_handle == 0)
        {
            return nullptr;
        }

        resources.bindless_atlas_handle = atlas_handle;

        ::hgl::mtl::ResolvedMaterial text_definition{};
        if (!::hgl::mtl::ResolveMaterialFromRecipe(
                recipe,
                text_definition))
        {
            MLogErrorF(ECSText,"[TextRenderPipeline] Text material definition lookup failed: recipe={} domain={}",
                recipe.recipe_name.c_str(),
                ::hgl::mtl::GetMaterialDomainName(recipe.domain));
            return nullptr;
        }

        ::hgl::mtl::MaterialTextureReferenceLayout texture_layout{};
        const int atlas_texture_index =
            ::hgl::mtl::FindMaterialTextureDeclaration(
                text_definition,
                "base_color");
        if (!::hgl::mtl::BuildMaterialTextureReferenceLayout(
                text_definition,
                texture_layout)
         || texture_layout.reference_count != 1
         || atlas_texture_index != 0)
        {
            MLogErrorF(ECSText,"[TextRenderPipeline] Text material must declare base_color as its only texture reference");
            return nullptr;
        }

        auto *texture_registry =
            graphics_context->GetSSBOBufferRegistry();
        if (!texture_registry)
        {
            MLogErrorF(ECSText,"[TextRenderPipeline] vk::Texture configuration registry unavailable");
            return nullptr;
        }
        // R3-G：退休基准与 RenderCollect 同口径（成功提交数，不是帧计数）。
        // rh7-material-runtime-retire：收割改由每帧退休泵
        // MaterialRuntimeTable::CollectRetiredTextureConfigurations 按「已证明完成」
        // 水位线驱动；world 缺失（CPU 测试）时凭据时钟为 0，退休行永不回收（fail-closed）。
        const uint64_t graphics_submit_serial =
            world ? world->Environment().GetGraphicsSubmitSerial() : 0u;

        guard.texture_registry = texture_registry;
        guard.texture_retire_epoch =
            scene::MaterialTextureConfigurationRetireEpoch(graphics_submit_serial);
        if (!texture_registry->AcquireMaterialTextureConfiguration(
                text_definition,
                texture_layout,
                guard.texture_configuration))
        {
            MLogErrorF(ECSText,"[TextRenderPipeline] Text texture configuration capacity exhausted");
            return nullptr;
        }

        const ::hgl::mtl::MaterialTextureReference atlas_reference{
            atlas_handle,
            0u};
        if (!texture_registry->WriteMaterialTextureConfiguration(
                guard.texture_configuration,
                &atlas_reference,
                1))
        {
            MLogErrorF(ECSText,"[TextRenderPipeline] Failed to write text texture configuration");
            return nullptr;
        }

        // CharQuad still consumes a one-row MaterialInstanceAddresses table,
        // but it now addresses only the independent texture-reference row.
        constexpr uint32_t data_index_row_bytes =
            sizeof(::hgl::mtl::MaterialInstanceAddresses);

        guard.material_instance_addresses_buffer =
            buffer_manager->CreateSSBO(
                "Text2D_MaterialInstanceAddresses",
                data_index_row_bytes,
                vk::SharingMode::Exclusive);
        if (!guard.material_instance_addresses_buffer)
        {
            return nullptr;
        }

        const uint64_t texture_pool_base = guard.texture_configuration.gpu_row
            - uint64_t(guard.texture_configuration.row_index) * uint64_t(guard.texture_configuration.row_stride);

        {
            const ::hgl::mtl::MaterialInstanceAddresses address_row{
                0u,
                guard.texture_configuration.row_index};
            guard.material_instance_addresses_buffer->GetGPUBuffer()->Write(
                &address_row,
                0,
                sizeof(address_row));
        }

        resources.texture_configuration = guard.texture_configuration;
        guard.texture_configuration = {};
        resources.material_instance_addresses_buffer =
            guard.material_instance_addresses_buffer;
        guard.material_instance_addresses_buffer = nullptr;
        resources.texture_pool_base = texture_pool_base;

        // b4b：壳体所有权交给注册表（唯一所有者）；资源桶只留非拥有观察指针。
        if (!font_registry->AdoptTileFont(key.font_handle, guard.tile_font))
        {
            MLogErrorF(ECSText,"[TextRenderPipeline] 图集壳体接管失败，放弃本次资源构建");
            return nullptr;      // guard 负责回滚壳体与其余部分
        }

        resources.tile_font   = guard.tile_font;
        resources.font_handle = key.font_handle;
        guard.tile_font       = nullptr;
        resources.material = guard.material;
        guard.committed = true;

        resources_by_font.emplace(key, std::move(resources));

        if (ULRE_DEBUG_ON(Text))
            MLogInfoF(ECSText,"[TextTrace] font resources created: atlas_handle={}", resources.bindless_atlas_handle);

        return &resources_by_font.find(key)->second;
    }

    bool TextRenderPipeline::PrepareFrameResources(scene::GraphicsContext*& graphics_context,
                                                   scene::ShaderProgramManager*& material_manager,
                                                   vk::RenderPass*& render_pass,
                                                   vk::Device*& device,
                                                   vk::IRenderTarget*& render_target)
    {
        if (!world)
            return false;

        if (!render_context)
            render_context = world->Environment().GetRenderContext();

        if (!render_context)
            return false;

        graphics_context = render_context ? render_context->GetGraphicsContext() : nullptr;
        if (!graphics_context && world)
            graphics_context = world->Environment().GetGraphicsContext();

        device = graphics_context ? graphics_context->GetDevice() : nullptr;
        if (!device)
            return false;

        material_manager = graphics_context ? graphics_context->GetMaterialManager() : nullptr;

        // 当前渲染目标唯一权威：world->Environment().GetRenderTarget()（RenderContext 副本已删除）
        render_target = world ? world->Environment().GetRenderTarget() : nullptr;

        render_pass = render_target ? render_target->GetRenderPass() : nullptr;

        if (!material_manager || !render_pass)
            return false;

        return true;
    }

    vk::RenderPass* TextRenderPipeline::ResolveActiveRenderPass() const
    {
        // 当前渲染目标唯一权威：world->Environment().GetRenderTarget()（`RenderTo` 期间它指向本次离屏 RT）
        vk::IRenderTarget* active_target = world ? world->Environment().GetRenderTarget() : nullptr;
        return active_target ? active_target->GetRenderPass() : nullptr;
    }

    void TextRenderPipeline::BuildInputs(ValueArray<TextComponent *> &texts,
                                         std::unordered_map<TextLayerKey, BatchInput, TextLayerKeyHash>& inputs)
    {
        for (TextComponent *text_comp : texts)
        {
            if (!text_comp || text_comp->GetText().IsEmpty())
                continue;

            Entity* owner = text_comp->GetOwner();

            // 2D 层级 bridge：宿主若有 Transform2DComponent，世界坐标取整同步到
            // 排版起点（值变化才 SetStartPosition，避免每帧误置 Layout 脏位）
            if (owner)
            {
                if (auto *t2 = owner->GetComponent<Transform2DComponent>())
                {
                    const math::Vector2f &wp = t2->GetWorldPosition();
                    scene::layout::TEXT_COORD_VEC pos;
                    pos.x = static_cast<int>(std::lround(wp.x));
                    pos.y = static_cast<int>(std::lround(wp.y));
                    if (pos != text_comp->GetStartPosition())
                        text_comp->SetStartPosition(pos);
                }
            }

            const hgl::FontAggregateHandle font_handle = text_comp->GetFontHandle();
            if (!font_handle.IsValid())
                continue;

            const TextLayerKey key{ font_handle, text_comp->GetRenderLayer() };
            if (inputs.find(key) == inputs.end())
            {
                BatchInput bi;
                bi.font_handle  = font_handle;
                bi.render_layer = key.layer;
                inputs.emplace(key, std::move(bi));
            }

            auto& input = inputs[key];
            input.texts.push_back(text_comp);
            input.total_chars += text_comp->GetText().Length();

            // 去重收集 CharStyle，分配 style_id
            const auto& cs = text_comp->GetCharStyle();
            uint16_t style_id = 0;
            auto it_found = std::find(input.styles.begin(), input.styles.end(), cs);
            if (it_found == input.styles.end())
            {
                style_id = static_cast<uint16_t>(input.styles.size());
                input.styles.push_back(cs);
            }
            else
            {
                style_id = static_cast<uint16_t>(std::distance(input.styles.begin(), it_found));
            }

            input.style_ids.push_back(style_id);

            if (text_comp->GetChangeMask() != 0)
                input.dirty = true;
        }
    }

    void TextRenderPipeline::ProcessInputs(std::unordered_map<TextLayerKey, BatchInput, TextLayerKeyHash>& inputs,
                                           vk::RenderPass* render_pass,
                                           vk::Device* device)
    {
        // L3-4b / L3-text-watermark：每帧开头尝试回收「上一轮替换下来的旧 SSBO」。
        // 已证明完成水位越过的条目当场销毁；无凭据/未越过的保持挂起（宁可留着，
        // 也不释放仍被读取的内存）。
        FlushRetiredSSBOs(device);

        // 本帧排期用的凭据（成功提交序号，R3-G 口径；0 = 无凭据 ⇒ 排期退化为永久挂起）。
        const uint64_t graphics_submit_serial =
            world ? world->Environment().GetGraphicsSubmitSerial() : 0ull;

        for (auto& pair : inputs)
        {
            auto& input = pair.second;

            if (!input.font_handle.IsValid() || input.texts.empty())
                continue;

            auto* resources = GetOrCreateResources({ input.font_handle, input.render_layer },
                                                   input.total_chars);
            if (!resources)
                continue;

            const bool font_changed = !resources->tile_font;
            const bool style_changed = font_changed || (resources->styles != input.styles);

            if (style_changed)
            {
                resources->styles = input.styles;
                input.dirty = true;
            }

            // 管线与 vk::RenderPass 是**绑定关系**：`VkPipelineRenderingCreateInfo` 里的
            // colorAttachmentCount / colorAttachmentFormats / depthAttachmentFormat 全部取自
            // 建它时那个 vk::RenderPass ⇒ 同一份 `pipeline` 不能跨 pass 复用。
            // 一个世界每帧会走多个 pass（CSM 级联 = 0 颜色附件、主 pass = 1 颜色附件），
            // 若只在 `pipeline == nullptr` 时建，则**第一个** pass（阴影）建的管线会被后续
            // 主 pass 一直沿用 ⇒ vkCmdDrawMeshTasks 报 VUID-pColorAttachments-08963 /
            // colorAttachmentCount-06179 / dynamicRenderingUnusedAttachments-08914。
            // ⇒ 判据必须带上 vk::RenderPass 指针。同 pass 反复进入无成本：
            // `CreatePipelineForProgram` 自带 (program_digest, strip_fragment_shader) 备忘。
            // 深度专用 pass（颜色附件数 0）**不建管线**：`RenderLayer` 在该 pass 直接跳过绘制
            // （见其守卫），建了也用不上，反而把 `pipeline_render_pass` 拉到该 pass 上。
            if (render_pass && resources->material && render_pass->GetColorCount() > 0
                && resources->pipeline_render_pass != render_pass)
            {
                // CharQuad mesh shader self-declares all vertex SSBOs; no geometry_vertex_format
                // EDS 1/2/3：管线只带 shader 部分 ⇒ 这份配置随资源留存，绘制期动态下发。
                resources->pipeline_config = ::hgl::mtl::MakeAlpha2DConfig();
                // 层级只影响提交时机（由哪个系统绘制），不影响混合/深度状态：
                // MakeAlpha2DConfig 默认 UI2D，这里按本桶实际层级覆盖。
                resources->pipeline_config.render_layer = input.render_layer;
                resources->pipeline = render_pass->CreatePipeline(resources->material,
                                                                  resources->pipeline_config);
                resources->pipeline_render_pass = resources->pipeline ? render_pass : nullptr;
                resources->pipeline_handle = resources->pipeline
                    ? render_pass->HandleOfPipeline(resources->pipeline)
                    : PipelineHandle();
                if (!resources->pipeline)
                    MLogErrorF(ECSText,"[TextRenderPipeline] Failed to create GPU text pipeline");
            }

            const bool should_layout = input.dirty ||
                                       resources->last_draw_char_count == 0 ||
                                       resources->last_string_count != static_cast<uint32_t>(input.texts.size());

            if (should_layout)
            {
                scene::layout::TextLayout layout_engine(resources->tile_font);
                if (layout_engine.Begin(&resources->chars_sets, input.total_chars))
                {
                    for (size_t ti = 0; ti < input.texts.size(); ++ti)
                    {
                        const auto* text_comp = input.texts[ti];
                        const uint16_t comp_style_id = (ti < input.style_ids.size()) ? input.style_ids[ti] : 0;
                        const scene::layout::CharStyle* comp_char_style =
                            (comp_style_id < static_cast<uint16_t>(input.styles.size()))
                            ? &input.styles[comp_style_id] : nullptr;

                        scene::layout::TextDrawStyle draw_style;
                        scene::layout::BuildDrawStyle(draw_style,
                                                      text_comp->GetParagraphStyle(),
                                                      text_comp->GetStartPosition(),
                                                      resources->tile_font->GetFontSource()->GetCharHeight(),
                                                      comp_style_id,
                                                      comp_char_style);

                        layout_engine.AddString(text_comp->GetText(), draw_style, &text_comp->GetDecorationSpans());
                    }

                    const int draw_count = layout_engine.End();

                    if (draw_count > 0)
                    {
                        const uint32_t new_char_count = static_cast<uint32_t>(draw_count);
                        bool published = false;

                        if (!device)
                        {
                            // 无 GPU 设备的纯 CPU 夹具：保持旧语义，仅提交逻辑版本。
                            published = true;
                        }
                        else
                        {
                            const auto& unique_chars = layout_engine.GetCharInfoTable();
                            const auto& gpu_instances = layout_engine.GetGpuCharInstances();

                            uint32_t shadow_uv_offset = 0;
                            {
                                const float off_px = 0.05f * static_cast<float>(
                                    resources->tile_font->GetFontSource()->GetCharHeight());
                                auto* atlas = resources->tile_font->GetTileData()->GetTexture();

                                if (atlas && atlas->GetWidth() > 0 && atlas->GetHeight() > 0)
                                {
                                    const float du = off_px / static_cast<float>(atlas->GetWidth());
                                    const float dv = off_px / static_cast<float>(atlas->GetHeight());

                                    shadow_uv_offset = (static_cast<uint32_t>(scene::FloatToHalf(dv)) << 16)
                                                     |  static_cast<uint32_t>(scene::FloatToHalf(du));
                                }
                            }

                            std::vector<scene::layout::CharStyle> upload_styles;
                            if (resources->styles.empty())
                            {
                                scene::layout::CharStyle s{};
                                s.text_color    = 0xFFFFFFFF;
                                s.outline_color = 0;
                                s.shadow_color  = 0xFF000000;
                                s.flags         = 0;
                                s.italic        = 0.0f;
                                s.bold_px       = 0.0f;
                                s.outline_px    = 0.0f;
                                s.shadow_uv_offset = 0;
                                s.scale           = 1.0f;
                                s.rotation        = 0;
                                upload_styles.push_back(s);
                            }
                            else
                            {
                                upload_styles = resources->styles;
                            }
                            for (auto& s : upload_styles)
                            {
                                s.shadow_uv_offset = shadow_uv_offset;
                                s.outline_px = std::min(s.outline_px, static_cast<float>(scene::TEXT_SDF_SPREAD));
                            }

                            const bool need_rebuild_char_info = !resources->char_info_view || resources->char_info_view->GetCount() < unique_chars.size();
                            const bool need_rebuild_style     = !resources->char_style_view || resources->char_style_view->GetCount() < upload_styles.size();
                            const bool need_rebuild_instance  = !resources->char_instance_view || resources->char_instance_view->GetCount() < gpu_instances.size();

                            const uint64_t ssbo_retire_epoch =
                                scene::MaterialTextureConfigurationRetireEpoch(graphics_submit_serial);

                            TextSSBOCandidate<scene::layout::TextCharInfo> info_candidate;
                            TextSSBOCandidate<scene::layout::CharStyle> style_candidate;
                            TextSSBOCandidate<scene::layout::CharInstance> instance_candidate;

                            bool prepared = true;
                            auto consume_fault = [this](const int table_index) -> bool
                            {
                                if (fail_next_rebuild_table_ != table_index)
                                    return false;
                                fail_next_rebuild_table_ = -1;
                                MLogWarningF(ECSText,"[TextRenderPipeline] 测试注入：表 {} 候选准备失败", table_index);
                                return true;
                            };

                            // 1) 所有需要扩容的表先建候选：任一失败都丢弃全部候选，旧表完全不动。
                            if (prepared && need_rebuild_char_info)
                            {
                                if (consume_fault(0)
                                 || !PrepareTextSSBO(device, "ECS:Text:CharInfo",
                                                     unique_chars.size(), info_candidate))
                                    prepared = false;
                            }
                            if (prepared && need_rebuild_style)
                            {
                                if (consume_fault(1)
                                 || !PrepareTextSSBO(device, "ECS:Text:CharStyle",
                                                     upload_styles.size(), style_candidate))
                                    prepared = false;
                            }
                            if (prepared && need_rebuild_instance)
                            {
                                if (consume_fault(2)
                                 || !PrepareTextSSBO(device, "ECS:Text:CharInstance",
                                                     gpu_instances.size(), instance_candidate))
                                    prepared = false;
                            }

                            // 2) 不需要扩容的表必须已有有效可写视图，否则视为失败（不混合新旧版本）。
                            if (prepared && !need_rebuild_char_info
                             && !(resources->char_info_view && resources->char_info_view->IsValid()
                               && resources->char_info_view->GetData()))
                                prepared = false;
                            if (prepared && !need_rebuild_style
                             && !(resources->char_style_view && resources->char_style_view->IsValid()
                               && resources->char_style_view->GetData()))
                                prepared = false;
                            if (prepared && !need_rebuild_instance
                             && !(resources->char_instance_view && resources->char_instance_view->IsValid()
                               && resources->char_instance_view->GetData()))
                                prepared = false;

                            // 3) 先确保参数行缓冲可用并完成映射；映射失败同样在提交三表前失败。
                            ::hgl::mtl::MeshDrawParams *param_row = nullptr;
                            vk::GPUBuffer *param_gpu = nullptr;
                            if (prepared)
                            {
                                if (!resources->mesh_draw_params)
                                    resources->mesh_draw_params = device->CreateSSBO(
                                        "ECS:Text:MeshDrawParams", sizeof(::hgl::mtl::MeshDrawParams));
                                param_gpu = resources->mesh_draw_params
                                    ? resources->mesh_draw_params->GetGPUBuffer() : nullptr;
                                param_row = param_gpu
                                    ? static_cast<::hgl::mtl::MeshDrawParams *>(
                                        param_gpu->Map(0, sizeof(::hgl::mtl::MeshDrawParams)))
                                    : nullptr;
                                if (!param_row)
                                    prepared = false;
                            }

                            if (prepared)
                            {
                                // 4) 所有候选与参数行就绪：原子提交三表替换，随后写数据。
                                if (need_rebuild_char_info)
                                    CommitTextSSBO(info_candidate, resources->char_info_buffer,
                                                   resources->char_info_view, resources->retired_ssbo, ssbo_retire_epoch);
                                if (need_rebuild_style)
                                    CommitTextSSBO(style_candidate, resources->char_style_buffer,
                                                   resources->char_style_view, resources->retired_ssbo, ssbo_retire_epoch);
                                if (need_rebuild_instance)
                                    CommitTextSSBO(instance_candidate, resources->char_instance_buffer,
                                                   resources->char_instance_view, resources->retired_ssbo, ssbo_retire_epoch);

                                if (need_rebuild_char_info)
                                    memset(resources->char_info_view->GetData(), 0,
                                           unique_chars.size() * sizeof(scene::layout::TextCharInfo));
                                if (need_rebuild_style)
                                    memset(resources->char_style_view->GetData(), 0,
                                           upload_styles.size() * sizeof(scene::layout::CharStyle));
                                if (need_rebuild_instance)
                                    memset(resources->char_instance_view->GetData(), 0,
                                           gpu_instances.size() * sizeof(scene::layout::CharInstance));

                                memcpy(resources->char_info_view->GetData(), unique_chars.data(),
                                       unique_chars.size() * sizeof(scene::layout::TextCharInfo));
                                memcpy(resources->char_style_view->GetData(), upload_styles.data(),
                                       upload_styles.size() * sizeof(scene::layout::CharStyle));
                                memcpy(resources->char_instance_view->GetData(), gpu_instances.data(),
                                       gpu_instances.size() * sizeof(scene::layout::CharInstance));
                                resources->char_info_view->MarkDirty();
                                resources->char_style_view->MarkDirty();
                                resources->char_instance_view->MarkDirty();

                                param_row->index_base      = 0;
                                param_row->vertex_base     = 0;
                                param_row->first_instance  = 0;
                                param_row->is_indexed      = 0;
                                param_row->vertex_count    = new_char_count;
                                param_row->index_count     = 0;
                                param_row->data_vertex_count = new_char_count;
                                param_row->data_index_count  = 0;

                                if (auto *rdm = render_context ? render_context->GetGraphicsContext()->GetSSBOBufferRegistry() : nullptr)
                                {
                                    const uint64_t null_addr = rdm->GetNullRowAddress();
                                    param_row->addr_position = null_addr;
                                    param_row->addr_uv = null_addr;
                                    param_row->addr_ntb = null_addr;
                                    param_row->addr_color = null_addr;
                                    param_row->addr_luminance = null_addr;
                                    param_row->addr_transform_id = null_addr;
                                    param_row->addr_size = null_addr;
                                    param_row->addr_index = null_addr;
                                }
                                param_row->char_height = static_cast<float>(
                                    resources->tile_font ? resources->tile_font->GetFontSource()->GetCharHeight() : 0);
                                param_gpu->Unmap();

                                published = true;
                            }
                            else
                            {
                                // 候选全部是独立资源，直接回滚；旧三表、旧参数行、旧绘制数量均保持。
                                DiscardTextSSBOCandidate(info_candidate);
                                DiscardTextSSBOCandidate(style_candidate);
                                DiscardTextSSBOCandidate(instance_candidate);
                                MLogWarningF(ECSText,"[TextRenderPipeline] 三表扩容/上传准备失败，保留上一有效版本并等待重试（待绘制字符={}）",
                                           new_char_count);
                            }
                        }

                        if (published)
                        {
                            resources->last_draw_char_count = new_char_count;
                            input.processed = true;
                        }
                        else
                        {
                            // 组件脏位与 input.processed 保持未消费状态，RunSync 不会清脏，下帧重试。
                            input.dirty = true;
                        }
                    }
                    else
                    {
                        resources->last_draw_char_count = 0;
                        input.processed = true;
                    }
                }
            }
            else
            {
                input.processed = true;         //未触发布局：本批组件本就无待消费变更（任一脏位都会置 input.dirty），清除无害
            }

            if (input.processed)
                resources->last_string_count = static_cast<uint32_t>(input.texts.size());


            // IndirectMeshDraw：写 mesh per-draw 参数行 row 0（每字体一次 draw，
            // gl_DrawID=0；shader 不再读 push constant。build 阶段写入，
            // RenderBufferUploadSystem 上传后再进录制）
            if (device && resources->last_draw_char_count > 0)
            {
                if (!resources->mesh_draw_params)
                    resources->mesh_draw_params = device->CreateSSBO(
                        "ECS:Text:MeshDrawParams", sizeof(::hgl::mtl::MeshDrawParams));

                if (resources->mesh_draw_params)
                {
                    auto *gpu = resources->mesh_draw_params->GetGPUBuffer();
                    auto *row = gpu ? static_cast<::hgl::mtl::MeshDrawParams *>(
                        gpu->Map(0, sizeof(::hgl::mtl::MeshDrawParams))) : nullptr;

                    if (row)
                    {
                        row->index_base      = 0;
                        row->vertex_base     = 0;
                        row->first_instance  = 0;

                        // GPU path: vertex_count = character count (CharQuad reads this)
                        row->is_indexed         = 0;
                        row->vertex_count       = resources->last_draw_char_count;
                        row->index_count        = 0;
                        row->data_vertex_count  = resources->last_draw_char_count;
                        row->data_index_count   = 0;

                        // 顶点/索引基址：text 不消费 Vertex 集（字符数据走 b14/15/16），
                        // 填 Null 行地址（64B 零填充，安全缺省）
                        if (auto *rdm = render_context ? render_context->GetGraphicsContext()->GetSSBOBufferRegistry() : nullptr)
                        {
                            const uint64_t null_addr = rdm->GetNullRowAddress();
                            row->addr_position = null_addr;
                            row->addr_uv = null_addr;
                            row->addr_ntb = null_addr;
                            row->addr_color = null_addr;
                            row->addr_luminance = null_addr;
                            row->addr_transform_id = null_addr;
                            row->addr_size = null_addr;
                            row->addr_index = null_addr;
                        }

                        // char_height = 字符高度（基础值，不乘 scale；CharQuad 基准线校正用）
                        // GPU 侧会按每个字符的 char_scale 单独缩放。
                        row->char_height = static_cast<float>(
                            resources->tile_font ? resources->tile_font->GetFontSource()->GetCharHeight() : 0);
                        gpu->Unmap();
                    }
                }
            }
        }

        // 某字体的文本组件可能已全部删除/清空 ⇒ 本帧不在 inputs（或批次为空）中，
        // 上面的循环覆盖不到它的历史资源 ⇒ 显式清零绘制计数，
        // 否则 Render 仍按旧 last_draw_char_count 发 DrawMeshTasks，画出上一帧的幽灵文本。
        for (auto &res_pair : resources_by_font)
        {
            auto it = inputs.find(res_pair.first);
            if (it == inputs.end() || it->second.texts.empty())
                res_pair.second.last_draw_char_count = 0;
        }
    }

    void TextRenderPipeline::ClearChanges(const ValueArray<TextComponent *> &texts)
    {
        for (TextComponent *text_comp : texts)
        {
            if (text_comp)
                text_comp->ClearAllChanges();
        }
    }
}
