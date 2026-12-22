#include <hgl/ecs/render/SystemPhases.h>
#include<hgl/ecs/systems/render/streaming/ModelStreamingSystem.h>

#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/assets/AssetSourceMount.h>
#include<hgl/asset/AssetByteSource.h>
#include<hgl/asset/AssetURI.h>
#include<hgl/scene/vulkan/assets/MaterialAsyncLoadLane.h>
#include<hgl/scene/assets/ModelLoadPlan.h>
#include<hgl/ecs/components/ModelRefComponent.h>   // A.1：定义先行接线在 A.2 消费
#include<hgl/ecs/support/assembly/ModelAssemblyStage.h>
#include<hgl/scene/mesh/ModelStreaming.h>
#include<hgl/filesystem/Path.h>
#include<hgl/asset/AssetReadService.h>
#include<hgl/filesystem/Path.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/utf.h>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::ecs
{
    namespace
    {
        /// 单帧最多发起几次模型包读盘。模型包是大文件，一帧两个已经足够把 IO
        /// 队列喂满，同时又不会让「解析 + 建显存」在第一帧堆成峰值。
        constexpr int kMaxSubmitPerFrame = 2;

        constexpr const char *kLogModule = "ModelStreaming";
    }//namespace

    ModelStreamingSystem::ModelStreamingSystem()
        : RenderSystem("ModelStreamingSystem")
    {
        // 与纹理/几何流送同相位：必须早于引擎的显存提交队列推进，
        // 否则本帧拿到的字节要等下一帧才可能变成可画的图元。
        SetExecutionPhase(ExecutionPhase::RenderPreBeginFrame);
    }

    ModelStreamingSystem::~ModelStreamingSystem()
    {
        Shutdown();
    }

    void ModelStreamingSystem::Shutdown()
    {
        for (AssetStream *stream : streams)
        {
            if (stream)
            {
                CancelStreamRead(stream);
                delete stream;
            }
        }

        streams.Clear();

        // R5-b：让正在推进的一方（回调栈里的 Advance）知道表已换过。
        ++stream_generation;

        read_service = nullptr;
        settings = BuildSettings();
    }

    void ModelStreamingSystem::PumpMaterialLane()
    {
        if (!context)
            return;

        if (scene::GraphicsContext *gc = context->Environment().GetGraphicsContext())
            gc->PumpMaterialAsyncLoadLane();
    }

    void ModelStreamingSystem::FanOutMaterialDeps(AssetStream *stream)
    {
        stream->material_fanout = true;

        if (!context || !stream)
            return;

        scene::GraphicsContext *gc = context->Environment().GetGraphicsContext();

        if (!gc)
            return;

        // 身份解析只为确认「这条流对应的资产还在表里」；解析不到就没有同目录可扇出。
        scene::ModelAssetRegistry *registry = scene::GetDefaultModelAssetRegistry();
        if (!registry || !registry->BorrowModelAsset(stream->handle))
            return;

        // 场景目录：优先取调用方给的基准目录，否则退到模型包所在目录。
        OSString scene_dir = settings.base_dir;

        if (scene_dir.IsEmpty())
        {
            const OSString &pack_path = stream->request.GetPackPath();

            // 目录型包裹优先转物理路径；归档型来源可能没有目录，此时 MDL4
            // 的 AssetID URI 仍能直接交给材质流送入口。
            if (pack_path.IsEmpty())
                return;

            OSString located = pack_path;
            if (asset::AssetURI::Parse(pack_path).IsMounted())
            {
                if (!scene::ResolveAssetPhysicalPath(pack_path, located)
                    || located.IsEmpty())
                    located.Clear();
            }
            if (!located.IsEmpty())
                scene_dir = filesystem::Path(located).GetParent().ToOSString();
        }

        ::hgl::mtl::MaterialAsyncLoadLane *lane = gc->GetMaterialAsyncLoadLane();

        if (!lane)
            return;             ///< 起不了线程 ⇒ 退回同步装载，行为与门禁之前一致

        // 只投递 MDL4 显式引用的 recipe / material_data，不再扫描整个模型目录。
        std::vector<scene::ModelMaterialBindingSpec> specs;
        if (!scene::ReadModelPackMaterialSpecsFromBytes(
                stream->request.GetPackBytes(),
                stream->request.GetPackSize(),
                stream->request.GetPackPath(),
                specs))
        {
            MLogErrorF(ECSRenderSystems,"[ModelStreaming] 材质扇出：模型包材质绑定无效 path={}",
                      stream->request.GetPackPath().c_str());
            return;
        }

        int recipes = 0;
        auto is_absolute = [](const OSString &path)
        {
            const int length = path.Length();
            return length > 0
                && (path[0] == OS_TEXT('/') || path[0] == OS_TEXT('\\')
                    || (length > 1 && path[1] == OS_TEXT(':')));
        };
        auto make_material_ref = [&](const std::string &relative) -> OSString
        {
            const OSString ref = hgl::ToOSString(relative.c_str());
            if (is_absolute(ref)
                || (relative.size() >= 4 && relative.compare(0, 4, "rcp:") == 0)
                || (relative.size() >= 7 && relative.compare(0, 7, "mtldata") == 0)
                || (relative.size() >= 5 && relative.compare(0, 5, "pack(") == 0))
                return ref;
            if (scene_dir.IsEmpty())
                return OSString();
            return scene_dir + OS_TEXT("/") + ref;
        };
        for (const scene::ModelMaterialBindingSpec &spec : specs)
        {
            const OSString recipe_path = make_material_ref(spec.recipe_file);
            if (recipe_path.IsEmpty())
            {
                MLogErrorF(ECSRenderSystems,"[ModelStreaming] 材质配方无法定位，且当前来源没有物理目录: {}",
                          spec.recipe_file.c_str());
            }
            else if (lane->BeginRecipeFile(recipe_path))
                ++recipes;
            if (!spec.data_file.empty())
            {
                const OSString data_path = make_material_ref(spec.data_file);
                if (!data_path.IsEmpty())
                    lane->BeginDataBlockFile(data_path);
            }
        }

        MLogDebugF(ECSRenderSystems,"[ModelStreaming] 显式材质扇出：dir={} recipes={}",
                  scene_dir.c_str(), recipes);
    }

    void ModelStreamingSystem::SetBuildSettings(const scene::GeometryVertexFormat &gvf,
                                                const ::hgl::mtl::MaterialRecipe *default_recipe,
                                                const ::hgl::mtl::MaterialRecipe *const *recipe_table,
                                                uint32_t recipe_table_count,
                                                const OSString &base_dir,
                                                bool auto_scene_materials)
    {
        settings.geometry_vertex_format = gvf;
        settings.default_recipe         = default_recipe;
        settings.recipe_table           = (recipe_table_count > 0) ? recipe_table : nullptr;
        settings.recipe_table_count     = (recipe_table_count > 0) ? recipe_table_count : 0;
        settings.base_dir               = base_dir;
        settings.auto_scene_materials   = auto_scene_materials;
        settings.valid                  = true;
    }

    bool ModelStreamingSystem::EnsureManagers()
    {
        if (!context)
            return false;

        if (!read_service)
        {
            if (scene::GraphicsContext *gc = context->Environment().GetGraphicsContext())
                read_service = gc->GetAssetReadService();
        }

        return read_service != nullptr;
    }

    ModelStreamingSystem::AssetStream *ModelStreamingSystem::FindStream(const ModelAssetHandle handle)const
    {
        if (!handle.IsValid())
            return nullptr;

        for (AssetStream *stream : streams)
            if (stream && stream->handle == handle)
                return stream;

        return nullptr;
    }

    void ModelStreamingSystem::ReleaseReadSubscription(AssetStream *stream)
    {
        if (!stream)
            return;

        if (stream->read_subscription && read_service)
            read_service->Cancel(stream->read_subscription);

        stream->read_subscription = 0;
        stream->read_task = 0;
        stream->read_generation = 0;
    }

    void ModelStreamingSystem::CancelStreamRead(AssetStream *stream)
    {
        if (!stream)
            return;

        ReleaseReadSubscription(stream);
        stream->request.Cancel();
        stream->read_path.Clear();
    }

    ModelStreamingSystem::AssetStream *ModelStreamingSystem::EnsureStream(const ModelAssetHandle handle,
                                                                         const uint64 dispatch_epoch)
    {
        if (!handle.IsValid())
            return nullptr;

        // R5-a：同一身份可能有**上一轮**的流。复用它的条件必须同时满足
        // 「代次一致」与「尚未 settled」：
        //   · 代次不一致 ⇒ 资产已重新派发（或已关闭后重开），旧流的数据不能再用；
        //   · 已 settled  ⇒ 旧请求已终结，跳过 settled 的 Advance 会让新请求
        //     永远推进不下去（资产停在 Loading）。
        for (int i = streams.GetCount() - 1; i >= 0; --i)
        {
            AssetStream *stream = streams[i];

            if (!stream)
            {
                streams.DeleteSwap(i);
                continue;
            }

            if (!(stream->handle == handle))
                continue;

            if (stream->dispatch_epoch == dispatch_epoch && !stream->settled)
                return stream;

            // 过期流：取消本世界的订阅并销毁。共享任务仅由最后一个订阅撤销。
            CancelStreamRead(stream);
            delete stream;
            streams.DeleteSwap(i);
            break;
        }

        AssetStream *stream = new AssetStream;

        stream->handle      = handle;
        stream->dispatch_epoch = dispatch_epoch;
        streams.Add(stream);

        return stream;
    }

    void ModelStreamingSystem::CountPrimitives(const scene::ModelAssetContent &content,
                                               int &total,
                                               int &ready,
                                               int &failed,
                                               scene::GeometryAssetRegistry *geometry_registry)
    {
        total  = 0;
        ready  = 0;
        failed = 0;

        for (const scene::PrimitiveAsset &primitive : content.assets)
        {
            ++total;

            if (scene::IsPrimitiveGeometryReady(primitive, geometry_registry))
            {
                ++ready;
                continue;
            }

            // 终态检测经几何代际身份作用域借用（rh4-pc-4e，§23.3）：不再经可能已退休
            // 的观察指针取表。借用成功即可读载荷状态（未就绪不影响读取）；借用失败
            // ⇒ 几何已退休/清表 ⇒ 终态。
            const hgl::GeometryHandle geo_handle = primitive.GetGeometryHandle();

            if (geo_handle.IsValid() && geometry_registry)
            {
                const auto geo_borrow = geometry_registry->BorrowGeometry(geo_handle);

                if (geo_borrow)
                {
                    // 几何读盘/解析失败是终态：`GeometryStreamingSystem` 不自动重试，
                    // 不按失败落定的话子项永远等不到 ⇒ 场景恒停在 `Assembling`。
                    if (geo_borrow->GetPayloadState() == hgl::PayloadState::LoadFailed)
                        ++failed;

                    // 其余状态（MetaOnly / Loading / Unloading）是真异步在途：
                    // 一律判失败会把「还在读盘」误杀成终态，必须继续等。
                    continue;
                }

                // 借用失败 ⇒ 几何已退休/清表 ⇒ 终态。
                ++failed;
                continue;
            }

            // 没有可解析的几何来源。`PrimitiveAsset` 是**不可变**配对：构造期既没有内联
            // 几何也没有可借用的资产身份，之后就没有任何路径能让它就绪 —— `LoadStaticMesh`
            // 对读盘失败的图元塞的正是这样一个默认构造占位（`out_assets.emplace_back()`）。
            // 它既不算就绪也不算失败的话，`GetPendingChildCount()` 永远归不了零，
            // `CommitModel()` 永远返回 false ⇒ 场景永久停在 `Assembling`。
            ++failed;
        }
    }

    void ModelStreamingSystem::PruneStreams()
    {
        scene::ModelAssetRegistry *registry = scene::GetDefaultModelAssetRegistry();

        if (!registry)
        {
            for (AssetStream *stream : streams)
                delete stream;

            streams.Clear();
            return;
        }

        for (int i = streams.GetCount() - 1; i >= 0; --i)
        {
            AssetStream *stream = streams[i];

            if (!stream)
            {
                streams.DeleteSwap(i);
                continue;
            }

            // 身份判活（而不是「指针还在表里」）：表被清空/重建后旧身份必然解析失败。
            // c45：身份仍在时还要看准入是否已关闭 —— 关闭后的迟到回调必须一律丢弃。
            if (registry->IsModelAssetHandleAlive(stream->handle))
            {
                auto borrow = registry->BorrowModelAsset(stream->handle);

                // R5-a：代次不符 ⇒ 这是上一轮的流（资产已 Reset / 重新派发），
                // 它的请求与产物都不再属于当前这一轮，必须丢弃并由下一次派发重建。
                if (borrow && !borrow->IsClosing()
                 && borrow->GetRequestEpoch() == stream->dispatch_epoch)
                    continue;
            }

            CancelStreamRead(stream);
            delete stream;
            streams.DeleteSwap(i);
        }
    }

    void ModelStreamingSystem::AcquireOneFrame()
    {
        scene::ModelAssetRegistry *registry = scene::GetDefaultModelAssetRegistry();

        if (!registry)
            return;

        if (!settings.valid)
        {
            // 没有几何顶点格式与配方就无法解析 —— 与其画出一个空场景，
            // 不如把原因写进句柄，调用方一眼能看出是「忘了配置」。
            for (scene::ModelAsset *asset : registry->GetAssets())
            {
                if (asset && asset->GetState() == scene::ModelAssetState::Unloaded)
                    asset->Fail("场景流送系统尚未配置几何顶点格式 / 材质配方（SetBuildSettings）");
            }

            return;
        }

        int submitted = 0;

        for (scene::ModelAsset *asset : registry->GetAssets())
        {
            if (submitted >= kMaxSubmitPerFrame)
                break;

            if (!asset)
                continue;

            const scene::ModelAssetState asset_state = asset->GetState();
            if (asset_state != scene::ModelAssetState::Unloaded
                && asset_state != scene::ModelAssetState::Loading)
                continue;

            const ModelAssetHandle handle = registry->HandleOf(asset);
            if (asset_state == scene::ModelAssetState::Loading)
            {
                AssetStream *existing = FindStream(handle);
                if (existing
                    && (existing->read_subscription != 0 || existing->request.IsReady()))
                    continue;
            }

            AssetStream *stream = EnsureStream(handle, asset->GetRequestEpoch());

            if (!stream)
                continue;

            // c45 / R5-b：关闭准入后不得再提交新读盘。这个判定必须在**分配字节源
            // 之前** —— 旧实现先 new 一个 `AssetURIByteSource`，再在下面检查关闭并
            // 直接 continue，于是关闭中的资产每帧泄漏一个 source。
            if (asset->IsClosing())
            {
                stream->settled = true;
                continue;
            }

            OSString read_path = ToOSString(asset->GetURI().c_str());
            OSString physical_path;

            if (scene::ResolveAssetPhysicalPath(read_path, physical_path))
                read_path = physical_path;

            AnsiString identity;
            if (!asset::AssetReadService::MakeModelReadKey(asset->GetURI(), identity))
            {
                asset->Fail("模型包读取身份无效");
                stream->settled = true;
                continue;
            }

            asset::AssetTaskId read_task = 0;
            uint64 read_generation = 0;
            const asset::AssetSubscriptionId subscription =
                read_service->Subscribe(identity, AnsiString("mdl4"),
                                        &read_task, &read_generation);

            if (subscription == 0)
            {
                if (asset_state == scene::ModelAssetState::Unloaded)
                    asset->Fail("模型包读盘提交失败");
                stream->settled = true;
                continue;
            }

            stream->read_subscription = subscription;
            stream->read_task = read_task;
            stream->read_generation = read_generation;
            stream->read_path = read_path;

            if (asset_state == scene::ModelAssetState::Unloaded)
            {
                if (!asset->BeginStreaming(read_task))
                {
                    // 关闭竞态：派发已被拒 ⇒ 仅撤销本世界订阅，其他世界不受影响。
                    ReleaseReadSubscription(stream);
                    stream->read_path.Clear();
                    stream->settled = true;
                    continue;
                }
            }

            // R5-a：首个世界 `BeginStreaming` 会推进派发代次；后续世界加入同一
            // 在途任务时沿用当前派发代次并持有自己的订阅份额。
            stream->dispatch_epoch = asset->GetRequestEpoch();
            stream->settled = false;
            ++submitted;
        }
    }

    void ModelStreamingSystem::Advance()
    {
        // R5-b：`AdvanceOne` 可能同步触发 `on_ready`，而回调里可以关闭资产甚至
        // `Shutdown()` 本系统（清空并销毁 `streams`）。旧实现用范围 for 缓存指针，
        // 回调返回后仍写 `stream->settled` —— 典型的 use-after-free。
        for (int i = 0; i < streams.GetCount(); ++i)
        {
            AssetStream *stream = streams[i];

            if (!stream || stream->settled)
                continue;

            const uint32 gen = stream_generation;
            const bool   done = AdvanceOne(stream);

            // 表已被回调换掉（Shutdown/重建）⇒ 立刻停手，绝不再碰旧指针。
            if (gen != stream_generation)
                return;

            // 表长度或该槽位已变（PruneStreams/回调重建）⇒ 重新对齐当前表。
            if (i >= streams.GetCount() || streams[i] != stream)
            {
                --i;
                continue;
            }

            if (done)
                stream->settled = true;
        }
    }

    bool ModelStreamingSystem::AdvanceOne(AssetStream *stream)
    {
        // 身份 → 载荷：整段推进期间持租约（推进里会改资产状态、登记计划单与产物）。
        scene::ModelAssetRegistry *registry = scene::GetDefaultModelAssetRegistry();

        scene::ModelAssetRegistry::ModelAssetBorrow asset_borrow =
            registry ? registry->BorrowModelAsset(stream->handle)
                     : scene::ModelAssetRegistry::ModelAssetBorrow();

        scene::ModelAsset *asset = asset_borrow ? asset_borrow.Get() : nullptr;

        if (!asset)
        {
            CancelStreamRead(stream);
            return true;                    ///< 身份已失效：本流收口（PruneStreams 会清掉）
        }

        // c45：已关闭准入 ⇒ 不再推进任何阶段（迟到回调不得写 content / 改状态）。
        if (asset->IsClosing())
        {
            CancelStreamRead(stream);
            return true;
        }

        // 4c 安全门禁（§23.3）：就绪判定经代际句柄作用域借用，注册表取自系统上下文。
        scene::GeometryAssetRegistry *geometry_registry = nullptr;
        if (context)
            if (scene::GraphicsContext *gc = context->Environment().GetGraphicsContext())
                geometry_registry = gc->GetGeometryAssetRegistry();

        scene::ModelAssetState state = asset->GetState();

        if (state == scene::ModelAssetState::Failed)
        {
            CancelStreamRead(stream);
            return true;
        }

        if (state == scene::ModelAssetState::Unloaded)
            return false;                   ///< 还没轮到它

        // ── 阶段 B-1：读盘完成 ⇒ 用同一份字节建计划单（不再读第二遍盘） ──────
        if (state == scene::ModelAssetState::Loading)
        {
            if (!stream->request.IsReady())
            {
                asset::AssetTaskSnapshot read_snapshot;
                if (stream->read_subscription == 0 || !read_service
                    || !read_service->GetSubscriptionSnapshot(stream->read_subscription, read_snapshot))
                {
                    ReleaseReadSubscription(stream);
                    asset->Fail("模型包读取请求已失效");
                    return true;
                }

                if (read_snapshot.state == asset::AssetTaskState::Pending
                    || read_snapshot.state == asset::AssetTaskState::Running)
                    return false;

                if (read_snapshot.state != asset::AssetTaskState::Ready)
                {
                    ReleaseReadSubscription(stream);
                    asset->Fail("模型包读取失败");
                    return true;
                }

                stream->read_generation = read_snapshot.generation;
                const bool bytes_ready = stream->request.SetPackBytes(read_snapshot.data,
                                                                     read_snapshot.size,
                                                                     stream->read_path);
                ReleaseReadSubscription(stream);
                stream->read_path.Clear();

                if (!bytes_ready)
                {
                    asset->Fail("模型包读取缓冲复制失败");
                    return true;
                }
            }

            scene::ModelLoadPlan plan;
            AnsiString           plan_error;

            if (!scene::BuildModelLoadPlanFromBytes(asset->GetURI(),
                                                    stream->request.GetPackBytes(),
                                                    stream->request.GetPackSize(),
                                                    plan,
                                                    nullptr,
                                                    &plan_error))
            {
                const AnsiString reason = plan_error.IsEmpty()
                                        ? AnsiString("场景依赖解析失败")
                                        : plan_error;

                asset->Fail(reason.c_str());
                return true;
            }

            stream->plan_built = true;

            // 计划单没有任何外部子项时 `SetPlan` 会在内部直接提交 ——
            // 但解析产物还没生成，因此这里**不能**提前返回，必须继续往下走。
            asset->SetPlan(plan, stream->request.GetPackPath());

            state = asset->GetState();

            // 字节已在手、目录已知：趁主线程还在建产物，把配方目录投给工作线程，
            // 让解析与下面这一段重叠，而不是等 `Build()` 时再同步扫盘。
            if (settings.preload_scene_recipes && !stream->material_fanout)
                FanOutMaterialDeps(stream);
        }

        // ── 阶段 B-2：解析产物（图元 + 节点树） ───────────────────────────────
        if (!stream->content_built)
        {
            if (state == scene::ModelAssetState::Failed)
                return true;

            // 配方门禁：等场景目录的配方在后台落地。`Build()` 之后紧接着的材质
            // 装配（`FindOrLoadMaterialRecipe` / 目录扫描回退）就全部命中表，
            // 主线程上不再出现整目录扫盘。
            //
            // 车道起不了 / 目录不可枚举 / 调用方关掉预载时这一步立刻放行。
            if (settings.preload_scene_recipes && context)
                if (scene::GraphicsContext *gc = context->Environment().GetGraphicsContext())
                    if (gc->IsMaterialAsyncLoadPending())
                        return false;

            // ── 阶段 B-2 前置：系统自装配 ─────────────────────────────────────
            // 门禁放行后，材质车道落在注册表里的配方与数据块已经够一次纯绑定
            // 解析 —— 全程零同步扫盘。只尝试一次：装配不成则回退调用方给的
            // `default_recipe`；两者皆空 ⇒ 终态失败（与旧版启动失败同语义）。
            const ::hgl::mtl::MaterialRecipe *default_eff     = settings.default_recipe;
            const ::hgl::mtl::MaterialRecipe *const *table_eff = settings.recipe_table;
            uint32_t table_count_eff = settings.recipe_table_count;

            if (!table_eff && settings.auto_scene_materials && !stream->mats_resolved && context)
            {
                stream->mats_resolved = true;

                if (scene::GraphicsContext *gc = context->Environment().GetGraphicsContext())
                {
                    std::vector<scene::ModelMaterialBindingSpec> specs;
                    if (scene::ReadModelPackMaterialSpecsFromBytes(
                            stream->request.GetPackBytes(),
                            stream->request.GetPackSize(),
                            stream->request.GetPackPath(),
                            specs))
                    {
                        OSString dir = settings.base_dir;
                        OSString located = stream->request.GetPackPath();
                        if (asset::AssetURI::Parse(located).IsMounted())
                        {
                            OSString physical;
                            if (scene::ResolveAssetPhysicalPath(located, physical))
                                located = physical;
                        }
                        if (dir.IsEmpty() && !located.IsEmpty())
                            dir = hgl::filesystem::Path(located).GetParent().ToOSString();

                        if (scene::ResolveSelfContainedModelMaterials(
                                *gc, specs, dir, stream->mats) &&
                            !stream->mats.table.empty())
                        {
                            default_eff     = stream->mats.fallback;
                            table_eff       = stream->mats.table.data();
                            table_count_eff = static_cast<uint32_t>(stream->mats.table.size());
                        }
                        else if (specs.empty())
                        {
                            // Material-less MDL4 models are valid: keep caller's default recipe.
                        }
                    }
                }

                if (!table_eff && !default_eff)
                {
                    asset->Fail("材质装配失败：模型包显式引用的配方或数据块不可用");
                    return true;
                }
            }

            scene::ModelAssetRegistry *registry = asset->GetRegistry();
            scene::ModelAssetContent  &content  = asset->GetMutableContent();

            if (!geometry_registry)
            {
                content.Clear();
                asset->Fail("模型流送缺少 GeometryAssetRegistry");
                return true;
            }

            const OSString base_dir = settings.base_dir.IsEmpty()
                                    ? stream->request.GetPackPath()
                                    : settings.base_dir;

            if (!stream->request.Build(registry->GetDevice(),
                                       geometry_registry,
                                       settings.geometry_vertex_format,
                                       default_eff,
                                       base_dir,
                                       content.assets,
                                       content.nodes,
                                       content.root_nodes,
                                       table_eff,
                                       table_count_eff,
                                       &content.meta))
            {
                content.Clear();
                asset->Fail("模型包解析失败");
                return true;
            }

            stream->content_built = true;

            // 计划单已判为空依赖（`SetPlan` 当时就提交了）：产物补完即完成。
            if (asset->GetState() == scene::ModelAssetState::Ready)
                return true;

            // 子项口径换成「图元数」：几何才是场景就绪的真门禁（见头文件说明）。
            int total  = 0;
            int ready  = 0;
            int failed = 0;

            CountPrimitives(content, total, ready, failed, geometry_registry);

            asset->SetChildTotal(total);

            if (total == 0)
            {
                // 没有任何图元需要等几何：没有可轮询的对象，直接提交。
                asset->CommitModel();
                return true;
            }

            // 产物出来时就已全部就绪（内置/已驻留几何）⇒ 当场提交成 `Ready`。
            if ((ready > 0 || failed > 0) && asset->SettleAllChildren(ready, failed))
            {
                asset->CommitModel();
                return true;
            }
        }

        // ── 阶段 C：逐帧结算仍未就绪的图元几何 ───────────────────────────────
        int total  = 0;
        int ready  = 0;
        int failed = 0;

        CountPrimitives(asset->GetContent(), total, ready, failed, geometry_registry);

        const int ready_delta  = ready  - asset->GetReadyChildCount();
        const int failed_delta = failed - asset->GetFailedChildCount();

        if (ready_delta > 0 || failed_delta > 0)
        {
            // 「落定」只是记账；把状态机推到 `Ready` 必须显式提交。
            if (asset->SettleAllChildren(ready_delta < 0 ? 0 : ready_delta,
                                         failed_delta < 0 ? 0 : failed_delta))
            {
                asset->CommitModel();
                return true;
            }
        }

        return false;
    }

    void ModelStreamingSystem::Update(float delta_time)
    {
        (void)delta_time;

        // IO 泵段依赖 LoadedFileManager；装配段⑦不依赖：无设备的进程里
        // 守卫/状态机（策略拦截、终态、防悬垂）仍要推进，产物段被空 content
        // 自然挡住，不会误接线。
        if (EnsureManagers())
        {
            read_service->Pump();       ///< ① 交付共享任务完成事件
            PruneStreams();             ///< ② 丢掉注册表已清掉的句柄（防悬垂）
            PumpMaterialLane();         ///< ③ 把材质车道解析好的配方提交进表
            AcquireOneFrame();          ///< ④ 本世界订阅模型包读取
            read_service->DispatchPending(); ///< ⑤ 每个共享键至多提交一次底层读盘
            Advance();                  ///< ⑥ 搬运字节并推进解析／构图
            read_service->Collect();    ///< ⑦ 回收已归零的文件引用
        }

        InstantiateModelRefs();         ///< ⑦ 装配段：推进 ModelRefComponent 三段实例化
    }

    void ModelStreamingSystem::InstantiateModelRefs()
    {
        if (!context)
            return;

        ValueArray<ModelRefComponent *> refs;
        context->GetComponents<ModelRefComponent>(refs);
        if (refs.GetCount() <= 0)
            return;                 ///< 组件表为空 ⇒ 零开销早退

        // registry::Clear() 会直接析构句柄；组件只借观察指针，用前先对一遍表
        // （与 PruneStreams 对 streams 的防悬垂同一口径）。
        scene::ModelAssetRegistry *registry = scene::GetDefaultModelAssetRegistry();

        // 装配规则本身在 `assembly::AdvanceModelAssembly`（纯状态机）；
        // 这里只提供「材质行绑定从哪来」——车道内部结构不外泄给装配驱动。
        assembly::MaterialRowsProvider provider;
        provider.user = this;
        provider.resolve = [](void *user,
                              ModelAssetHandle handle,
                              const scene::GlobalSSBOBinding *&out_rows,
                              uint32_t &out_row_count) -> bool
        {
            auto *self = static_cast<ModelStreamingSystem *>(user);
            AssetStream *st = self ? self->FindStream(handle) : nullptr;

            if (!st || st->mats.bindings.empty())
                return false;

            out_rows      = st->mats.bindings.data();
            out_row_count = static_cast<uint32_t>(st->mats.bindings.size());
            return true;
        };

        for (ModelRefComponent *ref : refs)
        {
            if (!ref)
                continue;

            assembly::AdvanceModelAssembly(*context, *ref, registry, provider);
        }
    }

    int ModelStreamingSystem::GetReadyModelCount()const
    {
        scene::ModelAssetRegistry *registry = scene::GetDefaultModelAssetRegistry();

        return registry ? registry->GetReadyCount() : 0;
    }
}//namespace hgl::ecs
