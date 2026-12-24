/**
 * TestResourceIdentityUnification —— 资源身份统一的**行为**验收（纯 CPU，链接 ULRE.Render.Vulkan）。
 *
 * 背景（见 doc/resource-identity-unification-handoff.md）：
 *   buffer 对象序号、纹理 unique_id、同步注册表描述 id 曾各自从 1 起号，而旧键只比较
 *   `(owner_id, generation)`。于是不同来源、甚至不同登记实例的首项完全可能取到同一个
 *   数字键，账本会把它们当成同一资源。本用例只用**生产类**证明统一后的契约：
 *
 *   1 登记域隔离 —— 两个独立 SyncResourceRegistry 的同号描述不得互相冒充；
 *   2 域/代际隔离 —— 同 kind 同槽位，域或代际不同即不同身份；
 *   3 账本行为   —— 只差域的两条身份必须各自取得写引用（不得误判独占冲突）；
 *   4 fail-closed —— 空身份 / 代际 0 / 未登记纹理一律被拒绝，且 reason 可归因；
 *   5 附件身份   —— 只有登记过本体句柄的纹理才交出可用身份。
 */

#include<hgl/render/vulkan/VKFrameSubmission.h>
#include<hgl/render/vulkan/VKResourceUseSet.h>
#include<hgl/render/vulkan/SyncResourceRegistry.h>
#include<hgl/render/vulkan/SyncResourceHandleMapping.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/core/ResourceDomain.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/io/FileInputStream.h>
using namespace hgl::render;



using namespace hgl;
using namespace hgl::scene;
using namespace hgl::vulkan;

namespace
{
    uint32 g_failures = 0;
    uint32 g_checks   = 0;

    bool Check(const bool condition,const char *message)
    {
        ++g_checks;

        if(condition)
            return true;

        ++g_failures;
        GLogError("[TestResourceIdentityUnification] FAIL: %s",message);
        return false;
    }

    bool ReasonIs(const FrameDiag &diag,const char *reason)
    {
        return diag.reason && AnsiString(diag.reason)==AnsiString(reason);
    }

    CommandOwner MakeOwner()
    {
        CommandOwner owner;
        owner.id         = 1u;
        owner.generation = 1u;
        return owner;
    }

