// TestTemplateBindingIdentity.cpp —— rh5-template-owner：模板绑定按身份核对，不只按行号
//
// 背景（inventory「GPU 长期表与行池」行 + T1 契约）：
// `ModelTemplateMaterialTable` 以**裸行号** `uint32_t template_id` 为键。行号由
// `GlobalSSBOBufferRegistry::Acquire(ModelTemplatePool)` 发出、`ReleaseID` 归还，
// 归还后会被下一个模板复用（ABA）。旧实现直接按键命中 ⇒ 旧绑定会命中**别人的**模板，
// 材质行与 Shading Group 全错，而且不报错 —— 这是「静默画错」类缺陷。
//
// 注册表早已提供代际身份（`ModelTemplateHandle` / `GetModelTemplateHandle` /
// `ResolveModelTemplateID`），本节点把它接进绑定表：有身份时命中必须核对
// 「身份仍解析到同一行号」。
//
// 本测试钉住的语义（模型模板身份 P0）：
//   TB-1 行为：无身份 fail-closed；有身份看「解析出的行号」，不看身份相等；
//   TB-2 行为：真实槽表上「归还 → 复用」换代，旧身份解析不到旧行号；
//   TB-3 契约：表头暴露身份/判据/陈旧计数；命中缺身份 fail-closed、登记核对调用方身份、
//            不得按行号补身份、所有权不跨代际、缓存核身份、Clear 检查退休返回值；
//   TB-4 行为：真实 host-backed 注册表退休 → 复用，绑定判据（FindBinding 所用）fail-closed；
//   TB-5 契约：构建/实例/收集调用点携带权威身份，销毁用原始句柄守卫防 ABA 误杀；
//            模板→几何依赖边在绑定发布成功之后登记（rh7-geometry-retire）；
//   TB-9 行为：模板身份在世即 pin 住几何（退休普查 BlockedByDependents），身份失效
//            同点摘边、Release() 兜底摘净，未接图/身份无效分别降级为 Unavailable/NoIdentity。
//
// 运行：`TestTemplateBindingIdentity`，退出码 0 = 全部通过；非零 = 失败阶段号。

#include <hgl/ecs/support/material/ModelTemplateMaterialTable.h>
#include <hgl/ecs/support/material/ModelTemplateBuilder.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceDependencyGraph.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/core/ResourceUnloadAdmission.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/scene/ssbo/ModelTemplateRows.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/module/GraphModuleManager.h>
#include <hgl/scene/vulkan/assets/ModelTemplateManager.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/type/String.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/io/FileOutputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#if defined(_WIN32)
#include <windows.h>
#include <stdlib.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;
#endif

namespace
{
    using namespace hgl;
    using namespace hgl::ecs;

    int g_failed = 0;
    int g_passed = 0;
    int g_phase  = 0;

    AnsiString g_fail_log;

    struct FakeTemplateSlot
    {
        uint32_t template_id = 0;
    };

    using SlotMap = GenerationalSlotMap<ModelTemplateTag, FakeTemplateSlot>;

    bool RegisterBlockedBinding(ModelTemplateMaterialTable *table)
    {
        TemplateRenderBinding binding;
        binding.template_id = 1u;
        binding.owns_gpu_rows = true;
        binding.uses_instance_material = true;
        binding.groups.Add(TemplateShadingGroupDesc{});
        return table->RegisterBinding(binding);
    }

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestTemplateBindingIdentity 失败（阶段 %d）: %s", g_phase, what);

            g_fail_log += AnsiString("[phase ");
            g_fail_log += AnsiString::numberOf(g_phase);
            g_fail_log += "] ";
            g_fail_log += what;
            g_fail_log += "\n";
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream fis(path);

        if (!fis || fis->GetSize() <= 0)
            return false;

        char  chunk[4096];
        int64 got;

        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out_text.Strcat(chunk, static_cast<int>(got));

