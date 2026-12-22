#include<hgl/ecs/support/debug/DebugViewPass.h>
#include<hgl/ecs/core/render/MaterialBatch.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/render/PrimitiveRenderItem.h>
#include<hgl/ecs/core/render/ModelTemplateRenderItem.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/support/material/ModelTemplateMaterialTable.h>
#include<hgl/ecs/support/pipeline/PipelineMaterialRenderer.h>
#include<hgl/ecs/support/primitive/PrimitiveOverlayRenderSystem.h>
#include<hgl/ecs/support/primitive/PrimitiveUI2DRenderSystem.h>
#include<hgl/ecs/support/text/TextRenderSystem.h>
#include<hgl/ecs/support/text/TextOverlayRenderSystem.h>
#include<hgl/ecs/support/line/LineRenderSystem.h>
#include<hgl/ecs/support/line/SimpleLineRenderSystem.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/geo/VKGeometry.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/graph/CameraInfo.h>
#include<hgl/scene/module/RenderTargetManager.h>
#include<hgl/scene/module/ShaderProgramManager.h>
#include<hgl/mtl/DebugViewRecipe.h>
#include<hgl/mtl/MaterialResolver.h>
#if ULRE_ENABLE_DEBUG_BRIDGE
#include<hgl/render/vulkan/DebugCaptureQueue.h>
#endif
#include<hgl/render/vulkan/DebugViewState.h>
#include<hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include<hgl/render/vulkan/VKOffscreenRenderTarget.h>
#include<hgl/render/vulkan/VKRenderAttachmentInfo.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/buffer/VertexAttribBuffer.h>
#include<hgl/sync/Mutex.h>
#include<hgl/type/UnorderedMap.h>
#include<hgl/type/ValueArray.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<cstring>

#include<hgl/mtl/MtlIncludes.h>



namespace hgl::ecs
{
    namespace
    {
        using namespace hgl::scene;
        using namespace hgl::mtl;

        struct WorldState
        {
            scene::RenderTargetManager *manager=nullptr;
            ::hgl::render::vulkan::OffscreenRenderTarget *target=nullptr;
            uint64_t target_id=0;
            uint64_t recorded_frame=0;
            ::hgl::render::vulkan::IRenderTarget *recorded_main=nullptr;
            render::DebugViewMode recorded_mode=render::DebugViewMode::Off;
            uint32_t recorded_batches=0;
            uint32_t recorded_entities=0;
            ::hgl::render::vulkan::DebugViewReport recorded_report;
            VkFormat color_format=VK_FORMAT_UNDEFINED;

            // 每种跳过原因每个世界只告警一次，避免逐帧刷屏。
            char logged_skip_reasons[8][96]{};
            uint32_t logged_skip_reason_count=0;
            bool logged_wire_applied=false;
        };

        hgl::Mutex &WorldLock()
        {
            static hgl::Mutex lock;
            return lock;
        }

        hgl::UnorderedMap<ECSContext *,WorldState> &Worlds()
        {
            static hgl::UnorderedMap<ECSContext *,WorldState> worlds;
            return worlds;
        }

        void SetStatus(ECSContext *world,render::DebugViewMode mode,uint64_t target_id,
                       uint32_t batches,const char *error,uint32_t entities=0,
                       const char *error_detail=nullptr,
                       const ::hgl::render::vulkan::DebugViewReport *report=nullptr)
        {
            if(mode==render::DebugViewMode::Off && error
               && ::hgl::render::vulkan::DebugViewState::GetRequestedMode()==render::DebugViewMode::CullIdentity)
                ::hgl::render::vulkan::DebugViewState::RequestMode(render::DebugViewMode::Off);
            ::hgl::render::vulkan::DebugViewState::SetStatus(world,mode,target_id,batches,error,entities,
                                          error_detail,report);
        }

        void AddSkipReason(::hgl::render::vulkan::DebugViewReport &report,const char *reason,uint32_t items)
        {
            if(!reason || !reason[0]) reason="unknown";
            report.complete=false;
            ++report.skipped_batches;
            report.skipped_items+=items;

            for(uint32_t i=0;i<report.skipped_reason_count;++i)
            {
                if(::strcmp(report.skipped_reasons[i].reason,reason)==0)
                {
                    ++report.skipped_reasons[i].batches;
                    report.skipped_reasons[i].items+=items;
                    return;
                }
            }

            if(report.skipped_reason_count>=::hgl::render::vulkan::DebugViewReport::kMaxSkipReasons)
                return;

            ::hgl::render::vulkan::DebugViewSkipReason &entry=report.skipped_reasons[report.skipped_reason_count++];
            snprintf(entry.reason,sizeof(entry.reason),"%s",reason);
            entry.batches=1;
            entry.items=items;
        }

        bool ShouldLogSkippedReason(WorldState *state,const char *reason)
        {
            if(!state || !reason) return true;
            for(uint32_t i=0;i<state->logged_skip_reason_count;++i)
                if(::strcmp(state->logged_skip_reasons[i],reason)==0)
                    return false;
            if(state->logged_skip_reason_count>=sizeof(state->logged_skip_reasons)/sizeof(state->logged_skip_reasons[0]))
                return false;
            snprintf(state->logged_skip_reasons[state->logged_skip_reason_count++],
                     sizeof(state->logged_skip_reasons[0]),"%s",reason);
            return true;
        }

