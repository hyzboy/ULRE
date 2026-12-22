#include<hgl/scene/module/EnvironmentManager.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/mtl/ShaderBufferSources.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/StructView.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>



namespace hgl::scene
{
    EnvironmentManager::Profile *EnvironmentManager::FindProfile(::hgl::render::EnvProfileID id) const
    {
        for (const auto &sp : profiles)
            if (sp.valid() && sp->id == id)
                return sp.get();
        return nullptr;
    }

    EnvironmentManager::Profile *EnvironmentManager::FindProfile(const AnsiString &name) const
    {
        for (const auto &sp : profiles)
            if (sp.valid() && sp->name == name)
                return sp.get();
        return nullptr;
    }

    /// 物化 profile 的**一个参数段**到 SSBO。
    ///
    /// 必须用 CreateSSBO：只有它带 SHADER_DEVICE_ADDRESS usage（BDA 取址前提）；
    /// 数据经**世界表**解引用（addr_ambient_env），不吃 Scene 集绑定。
    /// 段不在设备级 dirty 扫描 registry 内（仅 StagedBuffer 注册）：数据写进映射窗口即可，
    /// Commit() 只把窗口范围标脏交 L2（staged 由 RenderBufferUploadSystem 上传）。
    ///
    /// 地址不在这里入表（世界私有字段，`ECSContext::SyncWorldAddresses` 写本世界槽），
    /// 但物化处做一次取址 fail-fast：取不到地址 = shader 解引用 0 基址（UB），校验层抓不到这类崩。
    template<typename T>
    static bool MaterializeProfileSegment(GraphicsContext *gc,
                                          EnvironmentManager::Profile *profile,
                                          ::hgl::render::vulkan::StructView<T> *&segment,
                                          const T &init,
                                          const char *seg_name)
    {
        if (!profile)
            return false;

        if (segment)
            return true;

        if (!gc)
            return false;

        auto *buffer_manager = gc->GetBufferManager();
        if (!buffer_manager)
            return false;

        MLogInfoF(SceneModule,"[EnvironmentManager] Materialize{}: {}", seg_name, profile->name.c_str());

        AnsiString buf_name = seg_name;
        buf_name += ":";
        buf_name += profile->name;

        auto *buf = buffer_manager->CreateSSBO(buf_name, ::hgl::render::vulkan::StructView<T>::GetSize());
        if (!buf)
        {
            MLogErrorF(SceneModule,"[EnvironmentManager] create {} UBO failed: {}", seg_name, profile->name.c_str());
            return false;
        }

        buf->SetUpdateClass(::hgl::render::vulkan::BufferUpdateClass::Deferred);
        segment = ::hgl::render::vulkan::StructView<T>::Create(buf, false);
        if (!segment)
        {
            const BufferHandle handle = buf->GetHandle();
            MLogErrorF(SceneModule,"[EnvironmentManager] create {} accessor failed: {}", seg_name, profile->name.c_str());
            if (buffer_manager->ReleaseDeviceBuffer(handle) == BufferReleaseStatus::Failed)
                MLogErrorF(SceneModule,"[EnvironmentManager] create {} accessor 回滚释放未被受理", seg_name);
            return false;
        }

        segment->Update(init);      // 拷贝数据 + 置脏
        segment->Commit();          // 标脏交 L2

        if (gc->GetDevice()->GetBufferDeviceAddressAligned16(buf->GetBuffer()) == 0)
        {
            MLogErrorF(SceneModule,"[EnvironmentManager] {} 取不到设备地址（usage / 16B 对齐）：{}",
                      seg_name, profile->name.c_str());
            const BufferHandle handle = segment->GetBufferHandle();
            delete segment;
            segment = nullptr;
            if (buffer_manager->ReleaseDeviceBuffer(handle) == BufferReleaseStatus::Failed)
                MLogErrorF(SceneModule,"[EnvironmentManager] {} 取址失败回滚释放未被受理", seg_name);
            return false;
        }

        return true;
    }

    bool EnvironmentManager::MaterializeAmbientEnvUBO(Profile *profile)
    {
        if (gpu_detached)
            return false;

        return MaterializeProfileSegment(GetGraphicsContext(), profile,
                                         profile->ambient_env_ubo, profile->cpu.ambient_env, "AmbientEnvUBO");
    }

