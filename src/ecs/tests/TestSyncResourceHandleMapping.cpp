/**
 * rh5-wire-contract / WC-C：SyncResourceHandle ↔ ResourceHandle 显式映射契约。
 *
 * 纯 CPU（链接 ULRE.Vulkan 取 SyncResourceRegistry 实现，无设备）。钉住：
 *   1. 双向 round-trip 恒等（含 64 位 device_generation 经域记录承载、不截断）；
 *   2. fail-closed 边界（无效哨兵、代际 0、24 位越界、domain 0、域不匹配、kind 不符）；
 *   3. 代际语义对齐：两体系代际同从 1 起、销毁重注册必增、旧句柄不冒充新句柄；
 *   4. 设备重建：新设备代际 ⇒ 新域 ⇒ 旧映射句柄不通用（high 字不同）。
 */

#include<hgl/vk/SyncResourceHandleMapping.h>
#include<hgl/log/Log.h>

namespace
{
    using namespace hgl;
    using namespace hgl::graph;

    bool Check(const bool condition,const char *message)
    {
        if(condition)
            return true;

        GLogError("[TestSyncResourceHandleMapping] %s",message);
        return false;
    }

    // 分配一个 Sync 资源域（DeviceBound，完整 64 位设备代际由域记录承载）。
    uint64 AllocSyncDomain(ResourceDomainRegistry &registry,
                           const uint64 context_id,
                           const uint64 device_generation,
                           uint64 *out_device_generation = nullptr)
    {
        const ResourceDomainId id = registry.Allocate(
            MakeSyncResourceDomainDesc(context_id,device_generation));

        if(out_device_generation)
        {
            ResourceDomainInfo info;
            *out_device_generation =
                registry.Query(id,info) ? info.device_generation : 0;
        }

        return id;
    }
}//namespace

