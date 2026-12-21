// TestDanglingReferenceAudit.cpp —— 实体级悬垂引用审计（rh8-dangling-audit，不碰设备）
//
// 背景：账本只看得见「解析失败过」的句柄。一个从未被解析的悬挂持有者在账本上
// 永远是 0，`resource.audit_dangling` 因此长期只能报按大类聚合的计数。本节点补上
// 世界侧的不可变引用快照 + 类型无关存活判定，让审计能逐条回答「谁还握着什么」。
//
// 判据：
//   DA-1: 引用簿的分配 / 发布 / 摘除语义（摘除幂等、未知世界拒绝并记账）。
//   DA-2: 扫不全必须自称截断（超名额、发布者自报不完整），不得声称干净。
//   DA-3: 世界表满时拒绝分配（返回 0 且记账），不冒名顶替别的世界号。
//   DA-4: 五态判定齐全：live / dangling_slot / authority_absent / kind_mismatch /
//         invalid_reference。
//   DA-5: **从未被解析**（stale_resolve==0）的悬挂持有者仍被审计抓出。
//   DA-6: 审计不污染被审计的量：审计前后 unleased_peek / stale_resolve 零增长。
//   DA-7: 世界帧边界真的重读实体级持有者（四类组件），空句柄不占名额，
//         实体消失 / 世界关闭后不再报。
//   DA-8: 多世界快照按世界号归因，互不覆盖。
//   DA-9: 协议自描述字段清单与实际键集合一致（含 site_fields）。
#include <hgl/core/ResourceReferenceSnapshot.h>
#include <hgl/core/ResourceTelemetryLedger.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/core/ResourceHandleCodec.h>
#include <hgl/render/vulkan/ResourceTelemetryJson.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/components/Sprite2DComponent.h>
#include <hgl/ecs/components/GPUModelRefComponent.h>
#include <hgl/ecs/components/GeometryData.h>
#include <hgl/ecs/components/ModelRefComponent.h>
#include <hgl/util/json/JsonTool.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;

using namespace hgl;
using namespace hgl::ecs;
using namespace hgl::scene;

namespace
{
    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (ok)
        {
            ++g_passed;
            return true;
        }