        return true;
    }

    bool Contains(const AnsiString &src, const char *needle)
    {
        return strstr(src.c_str(), needle) != nullptr;
    }

    int IndexOf(const AnsiString &src, const char *needle)
    {
        const char *found = strstr(src.c_str(), needle);
        return found ? static_cast<int>(found - src.c_str()) : -1;
    }

    // ── TB-1 判定看行号，不看身份相等 ─────────────────────────────────────
    void TestBindingCurrentRule()
    {
        g_phase = 1;

        SlotMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::ModelTemplate)));

        FakeTemplateSlot payload;
        payload.template_id = 77;

        const ModelTemplateHandle handle = map.Acquire(&payload);

        if (!Check(handle.IsValid(), "TB-1 前置：登记给出有效身份"))
            return;

        TemplateRenderBinding binding;
        binding.template_id = 77;

        // 无身份 ⇒ fail-closed（模型模板身份 P0）：裸行号不含代际，行号被复用后
        // 无法证明历史归属，不得沿用「直接命中」把别人的材质行画上去。
        Check(!TemplateRenderBinding::IsCurrent(binding, 77),
              "TB-1 无身份必须 fail-closed（裸行号不含代际）");
        Check(!TemplateRenderBinding::IsCurrent(binding, 0),
              "TB-1 无身份时解析失败同样 fail-closed");

        // 有身份：解析出的行号必须与记录一致。
        binding.template_handle = handle;

        Check(TemplateRenderBinding::IsCurrent(binding, 77),
              "TB-1 身份仍解析到同一行号时必须成立");
        Check(!TemplateRenderBinding::IsCurrent(binding, 78),
              "TB-1 身份解析到别的行号必须判陈旧（行号已被复用给别人）");
        Check(!TemplateRenderBinding::IsCurrent(binding, 0),
              "TB-1 身份解析失败（表重建/已归还）必须判陈旧");

        FakeTemplateSlot *handed = nullptr;
        map.ReleaseSlot(handle, handed);
    }

    // ── TB-2 真实槽表：归还后复用必换代 ───────────────────────────────────
    void TestSlotGenerationalIdentity()
    {
        g_phase = 2;

        SlotMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::ModelTemplate)));

        FakeTemplateSlot first;
        first.template_id = 500;

        const ModelTemplateHandle h_first = map.Acquire(&first);
        if (!Check(h_first.IsValid(), "TB-2 首次登记给出有效身份"))
            return;

        Check(map.PeekForDiagnostics(h_first) == &first, "TB-2 身份解析到登记对象");
        Check(map.PeekForDiagnostics(h_first)->template_id == 500,
              "TB-2 身份携带的行号可读");

        FakeTemplateSlot *handed = nullptr;
        Check(map.ReleaseSlot(h_first, handed) == SlotMap::ReleaseResult::Released
                  && handed == &first,
              "TB-2 释放时交出载荷");

        // 行号 500 归还后被另一个模板复用：身份必须换代。
        FakeTemplateSlot second;
        second.template_id = 777;

        const ModelTemplateHandle h_second = map.Acquire(&second);
        Check(h_second.IsValid() && h_second != h_first, "TB-2 复用槽位必须换代");
        Check(map.PeekForDiagnostics(h_first) == nullptr,
              "TB-2 旧身份不得解析到复用后的新对象（否则会读到别人的模板）");
        Check(map.PeekForDiagnostics(h_second) == &second, "TB-2 新身份解析到新对象");
        Check(map.PeekForDiagnostics(h_second)->template_id == 777,
              "TB-2 新身份携带新行号");

        FakeTemplateSlot *handed2 = nullptr;
        map.ReleaseSlot(h_second, handed2);
    }

    // ── TB-3 契约 ─────────────────────────────────────────────────────────
    void TestContract(const AnsiString &header, const AnsiString &impl)
    {
        g_phase = 3;

        Check(Contains(header, "hgl::ModelTemplateHandle template_handle"),
              "TB-3 绑定必须记录模板行号的身份");
        Check(Contains(header, "static bool IsCurrent(const TemplateRenderBinding &binding"),
              "TB-3 必须提供单点陈旧判据");
        Check(Contains(header, "uint32_t stale_binding_rejects"),
              "TB-3 必须统计陈旧命中（非 0 说明有残留绑定）");
        Check(Contains(header, "GetStaleBindingRejects"),
              "TB-3 陈旧计数必须可读");
        Check(Contains(header, "FindBindingRaw"),
              "TB-3 注册合并/注销必须走不经身份校验的原始命中");

        Check(Contains(impl, "identity->ResolveModelTemplateID((*ptr)->template_handle)"),
              "TB-3 命中时必须向注册表核对身份解析出的行号");
        Check(Contains(impl, "++stale_binding_rejects"),
              "TB-3 陈旧命中必须计数");
        Check(!Contains(impl, "copy->template_handle = identity->GetModelTemplateHandle(binding.template_id)"),
              "TB-3 不得按当前行号补身份（只会拿到当前 occupant，行号复用即 ABA）");
        Check(Contains(impl, "if (!(*ptr)->template_handle.IsValid()"),
              "TB-3 身份源可用时缺身份必须 fail-closed");
        Check(Contains(impl, "identity->ResolveModelTemplateID(copy->template_handle) != binding.template_id"),
              "TB-3 登记必须核对调用方携带的身份仍解析到本行");
        Check(Contains(impl, "same_generation && previous->owns_gpu_rows"),
              "TB-3 所有权不得跨代际继承");
        Check(Contains(impl, "identity->ResolveModelTemplateID(entry->template_handle) != entry->template_id"),
              "TB-3 单图元缓存命中必须核对身份");
        Check(Contains(impl, "if (!scene::ModelTemplateManager::RetireModelTemplate("),
              "TB-3 Clear 必须检查退休返回值，不得把失败伪装成成功");
        Check(Contains(impl, "const auto *previous = FindBindingRaw(binding.template_id)"),
              "TB-3 合并上一份绑定必须用原始命中（陈旧行也要能摘掉）");
        Check(Contains(impl, "stale_binding_rejects = 0"),
              "TB-3 Clear 必须归零陈旧计数");

        const int raw_lookup   = IndexOf(impl, "TemplateRenderBinding *const *ptr = bindings.GetValuePointer(template_id)");
        const int identity_chk = IndexOf(impl, "identity->ResolveModelTemplateID((*ptr)->template_handle)");
        Check(raw_lookup >= 0 && identity_chk > raw_lookup,
              "TB-3 必须先取原始命中再做身份核对");
    }

    // ── TB-4 行为：真实 host-backed 注册表上退休 → 复用，绑定判据必须 fail-closed ──
    // 与生产共享同一退休/登记代码路径（ModelTemplateManager::RetireModelTemplate +
    // 注册表身份失效），并用 FindBinding 实际采用的 IsCurrent 判据核对，不是重写替身。
    void TestBindingIdentityAcrossRealRetirement()
    {
        g_phase = 4;

        scene::GraphModuleManager mgr;
        auto *registry = mgr.GetOrCreate<scene::GlobalSSBOBufferRegistry>();
        if (!Check(registry && registry->InitializeHostBackedForTest(1),
                   "TB-4 host-backed 注册表无设备可初始化"))
            return;

        auto *templates = registry->GetPool(scene::GlobalSSBOType::ModelTemplatePool);
        auto *parts = registry->GetPool(scene::GlobalSSBOType::ModelPartPool);
        const void *owner = reinterpret_cast<const void *>(0x3456);
        const uint64_t ready_epoch = 80;

        const uint32_t tid = registry->Acquire(scene::GlobalSSBOType::ModelTemplatePool);
        const uint32_t p0 = registry->Acquire(scene::GlobalSSBOType::ModelPartPool);
        scene::ssbo::ModelTemplateRow row{};
        row.part_offset = p0;
        row.part_count = 1;
        registry->Write(scene::GlobalSSBOType::ModelTemplatePool, tid, row);

        const ModelTemplateHandle old_handle = registry->GetModelTemplateHandle(tid);
        if (!Check(old_handle.IsValid(), "TB-4 创建时捕获权威身份"))
            return;

        TemplateRenderBinding binding;
        binding.template_id = tid;
        binding.template_handle = old_handle;

        // 存活：身份解析到本行 ⇒ 判据成立（FindBinding 会放行）。
        Check(TemplateRenderBinding::IsCurrent(binding, registry->ResolveModelTemplateID(old_handle)),
              "TB-4 存活绑定身份解析到本行必须成立");

        Check(scene::ModelTemplateManager::RetireModelTemplate(registry, tid, ready_epoch, owner),
              "TB-4 退休受理成功");

        // 退休即失效身份：同一判据必须 fail-closed（FindBinding 会拒绝并计陈旧）。
        Check(!TemplateRenderBinding::IsCurrent(binding, registry->ResolveModelTemplateID(old_handle)),
              "TB-4 退休后旧绑定必须 fail-closed（身份已失效）");

        templates->CollectRecyclable(ready_epoch, nullptr, owner);
        parts->CollectRecyclable(ready_epoch, nullptr, owner);

        // 行号被复用给新模板：旧绑定仍不得成立，新身份才成立。
        const uint32_t tid2 = registry->Acquire(scene::GlobalSSBOType::ModelTemplatePool);
        Check(tid2 == tid, "TB-4 收割后行号被复用（FIFO）");
        const ModelTemplateHandle new_handle = registry->GetModelTemplateHandle(tid2);
        Check(new_handle.IsValid() && new_handle != old_handle, "TB-4 复用身份必须换代");
        Check(!TemplateRenderBinding::IsCurrent(binding, registry->ResolveModelTemplateID(old_handle)),
              "TB-4 行号复用后旧绑定仍 fail-closed（ABA 防护）");

        TemplateRenderBinding fresh;
        fresh.template_id = tid2;
        fresh.template_handle = new_handle;
        Check(TemplateRenderBinding::IsCurrent(fresh, registry->ResolveModelTemplateID(new_handle)),
              "TB-4 新身份绑定必须成立");
    }

    // ── TB-5 契约：生产创建/销毁/收集调用点必须携带权威身份 ─────────────────
    void TestProductionPlumbingContract(const AnsiString &builder_impl,
                                       const AnsiString &instance_impl,
                                       const AnsiString &collect_impl)
    {
        g_phase = 5;

        Check(Contains(builder_impl, "binding.template_handle = registry->GetModelTemplateHandle(template_id)"),
              "TB-5 构建绑定必须在创建时捕获权威身份");
        Check(Contains(builder_impl, "registry->ResolveModelTemplateID(expected_handle) != template_id"),
              "TB-5 销毁必须用原始句柄守卫，行号被复用即拒绝");
        Check(Contains(instance_impl, "model_template_handle = registry->GetModelTemplateHandle(template_id)"),
              "TB-5 实例必须在创建时保存代际身份");
        Check(Contains(instance_impl, "DestroyMultiMaterialModelTemplate(registry, world, model_template_id, model_template_handle)"),
              "TB-5 实例销毁必须携带原始身份");
        Check(Contains(collect_impl, "binding.template_handle = ref->GetTemplateHandle()"),
              "TB-5 收集重建绑定必须携带实体权威身份");

        const int binding_lookup = IndexOf(builder_impl, "const bool has_binding = table && table->HasBinding(template_id)");
        const int retire = IndexOf(builder_impl, "if (!scene::ModelTemplateManager::RetireModelTemplate(");
        const int unregister = IndexOf(builder_impl, "return table->UnregisterBinding(template_id)");
        Check(binding_lookup >= 0 && binding_lookup < retire && retire < unregister,
              "TB-5 注销判定必须在退休失效身份之前，实际注销必须在受理之后");

        // rh7-geometry-retire（R5-c3 图强制）：两条多材质入口都必须把几何身份带到
        // 发布之后登记成依赖边 —— 边必须在 RegisterBinding 成功之后登记，否则构建中途
        // 失败会留下无人回收的出边（回滚路径不经过身份失效收口）。
        Check(Contains(builder_impl, "part.geometry_handle = asset.GetGeometryHandle()"),
              "TB-5 content 入口必须填充部件的几何代际身份");
        Check(Contains(instance_impl, "part.geometry_handle = asset ? asset->GetGeometryHandle() : hgl::GeometryHandle()"),
              "TB-5 装配入口必须填充部件的几何代际身份");
        const int binding_publish = IndexOf(builder_impl, "if (!mat_table->RegisterBinding(binding))");
        const int geometry_bind = IndexOf(builder_impl,
                                         "registry->BindModelTemplateGeometry(template_id, parts[p].geometry_handle)");
        Check(binding_publish >= 0 && geometry_bind > binding_publish,
              "TB-5 模板→几何依赖边必须在绑定发布成功之后登记");
    }

    void TestDestroyUnregistersBinding()
    {
        g_phase = 6;
        scene::GraphModuleManager mgr;
        auto *registry = mgr.GetOrCreate<scene::GlobalSSBOBufferRegistry>();
        if (!Check(registry && registry->InitializeHostBackedForTest(),
                   "TB-6 注册表初始化"))
            return;

        ECSContext context("TemplateDestroy");
        auto *table = context.RenderData().TemplateMaterials();
        auto *runtime = context.RenderData().RuntimeMaterials();
        const uint32_t tid = registry->Acquire(scene::GlobalSSBOType::ModelTemplatePool);
        const uint32_t part = registry->Acquire(scene::GlobalSSBOType::ModelPartPool);
        scene::ssbo::ModelTemplateRow row{};
        row.part_offset = part;
        row.part_count = 1;
        if (!Check(registry->Write(scene::GlobalSSBOType::ModelTemplatePool, tid, row),
                   "TB-6 模板行写入"))
            return;

        const auto handle = registry->GetModelTemplateHandle(tid);
        const auto material = runtime->Intern(MaterialRuntimeKey{1u, 991u, 0u});
        const uint32_t refs = runtime->GetRefCount(material);
        TemplateRenderBinding binding;
        binding.template_id = tid;
        binding.template_handle = handle;
        binding.owned_part_rows.Add(material);
        TemplateShadingGroupDesc group;
        group.runtime_row = material;
        group.slot_geometry.Add(1u);
        group.slot_count.Add(1u);
        binding.groups.Add(group);
        if (!Check(table->RegisterBinding(binding), "TB-6 登记绑定"))
            return;

        SinglePrimitiveTemplateKey key;
        key.geometry_id = 1u;
        table->RegisterSinglePrimitiveTemplate(key, tid);
        Check(DestroyMultiMaterialModelTemplate(registry, &context, tid, handle),
              "TB-6 模板退休成功");
        Check(registry->ResolveModelTemplateID(handle) == 0u,
              "TB-6 退休后身份失效");
        Check(table->GetCount() == 0 && table->FindSinglePrimitiveTemplate(key) == 0u,
              "TB-6 绑定与缓存均被注销");
        Check(runtime->GetRefCount(material) == refs, "TB-6 归还材质行引用");
        runtime->Release(material);
    }

    void TestClearRetirementIdentityAndRetry()
    {
        g_phase = 7;
        scene::GraphModuleManager mgr;
        auto *registry = mgr.GetOrCreate<scene::GlobalSSBOBufferRegistry>();
        if (!Check(registry && registry->InitializeHostBackedForTest(),
                   "TB-7 注册表初始化"))
            return;

        ECSContext context("TemplateClear");
        auto *table = context.RenderData().TemplateMaterials();
        auto *runtime = context.RenderData().RuntimeMaterials();
        auto *templates = registry->GetPool(scene::GlobalSSBOType::ModelTemplatePool);
        auto *parts = registry->GetPool(scene::GlobalSSBOType::ModelPartPool);
        const auto material = runtime->Intern(MaterialRuntimeKey{1u, 992u, 0u});
        const uint32_t refs = runtime->GetRefCount(material);

        const uint32_t tid = registry->Acquire(scene::GlobalSSBOType::ModelTemplatePool);
        const uint32_t part = registry->Acquire(scene::GlobalSSBOType::ModelPartPool);
        const auto handle = registry->GetModelTemplateHandle(tid);
        scene::ssbo::ModelTemplateRow row{};
        row.part_offset = part;
        row.part_count = 0;
        registry->Write(scene::GlobalSSBOType::ModelTemplatePool, tid, row);
        TemplateRenderBinding binding;
        binding.template_id = tid;
        binding.template_handle = handle;
        binding.owns_gpu_rows = true;
        binding.owned_part_rows.Add(material);
        TemplateShadingGroupDesc group;
        group.runtime_row = material;
        group.slot_geometry.Add(1u);
        group.slot_count.Add(1u);
        binding.groups.Add(group);
        if (!Check(table->RegisterBinding(binding), "TB-7 登记绑定"))
            return;

        scene::GraphModuleManager other_mgr;
        auto *other = other_mgr.GetOrCreate<scene::GlobalSSBOBufferRegistry>();
        if (!Check(other && other->InitializeHostBackedForTest(), "TB-7 第二注册域初始化"))
            return;
        const uint32_t other_id = other->Acquire(scene::GlobalSSBOType::ModelTemplatePool);
        const auto other_handle = other->GetModelTemplateHandle(other_id);
        Check(!table->Clear(other), "TB-7 错域清理必须阻塞");
        Check(table->GetCount() == 1 && other->ResolveModelTemplateID(other_handle) == other_id,
              "TB-7 错域不能删除绑定或退休其他注册表的行");

        Check(!table->Clear(registry), "TB-7 退休失败必须报告阻塞");
        Check(table->GetCount() == 1 && runtime->GetRefCount(material) == refs + 1,
              "TB-7 失败时保留绑定和材质引用");
        Check(registry->ResolveModelTemplateID(handle) == tid && !templates->IsPendingRelease(tid),
              "TB-7 失败时保留身份和行");

        row.part_count = 1;
        registry->Write(scene::GlobalSSBOType::ModelTemplatePool, tid, row);
        Check(table->Clear(registry), "TB-7 修复后可重试清理");
        Check(table->GetCount() == 0 && runtime->GetRefCount(material) == refs,
              "TB-7 重试成功释放绑定引用");
        templates->CollectRecyclable(UINT64_MAX, nullptr, &context);
        parts->CollectRecyclable(UINT64_MAX, nullptr, &context);

        const uint32_t old_id = registry->Acquire(scene::GlobalSSBOType::ModelTemplatePool);
        const uint32_t old_part = registry->Acquire(scene::GlobalSSBOType::ModelPartPool);
        row.part_offset = old_part;
        registry->Write(scene::GlobalSSBOType::ModelTemplatePool, old_id, row);
        binding.template_id = old_id;
        binding.template_handle = registry->GetModelTemplateHandle(old_id);
        if (!Check(table->RegisterBinding(binding), "TB-7 登记旧代际"))
            return;
        Check(scene::ModelTemplateManager::RetireModelTemplate(registry, old_id, 10u, &context),
              "TB-7 外部退休旧代际");
        templates->CollectRecyclable(10u, nullptr, &context);
        parts->CollectRecyclable(10u, nullptr, &context);
        const uint32_t new_id = registry->Acquire(scene::GlobalSSBOType::ModelTemplatePool);
        const auto new_handle = registry->GetModelTemplateHandle(new_id);
        Check(new_id == old_id && new_handle != binding.template_handle,
              "TB-7 行号被新代际复用");
        Check(table->Clear(registry), "TB-7 清除陈旧绑定");
        Check(registry->ResolveModelTemplateID(new_handle) == new_id
           && !templates->IsPendingRelease(new_id),
              "TB-7 清理旧绑定不得退休新代际");
        Check(runtime->GetRefCount(material) == refs, "TB-7 陈旧绑定归还引用");
        registry->ReleaseID(scene::GlobalSSBOType::ModelTemplatePool, new_id);

        const uint32_t close_id = registry->Acquire(scene::GlobalSSBOType::ModelTemplatePool);
        const uint32_t close_part = registry->Acquire(scene::GlobalSSBOType::ModelPartPool);
        row.part_offset = close_part;
        registry->Write(scene::GlobalSSBOType::ModelTemplatePool, close_id, row);
        binding.template_id = close_id;
        binding.template_handle = registry->GetModelTemplateHandle(close_id);
        if (!Check(table->RegisterBinding(binding), "TB-7 登记关闭时的绑定"))
            return;
        Check(context.Close().status == ::hgl::render::vulkan::DeviceCloseStatus::Blocked,
              "TB-7 无法取得注册表时世界关闭必须阻塞");
        Check(table->GetCount() == 1 && runtime->GetRefCount(material) == refs + 1,
              "TB-7 阻塞后保留模板绑定和材质引用");
        Check(table->Clear(registry), "TB-7 恢复注册表后完成模板退休");
        Check(context.Close().IsTerminalSuccess(), "TB-7 关闭可在退休后重试");
        runtime->Release(material);
    }

    void TestSinglePrimitiveCacheReplacement()
    {
        g_phase = 8;
        scene::GraphModuleManager mgr;
        auto *registry = mgr.GetOrCreate<scene::GlobalSSBOBufferRegistry>();
        if (!Check(registry && registry->InitializeHostBackedForTest(), "TB-8 注册表初始化"))
            return;

        ECSContext context("TemplateCache");
        auto *table = context.RenderData().TemplateMaterials();
        const uint32_t first = registry->Acquire(scene::GlobalSSBOType::ModelTemplatePool);
        const uint32_t second = registry->Acquire(scene::GlobalSSBOType::ModelTemplatePool);
        const uint32_t third = registry->Acquire(scene::GlobalSSBOType::ModelTemplatePool);
        TemplateRenderBinding binding;
        binding.uses_instance_material = true;
        TemplateShadingGroupDesc group;
        binding.groups.Add(group);
        binding.template_id = first;
        binding.template_handle = registry->GetModelTemplateHandle(first);
        Check(table->RegisterBinding(binding), "TB-8 登记第一绑定");
        binding.template_id = second;
        binding.template_handle = registry->GetModelTemplateHandle(second);
        Check(table->RegisterBinding(binding), "TB-8 登记第二绑定");
        binding.template_id = third;
        binding.template_handle = registry->GetModelTemplateHandle(third);
        Check(table->RegisterBinding(binding), "TB-8 登记第三绑定");

        SinglePrimitiveTemplateKey triangle;
        triangle.geometry_id = 42u;
        SinglePrimitiveTemplateKey line = triangle;
        line.primitive_type = ::hgl::render::PrimitiveType::Lines;
        SinglePrimitiveTemplateKey other = triangle;
        other.geometry_id = 43u;

        table->RegisterSinglePrimitiveTemplate(triangle, first);
        table->RegisterSinglePrimitiveTemplate(triangle, first);
        table->RegisterSinglePrimitiveTemplate(line, third);
        table->RegisterSinglePrimitiveTemplate(triangle, second);
        Check(table->FindSinglePrimitiveTemplate(triangle) == second
           && table->FindSinglePrimitiveTemplate(line) == third,
              "TB-8 同键替换不影响不同拓扑");
        Check(table->UnregisterBinding(first)
           && table->FindSinglePrimitiveTemplate(triangle) == second,
              "TB-8 注销旧绑定不删除新缓存");

        table->RegisterSinglePrimitiveTemplate(other, second);
        Check(table->FindSinglePrimitiveTemplate(triangle) == 0u
           && table->FindSinglePrimitiveTemplate(other) == second
           && table->FindSinglePrimitiveTemplate(line) == third,
              "TB-8 模板换键时删除旧正向索引");
        Check(table->UnregisterBinding(third)
           && table->FindSinglePrimitiveTemplate(line) == 0u
           && table->FindSinglePrimitiveTemplate(other) == second,
              "TB-8 不同键独立清理");

        const auto old_handle = registry->GetModelTemplateHandle(second);
        registry->ReleaseID(scene::GlobalSSBOType::ModelTemplatePool, second);
        const uint32_t reused = registry->Acquire(scene::GlobalSSBOType::ModelTemplatePool);
        binding.template_id = reused;
        binding.template_handle = registry->GetModelTemplateHandle(reused);
        Check(reused == second && binding.template_handle != old_handle, "TB-8 行号换代复用");
        Check(table->RegisterBinding(binding), "TB-8 登记复用行的新绑定");
        table->RegisterSinglePrimitiveTemplate(other, reused);
        Check(table->FindSinglePrimitiveTemplate(other) == reused, "TB-8 新代际缓存可命中");
        Check(table->UnregisterBinding(reused)
           && table->FindSinglePrimitiveTemplate(other) == 0u,
              "TB-8 新代际注销清理缓存");
        registry->ReleaseID(scene::GlobalSSBOType::ModelTemplatePool, first);
        registry->ReleaseID(scene::GlobalSSBOType::ModelTemplatePool, third);
        registry->ReleaseID(scene::GlobalSSBOType::ModelTemplatePool, reused);
    }

    // ── TB-9 行为：模板 → 几何 依赖边（rh7-geometry-retire / R5-c3 图强制）──
    //
    // R5-c3 原是一条顺序约定：调用方必须「先注销模板、再放手几何」，因为模板行把
    // `geometry_id` 烘进 VRAM 而构建过程不持有几何强引用。本用例把它升级为图事实：
    // 只要模板身份在世，几何退休普查（`BeginRetire` 的 `PrepareSet`）必须被拒；
    // 模板身份一旦失效，边必须同点消失（否则几何被幽灵边永久 pin 住）。
    void TestTemplateGeometryEdge()
    {
        g_phase = 9;

        struct GeoPayload
        {
            uint32_t tag = 0;
            ~GeoPayload() {}
        };

        // 声明顺序即销毁顺序的反面：图必须活得比注册表模块久（与生产中
        // `GraphicsContext::resource_dependency_graph_` 晚于模块销毁同源），
        // 否则注册表析构里的摘边会踩已析构的图。
        ResourceDependencyGraph dep_graph;
        ResourceUnloadAdmission admission(dep_graph);
        GeoPayload geometry_payload;
        GenerationalSlotMap<GeometryAssetTag, GeoPayload> geometries;
        scene::GraphModuleManager mgr;
        scene::GraphModuleManager unbound_mgr;

        geometries.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        const GeometryHandle geometry_handle = geometries.Acquire(&geometry_payload);
        const ResourceRef geometry_ref = ResourceRef::Of(geometry_handle);
        if (!Check(geometry_handle.IsValid(), "TB-9 几何身份夹具"))
            return;

        auto *registry = mgr.GetOrCreate<scene::GlobalSSBOBufferRegistry>();
        if (!Check(registry && registry->InitializeHostBackedForTest(), "TB-9 注册表初始化"))
            return;
        registry->SetDependencyGraph(&dep_graph);
        Check(registry->GetDependencyGraph() == &dep_graph, "TB-9 图绑定必须可读回");

        auto *unbound = unbound_mgr.GetOrCreate<scene::GlobalSSBOBufferRegistry>();
        if (!Check(unbound && unbound->InitializeHostBackedForTest(), "TB-9 未接图注册表初始化"))
            return;

        UnloadAdmission decision;

        // 未绑定依赖图 ⇒ Unavailable，且绝不产生边（行为与接入前逐字一致）。
        const uint32_t probe = unbound->Acquire(scene::GlobalSSBOType::ModelTemplatePool);
        Check(scene::ModelTemplateGeometryBind::Unavailable
                  == unbound->BindModelTemplateGeometry(probe, geometry_handle),
              "TB-9 未绑定依赖图必须返回 Unavailable");
        Check(dep_graph.GetStats().edge_count == 0, "TB-9 Unavailable 不得产生依赖边");

        const uint32_t tid = registry->Acquire(scene::GlobalSSBOType::ModelTemplatePool);

        // fail-closed 判定顺序：图 → 几何身份 → 模板身份。
        Check(scene::ModelTemplateGeometryBind::NoIdentity
                  == registry->BindModelTemplateGeometry(tid, GeometryHandle()),
              "TB-9 无效几何句柄必须是 NoIdentity（跳过登记，不是错误）");
        Check(scene::ModelTemplateGeometryBind::Rejected
                  == registry->BindModelTemplateGeometry(0u, geometry_handle),
              "TB-9 无效模板行必须是 Rejected");
        Check(dep_graph.GetStats().edge_count == 0, "TB-9 失败判定不得产生依赖边");

        Check(scene::ModelTemplateGeometryBind::Bound
                  == registry->BindModelTemplateGeometry(tid, geometry_handle),
              "TB-9 两端身份有效且已接图时必须 Bound");
        Check(dep_graph.GetStats().edge_count == 1, "TB-9 成功登记必须留下一条出边");
        Check(1u == admission.Prepare(geometry_ref, decision)
           && UnloadAdmission::BlockedByDependents == decision,
              "TB-9 模板在世期间几何退休普查必须 BlockedByDependents");

        // 同一几何被多个部件共享：三元组相同 ⇒ 幂等复用同一条边。
        Check(scene::ModelTemplateGeometryBind::Bound
                  == registry->BindModelTemplateGeometry(tid, geometry_handle),
              "TB-9 同模板重复绑定同一几何必须幂等");
        Check(dep_graph.GetStats().edge_count == 1, "TB-9 幂等绑定不得产生第二条边");

        // 不同模板共享同一几何：各自一条边，摘掉一条仍被另一条 pin 住。
        const uint32_t other = registry->Acquire(scene::GlobalSSBOType::ModelTemplatePool);
        Check(scene::ModelTemplateGeometryBind::Bound
                  == registry->BindModelTemplateGeometry(other, geometry_handle),
              "TB-9 第二个模板必须能各自 pin 同一几何");
        Check(dep_graph.GetStats().edge_count == 2, "TB-9 不同 dependent 必须是独立的边");

        // 摘边的唯一收口是「模板身份失效」：闸门放开后归还行号即失效身份。
        registry->SetGPURetireOpen(true);
        if (!Check(registry->ReleaseID(scene::GlobalSSBOType::ModelTemplatePool, other),
                   "TB-9 前置：第二个模板行必须能归还"))
            return;
        Check(dep_graph.GetStats().edge_count == 1,
              "TB-9 模板身份失效必须同点摘掉它的全部出边");
        Check(1u == admission.Prepare(geometry_ref, decision)
           && UnloadAdmission::BlockedByDependents == decision,
              "TB-9 另一个模板在世时几何仍必须阻塞");

        Check(registry->ReleaseID(scene::GlobalSSBOType::ModelTemplatePool, tid),
              "TB-9 前置：模板行必须能归还");
        Check(dep_graph.GetStats().edge_count == 0, "TB-9 最后一个依赖者消失后不得残留边");
        Check(0u == admission.Prepare(geometry_ref, decision)
           && UnloadAdmission::Allowed == decision,
              "TB-9 模板注销后几何必须转为可退休（R5-c3 由图强制）");

        // 关闭兜底：整表释放必须摘净在世边，否则设备关闭普查会被自己的出边拒掉。
        const uint32_t third = registry->Acquire(scene::GlobalSSBOType::ModelTemplatePool);
        Check(scene::ModelTemplateGeometryBind::Bound
                  == registry->BindModelTemplateGeometry(third, geometry_handle),
              "TB-9 前置：关闭兜底需要一条在世边");
        registry->Release();
        Check(dep_graph.GetStats().edge_count == 0, "TB-9 Release() 必须摘净全部出边");
        Check(0u == admission.Prepare(geometry_ref, decision)
           && UnloadAdmission::Allowed == decision,
              "TB-9 注册表释放后不得残留 pin 住几何的出边");

        // 解绑后回到「完全不触碰图」的形态（GraphModuleManager 析构里的摘边须为空操作）。
        registry->SetDependencyGraph(nullptr);
        Check(nullptr == registry->GetDependencyGraph(), "TB-9 允许显式解绑");

        geometries.Release(geometry_handle);
    }
}