    /// 解挂一个参数段的视图，返回供显式归还使用的句柄快照（不得在载荷退休后读取原指针）。
    template<typename T>
    static BufferHandle DetachProfileSegment(::hgl::render::vulkan::StructView<T> *&segment)
    {
        if (!segment)
            return BufferHandle();

        const BufferHandle handle = segment->GetBufferHandle();
        delete segment;
        segment = nullptr;
        return handle;
    }

    /// 归还一个参数段（运行期归还 / 初始化回滚共用；两个段同形）。
    template<typename T>
    static void ReleaseProfileSegment(::hgl::render::vulkan::StructView<T> *&segment, BufferManager *buffer_manager)
    {
        const BufferHandle handle = DetachProfileSegment(segment);
        if (!buffer_manager || !handle.IsValid())
            return;

        if (buffer_manager->ReleaseDeviceBuffer(handle) == BufferReleaseStatus::Failed)
            MLogErrorF(SceneModule,"[EnvironmentManager] environment-buffer 释放请求未被受理，责任仍由调用方承担");
    }

    void EnvironmentManager::DetachGpuResourcesForClose()
    {
        gpu_detached = true;

        for (auto &sp : profiles)
        {
            if (!sp.valid())
                continue;

            // 载荷仍由统一的生命周期簿持有并即将退休；此处只撤掉视图和 CPU 别名。
            (void)DetachProfileSegment(sp->ambient_env_ubo);
        }
    }

    void EnvironmentManager::EnsureDefault()
    {
        if (gpu_detached || FindProfile(::hgl::render::kEnvProfileDefault))
            return;

        auto *gc = GetGraphicsContext();
        MLogInfoF(SceneModule,"[EnvironmentManager] EnsureDefault: gc={:p} bm={:p}",
                 (void *)gc,
                 (void *)(gc ? gc->GetBufferManager() : nullptr));
        if (!gc || !gc->GetBufferManager())
            return;    // BufferManager 未就绪，推迟到下次访问

        auto p = hgl::SharedPtr<Profile>(new Profile());
        p->id = ::hgl::render::kEnvProfileDefault;
        p->name = "default";
        // T6b：这里不再调 `sky.SetTime(10,0,0)` —— 天空已不含光源参数（光晕色也不再是字段，
        // shader 直接读主光色）；默认 profile 的天空数据（底色 / 光晕强度 / IBL 句柄）与旧值逐字段相同，
        // 主光走世界私有光源行。
        profiles.Add(p);

        // default 立即物化并标脏：任何 world 第一帧的设备级上传扫描即可拿到有效数据。
        MaterializeAmbientEnvUBO(p.get());

        MLogInfoF(SceneModule,"[EnvironmentManager] default profile ready (ambient_env UBO={:p})",
                 (void *)(p->ambient_env_ubo ? p->ambient_env_ubo->GetGPUBuffer() : nullptr));
    }

    EnvironmentManager::EnvironmentManager(GraphicsContext *gc)
        : GraphModuleInherit<EnvironmentManager, GraphModule>(gc, "EnvironmentManager")
    {
    }

    EnvironmentManager::~EnvironmentManager()
    {
        // 唯一强引用在本表：表项销毁即归还 profile（GPU 物化由 Release() 负责）。
        profiles.Clear();
    }

    void EnvironmentManager::OnGraphicsContextChanged(GraphicsContext *)
    {
        EnsureDefault();
    }

    void EnvironmentManager::Release()
    {
        auto *gc = GetGraphicsContext();
        auto *buffer_manager = gc ? gc->GetBufferManager() : nullptr;

        for (auto &sp : profiles)
        {
            if (!sp.valid())
                continue;

            if (gpu_detached)
            {
                (void)DetachProfileSegment(sp->ambient_env_ubo);
                continue;
            }

            ReleaseProfileSegment(sp->ambient_env_ubo, buffer_manager);
        }
    }

    ::hgl::render::EnvProfileID EnvironmentManager::Create(const AnsiString &name, const EnvironmentInfo &init_info)
    {
        if (auto *exist = FindProfile(name))
            return exist->id;

        auto p = hgl::SharedPtr<Profile>(new Profile());
        p->id = next_id++;
        p->name = name;
        p->cpu = init_info;
        profiles.Add(p);
        return p->id;
    }