    // ── 1. 登记域隔离：两个独立注册表实例的同号描述不得相等 ─────────────────
    bool TestRegistryDomainIsolation()
    {
        ResourceDomainRegistry domains;

        SyncResourceRegistry a;
        SyncResourceRegistry b;

        const uint64 domain_a = domains.Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::SyncResource));
        const uint64 domain_b = domains.Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::SyncResource));

        if(!Check(domain_a!=0 && domain_b!=0 && domain_a!=domain_b,"前置：两个同步域必须各自分配成功"))
            return false;

        if(!Check(a.BindIdentityDomain(domain_a) && b.BindIdentityDomain(domain_b),
                  "前置：注册表必须接受各自的身份域"))
            return false;

        const SyncResourceHandle ra = a.RegisterBuffer(0x1000u,256);
        const SyncResourceHandle rb = b.RegisterBuffer(0x2000u,256);

        const SyncResourceDesc *da = a.Get(ra);
        const SyncResourceDesc *db = b.Get(rb);

        if(!Check(da && db,"前置：两块 buffer 必须登记成功"))
            return false;

        // 旧实现下两者都是 (id=1, generation=1)：同号描述正是碰撞条件。
        if(!Check(da->id==db->id && da->generation==db->generation,
                  "前置：两个登记实例的同号描述必须取到相同的旧数字（本用例要暴露的条件）"))
            return false;

        if(!Check(IsUsableResourceIdentity(da->identity) && IsUsableResourceIdentity(db->identity),
                  "两个登记实例都必须交出结构有效的统一身份"))
            return false;

        if(!Check(!SameResourceIdentity(da->identity,db->identity),
                  "不同登记实例的同号描述不得被当成同一资源"))
            return false;

        // 同一注册表内：销毁后同槽重注册必须换代际 ⇒ 身份不同。
        const ResourceIdentity before = da->identity;

        if(!Check(a.Destroy(ra),"前置：销毁登记必须成功"))
            return false;

        const SyncResourceHandle ra2 = a.RegisterBuffer(0x3000u,256);
        const SyncResourceDesc *da2 = a.Get(ra2);

        if(!Check(da2!=nullptr,"前置：同槽重注册必须成功"))
            return false;

        if(!Check(!SameResourceIdentity(before,da2->identity),
                  "同槽复用必须换代际，旧身份不得命中新占用者"))
            return false;

        return true;
    }

    // ── 2. 域/代际隔离（同 kind、同槽位）────────────────────────────────────
    bool TestDomainAndGenerationIsolation()
    {
        ResourceHandle<BufferTag>::SlotRef slot;
        slot.index      = 7u;
        slot.generation = 3u;

        const ResourceIdentity a =
            ResourceIdentity::Of(ResourceHandle<BufferTag>::Make(0x11000ull,slot));

        slot.generation = 4u;

        const ResourceIdentity b =
            ResourceIdentity::Of(ResourceHandle<BufferTag>::Make(0x11000ull,slot));

        slot.generation = 3u;

        const ResourceIdentity c =
            ResourceIdentity::Of(ResourceHandle<BufferTag>::Make(0x22000ull,slot));

        if(!Check(IsUsableResourceIdentity(a) && IsUsableResourceIdentity(b) && IsUsableResourceIdentity(c),
                  "三个身份都必须结构有效"))
            return false;

        if(!Check(!SameResourceIdentity(a,b),"同域同槽的下一代际必须是不同身份"))
            return false;

        if(!Check(!SameResourceIdentity(a,c),"同槽同代际的不同域必须是不同身份"))
            return false;

        return true;
    }

    // ── 3. 账本行为：只差域的两条身份各自取得写引用 ─────────────────────────
    bool TestLedgerKeepsDistinctDomains()
    {
        ResourceDomainRegistry domains;

        SyncResourceRegistry a;
        SyncResourceRegistry b;

        if(!Check(a.BindIdentityDomain(domains.Allocate(
                      ResourceDomainDesc::CpuOnly(ResourceKind::SyncResource)))
               && b.BindIdentityDomain(domains.Allocate(
                      ResourceDomainDesc::CpuOnly(ResourceKind::SyncResource))),
                  "前置：两个同步域必须绑定成功"))
            return false;

        const SyncResourceDesc *da = a.Get(a.RegisterBuffer(0x1000u,256));
        const SyncResourceDesc *db = b.Get(b.RegisterBuffer(0x2000u,256));

        if(!Check(da && db,"前置：两块 buffer 必须登记成功"))
            return false;

        FrameSubmission tx;

        if(!Check(tx.Open(1u,1u,8u,"identity-domains"),"前置：事务必须建立"))
            return false;

        const CommandOwner owner = MakeOwner();

        ResourceLease lease_a, lease_b;

        if(!Check(tx.AcquireResource(da->identity,owner,ResourceUsage::Write,lease_a).Ok(),
                  "第一条身份必须取得写引用"))
            return false;

        // 旧双字段键在这里会判 exclusive-usage-held（两键相等）；统一身份必须各自成立。
        if(!Check(tx.AcquireResource(db->identity,owner,ResourceUsage::Write,lease_b).Ok(),
                  "只差域的另一条身份必须也能取得写引用（不得互相冒充）"))
            return false;

        if(!Check(tx.GetActiveRefCount()==2u,"两条不同身份必须各自占用一个引用槽"))
            return false;

        return true;
    }

    // ── 4. fail-closed：空身份 / 代际 0 一律拒绝 ────────────────────────────
    bool TestFailClosedIdentities()
    {
        FrameSubmission tx;

        if(!Check(tx.Open(2u,2u,8u,"identity-fail-closed"),"前置：事务必须建立"))
            return false;

        const CommandOwner owner = MakeOwner();
        ResourceLease lease;

        const FrameDiag empty_diag = tx.AcquireResource(ResourceIdentity(),owner,ResourceUsage::Read,lease);
        if(!Check(empty_diag.status==FrameSubmitStatus::Invalid
               && ReasonIs(empty_diag,"identity-empty"),
                  "空身份必须 Invalid 且 reason=identity-empty"))
            return false;

        // 代际 0：用真实构造入口无法造出（Make 会拒绝），因此直接取低字保留位的情况
        // 只能来自线格式往返；这里用 FromRaw 复现「外部拿到的坏句柄」。
        ResourceHandle<BufferTag>::SlotRef slot;
        slot.index      = 1u;
        slot.generation = 0u;

        if(!Check(!ResourceHandle<BufferTag>::Make(0x33000ull,slot).IsValid(),
                  "构造入口必须拒绝代际 0"))
            return false;

        const uint64 zero_gen_low =
            (static_cast<uint64>(ResourceKind::Buffer) << ResourceLineView::KindShift)
            | (static_cast<uint64>(1u) << ResourceLineView::IndexShift);

        const ResourceIdentity zero_gen =
            ResourceIdentity::Of(ResourceHandle<BufferTag>::FromRaw(zero_gen_low,0x33000ull));

        const FrameDiag gen_diag = tx.AcquireResource(zero_gen,owner,ResourceUsage::Read,lease);
        if(!Check(gen_diag.status==FrameSubmitStatus::Invalid
               && ReasonIs(gen_diag,"identity-generation-zero"),
                  "代际 0 身份必须 Invalid 且 reason=identity-generation-zero"))
            return false;

        if(!Check(tx.GetActiveRefCount()==0u,"被拒的身份不得占用任何引用槽"))
            return false;

        return true;
    }

    // ── 5. 附件身份只来自登记过的纹理本体 ───────────────────────────────────
    bool TestAttachmentIdentityRequiresRegistration()
    {
        // 测试替身：纹理的构造/析构只对 TextureManager 开放，这里用派生类拿到
        // 「一个未登记在任何管理器里的纹理本体」，正是本用例要验证的 fail-closed 前提。
        class UnregisteredTexture2D final : public Texture2D
        {
        public:

            UnregisteredTexture2D() : Texture2D(nullptr, TextureID(), nullptr) {}
        };

        UnregisteredTexture2D unregistered;

        const ResourceIdentity key = MakeAttachmentResourceIdentity(&unregistered);

        if(!Check(!IsUsableResourceIdentity(key),
                  "未登记纹理不得交出可用身份（不得退回进程计数器）"))
            return false;

        if(!Check(!IsUsableResourceIdentity(MakeAttachmentResourceIdentity(nullptr)),
                  "空附件必须交出空身份"))
            return false;

        // 用途账本同样 fail-closed：即使已进入 Recording，也必须按身份拒绝，
        // 而不是「记成某个真实资源」。
        ResourceUseSet uses;

        if(!Check(uses.Open(MakeOwner(),8u,true,"unregistered-attachment"),
                  "前置：用途集合必须建立"))
            return false;

        if(!Check(uses.BeginRecording().Ok(),"前置：用途集合必须进入 Recording"))
            return false;

        ResourceLease lease;
        const FrameDiag diag = uses.AddUse(key,ResourceUsage::Write,lease);

        if(!Check(diag.status==FrameSubmitStatus::Invalid
               && ReasonIs(diag,"identity-empty"),
                  "未登记附件的用途必须按空身份拒绝"))
            return false;

        if(!Check(uses.GetActiveUseCount()==0u,"被拒的用途不得占用任何用途槽"))
            return false;

        return true;
    }
    // ── 6. 旧身份机制不得回流 ──────────────────────────────────────────────
    bool ReadText(const OSString &path,AnsiString &out)
    {
        hgl::io::OpenFileInputStream in(path);

        if(!in)
            return false;

        out.Clear();

        char buf[4096];
        int64 n = 0;

        while((n=in->Read(buf,sizeof(buf))) > 0)
            out.Strcat(buf,static_cast<int>(n));

        return true;
    }

    bool TestLegacyIdentityGone()
    {
        struct Probe
        {
            const OSString path;
            const char    *forbidden;
            const char    *what;
        };

        const Probe probes[] =
        {
            {OS_TEXT("inc/hgl/render/vulkan/VKFrameSubmission.h"),"struct ResourceKey","帧事务不得再有旧双字段键"},
            {OS_TEXT("inc/hgl/render/vulkan/VKRenderTarget.h"),"MakeAttachmentResourceKey","附件不得再导出旧键构造"},
            {OS_TEXT("inc/hgl/render/vulkan/buffer/BufferOwner.h"),"ResourceKey       GetResource","BufferOwner 不得再交出旧键"},
        };

        for(const Probe &probe:probes)
        {
            AnsiString text;

            if(!Check(ReadText(probe.path,text),
                      "前置：契约头必须可读（工作目录应为仓库根）"))
                return false;

            if(!Check(text.FindSubStringPosition(probe.forbidden)<0,probe.what))
                return false;
        }

        return true;
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceIdentityUnification"));

    Check(TestRegistryDomainIsolation(),"登记域隔离");
    Check(TestDomainAndGenerationIsolation(),"域/代际隔离");
    Check(TestLedgerKeepsDistinctDomains(),"账本按域区分身份");
    Check(TestFailClosedIdentities(),"身份 fail-closed");
    Check(TestAttachmentIdentityRequiresRegistration(),"附件身份必须来自登记");
    Check(TestLegacyIdentityGone(),"旧身份机制不得回流");

    if(g_failures>0)
    {
        GLogError("[TestResourceIdentityUnification] %u/%u 项失败",g_failures,g_checks);
        return 1;
    }

    GLogInfo("[TestResourceIdentityUnification] PASS (%u 项)",g_checks);
    return 0;
}