int main(int argc, char **argv)
{
    hgl::logger::InitLogger(OS_TEXT("TestTemplateBindingIdentity"));

    if (argc == 2 && hgl::AnsiString(argv[1]).FindString(hgl::AnsiString("--blocked-")) == 0)
    {
#if defined(_WIN32)
        SetErrorMode(SEM_NOGPFAULTERRORBOX);
        _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
        const hgl::AnsiString mode(argv[1]);
        if (mode == "--blocked-ecs")
        {
            hgl::ecs::ECSContext context("BlockedDestructor");
            if (!RegisterBlockedBinding(context.RenderData().TemplateMaterials()))
                return 72;
            if (context.Close().status != hgl::render::vulkan::DeviceCloseStatus::Blocked)
                return 73;
            return 0;
        }
        if (mode == "--blocked-world")
        {
            hgl::ecs::WorldRenderData data;
            if (!RegisterBlockedBinding(data.TemplateMaterials()) || data.Clear())
                return 72;
            return 0;
        }
        if (mode == "--blocked-table")
        {
            hgl::ecs::WorldRenderData data;
            hgl::ecs::ModelTemplateMaterialTable table(&data);
            if (!RegisterBlockedBinding(&table) || table.Clear())
                return 72;
            return 0;
        }
        if (mode == "--blocked-graphics")
        {
            hgl::ecs::ECSContext context("Dependent");
            hgl::scene::GraphicsContext graphics(nullptr);
            if (!graphics.RegisterCloseDependent(&context)
             || graphics.Close().status != hgl::render::vulkan::DeviceCloseStatus::Blocked)
                return 72;
            return 0;
        }
        return 74;
    }

    AnsiString header;
    AnsiString impl;

    if (!ReadSource(OS_TEXT("inc/hgl/ecs/support/material/ModelTemplateMaterialTable.h"), header)
     || !ReadSource(OS_TEXT("src/ecs/support/material/ModelTemplateMaterialTable.cpp"), impl))
    {
        GLogError(u8"TestTemplateBindingIdentity: 读取 ModelTemplateMaterialTable 源文件失败");
        return 9;
    }

    AnsiString builder_impl;
    AnsiString instance_impl;
    AnsiString collect_impl;
    ReadSource(OS_TEXT("src/ecs/support/material/ModelTemplateBuilder.cpp"), builder_impl);
    ReadSource(OS_TEXT("src/ecs/support/assembly/StaticMeshModelInstance.cpp"), instance_impl);
    ReadSource(OS_TEXT("src/ecs/systems/render/collect/RenderCollect_PrimitiveNormalize.cpp"), collect_impl);

    TestBindingCurrentRule();
    TestSlotGenerationalIdentity();
    TestContract(header, impl);
    TestBindingIdentityAcrossRealRetirement();
    TestProductionPlumbingContract(builder_impl, instance_impl, collect_impl);
    TestDestroyUnregistersBinding();
    TestClearRetirementIdentityAndRetry();
    TestSinglePrimitiveCacheReplacement();
    TestTemplateGeometryEdge();

    if (g_failed > 0)
    {
        GLogError(u8"=== TestTemplateBindingIdentity: %d 项通过，%d 项失败 ===", g_passed, g_failed);

        hgl::io::FileOutputStream *fos = hgl::io::CreateFileOutputStream(
            OS_TEXT("TestTemplateBindingIdentity.failures.txt"));

        if (fos)
        {
            fos->Write(g_fail_log.c_str(), g_fail_log.Length());
            delete fos;
        }

        return g_phase > 0 ? g_phase : 1;
    }

    GLogInfo(u8"=== TestTemplateBindingIdentity: %d 项全部通过 ===", g_passed);
    return 0;
}