    ::hgl::render::EnvProfileID EnvironmentManager::Find(const AnsiString &name) const
    {
        auto *p = FindProfile(name);
        return p ? p->id : ::hgl::render::kEnvProfileInvalid;
    }

    EnvironmentInfo *EnvironmentManager::Edit(::hgl::render::EnvProfileID id)
    {
        auto *p = FindProfile(id);
        return p ? &p->cpu : nullptr;
    }

    void EnvironmentManager::MarkDirty(::hgl::render::EnvProfileID id)
    {
        auto *p = FindProfile(id);
        if (!p)
            return;

        if (p->ambient_env_ubo)
        {
            p->ambient_env_ubo->Update(p->cpu.ambient_env);
            p->ambient_env_ubo->Commit();
        }
        // 影子数据不在本模块（T6b/P4：随世界，见 ECSContext::CommitShadowInfo）。
    }

    bool EnvironmentManager::SetAmbientProvider(::hgl::render::EnvProfileID id, const AnsiString &module_name)
    {
        auto *p = FindProfile(id);
        if (!p)
        {
            MLogWarningF(SceneModule,"[EnvironmentManager] SetAmbientProvider: 无效 profile 句柄 {}", id);
            return false;
        }

        if (p->ambient_module_name == module_name)
            return true;

        MLogInfoF(SceneModule,"[EnvironmentManager] ambient provider: profile={} {} -> {}",
                 p->name.c_str(),
                 p->ambient_module_name.IsEmpty() ? "(template default)"
                                                  : p->ambient_module_name.c_str(),
                 module_name.IsEmpty() ? "(template default)" : module_name.c_str());

        p->ambient_module_name = module_name;
        return true;
    }

    const AnsiString &EnvironmentManager::GetAmbientProvider(::hgl::render::EnvProfileID id) const
    {
        static const AnsiString empty;

        auto *p = FindProfile(id);
        if (!p)
            p = FindProfile(::hgl::render::kEnvProfileDefault);      // 无效句柄回退 default（与 Edit 同语义）

        return p ? p->ambient_module_name : empty;
    }

    uint64_t EnvironmentManager::GetAmbientEnvAddress(::hgl::render::EnvProfileID id)
    {
        if (gpu_detached)
            return 0;

        EnsureDefault();

        Profile *p = FindProfile(id);
        if (!p)
            p = FindProfile(::hgl::render::kEnvProfileDefault);      // 无效句柄回退 default（与 Edit 同语义）
        if (!p || !MaterializeAmbientEnvUBO(p))
            return 0;

        auto *gc = GetGraphicsContext();
        auto *device = gc ? gc->GetDevice() : nullptr;
        if (!device)
            return 0;

        const uint64_t addr = device->GetBufferDeviceAddressAligned16(p->ambient_env_ubo->GetBuffer()->GetBuffer());
        if (addr == 0)
        {
            // 0 地址 = 读该段的 shader 解引用 0 基址（UB）⇒ 调用方必须保证不写进表
            MLogErrorF(SceneModule,"[EnvironmentManager] GetAmbientEnvAddress 取不到设备地址: {}", p->name.c_str());
        }
        return addr;
    }

    void EnvironmentManager::Release(::hgl::render::EnvProfileID id)
    {
        // 内置 default 可共享（任何世界都能用它），**不随任何世界销毁**；无效句柄 no-op。
        if (id == ::hgl::render::kEnvProfileInvalid || id == ::hgl::render::kEnvProfileDefault)
            return;

        for (int i = 0; i < profiles.GetCount(); ++i)
        {
            Profile *p = profiles[i].get();
            if (!p || p->id != id)
                continue;

            auto *gc = GetGraphicsContext();
            auto *buffer_manager = gc ? gc->GetBufferManager() : nullptr;

            if (gpu_detached)
                (void)DetachProfileSegment(p->ambient_env_ubo);
            else
                ReleaseProfileSegment(p->ambient_env_ubo, buffer_manager);

            MLogInfoF(SceneModule,"[EnvironmentManager] Release profile: {} (id={})",
                     p->name.c_str(), p->id);

            profiles.Delete(i);      // 唯一强引用随之释放 ⇒ Profile 析构
            return;
        }
    }
}//namespace hgl::scene