        bool DropWorld(ECSContext *world,const ::hgl::render::vulkan::GpuSubmissionToken *usage_token=nullptr,bool shutdown=false)
        {
            WorldState *state=Worlds().GetValuePointer(world);
            if(!state) return true;
            if(state->target && state->manager
               && !state->manager->Destroy(state->target,usage_token))
            {
                MLogErrorF(ECSDebug,"[DebugViewPass] Failed to destroy debug target");
                if(!shutdown) return false;
            }
            if(state->target_id)
            {
#if ULRE_ENABLE_DEBUG_BRIDGE
                ::hgl::render::vulkan::DebugCaptureQueue::UnregisterTarget(state->target_id);
#endif
            }
            Worlds().DeleteByKey(world);
            return true;
        }

        void ClearStatus(ECSContext *world,bool shutdown)
        {
            ::hgl::render::vulkan::DebugViewState::ClearStatus(world,shutdown && Worlds().IsEmpty());
        }

        bool CreateTarget(ECSContext *world,::hgl::render::vulkan::IRenderTarget *main,render::DebugViewMode mode,
                          WorldState &state,const char *&error)
        {
            scene::GraphicsContext *graphics=world->Environment().GetGraphicsContext();
            scene::RenderTargetManager *manager=graphics?graphics->GetRenderTargetManager():nullptr;
            if(!manager || !main->GetDepthTexture())
            {
                error="target_creation_failed";
                return false;
            }

            const VkFormat color_format=mode==render::DebugViewMode::WorldPosition
                ?VK_FORMAT_R32G32B32A32_SFLOAT
                :mode==render::DebugViewMode::CullIdentity
                    ?VK_FORMAT_R32G32B32A32_UINT
                    :VK_FORMAT_R8G8B8A8_UNORM;
            if(mode==render::DebugViewMode::WorldPosition
               || mode==render::DebugViewMode::CullIdentity)
            {
                const ::hgl::render::vulkan::PhysicalDevice *physical=graphics->GetPhyDevice();
                const VkFormatFeatureFlags required=VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT
                                                     |VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
                if(!physical || !physical->OptimalSupport(color_format,required))
                {
                    error=mode==render::DebugViewMode::WorldPosition
                        ?"position_format_unavailable":"identity_format_unavailable";
                    return false;
                }
            }
            ::hgl::render::vulkan::FramebufferInfo info;
            if(!info.AddColor(color_format)
               || !info.SetDepth(main->GetDepthTexture()->GetFormat()))
            {
                error=mode==render::DebugViewMode::WorldPosition
                    ?"position_format_unavailable"
                    :mode==render::DebugViewMode::CullIdentity
                        ?"identity_target_creation_failed":"target_creation_failed";
                return false;
            }
            const VkExtent2D extent=main->GetExtent();
            info.SetExtent(extent.width,extent.height);
            static uint64_t serial=0;
            const AnsiString name=AnsiString("DebugView_")+AnsiString::numberOf(++serial);
            ::hgl::render::vulkan::OffscreenRenderTarget *target=manager->CreateOffscreenRT(world,name,&info,1,false);
            if(!target)
            {
                error=mode==render::DebugViewMode::WorldPosition
                    ?"position_target_creation_failed"
                    :mode==render::DebugViewMode::CullIdentity
                        ?"identity_target_creation_failed":"target_creation_failed";
                return false;
            }
#if ULRE_ENABLE_DEBUG_BRIDGE
            const uint64_t id=::hgl::render::vulkan::DebugCaptureQueue::RegisterTarget(
                true,true,::hgl::render::vulkan::DebugCaptureQueue::Source::DebugView);
            if(!id)
            {
                if(!manager->Destroy(target))
                    MLogErrorF(ECSDebug,"[DebugViewPass] Failed to clean up target after registration failure");
                error="target_registration_failed";
                return false;
            }
#else
            // Bridge 关闭时没有捕获注册表：DebugView 仅保留屏上 blit 路径。
            const uint64_t id=0;
#endif
            target->SetClearColor(Color4f(0,0,0,0));
            // 批次 F：把真实附件事实（VkImage/格式/尺寸/TRANSFER_SRC）登记到这个 id 上。
            // 本 pass 自持 id（::hgl::render::vulkan::Source::DebugView）而不走 RegisterDebugCapture，不补齐声明的话
            // 多附件同帧捕获组会被判为 attachment_capability_undeclared。
            // DebugView 目标只由本 pass 在图形队列上写入，等价于托管 opt-in。
            target->DeclareDebugCaptureAttachments(id,true);
            state.manager=manager;
            state.target=target;
            state.target_id=id;
            state.color_format=color_format;
            return true;
        }

        struct PreparedBatch
        {
            MaterialBatch *batch=nullptr;
            ::hgl::render::vulkan::ShaderProgram *program=nullptr;
            ::hgl::render::vulkan::Pipeline *pipeline=nullptr;
            // 绘制前要按本体身份登记管线 Read 用途（C03 门），裸 ::hgl::render::vulkan::Pipeline* 不够。
            PipelineHandle pipeline_handle;
            // 调试绘制配置（Wireframe 为 batch 配置副本，不修改作者批次）。
            mtl::MaterialPipelineConfig pipeline_config;
        };

        bool SameVertexFormat(const scene::GeometryVertexFormat &a,const scene::GeometryVertexFormat &b)
        {
            if(a.GetCount()!=b.GetCount()) return false;
            for(uint32_t i=0;i<a.GetCount();++i)
            {
                const auto *lhs=a.Get(i);
                const auto *rhs=b.Get(i);
                if(lhs->semantic!=rhs->semantic || lhs->format!=rhs->format
                   || lhs->vec_size!=rhs->vec_size || lhs->stride!=rhs->stride)
                    return false;
            }
            return true;
        }