int main()
{
    ResourceDomainRegistry domains;
    SyncResourceRegistry   registry;

    registry.SetDeviceGeneration(7);

    // ── 1. 正向映射 + round-trip 恒等 ─────────────────────────────────────────
    const uint64 domain = AllocSyncDomain(domains,0x1234,7);
    if(!Check(domain != 0,"DeviceBound 域分配必须成功"))
        return 1;

    const SyncResourceHandle buf = registry.RegisterBuffer(0x2000,4096);
    if(!Check(buf.IsValid() && buf.generation >= 1 && buf.device_generation == 7,
              "首登记代际必须从 1 起（与统一句柄 0 保留语义对齐）"))
        return 2;

    const auto unified = MakeSyncResourceHandle(domain,buf);
    if(!Check(unified.IsValid() && unified.IsKindOfTag(),
             "正向映射必须得到合法的 SyncResource 句柄"))
        return 3;
    if(!Check(unified.Domain() == domain
           && unified.Index() == buf.index
           && unified.Generation() == buf.generation,
              "正向映射字段必须逐一对应（index→slot_index、generation→slot_generation）"))
        return 4;

    // 反向映射的 device_generation 必须由调用方从域记录取回（契约本体）。
    uint64 devgen_from_domain = 0;
    ResourceDomainInfo dinfo;
    if(!Check(domains.Query(domain,dinfo) && dinfo.device_generation == 7,
              "域记录必须报告登记时的设备代际"))
        return 5;
    devgen_from_domain = dinfo.device_generation;

    const auto back = ToSyncResourceHandle(unified,devgen_from_domain,true);
    if(!Check(back == buf,"双向 round-trip 必须恒等"))
        return 6;

    // ── 2. 设备代际经域记录承载：完整 64 位不截断 ────────────────────────────
    constexpr uint64 kHugeGen = 0x0000FFFF12345678ull;
    const uint64 domain64 = AllocSyncDomain(domains,0x1234,kHugeGen);
    uint64 queried = 0;
    const uint64 domain_again = AllocSyncDomain(domains,0x9999,kHugeGen,&queried);
    if(!Check(domain64 != 0 && domain_again != 0 && queried == kHugeGen,
             "域记录必须原样承载完整 64 位设备代际"))
        return 7;

    const auto wide_handle = MakeSyncResourceHandle(domain64,SyncResourceHandle{3,5,kHugeGen});
    if(!Check(wide_handle.IsValid(),"合法 sync 句柄映射必须成功"))
        return 8;
    const auto wide_back = ToSyncResourceHandle(wide_handle,kHugeGen,true);
    if(!Check(wide_back.device_generation == kHugeGen && wide_back.generation == 5,
              "反向映射取回的设备代际必须与域记录一致、不截断"))
        return 9;

    // ── 3. fail-closed 边界 ──────────────────────────────────────────────────
    if(!Check(!MakeSyncResourceHandle(domain,SyncResourceHandle()).IsValid(),
              "无效哨兵 index(0xFFFFFFFF) 必须映射为无效句柄"))
        return 10;

    if(!Check(!MakeSyncResourceHandle(domain,SyncResourceHandle{1,0,7}).IsValid(),
              "代际 0 必须被拒绝（与 ResourceHandle 的 0 保留语义一致）"))
        return 11;

    if(!Check(!MakeSyncResourceHandle(domain,SyncResourceHandle{0x1000000,1,7}).IsValid(),
              "index 越过 24 位槽位上限必须拒绝，不得掩码截断"))
        return 12;

    if(!Check(!MakeSyncResourceHandle(0,buf).IsValid(),
              "domain 0（无域身份）必须拒绝"))
        return 13;

    if(!Check(!ToSyncResourceHandle(unified,7,false).IsValid(),
              "域不匹配时反向映射必须返回无效"))
        return 14;

    {
        // kind 不符：手改线格式 kind 位为 Buffer，IsValid 仍真但 IsKindOfTag 假。
        const uint64 foreign_kind =
            (unified.LowWord() & ~static_cast<uint64>(ResourceHandle<SyncResourceTag>::KindMask))
            | (static_cast<uint64>(ResourceKind::Buffer) << ResourceHandle<SyncResourceTag>::KindShift);
        const auto spoof = ResourceHandle<SyncResourceTag>::FromRaw(foreign_kind,unified.HighWord());
        if(!Check(spoof.IsValid() && !spoof.IsKindOfTag(),"跨 kind 句柄必须被类型防护识破"))
            return 15;
        if(!Check(!ToSyncResourceHandle(spoof,7,true).IsValid(),
                  "kind 不符的句柄反向映射必须无效"))
            return 16;
    }

    // ── 4. ABA：销毁 + 重注册同槽位 ⇒ 代际递增 ⇒ 映射句柄不同 ────────────────
    const SyncResourceHandle victim = registry.RegisterBuffer(0x3000,1024);
    const auto victim_handle = MakeSyncResourceHandle(domain,victim);
    if(!Check(registry.Destroy(victim),"销毁必须成功"))
        return 17;

    const SyncResourceHandle reborn = registry.RegisterBuffer(0x4000,2048);
    // registry 在 Destroy 与 Register 各推进一次 generation（净 +2）；
    // 契约只钉“同槽重注册复用 index 且代际严格增大”，不断言具体步长。
    if(!Check(reborn.index == victim.index && reborn.generation > victim.generation,
              "同槽位重注册必须复用 index 且代际严格增大（sync 侧 ABA 语义）"))
        return 18;

    const auto reborn_handle = MakeSyncResourceHandle(domain,reborn);
    if(!Check(reborn_handle != victim_handle && reborn_handle.IsValid(),
              "映射后统一句柄必须可区分 ABA（旧句柄不冒充新占用者）"))
        return 19;

    // ── 5. 设备重建：新设备代际 ⇒ 新域 ⇒ 旧映射句柄不通用 ────────────────────
    registry.SetDeviceGeneration(8);
    const SyncResourceHandle post_rebuild = registry.RegisterBuffer(0x5000,512);
    if(!Check(!registry.IsValid(buf) && post_rebuild.device_generation == 8,
              "设备重建后旧 sync 句柄必须失效、新登记携带新代际"))
        return 20;

    const uint64 domain_new_device = AllocSyncDomain(domains,0x1234,8);
    if(!Check(domain_new_device != 0 && domain_new_device != domain,
              "新设备代际必须分配新域（id 永不复用）"))
        return 21;

    const auto rebuilt_handle = MakeSyncResourceHandle(domain_new_device,post_rebuild);
    if(!Check(rebuilt_handle.IsValid() && rebuilt_handle.Domain() != unified.Domain(),
              "设备重建前后的映射句柄域字必须不同（旧句柄在新域中不可解析）"))
        return 22;

    ResourceDomainInfo old_info,new_info;
    if(!Check(domains.Query(domain,old_info) && old_info.device_generation == 7
           && domains.Query(domain_new_device,new_info) && new_info.device_generation == 8,
              "域记录必须各自报告正确的设备代际"))
        return 23;

    GLogInfo("[TestSyncResourceHandleMapping] PASS");
    return 0;
}