        ++g_failed;
        GLogError(u8"TestDanglingReferenceAudit 失败: %s", what);
        return false;
    }

    struct Payload { int v = 0; };

    nlohmann::json Parse(const AnsiString &text)
    {
        return nlohmann::json::parse(text.c_str(), nullptr, false);
    }

    ResourceReferenceSite MakeSite(const ResourceRef &ref,
                                   const uint64 world,
                                   const uint64 holder,
                                   const char *site)
    {
        ResourceReferenceSite entry;
        entry.ref    = ref;
        entry.world  = world;
        entry.holder = holder;
        entry.site   = site;
        return entry;
    }

    uint64 DomainOf(const ResourceKind kind)
    {
        return GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(kind));
    }

    /// 协议自描述清单必须与真实键集合逐一对应（多一个少一个都算契约破裂）。
    bool KeysMatchList(const nlohmann::json &node, const nlohmann::json &listed)
    {
        if (!node.is_object() || !listed.is_array())
            return false;

        if (static_cast<int>(node.size()) != static_cast<int>(listed.size()))
            return false;

        for (const auto &name : listed)
        {
            if (!name.is_string() || !node.contains(name.get<std::string>()))
                return false;
        }

        return true;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestDanglingReferenceAudit"));

    // ── DA-1：引用簿语义 ─────────────────────────────────────────────────
    {
        ResourceReferenceBook book;

        const uint64 w1 = book.AllocateWorld();
        const uint64 w2 = book.AllocateWorld();

        Check(w1 != 0 && w2 != 0 && w1 != w2, "DA-1 世界号必须非零且互不相同");

        ValueArray<ResourceReferenceSite> sites;
        sites.Add(MakeSite(ResourceRef(1, 1), w1, 7, "probe.site"));

        Check(book.Publish(w1, sites, true), "DA-1 已分配世界必须接受发布");

        auto snap = book.GetSnapshot();
        // 发布者数按「已占名额的世界」计：已分配但本帧还没发布的世界也算在内，
        // 否则读侧会把一个真实存在、只是暂时空手的世界当成不存在。
        Check(snap.publishers == 2, "DA-1 发布者数必须含已分配未发布的世界");
        Check(snap.sites.GetCount() == 1, "DA-1 快照必须带回该世界的持有者");
        Check(!snap.truncated, "DA-1 完整发布不得标截断");
        Check(snap.sites[0].holder == 7, "DA-1 持有者标识必须原样带回");

        ValueArray<ResourceReferenceSite> empty;
        Check(book.Publish(w1, empty, true), "DA-1 空发布是合法的「本帧没握东西」");
        Check(book.GetSnapshot().sites.GetCount() == 0, "DA-1 重读必须覆盖旧快照而非追加");

        Check(book.Retire(w1), "DA-1 已登记世界必须可摘除");
        Check(!book.Retire(w1), "DA-1 摘除必须幂等（第二次返回假）");
        Check(!book.Publish(w1, sites, true), "DA-1 摘除后不得复活");
        Check(book.GetPublishRejected() == 1, "DA-1 未知世界的发布必须记账拒绝");
        Check(book.GetSnapshot().publishers == 1, "DA-1 摘除一个后剩另一个世界");
    }

    // ── DA-2：截断必须自称截断 ───────────────────────────────────────────
    {
        ResourceReferenceBook book;
        const uint64 world = book.AllocateWorld();

        ValueArray<ResourceReferenceSite> many;
        for (int i = 0; i < ResourceReferenceBook::kMaxSitesPerWorld + 3; ++i)
            many.Add(MakeSite(ResourceRef(1, 1), world, static_cast<uint64>(i), "probe.overflow"));

        Check(book.Publish(world, many, true), "DA-2 超名额发布仍接受（有界收下）");

        auto snap = book.GetSnapshot();
        Check(snap.sites.GetCount() == ResourceReferenceBook::kMaxSitesPerWorld,
              "DA-2 快照名额必须有界");
        Check(snap.truncated, "DA-2 超名额必须标截断（没发现不等于没有）");

        ValueArray<ResourceReferenceSite> few;
        few.Add(MakeSite(ResourceRef(1, 1), world, 1, "probe.partial"));
        book.Publish(world, few, false);
        Check(book.GetSnapshot().truncated, "DA-2 发布者自报不完整必须标截断");
    }

    // ── DA-3：世界表满 ───────────────────────────────────────────────────
    {
        ResourceReferenceBook book;
        int allocated = 0;

        while (book.AllocateWorld() != 0)
            ++allocated;

        Check(allocated == ResourceReferenceBook::kMaxWorlds, "DA-3 世界表容量必须是声明的上限");
        Check(book.GetPublishRejected() == 1, "DA-3 满表分配必须记账拒绝");
    }

    // ── DA-4：五态判定 ───────────────────────────────────────────────────
    GetResourceReferenceBook().Reset();
    GetResourceTelemetryLedger().Reset();

    GenerationalSlotMap<TextureAssetTag, Payload> textures;
    textures.BindDomain(DomainOf(ResourceKind::Texture));

    GenerationalSlotMap<GeometryAssetTag, Payload> geometries;
    geometries.BindDomain(DomainOf(ResourceKind::Geometry));

    Payload payload_a, payload_b;
    const auto live_handle = textures.Acquire(&payload_a);
    const auto dead_handle = textures.Acquire(&payload_b);
    textures.Release(dead_handle);

    Check(ClassifyResourceReference(ResourceRef::Of(live_handle)) == ResourceReferenceStatus::Live,
          "DA-4 存活句柄必须判 live");
    Check(ClassifyResourceReference(ResourceRef::Of(dead_handle)) == ResourceReferenceStatus::DanglingSlot,
          "DA-4 已释放句柄必须判 dangling_slot");
    Check(ClassifyResourceReference(ResourceRef(live_handle.LowWord(), live_handle.HighWord()))
              == ResourceReferenceStatus::Live,
          "DA-4 裸字往返必须与类型化判定同结论");
    Check(ClassifyResourceReference(ResourceRef(live_handle.LowWord(), geometries.GetDomain()))
              == ResourceReferenceStatus::KindMismatch,
          "DA-4 跨大类拼出的引用必须判 kind_mismatch");
    Check(ClassifyResourceReference(ResourceRef(0, live_handle.HighWord()))
              == ResourceReferenceStatus::InvalidReference,
          "DA-4 结构非法的引用必须判 invalid_reference");
    Check(ClassifyResourceReference(ResourceRef())
              == ResourceReferenceStatus::InvalidReference,
          "DA-4 空引用必须判 invalid_reference");

    ResourceRef orphan_ref;

    {
        GenerationalSlotMap<SamplerTag, Payload> scoped;
        scoped.BindDomain(DomainOf(ResourceKind::Sampler));
        Payload scoped_payload;
        const auto scoped_handle = scoped.Acquire(&scoped_payload);
        orphan_ref = ResourceRef::Of(scoped_handle);

        Check(ClassifyResourceReference(orphan_ref) == ResourceReferenceStatus::Live,
              "DA-4 作用域内表存活");

        scoped.Release(scoped_handle);
    }

    // 表已析构 ⇒ 域权威被摘除。此时槽位是否还活着无从谈起，必须与「槽位已死」区分开：
    // 前者是 authority_absent（整张表没了），后者是 dangling_slot（表还在，条目没了）。
    Check(ClassifyResourceReference(orphan_ref) == ResourceReferenceStatus::AuthorityAbsent,
          "DA-4 表析构后必须判 authority_absent");
    Check(!GetResourceAuthorityDirectory().Find(orphan_ref.high),
          "DA-4 表析构必须把域权威从名录摘除");

    // ── DA-5 / DA-6：从未被解析的悬挂持有者 + 审计零污染 ─────────────────
    {
        ResourceReferenceBook &book = GetResourceReferenceBook();
        book.Reset();
        GetResourceTelemetryLedger().Reset();
        GetResourceTelemetryLedger().Publish(textures, 64);

        const uint64 world = book.AllocateWorld();
        ValueArray<ResourceReferenceSite> sites;
        sites.Add(MakeSite(ResourceRef::Of(dead_handle), world, MakeResourceHolderId(3, 1),
                           "Sprite2DComponent.texture_handle"));
        book.Publish(world, sites, true);

        const auto before = Parse(BuildResourceMetricsJSON());
        const auto audit  = Parse(BuildResourceDanglingAuditJSON());
        const auto after  = Parse(BuildResourceMetricsJSON());

        Check(audit.value("valid", false), "DA-5 审计文档必须自认有效");
        Check(audit.value("total_stale_resolve", 99) == 0,
              "DA-5 前置：这条悬挂从未被解析过（账本计数为 0）");
        Check(audit["suspects"].is_array() && audit["suspects"].empty(),
              "DA-5 账本侧确实没有嫌疑大类");
        Check(audit.value("reference_dangling", 0) == 1,
              "DA-5 从未被解析的悬挂持有者必须被实体级扫描抓出");
        Check(!audit.value("healthy", true), "DA-5 有悬挂持有者时不得声称健康");
        Check(audit["dangling_sites"][0].value("status", std::string()) == "dangling_slot",
              "DA-5 站点必须带判定结论");
        Check(audit["dangling_sites"][0].value("site", std::string()) == "Sprite2DComponent.texture_handle",
              "DA-5 站点必须能归因到具体持有位置");
        Check(audit["dangling_sites"][0].value("holder", uint64(0)) == MakeResourceHolderId(3, 1),
              "DA-5 站点必须能归因到具体实体");
        Check(audit["dangling_sites"][0].value("kind", std::string()) == "texture",
              "DA-5 站点必须带资源大类");

        char hex[kResourceHandleHexBufferSize];
        Check(EncodeResourceHandleWords(dead_handle.LowWord(), dead_handle.HighWord(), hex, sizeof(hex)),
              "DA-5 类型擦除 hex 编码必须成功");
        Check(audit["dangling_sites"][0].value("handle", std::string()) == hex,
              "DA-5 站点句柄文本必须是 128 位原样编码");

        Check(before["total_stale_resolve"] == after["total_stale_resolve"],
              "DA-6 审计不得累加 stale_resolve");
        Check(before["rows"][0]["unleased_peek"] == after["rows"][0]["unleased_peek"],
              "DA-6 审计不得累加 unleased_peek（必须走不计数判定）");
        Check(after["rows"][0].value("unleased_peek", 99) == 0,
              "DA-6 全程零裸指针窥探");
    }

    // ── DA-7：世界帧边界重读实体级持有者 ─────────────────────────────────
    GetResourceReferenceBook().Reset();
    {
        ECSContext world("DanglingAuditWorld");
        world.SetActive(true);

        Entity *holder = world.CreateEntity("Holder");
        Check(holder != nullptr, "DA-7 实体创建必须成功");

        auto *sprite = holder->AddComponent<Sprite2DComponent>();
        Check(sprite != nullptr, "DA-7 精灵组件挂载必须成功");
        sprite->SetTextureHandle(dead_handle);

        world.Tick(0.016f);

        auto snap = GetResourceReferenceBook().GetSnapshot();
        Check(snap.publishers == 1, "DA-7 帧边界必须发布本世界的引用快照");
        Check(snap.sites.GetCount() == 1, "DA-7 一个非空持有者应占一个名额");
        Check(AnsiString(snap.sites[0].site) == "Sprite2DComponent.texture_handle",
              "DA-7 站点名必须指向精灵纹理持有位");
        Check(snap.sites[0].holder == MakeResourceHolderId(holder->GetEntityID().index,
                                                           holder->GetEntityID().generation),
              "DA-7 持有者标识必须由实体 index/generation 拼出");

        const auto audit = Parse(BuildResourceDanglingAuditJSON());
        Check(audit.value("reference_dangling", 0) == 1, "DA-7 世界侧悬挂必须进入审计结论");
        Check(audit.value("reference_sites", 0) == 1, "DA-7 审计必须报出扫描到的持有者总数");

        // 空句柄是「没握东西」，不是悬垂。
        sprite->SetTextureHandle(TextureHandle());
        world.Tick(0.016f);
        Check(GetResourceReferenceBook().GetSnapshot().sites.GetCount() == 0,
              "DA-7 空句柄不得占快照名额");
        Check(Parse(BuildResourceDanglingAuditJSON()).value("healthy", false),
              "DA-7 持有者放手后必须恢复健康结论");

        // 其余三类持有位同样必须被扫描。
        GenerationalSlotMap<PrimitiveAssetTag, Payload> primitives;
        primitives.BindDomain(DomainOf(ResourceKind::Primitive));
        GenerationalSlotMap<ModelAssetTag, Payload> models;
        models.BindDomain(DomainOf(ResourceKind::ModelAsset));
        GenerationalSlotMap<ModelTemplateTag, Payload> templates;
        templates.BindDomain(DomainOf(ResourceKind::ModelTemplate));

        Payload primitive_payload, model_payload, template_payload;
        const auto primitive_handle = primitives.Acquire(&primitive_payload);
        const auto model_handle     = models.Acquire(&model_payload);
        const auto template_handle  = templates.Acquire(&template_payload);

        auto *geometry = holder->AddComponent<hgl::ecs::GeometryData>();
        auto *model    = holder->AddComponent<ModelRefComponent>();
        auto *gpu      = holder->AddComponent<GPUModelRefComponent>();

        Check(geometry != nullptr && model != nullptr && gpu != nullptr,
              "DA-7 其余三类组件挂载必须成功");

        geometry->SetPrimitiveAssetHandle(primitive_handle);
        model->asset_handle = model_handle;
        gpu->SetTemplateBindingHandle(template_handle);

        world.Tick(0.016f);
        Check(GetResourceReferenceBook().GetSnapshot().sites.GetCount() == 3,
              "DA-7 四类持有位都要扫描（精灵此刻为空，其余三条非空）");

        primitives.Release(primitive_handle);
        models.Release(model_handle);
        templates.Release(template_handle);

        world.Tick(0.016f);
        Check(Parse(BuildResourceDanglingAuditJSON()).value("reference_dangling", 0) == 3,
              "DA-7 三类持有位的悬挂都必须被抓出");

        world.DestroyEntity(holder->GetEntityID());
        world.Tick(0.016f);
        Check(GetResourceReferenceBook().GetSnapshot().sites.GetCount() == 0,
              "DA-7 实体消失后不得继续报旧持有者");
    }

    Check(GetResourceReferenceBook().GetSnapshot().publishers == 0,
          "DA-7 世界析构后必须摘除登记（旧世界不得被当成悬垂误报）");

    // ── DA-8：多世界归因 ─────────────────────────────────────────────────
    GetResourceReferenceBook().Reset();
    {
        ECSContext first("DanglingAuditFirst");
        ECSContext second("DanglingAuditSecond");
        first.SetActive(true);
        second.SetActive(true);

        Entity *e1 = first.CreateEntity("FirstHolder");
        Entity *e2 = second.CreateEntity("SecondHolder");
        e1->AddComponent<Sprite2DComponent>()->SetTextureHandle(dead_handle);
        e2->AddComponent<Sprite2DComponent>()->SetTextureHandle(dead_handle);

        first.Tick(0.016f);
        second.Tick(0.016f);

        auto snap = GetResourceReferenceBook().GetSnapshot();
        Check(snap.publishers == 2, "DA-8 两个世界必须各自登记");
        Check(snap.sites.GetCount() == 2, "DA-8 两个世界的持有者必须同时在快照里");
        Check(snap.sites[0].world != snap.sites[1].world, "DA-8 站点必须按世界号归因");

        const auto audit = Parse(BuildResourceDanglingAuditJSON());
        Check(audit.value("reference_publishers", 0) == 2, "DA-8 审计必须报出发布者数");
        Check(audit.value("reference_dangling", 0) == 2, "DA-8 两个世界的悬挂都要报");
    }

    // ── DA-9：协议自描述契约 ─────────────────────────────────────────────
    {
        ResourceReferenceBook &book = GetResourceReferenceBook();
        book.Reset();
        const uint64 world = book.AllocateWorld();
        ValueArray<ResourceReferenceSite> sites;
        sites.Add(MakeSite(ResourceRef::Of(dead_handle), world, 11, "probe.contract"));
        book.Publish(world, sites, true);

        const auto audit = Parse(BuildResourceDanglingAuditJSON());

        // rh9-audit 又改了 suspects 的收录语义 ⇒ 再升一次 major（/2 → /3）。
        Check(audit.value("schema", std::string()) == "ulre.resource.dangling/3",
              "DA-9 suspects 语义变更是破坏性扩展，schema 名必须升版");
        Check(audit.value("scope", std::string()) == "ledger_counters_and_reference_snapshot",
              "DA-9 scope 必须声明扫描范围已含引用快照");
        Check(audit["limitation"].is_string() && !audit["limitation"].get<std::string>().empty(),
              "DA-9 能力边界必须仍写在 limitation 里");

        nlohmann::json data_keys = nlohmann::json::object();
        for (auto it = audit.begin(); it != audit.end(); ++it)
        {
            if (it.key() == "schema" || it.key() == "schema_version" || it.key() == "schema_hash"
             || it.key() == "fields" || it.key() == "site_fields" || it.key() == "suspect_fields")
                continue;

            data_keys[it.key()] = true;
        }

        Check(KeysMatchList(data_keys, audit["fields"]), "DA-9 fields 必须与顶层数据键集合一致");
        Check(KeysMatchList(audit["dangling_sites"][0], audit["site_fields"]),
              "DA-9 site_fields 必须与站点键集合一致");

        book.Reset();
        const auto clean = Parse(BuildResourceDanglingAuditJSON());
        Check(clean.value("healthy", false), "DA-9 无嫌疑无悬挂且未截断时必须判健康");
        Check(clean.value("reference_dangling", 99) == 0, "DA-9 干净结论的悬挂数必须为 0");
        Check(clean.value("reference_truncated", true) == false, "DA-9 干净结论不得标截断");
    }

    GetResourceReferenceBook().Reset();
    GetResourceTelemetryLedger().Reset();

    if (g_failed > 0)
    {
        GLogError(u8"=== TestDanglingReferenceAudit: %d 项失败 / %d 项通过 ===", g_failed, g_passed);
        return 1;
    }

    GLogInfo(u8"=== TestDanglingReferenceAudit: %d 项全部通过 ===", g_passed);
    return 0;
}