        // 返回 nullptr=可绘制；否则为**具体**拒绝原因（D1/U11：把真实错误传到 Bridge，
        // 不再把所有失败压成一个 unsupported_scene_batch）。
        const char *PrepareBatch(ECSContext *world,scene::GraphicsContext *graphics,::hgl::render::vulkan::RenderPass *pass,
                          MaterialBatch *batch,render::DebugViewMode mode,PreparedBatch &prepared)
        {
            if(!batch->gpu_driven_override || !batch->icb_mesh_tasks || !batch->renderer
               || batch->pipeline_config.alpha_blend || batch->pipeline_config.overlay
               || !batch->pipeline_config.depth_test || !batch->pipeline_config.depth_write)
                return "batch_not_gpu_driven_or_pipeline";
            const mtl::MaterialRecipe *base=nullptr;
            const scene::GeometryVertexFormat *format=nullptr;
            ::hgl::render::PrimitiveType primitive_type=::hgl::render::PrimitiveType::Triangles;
            mtl::ResolvedMaterialRenderState base_state{};
            for(RenderItem *item:batch->items)
            {
                const auto *primitive=dynamic_cast<const PrimitiveRenderItem *>(item);
                const MaterialRuntimeRow *row=primitive?primitive->GetMaterialRuntimeRow():nullptr;
                const scene::GeometryVertexFormat *item_format=nullptr;
                const ::hgl::render::vulkan::VertexAttribBuffer *color_vab=nullptr;
                ::hgl::render::PrimitiveType item_type=::hgl::render::PrimitiveType::Triangles;
                bool item_type_valid=false;
                const auto *template_item=dynamic_cast<const ModelTemplateRenderItem *>(item);
                // ModelTemplateRenderItem 派生自 PrimitiveRenderItem：GPU 驱动批的
                // 模板载体同样能通过基类转换取到实体几何数据，用作回退。
                const GeometryData *geometry=primitive
                    ?world->GetGeometryData(primitive->GetEntityID()):nullptr;
                // 4d：作用域借用 —— 视图活到循环体尾，覆盖下方对 asset 的全部读取；
                // asset_geometry 指向 Geometry 子对象，寿命沿用几何域延迟回收契约（与改造前一致）。
                const auto asset_view=geometry?geometry->BorrowPrimitiveAsset()
                                              :GeometryData::PrimitiveAssetView{};
                const scene::PrimitiveAsset *asset=asset_view.Get();
                const auto *asset_geometry=asset?asset->GetGeometry():nullptr;
                if(template_item)
                {
                    const ModelTemplateMaterialTable *table=world->RenderData().TemplateMaterials();
                    const TemplateRenderBinding *binding=table
                        ?table->FindBinding(template_item->GetTemplateID()):nullptr;
                    const uint32_t group_index=template_item->GetShadingGroup();
                    if(!binding || group_index>=static_cast<uint32_t>(binding->groups.GetCount()))
                        return "template_material_binding_missing";
                    const TemplateShadingGroupDesc &group=binding->groups[group_index];
                    item_format=group.vertex_format;
                    item_type=group.primitive_type;
                    item_type_valid=true;
                }
                if(asset_geometry)
                {
                    // 载体组未登记顶点格式时（meshlet 实例化路径）回退实体几何资产。
                    if(!item_format) item_format=&asset_geometry->GetGeometryVertexFormat();
                    if(!item_type_valid) item_type=asset->GetPrimitiveType();
                    color_vab=asset_geometry->GetVertexAttribBuffer(::hgl::render::VertexSemantic::Color);
                }
                if(!row) return "item_missing_material_runtime_row";
                if(!item_format) return "item_missing_geometry_format";
                const mtl::MaterialRecipe &recipe=row->cached_normalized_recipe;
                if(recipe.domain!=mtl::MaterialDomain::StandardOpaque) return "domain_not_standard_opaque";
                const auto &binding=row->material_ssbo_binding;
                if(!binding.IsValid() || binding.ssbo_type!=::hgl::scene::GlobalSSBOType::PBRSurface)
                    return "material_rows_not_pbr_surface";
                mtl::ResolvedMaterial definition{};
                if(!mtl::ResolveMaterialFromRecipe(recipe,definition)) return "material_resolve_failed";
                const mtl::ResolvedMaterialRenderState state=mtl::ResolveMaterialRenderState(definition,recipe);
                if(state.dither || !(state.pipeline_config==batch->pipeline_config))
                    return "render_state_mismatch";
                if(mode==render::DebugViewMode::CullIdentity && state.alpha_test)
                    return "identity_rejects_alpha_test";
                if(!recipe.surface_module_name.empty()
                   || (recipe.has_compile_defines && !recipe.compile_defines.empty())
                   || recipe.has_sampler_names || !mtl::IsDefault3DNodeConfig(recipe.vertex_node_config))
                    return "recipe_not_plain_surface";
                if(!item_format->Find(::hgl::render::VertexSemantic::Normal)
                   || !item_format->Find(::hgl::render::VertexSemantic::TexCoord)) return "vertex_format_missing_normal_uv";
                const auto *color=item_format->Find(::hgl::render::VertexSemantic::Color);
                if(color)
                {
                    if(color->format!=VF_V4F || color->vec_size!=4 || color->stride!=16
                       || (!template_item && (!color_vab
                           || color_vab->GetFormat()!=VF_V4F
                           || color_vab->GetStride()!=16)))
                        return "vertex_color_format_mismatch";
                }
                if(item_type!=::hgl::render::PrimitiveType::Triangles)
                    return "non_triangle_primitive";
                if(base && (primitive_type!=item_type || !SameVertexFormat(*format,*item_format)
                            || state.alpha_test!=base_state.alpha_test
                            || state.dither!=base_state.dither
                            || (state.alpha_test && state.alpha_cutoff!=base_state.alpha_cutoff)))
                    return "cross_item_format_mismatch";
                if(!base)
                {
                    base=&recipe;
                    format=item_format;
                    primitive_type=item_type;
                    base_state=state;
                }
            }
            if(!base) return "batch_has_no_items";
            mtl::MaterialRecipe debug_recipe;
            if(!mtl::BuildDebugViewRecipe(mode,base,debug_recipe)) return "debug_recipe_build_failed";
            mtl::MaterialBuildRequest request{};
            request.recipe=debug_recipe;
            request.primitive_type=primitive_type;
            request.vertex_input = ::hgl::scene::ProjectMaterialVertexInputFacts(format);
            // 调试管线必须沿用原批次的派发形态：间接命令（groupCountX）是按**原程序**
            // 的拓扑算好的 —— 含 Task stage 的批次按 meshlet 数派发，直连批次按顶点/
            // 三角形数派发（RenderBatchPipeline.cpp::GetBatchDispatchMode）。此前恒为
            // true，直连批次于是驱动了 meshlet_64.mesh 并越界读全局描述符池 ⇒ 整模型不显示。
            bool has_task_stage=false;
            if(batch->key.shader_program)
                for(const auto &stage:batch->key.shader_program->GetStageList())
                    if(stage.stage==VK_SHADER_STAGE_TASK_BIT_EXT) has_task_stage=true;
            request.use_meshlet_task_pipeline=has_task_stage;
            mtl::ResolvedMaterial definition{};
            if(!mtl::ResolveMaterialFromRecipe(debug_recipe,definition)
               || !scene::SelectCurrentScenePassProfileRequest(definition,request,request.render_template_request))
                return "debug_pass_profile_request_failed";
            scene::ShaderProgramManager *manager=graphics->GetMaterialManager();
            ::hgl::render::vulkan::ShaderProgram *program=manager?manager->AcquireShaderProgram(request):nullptr;
            mtl::MaterialPipelineConfig debug_pipeline_config=batch->pipeline_config;
            if(mode==render::DebugViewMode::Wireframe)
            {
                debug_pipeline_config.wireframe=true;
                debug_pipeline_config.line_width=1.0f;
                debug_pipeline_config.dynamic_line_width=false;
            }
            ::hgl::render::vulkan::Pipeline *pipeline=program?pass->CreatePipeline(program,debug_pipeline_config):nullptr;
            if(!pipeline) return "pipeline_creation_failed";
            // 管线身份由所属 ::hgl::render::vulkan::RenderPass 分配；没有它，PipelineUseGate 会拒绝本次绘制，
            // 表现为「视图请求成功但屏幕/离屏结果为空」。
            const PipelineHandle pipeline_handle=pass->HandleOfPipeline(pipeline);
            if(!pipeline_handle.IsValid()) return "pipeline_identity_unavailable";
            bool mesh=false;
            for(const auto &stage:program->GetStageList())
                if(stage.stage==VK_SHADER_STAGE_MESH_BIT_EXT) mesh=true;
            if(!mesh) return "program_not_meshlet";
            prepared={batch,program,pipeline,pipeline_handle,debug_pipeline_config};
            return nullptr;
        }

        bool IsSkyBatch(ECSContext *world,MaterialBatch *batch)
        {
            if(!world || !batch || batch->items.empty())
                return false;

            for(RenderItem *item:batch->items)
            {
                const auto *primitive=dynamic_cast<const PrimitiveRenderItem *>(item);
                const MaterialRuntimeRow *row=primitive?primitive->GetMaterialRuntimeRow():nullptr;
                if(!row || row->cached_normalized_recipe.domain!=mtl::MaterialDomain::Sky)
                    return false;
            }

            return true;
        }

        void ReplayAuxiliaryLayers(ECSContext *world,::hgl::render::vulkan::RenderCmdBuffer *cmd,::hgl::render::vulkan::SwapchainRenderTarget *swapchain,
                                   const ValueArray<MaterialBatch *> *fallback_batches=nullptr)
        {
            if(!world || !cmd || !swapchain) return;

            ::hgl::render::vulkan::Texture2D *color_tex=swapchain->GetColorTexture(0);
            if(!color_tex) return;

            ::hgl::render::vulkan::RenderPassOptions replay_options;
            replay_options.bind_color=true;
            replay_options.load_color=true;
            replay_options.color_old_layout=color_tex->GetImageLayout();
            replay_options.bind_depth=swapchain->hasDepth();
            replay_options.load_depth=replay_options.bind_depth;
            // 主帧深度已包含全部场景与辅助层；回放只做只读深度测试，避免把
            // swapchain 深度留在 ATTACHMENT_OPTIMAL（后续帧主 pass 仍预期
            // READ_ONLY_OPTIMAL，会在提交时触发 VUID-vkCmdDraw-None-09600）。
            replay_options.depth_read_only=replay_options.bind_depth;
            if(replay_options.bind_depth)
            {
                ::hgl::render::vulkan::Texture2D *depth_tex=swapchain->GetDepthTexture();
                if(depth_tex) replay_options.depth_old_layout=depth_tex->GetImageLayout();
            }
            replay_options.pass_name="pass:debug_view_overlay_replay";

            if(!cmd->BeginRendering(swapchain,&replay_options))
            {
                MLogErrorF(ECSDebug,"[DebugView] Failed to reopen swapchain for auxiliary layer replay");
                return;
            }

            // Partial 跳过的原 Scene 批次仅回放到主交换链（不进入调试目标），
            // 让屏上仍保留原有不支持内容的可见性；其遮挡由主深度继续控制。
            if(fallback_batches)
            {
                for(MaterialBatch *batch : *fallback_batches)
                {
                    if(!batch || !batch->renderer || batch->items.empty()) continue;
                    batch->renderer->Render(cmd,batch->transform_buffer,batch,
                                            world->Environment().GetRenderContext(),
                                            world->GetActiveCameraRow(),RenderPassSlot::Main);
                }
            }

            auto replay=[&](auto *system)
            {
                if(system && system->IsEnabled())
                    system->RenderOverlayReplay(cmd);
            };

            // 与主帧固定分段顺序一致：Line → Gizmo → UI2D 图元/Text → Overlay Text。
            if(auto system=world->GetSystem<LineRenderSystem>()) replay(system.get());
            if(auto system=world->GetSystem<SimpleLineRenderSystem>()) replay(system.get());
            if(auto system=world->GetSystem<PrimitiveOverlayRenderSystem>()) replay(system.get());
            if(auto system=world->GetSystem<PrimitiveUI2DRenderSystem>()) replay(system.get());
            if(auto system=world->GetSystem<TextRenderSystem>()) replay(system.get());
            if(auto system=world->GetSystem<TextOverlayRenderSystem>()) replay(system.get());

            cmd->EndRenderingPresent(swapchain);
        }

        bool BlitToSwapchain(::hgl::render::vulkan::RenderCmdBuffer *cmd,::hgl::render::vulkan::Texture2D *src_tex,::hgl::render::vulkan::SwapchainRenderTarget *swapchain)
        {
            if(!cmd || !src_tex || !swapchain) return false;
            ::hgl::render::vulkan::Texture2D *dst_tex=swapchain->GetColorTexture(0);
            if(!dst_tex) return false;

            const VkExtent2D &extent=swapchain->GetExtent();
            if(!extent.width || !extent.height) return false;

            VkImageMemoryBarrier2 barriers[2]{};

            barriers[0].sType               =VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
            barriers[0].srcStageMask        =VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
            barriers[0].srcAccessMask       =VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
            barriers[0].dstStageMask        =VK_PIPELINE_STAGE_2_BLIT_BIT;
            barriers[0].dstAccessMask       =VK_ACCESS_2_TRANSFER_READ_BIT;
            barriers[0].oldLayout           =src_tex->GetImageLayout();
            barriers[0].newLayout           =VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            barriers[0].srcQueueFamilyIndex =VK_QUEUE_FAMILY_IGNORED;
            barriers[0].dstQueueFamilyIndex =VK_QUEUE_FAMILY_IGNORED;
            barriers[0].image               =src_tex->GetImage();
            barriers[0].subresourceRange    ={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};

            barriers[1].sType               =VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
            barriers[1].srcStageMask        =VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
            barriers[1].srcAccessMask       =VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
            barriers[1].dstStageMask        =VK_PIPELINE_STAGE_2_BLIT_BIT;
            barriers[1].dstAccessMask       =VK_ACCESS_2_TRANSFER_WRITE_BIT;
            barriers[1].oldLayout           =dst_tex->GetImageLayout();
            barriers[1].newLayout           =VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            barriers[1].srcQueueFamilyIndex =VK_QUEUE_FAMILY_IGNORED;
            barriers[1].dstQueueFamilyIndex =VK_QUEUE_FAMILY_IGNORED;
            barriers[1].image               =dst_tex->GetImage();
            barriers[1].subresourceRange    ={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};

            VkDependencyInfo dep_info{};
            dep_info.sType                   =VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
            dep_info.imageMemoryBarrierCount=2;
            dep_info.pImageMemoryBarriers   =barriers;

            cmd->PipelineBarrier2(&dep_info);
            src_tex->SetImageLayout(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            dst_tex->SetImageLayout(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

            VkImageBlit blit{};
            blit.srcSubresource.aspectMask    =VK_IMAGE_ASPECT_COLOR_BIT;
            blit.srcSubresource.mipLevel      =0;
            blit.srcSubresource.baseArrayLayer=0;
            blit.srcSubresource.layerCount    =1;
            blit.srcOffsets[0]                ={0,0,0};
            blit.srcOffsets[1]                ={static_cast<int32_t>(extent.width),static_cast<int32_t>(extent.height),1};

            blit.dstSubresource.aspectMask    =VK_IMAGE_ASPECT_COLOR_BIT;
            blit.dstSubresource.mipLevel      =0;
            blit.dstSubresource.baseArrayLayer=0;
            blit.dstSubresource.layerCount    =1;
            blit.dstOffsets[0]                ={0,0,0};
            blit.dstOffsets[1]                ={static_cast<int32_t>(extent.width),static_cast<int32_t>(extent.height),1};

            vkCmdBlitImage(*cmd,
                           src_tex->GetImage(),VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           dst_tex->GetImage(),VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1,&blit,
                           VK_FILTER_NEAREST);

            barriers[0].srcStageMask =VK_PIPELINE_STAGE_2_BLIT_BIT;
            barriers[0].srcAccessMask=VK_ACCESS_2_TRANSFER_READ_BIT;
            barriers[0].dstStageMask =VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            barriers[0].dstAccessMask=VK_ACCESS_2_SHADER_READ_BIT;
            barriers[0].oldLayout    =VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            barriers[0].newLayout    =VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

            barriers[1].srcStageMask =VK_PIPELINE_STAGE_2_BLIT_BIT;
            barriers[1].srcAccessMask=VK_ACCESS_2_TRANSFER_WRITE_BIT;
            barriers[1].dstStageMask =VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
            barriers[1].dstAccessMask=VK_ACCESS_2_NONE;
            barriers[1].oldLayout    =VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            barriers[1].newLayout    =VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

            cmd->PipelineBarrier2(&dep_info);
            src_tex->SetImageLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            dst_tex->SetImageLayout(VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);

            return true;
        }
    }

    bool DebugViewPass::RequestMode(render::DebugViewMode mode)
    {
        return ::hgl::render::vulkan::DebugViewState::RequestMode(mode);
    }

    render::DebugViewMode DebugViewPass::GetRequestedMode()
    {
        return ::hgl::render::vulkan::DebugViewState::GetRequestedMode();
    }

    render::DebugViewMode DebugViewPass::GetAppliedMode()
    {
        return ::hgl::render::vulkan::DebugViewState::GetAppliedMode();
    }

    bool DebugViewPass::SetPolicy(render::DebugViewPolicy policy)
    {
        return ::hgl::render::vulkan::DebugViewState::SetPolicy(policy);
    }

    render::DebugViewPolicy DebugViewPass::GetPolicy()
    {
        return ::hgl::render::vulkan::DebugViewState::GetPolicy();
    }

    DebugViewPass::BatchRejectClass DebugViewPass::ClassifyBatchReject(const char *reason) noexcept
    {
        if(!reason) return BatchRejectClass::Failed;

        static const char *const kUnsupportedReasons[]=
        {
            "batch_not_gpu_driven_or_pipeline",
            "template_material_binding_missing",
            "item_missing_material_runtime_row",
            "item_missing_geometry_format",
            "domain_not_standard_opaque",
            "material_rows_not_pbr_surface",
            "recipe_not_plain_surface",
            "vertex_format_missing_normal_uv",
            "vertex_color_format_mismatch",
            "non_triangle_primitive",
            "cross_item_format_mismatch",
            "identity_rejects_alpha_test",
        };

        for(const char *known:kUnsupportedReasons)
            if(::strcmp(reason,known)==0)
                return BatchRejectClass::Unsupported;

        return BatchRejectClass::Failed;
    }

    uint64_t DebugViewPass::GetTargetID()
    {
        return ::hgl::render::vulkan::DebugViewState::GetTargetID();
    }

    uint32_t DebugViewPass::GetTrackedCount()
    {
        return ::hgl::render::vulkan::DebugViewState::GetTrackedCount();
    }

    AnsiString DebugViewPass::GetStatusJSON()
    {
        return ::hgl::render::vulkan::DebugViewState::GetStatusJSON();
    }

    void DebugViewPass::Record(ECSContext *world,::hgl::render::vulkan::RenderCmdBuffer *cmd,::hgl::render::vulkan::IRenderTarget *main)
    {
        if(!world || !cmd || !main || !main->IsSwapchain()) return;
        auto *swapchain=dynamic_cast<::hgl::render::vulkan::SwapchainRenderTarget *>(main);
        if(!swapchain) return;
        hgl::MutexLock world_lock(&WorldLock());
        scene::GraphicsContext *graphics=world->Environment().GetGraphicsContext();
        const ::hgl::render::vulkan::DeviceRuntimeState *dev_attr=graphics?graphics->GetDevAttr():nullptr;
        const bool wire_fill_mode=dev_attr?dev_attr->fill_mode_non_solid:false;
        const bool wire_polygon_dynamic=dev_attr?dev_attr->cmd_set_polygon_mode!=nullptr:false;
        const char *wire_raster_reason=::hgl::render::vulkan::DebugViewState::EvaluateWireframeRaster(wire_fill_mode,wire_polygon_dynamic);
        if(graphics)
            ::hgl::render::vulkan::DebugViewState::SetWireRasterCapability(wire_raster_reason==nullptr,wire_raster_reason);

        const render::DebugViewMode mode=::hgl::render::vulkan::DebugViewState::GetRequestedMode();
        if(mode==render::DebugViewMode::Off)
        {
            if(!DropWorld(world,&main->GetLastQueueSubmission()))
            {
                WorldState *state=Worlds().GetValuePointer(world);
#if ULRE_ENABLE_DEBUG_BRIDGE
                ::hgl::render::vulkan::DebugCaptureQueue::FailQueued(state->target_id,"target_destroy_failed");
#endif
                SetStatus(world,render::DebugViewMode::Off,state->target_id,0,"target_destroy_failed");
                return;
            }
            ClearStatus(world,false);
            return;
        }
        const uint64_t frame=swapchain->GetDebugCaptureFrameID();
        const uint64_t capture_target_id=swapchain->GetDebugCaptureTargetID();
        const bool capture_requested=(frame && capture_target_id);

        WorldState *state=Worlds().GetValuePointer(world);
        if(mode==render::DebugViewMode::Wireframe && graphics && wire_raster_reason)
        {
            if(!state)
            {
                WorldState unavailable;
                Worlds().Add(world,unavailable);
                state=Worlds().GetValuePointer(world);
            }
            if(ShouldLogSkippedReason(state,wire_raster_reason))
                MLogWarningF(ECSDebug,"[DebugView] Wireframe 不可用：{}",wire_raster_reason);
#if ULRE_ENABLE_DEBUG_BRIDGE
            if(capture_requested && state && state->target_id)
                ::hgl::render::vulkan::DebugCaptureQueue::FailQueued(state->target_id,
                                                  "wireframe_raster_unavailable",
                                                  wire_raster_reason);
#endif
            SetStatus(world,render::DebugViewMode::Off,state?state->target_id:0,0,
                      "wireframe_raster_unavailable",0,wire_raster_reason);
            return;
        }
        const VkFormat requested_format=mode==render::DebugViewMode::WorldPosition
            ?VK_FORMAT_R32G32B32A32_SFLOAT
            :mode==render::DebugViewMode::CullIdentity
                ?VK_FORMAT_R32G32B32A32_UINT
                :VK_FORMAT_R8G8B8A8_UNORM;
        if(state && state->target && (state->color_format!=requested_format
                     || state->target->GetExtent().width!=main->GetExtent().width
                     || state->target->GetExtent().height!=main->GetExtent().height))
        {
            if(!DropWorld(world,&main->GetLastQueueSubmission()))
            {
#if ULRE_ENABLE_DEBUG_BRIDGE
                if(capture_requested)
                    ::hgl::render::vulkan::DebugCaptureQueue::FailQueued(state->target_id,"target_destroy_failed");
#endif
                SetStatus(world,render::DebugViewMode::Off,state->target_id,0,"target_destroy_failed");
                return;
            }
            state=nullptr;
        }
        if(!state || !state->target)
        {
            WorldState fresh;
            const char *target_error=nullptr;
            if(!CreateTarget(world,main,mode,fresh,target_error))
            {
                SetStatus(world,render::DebugViewMode::Off,state?state->target_id:0,0,
                          target_error?target_error:"target_creation_failed");
                return;
            }
            if(state)
                *state=fresh;
            else
            {
                Worlds().Add(world,fresh);
                state=Worlds().GetValuePointer(world);
            }
        }
        state->recorded_frame=0;
        state->recorded_main=nullptr;
        state->recorded_report=::hgl::render::vulkan::DebugViewReport{};
        ::hgl::render::vulkan::RenderPass *pass=state->target->GetRenderPass();
        ValueArray<PreparedBatch> prepared;
        ValueArray<MaterialBatch *> fallback_batches;
        const char *error=nullptr;
        const char *error_detail=nullptr;
        const render::DebugViewPolicy policy=::hgl::render::vulkan::DebugViewState::GetPolicy();
        ::hgl::render::vulkan::DebugViewReport report;
        if(!graphics || !pass) error="render_context_unavailable";
        const ::hgl::graph::CameraInfo *camera=world->Runner().FrameCache().cameraInfo;
        if(!error && (!camera || camera->use_reversed_z>1
                      || camera!=world->GetActiveCameraInfo()))
            error="unsupported_camera";
        if(!error)
            for(auto &pair:world->Runner().FrameCache().materialBatches)
            {
                MaterialBatch *batch=pair.second.get();
                if(!batch || batch->items.empty()
                   || batch->pipeline_config.render_layer!=mtl::RenderLayer::Scene) continue;
                if(IsSkyBatch(world,batch)) continue;
                PreparedBatch entry;
                if(const char *reason=PrepareBatch(world,graphics,pass,batch,mode,entry))
                {
                    const bool unsupported=(ClassifyBatchReject(reason)==BatchRejectClass::Unsupported);
                    if(policy==render::DebugViewPolicy::Partial && unsupported)
                    {
                        AddSkipReason(report,reason,static_cast<uint32_t>(batch->items.size()));
                        if(batch->renderer) fallback_batches.Add(batch);
                        if(ShouldLogSkippedReason(state,reason))
                        {
                            const char *domain_name="unknown";
                            const char *recipe_name="";
                            if(!batch->items.empty())
                            {
                                const auto *primitive=dynamic_cast<const PrimitiveRenderItem *>(batch->items[0]);
                                const MaterialRuntimeRow *row=primitive?primitive->GetMaterialRuntimeRow():nullptr;
                                if(row)
                                {
                                    domain_name=GetMaterialDomainName(row->cached_normalized_recipe.domain);
                                    recipe_name=row->cached_normalized_recipe.recipe_name.c_str();
                                }
                            }
                            MLogWarningF(ECSDebug,"[DebugView] Partial 跳过不支持的场景批：{}（domain={} recipe={} items={}）",
                                        reason,domain_name,recipe_name,batch->items.size());
                        }
                        continue;
                    }

                    if(unsupported)
                    {
                        error="unsupported_scene_batch";
                        error_detail=reason;
                    }
                    else
                    {
                        error=reason;
                    }
                    MLogErrorF(ECSDebug,"[DebugView] 场景批不合格：{}（items={}）",
                              reason,batch->items.size());
                    break;
                }
                prepared.Add(entry);
            }
        if(!error && prepared.GetCount()==0)
        {
            error="no_supported_scene_batches";
            report.complete=false;
            if(report.skipped_reason_count>0)
                error_detail=report.skipped_reasons[0].reason;
        }
        if(!error && !main->GetDevice()->WaitIdle())
            error="device_wait_failed";
        if(error)
        {
            report.complete=false;
#if ULRE_ENABLE_DEBUG_BRIDGE
            if(capture_requested)
                ::hgl::render::vulkan::DebugCaptureQueue::FailQueued(state->target_id,error,error_detail);
#endif
            SetStatus(world,render::DebugViewMode::Off,state->target_id,0,error,0,
                      error_detail,policy==render::DebugViewPolicy::Partial?&report:nullptr);
            return;
        }
#if ULRE_ENABLE_DEBUG_BRIDGE
        if(capture_requested)
        {
            ::hgl::render::vulkan::DebugCaptureQueue::BeginFrame(state->target_id,frame,static_cast<uint32_t>(mode));
            if(!::hgl::render::vulkan::DebugCaptureQueue::CopyCamera(capture_target_id,state->target_id,frame))
            {
                ::hgl::render::vulkan::DebugCaptureQueue::FailQueued(state->target_id,"camera_snapshot_unavailable");
                SetStatus(world,render::DebugViewMode::Off,state->target_id,0,"camera_snapshot_unavailable");
                return;
            }
        }
#endif
        cmd->SetClearColor(0,state->target->GetClearColor());
        if(mode==render::DebugViewMode::CullIdentity)
            cmd->SetClearColorUint(0,UINT32_MAX,UINT32_MAX,UINT32_MAX,UINT32_MAX);
        ::hgl::render::vulkan::RenderPassOptions render_options;
        render_options.clear_depth_value=camera->use_reversed_z?0.0f:1.0f;
        if(!cmd->BeginRendering(state->target,&render_options))
        {
#if ULRE_ENABLE_DEBUG_BRIDGE
            if(capture_requested)
                ::hgl::render::vulkan::DebugCaptureQueue::FailQueued(state->target_id,"begin_render_failed");
#endif
            SetStatus(world,render::DebugViewMode::Off,state->target_id,0,"begin_render_failed");
            return;
        }
        for(const PreparedBatch &entry:prepared)
        {
            PipelineMaterialRenderer renderer(entry.program,entry.pipeline,entry.pipeline_handle);
            renderer.Render(cmd,entry.batch->transform_buffer,entry.batch,
                            world->Environment().GetRenderContext(),world->GetActiveCameraRow(),
                            RenderPassSlot::Main,CullOutputStreamMask::EarlyOnly,
                            &entry.pipeline_config);
        }
        cmd->EndRenderingPresent(state->target);

        bool debug_blitted=false;
        if(mode!=render::DebugViewMode::CullIdentity)
        {
            debug_blitted=BlitToSwapchain(cmd,state->target->GetColorTexture(0),swapchain);
            if(debug_blitted)
                ReplayAuxiliaryLayers(world,cmd,swapchain,&fallback_batches);
        }

        uint32_t total_entities=0;
        for(const PreparedBatch &entry:prepared)
            total_entities+=static_cast<uint32_t>(entry.batch->items.size());

        if(mode==render::DebugViewMode::Wireframe && !state->logged_wire_applied)
        {
            state->logged_wire_applied=true;
            MLogInfoF(ECSDebug,"[DebugView] Wireframe 已应用：真实 polygonMode=LINE，line_width=1.0，batches={}，items={}，complete={}",
                     prepared.GetCount(),total_entities,report.complete?"true":"false");
        }

        state->recorded_frame=frame;
        state->recorded_main=main;
        state->recorded_mode=mode;
        state->recorded_batches=prepared.GetCount();
        state->recorded_entities=total_entities;
        state->recorded_report=report;

        if(capture_requested)
        {
            swapchain->SetFrameNotifications(&DebugViewPass::ProcessSubmitted,
                                             &DebugViewPass::SubmissionFailed);
        }
        else
        {
            SetStatus(world,mode,state->target_id,prepared.GetCount(),nullptr,total_entities,
                      nullptr,&report);
        }
    }

    void DebugViewPass::ProcessSubmitted(::hgl::render::vulkan::IRenderTarget *main,uint64_t frame_id)
    {
        hgl::MutexLock world_lock(&WorldLock());
        for(auto &[world,state]:Worlds())
        {
            if(state.recorded_main!=main || !frame_id || state.recorded_frame!=frame_id) continue;
            SetStatus(world,state.recorded_mode,state.target_id,state.recorded_batches,nullptr,
                      state.recorded_entities,nullptr,&state.recorded_report);
#if ULRE_ENABLE_DEBUG_BRIDGE
            ::hgl::render::vulkan::DebugCaptureQueue::Process(state.target,state.target_id,frame_id);
#endif
            state.recorded_frame=0;
            state.recorded_main=nullptr;
        }
    }

    void DebugViewPass::SubmissionFailed(::hgl::render::vulkan::IRenderTarget *main,uint64_t frame_id)
    {
        hgl::MutexLock world_lock(&WorldLock());
        for(auto &[world,state]:Worlds())
        {
            if(state.recorded_main!=main || !frame_id || state.recorded_frame!=frame_id) continue;
            state.recorded_frame=0;
            state.recorded_main=nullptr;
#if ULRE_ENABLE_DEBUG_BRIDGE
            ::hgl::render::vulkan::DebugCaptureQueue::FailQueued(state.target_id,"submission_failed");
#endif
            SetStatus(world,render::DebugViewMode::Off,state.target_id,0,"submission_failed");
        }
    }

    void DebugViewPass::Reset(ECSContext *world)
    {
        hgl::MutexLock world_lock(&WorldLock());
        ::hgl::render::vulkan::IRenderTarget *main=world ? world->Environment().GetRenderTarget() : nullptr;
        DropWorld(world,main ? &main->GetLastQueueSubmission() : nullptr,true);
        ClearStatus(world,true);
    }
}
