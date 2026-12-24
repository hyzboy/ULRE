// TestTextureHandleLifecycle.cpp —— P2-1：纹理资产引用从裸指针迁到代际句柄
//
// 判据分两类，缺一不可：
//   1) **结构契约**（编译期）：`Sprite2DComponent` 不再暴露裸 `Texture*` /
//      `TextureAsset*` 的取值入口，覆盖纹理的唯一载体是 `TextureHandle`。
//      结构契约必须编译期钉死 —— 否则一次"顺手加个 getter"就能把悬空风险放回来。
//   2) **失效行为**（运行期）：句柄表释放/换代后 `ResolveAsset()` 必须返回 nullptr，
//      消费方因此 fail-closed。这条不需要设备：空表本身就是"全部句柄失效"的状态。
//
// T1（rh4-texture-owner）追加第三类判据：**在途壳体不得被销毁**。GPU 上传任务的
// `user_data` 直接就是 `TextureAsset*`（回调内不再二次解析），而
// `GpuUploadQueue::~GpuUploadQueue` 会为在途任务补发 `on_complete` —— 因此
// 「先删壳体、后清队列」必然是 use-after-free。T1 从两侧收口：
// 表侧门禁（在途壳体延迟释放）+ 管理器侧顺序（先排空上传队列，后释放句柄表）。
//
// T2（rh4-texture-owner）追加第四类判据：**生产入口一律以句柄交付**。6 个工厂/查询
// 入口（含表侧同名工厂）不得再返回裸 `TextureAsset*`，`GetTextureAssets` 这类
// 「直接外露拥有容器」的入口改为只读句柄视图 —— 否则调用方只要把返回值存进字段，
// 悬空风险就绕过句柄回来了。
//
// 运行：`TestTextureHandleLifecycle`，退出码 0 = 全部通过。

#include <hgl/ecs/components/Sprite2DComponent.h>
#include <hgl/scene/module/TextureAssetTable.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/module/GpuUploadQueue.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <hgl/render/vulkan/DeferredRetirementQueue.h>
#include <hgl/thread/Thread.h>
#include <hgl/sync/Semaphore.h>

#include <type_traits>
#include <utility>
using namespace hgl::render;
using namespace hgl::vulkan;



using namespace hgl;
using namespace hgl::scene;

// ── 编译期权限负例（s3-domain-texture）────────────────────────────────────
// 纹理对象的构造/析构只对 `TextureManager` 开放：业务层既不能 `new Texture2D`，
// 也不能 `delete` 任何纹理。创建走 CreateTexture2D/Cube/2DArray，销毁走句柄退休
// (`RetireTextureAsset` + 提交凭据) 或份额最后归还。权限一旦放开，这两条断言
// 就会编译失败 —— 它们本身就是负例，不需要运行。
static_assert(!std::is_destructible_v<Texture2D>,
              "业务层不得 delete 纹理：销毁必须由 TextureManager 在退休证据成立后执行");
static_assert(!std::is_destructible_v<Texture2DArray>,
              "业务层不得 delete 纹理数组：销毁必须由 TextureManager 执行");
static_assert(!std::is_destructible_v<TextureCube>,
              "业务层不得 delete 立方纹理：销毁必须由 TextureManager 执行");

namespace
{
    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestTextureHandleLifecycle 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    // ── 结构契约（编译期）────────────────────────────────────────────────
    static_assert(std::is_same_v<decltype(((ecs::Sprite2DComponent *)nullptr)->GetTextureHandle()),
                                 TextureHandle>,
                  "P2-1 Sprite2DComponent 的覆盖纹理必须只以 TextureHandle 形式暴露");

    static_assert(std::is_same_v<decltype(ecs::Sprite2DComponent::texture_handle), TextureHandle>,
                  "P2-1 Sprite2DComponent::texture_handle 必须是 TextureHandle");

    static_assert(!std::is_pointer_v<decltype(ecs::Sprite2DComponent::texture_handle)>,
                  "P2-1 覆盖纹理不得再以裸指针持有");

    // ── T2 结构契约（编译期）：生产入口以句柄交付 ──────────────────────────
    //
    // 源码契约用例能防止「悄悄加回裸指针重载」，但签名本身必须由编译期钉死：
    // 否则一次改动就把跨帧持有的裸指针重新放回公共 API。
    static_assert(std::is_same_v<decltype(std::declval<TextureAssetTable &>()
                                              .CreateFromFilename(std::declval<const OSString &>(), false)),
                                 TextureHandle>,
                  "T2 TextureAssetTable::CreateFromFilename 必须返回 TextureHandle");

    static_assert(std::is_same_v<decltype(std::declval<TextureAssetTable &>()
                                              .GetOrCreateTextureArray(std::declval<const TextureURI &>())),
                                 TextureHandle>,
                  "T2 TextureAssetTable::GetOrCreateTextureArray 必须返回 TextureHandle");

    static_assert(std::is_same_v<decltype(std::declval<const TextureAssetTable &>()
                                              .FindRenderTarget(std::declval<const OSString &>(),
                                                                std::declval<const OSString &>())),
                                 TextureHandle>,
                  "T2 TextureAssetTable::FindRenderTarget 必须返回 TextureHandle");

    static_assert(std::is_same_v<decltype(std::declval<TextureAssetTable &>()
                                              .GetOrCreateRenderTarget(std::declval<const OSString &>(),
                                                                       std::declval<const OSString &>())),
                                 TextureHandle>,
                  "T2 TextureAssetTable::GetOrCreateRenderTarget 必须返回 TextureHandle");

    static_assert(std::is_same_v<decltype(std::declval<TextureAssetTable &>()
                                              .WrapTexture((Texture *)nullptr)),
                                 TextureHandle>,
                  "T2 TextureAssetTable::WrapTexture 必须返回 TextureHandle");

    static_assert(std::is_same_v<decltype(std::declval<TextureManager &>()
                                              .CreateTextureAsset(std::declval<const OSString &>(), false)),
                                 TextureHandle>,
                  "T2 TextureManager::CreateTextureAsset 必须返回 TextureHandle");

    static_assert(std::is_same_v<decltype(std::declval<TextureManager &>().WrapTextureAsset((Texture *)nullptr)),
                                 TextureHandle>,
                  "T2 TextureManager::WrapTextureAsset 必须返回 TextureHandle");

    static_assert(std::is_same_v<decltype(std::declval<TextureManager &>()
                                              .GetOrCreateRenderTargetAsset(std::declval<const OSString &>(),
                                                                            std::declval<const OSString &>())),
                                 TextureHandle>,
                  "T2 TextureManager::GetOrCreateRenderTargetAsset 必须返回 TextureHandle");

    static_assert(std::is_same_v<decltype(std::declval<TextureManager &>()
                                              .GetOrCreateTextureArrayAsset(std::declval<const TextureURI &>())),
                                 TextureHandle>,
                  "T2 TextureManager::GetOrCreateTextureArrayAsset 必须返回 TextureHandle");

    static_assert(std::is_same_v<decltype(std::declval<const TextureManager &>()
                                              .FindRenderTargetAsset(std::declval<const OSString &>(),
                                                                     std::declval<const OSString &>())),
                                 TextureHandle>,
                  "T2 TextureManager::FindRenderTargetAsset 必须返回 TextureHandle");

    /// 只读句柄视图必须返回「解析得动的句柄」而不是指针容器。
    static_assert(std::is_same_v<decltype(std::declval<const TextureManager &>()
                                              .GetTextureAssetHandles(std::declval<ValueArray<TextureHandle> &>())),
                                 int>,
                  "T2 TextureManager::GetTextureAssetHandles 必须返回句柄条数");

    // ── 失效行为（运行期）────────────────────────────────────────────────
    void TestEmptyTableResolvesNothing()
    {
        // owner 可为 nullptr：本用例不创建任何资产，只验证"解析入口不会凭空成功"。
        TextureAssetTable table(nullptr);

        Check(0 == table.GetAssets().GetCount(), "P2-1 新表必须为空");

        const TextureHandle made_up = TextureHandle::Make(0x7FFFFFFF, TextureHandle::SlotRef{0, 1});
        Check(nullptr == table.ResolveAsset(made_up), "P2-1 空表必须拒绝解析（不存在凭空有效的句柄）");
        Check(1u == table.GetHandleStats().stale_resolve_count, "P2-1 失败解析必须计入失配拦截");

        Check(!table.HandleOf(nullptr).IsValid(), "P2-1 空指针反查必须得到无效句柄");
        Check(!table.HandleOf(reinterpret_cast<const TextureAsset *>(0x1)).IsValid(),
              "P2-1 表外资产反查必须得到无效句柄");

        Check(0u == table.GetHandleStats().slot_count, "P2-1 未登记资产时不得占用槽位");

        table.ReleaseAll(); // 空表释放必须安全（关闭路径会走到）
        Check(0 == table.GetAssets().GetCount(), "P2-1 空表 ReleaseAll 后仍为空");
    }

    void TestComponentSetterSemantics()
    {
        ecs::Sprite2DComponent sprite;

        Check(!sprite.HasTextureOverride(), "P2-1 初始状态不得声称有覆盖");
        Check(!sprite.GetTextureHandle().IsValid(), "P2-1 初始句柄必须无效");

        const TextureHandle h = TextureHandle::Make(0x7FFFFFFF, TextureHandle::SlotRef{3, 7});

        sprite.SetTextureHandle(h);
        Check(sprite.GetTextureHandle() == h, "P2-1 设置的句柄必须原样保存");
        Check(sprite.HasTextureOverride(), "P2-1 有效句柄必须被识别为覆盖");
        Check(1u == sprite.texture_generation, "P2-1 设置句柄必须递增授权代");

        sprite.SetTextureHandle(h);
        Check(1u == sprite.texture_generation, "P2-1 重复设置同一句柄不得递增授权代（避免重复下发）");

        const TextureHandle h2 = TextureHandle::Make(0x7FFFFFFF, TextureHandle::SlotRef{4, 7});
        sprite.SetTextureHandle(h2);
        Check(2u == sprite.texture_generation, "P2-1 换句柄必须递增授权代");

        sprite.ClearTextureOverride();
        Check(!sprite.GetTextureHandle().IsValid(), "P2-1 清除后句柄必须无效");
        Check(!sprite.HasTextureOverride(), "P2-1 清除后不得声称有覆盖");
        Check(3u == sprite.texture_generation, "P2-1 清除必须递增授权代（停止后续下发）");

        sprite.ClearTextureOverride();
        Check(3u == sprite.texture_generation, "P2-1 空清除不得递增授权代");
    }

    void TestUriClearsHandle()
    {
        ecs::Sprite2DComponent sprite;

        const TextureHandle h = TextureHandle::Make(0x7FFFFFFF, TextureHandle::SlotRef{5, 1});
        sprite.SetTextureHandle(h);

        // 切到 URI 路径：句柄必须被清掉（两条来源互斥，不允许同时生效）。
        sprite.SetTextureURI(OS_TEXT("res/image/PeachHouse.Tex2D"));

        Check(!sprite.GetTextureHandle().IsValid(), "P2-1 设置 URI 必须清空句柄（两条来源互斥）");
        Check(sprite.HasTextureOverride(), "P2-1 URI 本身也是覆盖意图");
    }

    // ── T1（rh4-texture-owner）：表侧在途门禁 ────────────────────────────────
    //
    // 缺陷：`ReleaseAll()` 对在途（`IsAsyncRequested()`）的壳体一样 `Release()+delete`。
    // GPU 上传任务的 `user_data` 就是这枚裸指针，回调（`OnTextureUploadFinished`）
    // 拿到后直接 `FailAsyncLoad()/CommitAsyncTexture()`，不再二次解析；而
    // `GpuUploadQueue::~GpuUploadQueue` 会给在途任务补发一次 `on_complete`
    // —— 只要关机时还有上传在途，回调必然踩在已释放内存上。
    //
    // 收口语义：身份一律先失效（消费方 fail-closed），壳体则在途期间**不销毁**，
    // 留到下一次 `ReleaseAll()`（在途解除后）再真正回收。
    void TestReleaseAllHoldsInFlightAsset()
    {
        TextureAssetTable table(nullptr);

        // T2：表侧工厂只交句柄；壳体指针是就地解析出的临时借用。
        const TextureHandle handle = table.GetOrCreateRenderTarget(OS_TEXT("T1Gate"), OS_TEXT("color"));
        TextureAsset *asset = handle.IsValid() ? table.ResolveAsset(handle) : nullptr;

        if (!Check(nullptr != asset, "T1 用例前提：无设备也能登记一个 RenderTarget 句柄"))
            return;

        Check(handle == table.HandleOf(asset), "T1 HandleOf 必须反查回登记时的同一句柄");

        asset->MarkAsyncRequested(0xABCDULL);   // MetaOnly ⇒ LoadFailed/Loading 之外：置为在途
        Check(asset->IsAsyncRequested(), "T1 用例前提：标记后必须处于在途状态");

        table.ReleaseAll();

        // 1) 身份必须已失效 —— 消费方从此拿不到指针，不会误用。
        Check(nullptr == table.ResolveAsset(handle), "T1 ReleaseAll 后旧句柄必须解析失败");

        // 2) 壳体不得被销毁 —— 在途回调回来时必须有活对象可落。
        Check(1 == table.GetAssets().GetCount(), "T1 在途句柄的壳体不得在 ReleaseAll 中销毁");

        if (1 != table.GetAssets().GetCount())
            return;   // 红态下指针已悬垂，后续断言不再执行

        TextureAsset *held = table.GetAssets()[0];
        Check(asset == held, "T1 延迟释放的必须是同一枚壳体");
        Check(nullptr != held && held->IsAsyncRequested(), "T1 隔离期间不得提前抹掉在途标记");
        Check(nullptr != held && 0xABCDULL == held->GetAsyncRequestID(), "T1 隔离期间必须保留请求号");

        // 3) 在途解除后必须真正收尾，否则门禁退化成纯泄漏。
        held->ClearAsyncRequest();
        table.ReleaseAll();
        Check(0 == table.GetAssets().GetCount(), "T1 在途解除后下一次 ReleaseAll 必须回收壳体");
    }

    void TestReleaseAllFreesSettledAssetsOnly()
    {
        TextureAssetTable table(nullptr);

        // T2：表侧工厂只交句柄（命中已有资产时按登记序返回同一句柄）。
        const TextureHandle settled_handle = table.GetOrCreateRenderTarget(OS_TEXT("T1Settled"), OS_TEXT("color"));
        const TextureHandle flight_handle = table.GetOrCreateRenderTarget(OS_TEXT("T1InFlight"), OS_TEXT("color"));
        TextureAsset *settled = settled_handle.IsValid() ? table.ResolveAsset(settled_handle) : nullptr;
        TextureAsset *flight = flight_handle.IsValid() ? table.ResolveAsset(flight_handle) : nullptr;

        if (!Check(settled && flight && 2 == table.GetAssetCount(),
                   "T1 用例前提：登记 2 个句柄"))
            return;

        flight->MarkAsyncRequested(0x1234ULL);

        table.ReleaseAll();

        // 无论是否销毁，两条身份都必须失效：门禁不是"保住可用"，只是"保住不悬垂"。
        Check(nullptr == table.ResolveAsset(settled_handle), "T1 已了结句柄必须失效");
        Check(nullptr == table.ResolveAsset(flight_handle), "T1 在途句柄同样必须失效");

        Check(1 == table.GetAssets().GetCount(), "T1 只有在途的那一枚壳体允许留下");

        if (1 != table.GetAssets().GetCount())
            return;

        Check(flight == table.GetAssets()[0], "T1 留下的必须正是在途的那一枚");

        table.ReleaseAll();
        Check(1 == table.GetAssets().GetCount(), "T1 在途未解除时重复 ReleaseAll 不得销毁壳体");

        table.GetAssets()[0]->ClearAsyncRequest();
        table.ReleaseAll();
        Check(0 == table.GetAssets().GetCount(), "T1 全部了结后必须清空表");
    }

    /// 读取源码文本（ctest 工作目录 = 仓库根）。
    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream fis(path);

        if (!fis || fis->GetSize() <= 0)
            return false;

        char  chunk[4096];
        int64 got;

        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out_text.Strcat(chunk, static_cast<int>(got));

        return out_text.Length() > 0;
    }

    /// 在 `begin` 之后的窗口内，`first` 必须先于 `second` 出现。
    bool OrderAfter(const AnsiString &src, const char *begin, const char *first, const char *second)
    {
        const int head = src.FindSubStringPosition(AnsiString(begin));

        if (head < 0)
            return false;

        // SubString 越界返回空串：窗口必须钳制到文件尾，否则靠近 EOF 的标记恒判假。
        // 窗口按「关闭序列长度」给足余量：新增关闭期门禁（如视图借用裁决）会让
        // 同一函数的标记整体后移，沿用窄窗口会把正确实现误判成顺序颠倒。
        const int remain = src.Length() - head;
        const AnsiString seg = src.GetSubString(head, remain < 8000 ? remain : 8000);
        const int p1 = seg.FindSubStringPosition(AnsiString(first));
        const int p2 = seg.FindSubStringPosition(AnsiString(second));

        return p1 >= 0 && p2 >= 0 && p1 < p2;
    }

    void TestShutdownOrderContract()
    {
        AnsiString src;

        if (!Check(ReadSource(OS_TEXT("src/Scene/module/TextureManager.cpp"), src),
                   "T1 源码契约：必须能读到 TextureManager 实现"))
            return;

        // 上传队列必须先于句柄表排空：关闭队列会给在途任务补发回调，
        // 回调要落在**仍然存活**的壳体上。顺序反过来就是关机 UAF。
        //
        // R1-a 起入口改为可失败的 `CloseUploadQueueForShutdown()`（内部才 delete），
        // 因此契约针指向该调用：它仍是"队列先于句柄表"的唯一顺序点。
        Check(OrderAfter(src, "void TextureManager::Release()",
                         "CloseUploadQueueForShutdown()",
                         "texture_asset_table.ReleaseAll();"),
              "T1 关机顺序：必须先关闭上传队列，再释放纹理句柄表");

        // 关闭结论必须被检查：未证明静默时不得继续销毁纹理。
        Check(src.FindSubStringPosition(AnsiString(
                  "CloseUploadQueueForShutdown() == GpuUploadQueue::CloseResult::BlockedNotProven")) >= 0,
              "R1-a 关闭准入：Release 必须检查上传队列关闭结论，未证明时中止纹理销毁");
    }

    // ── T2（rh4-texture-owner）：生产入口句柄化 ───────────────────────────
    //
    // 为什么这里用「源码契约」而不是编译期断言：T2 的交付物**就是签名本身**。若用例
    // 直接 `TextureHandle h = manager.CreateTextureAsset(...)`，旧实现下整个可执行文件
    // 编译不过，红态会连带吞掉同批其它用例的证据。因此本用例先在旧实现上**确定地
    // 运行失败**，实现转绿；实现提交里再补 `static_assert` 把签名永久钉死。
    void TestProductionEntryHandleContract()
    {
        AnsiString src;

        if (!Check(ReadSource(OS_TEXT("inc/hgl/scene/module/TextureManager.h"), src),
                   "T2 源码契约：必须能读到 TextureManager 头文件"))
            return;

        // 6 个生产入口（`ResolveTextureAsset` 本来就是句柄入参，不在改造名单里）
        Check(src.Contains("TextureHandle CreateTextureAsset"),
              "T2 契约：CreateTextureAsset 必须返回 TextureHandle");
        Check(src.Contains("TextureHandle WrapTextureAsset"),
              "T2 契约：WrapTextureAsset 必须返回 TextureHandle");
        Check(src.Contains("TextureHandle GetOrCreateRenderTargetAsset"),
              "T2 契约：GetOrCreateRenderTargetAsset 必须返回 TextureHandle");
        Check(src.Contains("TextureHandle GetOrCreateTextureArrayAsset"),
              "T2 契约：GetOrCreateTextureArrayAsset 必须返回 TextureHandle");
        Check(src.Contains("TextureHandle FindRenderTargetAsset"),
              "T2 契约：FindRenderTargetAsset 必须返回 TextureHandle");

        // 裸指针返回入口必须彻底消失（不留兼容重载，避免双轨解析）
        Check(!src.Contains("TextureAsset *CreateTextureAsset"),
              "T2 契约：不得残留返回裸指针的 CreateTextureAsset");
        Check(!src.Contains("TextureAsset *WrapTextureAsset"),
              "T2 契约：不得残留返回裸指针的 WrapTextureAsset");
        Check(!src.Contains("TextureAsset *GetOrCreateRenderTargetAsset"),
              "T2 契约：不得残留返回裸指针的 GetOrCreateRenderTargetAsset");
        Check(!src.Contains("TextureAsset *GetOrCreateTextureArrayAsset"),
              "T2 契约：不得残留返回裸指针的 GetOrCreateTextureArrayAsset");
        Check(!src.Contains("TextureAsset *FindRenderTargetAsset"),
              "T2 契约：不得残留返回裸指针的 FindRenderTargetAsset");

        // 拥有容器不得再外露：只给只读句柄视图 + 计数
        Check(!src.Contains("GetTextureAssets"),
              "T2 契约：必须移除暴露拥有容器的 GetTextureAssets");
        Check(src.Contains("GetTextureAssetHandles"),
              "T2 契约：必须提供只读句柄视图 GetTextureAssetHandles");
        Check(src.Contains("GetTextureAssetCount"),
              "T2 契约：必须提供 GetTextureAssetCount 供诊断/记账");
    }

    void TestAssetTableHandleContract()
    {
        AnsiString src;

        if (!Check(ReadSource(OS_TEXT("inc/hgl/scene/module/TextureAssetTable.h"), src),
                   "T2 源码契约：必须能读到 TextureAssetTable 头文件"))
            return;

        // 表侧工厂同样以句柄交付：装配期需要指针时只能经 ResolveAsset 取临时借用，
        // 否则「注册即拿到裸指针」会把所有权边界重新打穿。
        Check(src.Contains("TextureHandle CreateFromFilename"),
              "T2 契约：CreateFromFilename 必须返回 TextureHandle");
        Check(src.Contains("TextureHandle GetOrCreateTextureArray"),
              "T2 契约：GetOrCreateTextureArray 必须返回 TextureHandle");
        Check(src.Contains("TextureHandle GetOrCreateRenderTarget"),
              "T2 契约：GetOrCreateRenderTarget 必须返回 TextureHandle");
        Check(src.Contains("TextureHandle FindRenderTarget"),
              "T2 契约：FindRenderTarget 必须返回 TextureHandle");
        Check(src.Contains("TextureHandle WrapTexture"),
              "T2 契约：WrapTexture 必须返回 TextureHandle");
        Check(src.Contains("SnapshotHandles"),
              "T2 契约：表侧必须提供 SnapshotHandles 只读句柄视图");
    }

    // ── T2 行为用例：入口交付 + 只读视图自洽 ──────────────────────────────
    //
    // 签名对了还不够：必须验证「失败交付无效句柄且不留半登记」「命中返回同一句柄」
    // 「快照与容器严格同序」「ReleaseAll 后旧句柄确定失效」四条语义，
    // 否则调用方在关机/换代时仍会拿到能解析出旧对象的身份。
    void TestTableHandoffBehavior()
    {
        TextureAssetTable table(nullptr);

        // 1) 失败路径：无效句柄，且表内不得留下半登记。
        Check(!table.CreateFromFilename(OS_TEXT(""), false).IsValid(),
              "T2 空文件名必须返回无效句柄");
        Check(!table.GetOrCreateRenderTarget(OS_TEXT(""), OS_TEXT("color")).IsValid(),
              "T2 空 RenderTarget 名必须返回无效句柄");
        Check(!table.WrapTexture(nullptr).IsValid(), "T2 空纹理必须返回无效句柄");
        Check(0 == table.GetAssetCount(), "T2 失败的入口不得在表内留下半登记");

        // 2) 命中已有资产：返回登记时的同一句柄，而不是再来一枚。
        const TextureHandle first = table.GetOrCreateRenderTarget(OS_TEXT("T2Rt"), OS_TEXT("color"));
        TextureAsset *asset = first.IsValid() ? table.ResolveAsset(first) : nullptr;

        if (!Check(nullptr != asset, "T2 用例前提：登记成功且句柄可解析"))
            return;

        const TextureHandle again = table.GetOrCreateRenderTarget(OS_TEXT("T2Rt"), OS_TEXT("color"));
        Check(first == again, "T2 命中已有资产必须返回同一句柄");
        Check(1 == table.GetAssetCount(), "T2 命中已有资产不得重复登记");
        Check(first == table.FindRenderTarget(OS_TEXT("T2Rt"), OS_TEXT("color")),
              "T2 FindRenderTarget 必须返回同一句柄");
        Check(!table.FindRenderTarget(OS_TEXT("T2Rt"), OS_TEXT("depth")).IsValid(),
              "T2 未登记的附件必须返回无效句柄");

        // 3) 快照：条数与计数一致，且与 assets 严格同序（诊断按下标配对）。
        ValueArray<TextureHandle> snapshot;
        bool ordered = true;

        Check(table.SnapshotHandles(snapshot) == table.GetAssetCount(),
              "T2 句柄快照条数必须等于在表数量");

        for (int i = 0; i < snapshot.GetCount(); ++i)
        {
            if (table.ResolveAsset(snapshot[i]) != table.GetAssets()[i])
                ordered = false;
        }

        Check(1 == snapshot.GetCount() && ordered, "T2 快照必须与 assets 严格同序同长");

        // 4) 收尾：身份全部失效，快照为空。
        table.ReleaseAll();

        Check(0 == table.SnapshotHandles(snapshot), "T2 ReleaseAll 后句柄快照必须为空");
        Check(nullptr == table.ResolveAsset(first), "T2 ReleaseAll 后旧句柄必须解析失败");
        Check(0 == table.GetAssetCount(), "T2 ReleaseAll 后在表数量必须归零");
    }

    // ── T3c 行为用例：异步读盘请求索引（request_id → 句柄） ────────────────
    //
    // 判据：反查必须 O(1) 命中同一句柄；换请求号后旧号立即失效；完成/失败使索引陈旧时
    // 反查与计数都必须判假（不能凭陈旧条目把已完成的资产当成「在途」）。
    void TestAsyncRequestIndexBehavior()
    {
        // 用管理器（而非裸表）：既覆盖表侧索引，也覆盖管理器转发层；
        // `nullptr` 设备下登记/解析都成立（同 T2 的 manager 用例）。
        TextureManager manager(nullptr);

        const TextureHandle handle =
            manager.CreateTextureAsset(OS_TEXT("t3c-index.Tex2D"), false);

        if (!Check(handle.IsValid() && nullptr != manager.ResolveTextureAsset(handle),
                   "T3c 用例前提：登记成功且句柄可解析"))
        {
            manager.Release();
            return;
        }

        Check(!manager.FindTextureAssetByRequest(0).IsValid(), "T3c 请求号 0 必须反查失败");
        Check(!manager.MarkTextureAssetAsyncRequested(TextureHandle(), 7),
              "T3c 无效句柄标记必须失败");

        // 1) 登记后可按请求号反查；在途计数为 1。
        Check(manager.MarkTextureAssetAsyncRequested(handle, 42), "T3c 标记在途必须成功");
        Check(manager.FindTextureAssetByRequest(42) == handle, "T3c 必须按请求号反查到同一句柄");
        Check(1 == manager.GetTextureAssetAsyncRequestCount(), "T3c 在途计数必须为 1");

        // 2) 同一句柄换请求号：旧号必须立刻失效（否则一次读盘会被两处认领）。
        Check(manager.MarkTextureAssetAsyncRequested(handle, 43), "T3c 换请求号必须成功");
        Check(!manager.FindTextureAssetByRequest(42).IsValid(), "T3c 旧请求号必须立即失效");
        Check(manager.FindTextureAssetByRequest(43) == handle, "T3c 新请求号必须可反查");
        Check(1 == manager.GetTextureAssetAsyncRequestCount(), "T3c 换号后在途数仍为 1");

        // 3) 撤销在途标记（取消语义）：状态回到 MetaOnly，索引同时摘除。
        Check(manager.ClearTextureAssetAsyncRequest(handle), "T3c 撤销在途标记必须成功");
        Check(!manager.FindTextureAssetByRequest(43).IsValid(), "T3c 撤销后必须反查失败");
        Check(0 == manager.GetTextureAssetAsyncRequestCount(), "T3c 撤销后在途数必须归零");
        Check(manager.ResolveTextureAsset(handle)->GetPayloadState() == hgl::PayloadState::MetaOnly,
              "T3c 撤销后必须退回 MetaOnly");

        // 4) 失败是终态：资产自己置 LoadFailed（上传任务持有壳体，表不介入），
        //    索引条目变陈旧 ⇒ 反查与计数都必须判假。
        Check(manager.MarkTextureAssetAsyncRequested(handle, 44), "T3c 重新在途必须成功");
        manager.ResolveTextureAsset(handle)->FailAsyncLoad("T3c 用例构造的失败");
        Check(!manager.FindTextureAssetByRequest(44).IsValid(), "T3c 失败后陈旧索引不得命中");
        Check(0 == manager.GetTextureAssetAsyncRequestCount(), "T3c 失败后不得再计入在途");

        // 5) 整表释放：索引随身份一起作废。
        Check(manager.MarkTextureAssetAsyncRequested(handle, 45), "T3c 释放前重新在途必须成功");
        manager.Release();
        Check(0 == manager.GetTextureAssetAsyncRequestCount(), "T3c ReleaseAll 后索引必须清空");
        Check(!manager.FindTextureAssetByRequest(45).IsValid(), "T3c ReleaseAll 后必须反查失败");
    }

    // ── T4 行为用例：GPU 上传任务索引（task_id → 句柄，取走即注销） ──────────
    //
    // 判据：回调只按 task_id 回表取句柄，因此索引必须「写一次、取一次」；
    // 取不到（未登记 / 已取走 / ReleaseAll 清空）就是「壳体已不可达」，
    // 回调据此销毁上传结果而不是触碰旧对象。
    void TestUploadTaskIndexBehavior()
    {
        TextureManager manager(nullptr);

        const TextureHandle handle =
            manager.CreateTextureAsset(OS_TEXT("t4-upload.Tex2D"), false);

        if (!Check(handle.IsValid(), "T4 用例前提：登记成功且句柄有效"))
        {
            manager.Release();
            return;
        }

        Check(!manager.RegisterTextureUploadTask(0, handle), "T4 task_id 0 必须拒绝登记");
        Check(!manager.RegisterTextureUploadTask(1001, TextureHandle()),
              "T4 无效句柄必须拒绝登记");

        Check(manager.RegisterTextureUploadTask(1001, handle), "T4 登记上传任务必须成功");
        Check(manager.TakeTextureUploadHandle(1001) == handle,
              "T4 必须按 task_id 取回登记时的句柄");

        // 取走即注销：第二个回调（理论上不存在）不得再命中。
        Check(!manager.TakeTextureUploadHandle(1001).IsValid(),
              "T4 取走后同一 task_id 必须失效");
        Check(!manager.TakeTextureUploadHandle(2002).IsValid(),
              "T4 未登记的 task_id 必须返回无效句柄");

        // ReleaseAll 清空索引 ⇒ 关机时在途任务回调取不到句柄（转丢弃上传结果）。
        Check(manager.RegisterTextureUploadTask(1003, handle), "T4 释放前登记必须成功");
        manager.Release();
        Check(!manager.TakeTextureUploadHandle(1003).IsValid(),
              "T4 ReleaseAll 后索引必须清空");
    }

    // ── T4 收口：取消/丢弃必须是**可观测的终态** ────────────────────────────
    //
    // 缺陷：`CancelUpload` 把就绪任务置 Cancelled 后，`Update()` 直接
    // `Unregister+delete`，**不发 on_complete**；在飞任务被置 Discarded 完成后
    // 也只 `PushCompleted` 不通知。上层资产因此永久停在 Loading，上传索引
    // （task_id → 句柄）永远无人取走，目标纹理无人回收。
    // 契约：任何终态（Completed/Cancelled/Discarded）都恰好通知一次，
    // 与 FailTask / 析构补发路径同一口径。

    struct UploadTerminalRecorder
    {
        int             calls     = 0;
        UploadTaskState last_state = UploadTaskState::Queued;
        uint64_t        last_id    = 0;
    };

    void RecordUploadTerminal(GpuUploadTask *task, void *user_data)
    {
        auto *rec = static_cast<UploadTerminalRecorder *>(user_data);

        if (!rec || !task)
            return;

        ++rec->calls;
        rec->last_state = task->state;
        rec->last_id    = task->task_id;
    }

    void TestCancelledQueuedUploadNotifies()
    {
        // 无设备即可构造：Normal 任务只入就绪队列，不触发任何 Vulkan 派发。
        GpuUploadQueue queue(nullptr);
        UploadTerminalRecorder rec;

        GpuUploadTask *task = new GpuUploadTask();   // 所有权随 Enqueue 移交队列
        task->priority    = UploadPriority::Normal;
        task->on_complete = RecordUploadTerminal;
        task->user_data   = &rec;

        const uint64_t id = queue.Enqueue(task);

        if (!Check(id != 0, "T4 取消用例前提：入队必须成功"))
            return;

        Check(queue.CancelUpload(id), "T4 就绪任务必须可撤销");
        Check(queue.GetTaskState(id) == UploadTaskState::Cancelled,
              "T4 撤销后就绪任务必须处于 Cancelled");

        queue.Update();

        Check(rec.calls == 1, "T4 就绪任务被取消后 Update 必须补发一次终态回调");
        Check(rec.last_state == UploadTaskState::Cancelled,
              "T4 取消终态回调必须携带 Cancelled 状态");
        Check(rec.last_id == id, "T4 终态回调必须落在被取消的任务上");
        Check(nullptr == queue.FindTask(id), "T4 取消回收后任务对象不得再可查");

        // 终态只发一次：再轮询不得重复通知。
        queue.Update();
        Check(rec.calls == 1, "T4 取消终态回调不得重复派发");
    }

    void TestDiscardedUploadNotifies()
    {
        // 在飞任务被撤销后走 Discarded 终态。完整链路现在可以**执行**：
        // 队列在无设备时把「在飞 + 队列完成」判为完成，进入 Discarded 分支。
        GpuUploadQueue queue(nullptr);
        UploadTerminalRecorder rec;

        GpuUploadTask *task = new GpuUploadTask();   // 所有权随 Enqueue 移交队列
        task->priority    = UploadPriority::Normal;
        task->on_complete = RecordUploadTerminal;
        task->user_data   = &rec;

        const uint64_t id = queue.Enqueue(task);

        if (!Check(id != 0, "T4 丢弃用例前提：入队必须成功"))
            return;

        if (!Check(queue.MarkTaskInFlightForTesting(id),
                   "T4 丢弃用例前提：任务必须能被置为在飞"))
            return;

        Check(queue.GetTaskState(id) == UploadTaskState::InFlight,
              "T4 丢弃用例前提：任务处于 InFlight");
        Check(queue.CancelUpload(id), "T4 在飞任务必须可撤销");
        Check(queue.GetTaskState(id) == UploadTaskState::Discarded,
              "T4 在飞任务撤销后必须处于 Discarded");

        queue.Update();

        Check(rec.calls == 1, "T4 在飞任务被撤销后 Update 必须补发一次终态回调");
        Check(rec.last_state == UploadTaskState::Discarded,
              "T4 终态回调必须携带 Discarded 状态");
        Check(rec.last_id == id, "T4 终态回调必须落在被撤销的任务上");

        queue.Update();
        Check(rec.calls == 1, "T4 丢弃终态回调不得重复派发");

        ValueArray<GpuUploadTask *> completed;
        queue.ExtractCompletedTasks(completed);
        Check(completed.GetCount() == 1 && completed[0]->task_id == id,
              "T4 撤销任务必须先发回调、再进完成表");
        delete completed[0];
        Check(queue.GetTaskState(id) == UploadTaskState::Cancelled,
              "T4 撤销终态查询不因成功历史而变成 Completed");
    }

    // ── C01 缺陷用例：就绪任务取消出队时序与持锁回调并发互斥检测 ───────────────
    //
    // 缺陷 1：队首 Cancelled 任务在 `Update()` 处理时，先调用 `on_complete`，
    //        后执行 `task_scheduler.Unregister(task)`、`delete task`、`PopQueued`。
    //        若回调中重入 `Update()`，由于任务仍在队首，内层会二次派发回调并 delete，
    //        导致重复回调与 Double-Free 崩溃。
    //
    // 缺陷 2：`Update()` 全程持有 `mutex_` 派发 `on_complete` 回调。
    //        回调执行期间外部线程尝试操作队列（如 Enqueue/Update）被互斥锁完全阻塞，
    //        若回调等待外部线程则直接发生死锁。

    struct ReentrantCancelProbe
    {
        GpuUploadQueue *queue = nullptr;
        uint64_t        task_id = 0;
        int             calls = 0;
        bool            task_still_found_in_callback = false;
        bool            task_still_in_flight_or_queued = false;
    };

    void ProbeCancelledReentrancy(GpuUploadTask *task, void *user_data)
    {
        auto *probe = static_cast<ReentrantCancelProbe *>(user_data);
        if (!probe || !task)
            return;

        ++probe->calls;

        if (probe->queue)
        {
            if (probe->queue->FindTask(probe->task_id) != nullptr)
                probe->task_still_found_in_callback = true;

            const UploadTaskState state = probe->queue->GetTaskState(probe->task_id);
            if (state == UploadTaskState::Queued)
                probe->task_still_in_flight_or_queued = true;
        }
    }

    void TestCancelledQueuedUploadReentrancyContract()
    {
        GpuUploadQueue queue(nullptr);
        ReentrantCancelProbe probe;
        probe.queue = &queue;

        GpuUploadTask *task = new GpuUploadTask();
        task->priority = UploadPriority::Normal;
        task->on_complete = ProbeCancelledReentrancy;
        task->user_data = &probe;

        const uint64_t id = queue.Enqueue(task);
        if (!Check(id != 0, "C01 取消重入用例前提：入队必须成功"))
            return;

        probe.task_id = id;
        Check(queue.CancelUpload(id), "C01 取消重入用例前提：就绪任务必须可撤销");

        queue.Update();

        Check(probe.calls == 1, "C01 取消终态必须回调一次");
        Check(!probe.task_still_found_in_callback,
              "C01 出队契约：终态回调执行期间任务必须已从就绪表注销（当前代码在回调后注销，重入会导致 Double-Free）");
        Check(!probe.task_still_in_flight_or_queued,
              "C01 状态契约：终态回调执行期间任务不得仍作为就绪任务留在队列中");

        AnsiString src;
        if (!Check(ReadSource(OS_TEXT("src/Scene/module/GpuUploadQueue.cpp"), src),
                   "C01 源码契约：必须能读到 GpuUploadQueue 实现"))
            return;

        Check(OrderAfter(src, "task->state == UploadTaskState::Cancelled",
                         "task_scheduler.PopQueued",
                         "task->on_complete"),
              "C01 源码契约：Cancelled 任务处理必须先弹出/注销再调用 on_complete");
    }

    struct CallbackConcurrencyTracker
    {
        GpuUploadQueue *queue = nullptr;
        hgl::Semaphore enter_callback_sem{1};
        hgl::Semaphore enqueued_sem{1};
        atom_bool in_callback{false};
        atom_bool enqueued_during_callback{false};
        atom_bool worker_done{false};
    };

    class ConcurrentEnqueueWorker : public Thread
    {
        CallbackConcurrencyTracker *tracker_;

    public:
        ConcurrentEnqueueWorker(CallbackConcurrencyTracker *tracker)
            : tracker_(tracker)
        {}

        bool Execute() override
        {
            if (!tracker_->enter_callback_sem.Acquire(2.0))
                return false;

            GpuUploadTask *task = new GpuUploadTask();
            task->priority = UploadPriority::Low;
            const uint64_t id = tracker_->queue->Enqueue(task);

            if (id != 0 && tracker_->in_callback.load())
            {
                tracker_->enqueued_during_callback.store(true);
            }

            tracker_->enqueued_sem.Post();
            tracker_->worker_done.store(true);
            return false;
        }
    };

    void ConcurrencyCallback(GpuUploadTask *task, void *user_data)
    {
        auto *tracker = static_cast<CallbackConcurrencyTracker *>(user_data);
        if (!tracker)
            return;

        tracker->in_callback.store(true);
        tracker->enter_callback_sem.Post();

        // 限时等待工作线程完成入队（0.05 秒 = 50ms）。
        // 若回调在锁外执行，工作线程可立即完成入队；若在锁内执行，工作线程将被互斥锁阻塞超时。
        tracker->enqueued_sem.Acquire(0.05);

        tracker->in_callback.store(false);
    }

    void TestCallbackLockBoundaryAndConcurrency()
    {
        GpuUploadQueue queue(nullptr);
        CallbackConcurrencyTracker tracker;
        tracker.queue = &queue;

        ConcurrentEnqueueWorker worker(&tracker);
        worker.Start();

        GpuUploadTask *task = new GpuUploadTask();
        task->priority = UploadPriority::Normal;
        task->on_complete = ConcurrencyCallback;
        task->user_data = &tracker;

        const uint64_t id = queue.Enqueue(task);
        if (!Check(id != 0, "C01 并发锁边界用例前提：入队必须成功"))
        {
            tracker.enter_callback_sem.Post();
            worker.Join();
            return;
        }

        Check(queue.CancelUpload(id), "C01 并发锁边界用例前提：就绪任务必须可撤销");

        queue.Update();

        Check(tracker.enqueued_during_callback.load(),
              "C01 锁边界契约：on_complete 终态回调执行期间不得持有内部互斥锁（外部线程必须能并发 Enqueue）");

        worker.Join();
    }

    void TestFailureNotificationRunsWithoutQueueLock()
    {
        // Update 派发失败：没有设备时 Normal 纹理任务进入失败终态。回调中工作线程
        // 必须能并发 Enqueue；若 Update 持锁回调，工作线程会被 mutex_ 挡住而超时。
        {
            GpuUploadQueue queue(nullptr);
            CallbackConcurrencyTracker tracker;
            tracker.queue = &queue;
            ConcurrentEnqueueWorker worker(&tracker);
            worker.Start();

            GpuUploadTask *task = new GpuUploadTask();
            task->priority = UploadPriority::Normal;
            task->on_complete = ConcurrencyCallback;
            task->user_data = &tracker;
            const uint64_t id = queue.Enqueue(task);
            if (Check(id != 0, "Q2 Update 失败回调前提：入队成功"))
            {
                queue.Update();
                Check(tracker.enqueued_during_callback.load(),
                      "Q2 Update 失败终态回调不得持队列锁（并发线程可入队）");
                Check(nullptr == queue.FindTask(id),
                      "Q2 失败回调前任务必须已从任务表摘除");
                Check(queue.GetTaskState(id) == UploadTaskState::Cancelled,
                      "Q2 失败终态查询返回 Cancelled");
            }
            worker.Join();
            queue.Close();
        }

        // WaitTask 同步派发失败：同一边界，回调不得持锁。
        {
            GpuUploadQueue queue(nullptr);
            CallbackConcurrencyTracker tracker;
            tracker.queue = &queue;
            ConcurrentEnqueueWorker worker(&tracker);
            worker.Start();

            GpuUploadTask *task = new GpuUploadTask();
            task->priority = UploadPriority::Normal;
            task->on_complete = ConcurrencyCallback;
            task->user_data = &tracker;
            const uint64_t id = queue.Enqueue(task);
            if (Check(id != 0, "Q2 WaitTask 失败回调前提：入队成功"))
            {
                queue.WaitTask(id);
                Check(tracker.enqueued_during_callback.load(),
                      "Q2 WaitTask 派发失败回调不得持队列锁");
                Check(nullptr == queue.FindTask(id),
                      "Q2 WaitTask 失败后任务不得再可查");
            }
            worker.Join();
            queue.Close();
        }

        // Immediate 入队同步派发失败：Enqueue 在锁外通知后返回任务 ID。
        {
            GpuUploadQueue queue(nullptr);
            CallbackConcurrencyTracker tracker;
            tracker.queue = &queue;
            ConcurrentEnqueueWorker worker(&tracker);
            worker.Start();

            GpuUploadTask *task = new GpuUploadTask();
            task->priority = UploadPriority::Immediate;
            task->on_complete = ConcurrencyCallback;
            task->user_data = &tracker;
            const uint64_t id = queue.Enqueue(task);
            Check(id != 0 && tracker.enqueued_during_callback.load(),
                  "Q2 Immediate 派发失败回调不得持队列锁");
            Check(queue.GetTaskState(id) == UploadTaskState::Cancelled,
                  "Q2 Immediate 失败终态可从历史查询");
            worker.Join();
            queue.Close();
        }
    }

    struct CloseCallbackProbe
    {
        GpuUploadQueue *queue = nullptr;
        uint64_t id = 0;
        int calls = 0;
        bool still_found = false;
        bool rejected_reentry = false;
        int rejected_calls = 0;
    };

    void OnRejectedDuringClose(GpuUploadTask *task, void *user)
    {
        auto *p = static_cast<CloseCallbackProbe *>(user);
        if (p && task)
            ++p->rejected_calls;
    }

    void OnCloseQueued(GpuUploadTask *task, void *user)
    {
        auto *p = static_cast<CloseCallbackProbe *>(user);
        if (!p || !task || !p->queue)
            return;
        ++p->calls;
        p->still_found = p->queue->FindTask(p->id) != nullptr;
        GpuUploadTask *again = new GpuUploadTask();
        again->priority = UploadPriority::Low;
        again->on_complete = OnRejectedDuringClose;
        again->user_data = p;
        p->rejected_reentry = (p->queue->Enqueue(again) == 0);
    }

    void TestCloseQueuedCallbackRunsAfterRemoval()
    {
        GpuUploadQueue queue(nullptr);
        CloseCallbackProbe probe;
        probe.queue = &queue;

        GpuUploadTask *task = new GpuUploadTask();
        task->priority = UploadPriority::Normal;
        task->on_complete = OnCloseQueued;
        task->user_data = &probe;
        const uint64_t id = queue.Enqueue(task);
        probe.id = id;
        if (!Check(id != 0, "Q2 Close 回调前提：入队成功"))
            return;

        Check(queue.Close() == GpuUploadQueue::CloseResult::Closed,
              "Q2 空设备队列正常关闭");
        Check(probe.calls == 1, "Q2 就绪任务在 Close 时恰好通知一次");
        Check(!probe.still_found, "Q2 Close 回调前任务已从任务表摘除");
        Check(probe.rejected_reentry && probe.rejected_calls == 1,
              "Q2 Close 回调中的新入队明确拒绝且只通知一次");
    }

    void TestQuiesceExtractCompletedLifecycleContract()
    {
        // 1. 源码契约：Quiesce 结算在飞任务必须将其移出在飞队列并压入完成表
        AnsiString queue_cpp;
        if (Check(ReadSource(OS_TEXT("src/Scene/module/GpuUploadQueue.cpp"), queue_cpp),
                  "C01 Quiesce 源码契约：必须能读到 GpuUploadQueue.cpp"))
        {
            const int quiesce_pos = queue_cpp.FindSubStringPosition(AnsiString("GpuUploadQueue::QuiesceOwner"));
            Check(quiesce_pos >= 0, "C01 Quiesce 源码契约：必须存在 QuiesceOwner");
            if (quiesce_pos >= 0)
            {
                const AnsiString quiesce_body = queue_cpp.GetSubString(quiesce_pos, 4000);
                Check(quiesce_body.FindSubStringPosition(AnsiString("task_scheduler.PushCompleted")) >= 0,
                      "C01 Quiesce 源码契约：QuiesceOwner 结算在飞任务必须将其送入完成表 PushCompleted");
                Check(quiesce_body.FindSubStringPosition(AnsiString("task_scheduler.RemoveInFlight")) >= 0 ||
                      quiesce_body.FindSubStringPosition(AnsiString("task_scheduler.RemoveFromInFlight")) >= 0,
                      "C01 Quiesce 源码契约：QuiesceOwner 结算在飞任务必须将其从在飞表摘除");
            }
        }

        // 2. 可执行纯 CPU 契约：在飞任务经 Quiesce 结算后必须移出在飞表并能被 ExtractCompletedTasks 提取
        GpuUploadQueue queue(nullptr);
        queue.MarkDeviceIdleForTesting(true);

        GpuUploadTask *task = new GpuUploadTask();
        task->priority = UploadPriority::Normal;

        const uint64_t id = queue.Enqueue(task);
        if (!Check(id != 0, "C01 Quiesce 提取用例前提：入队必须成功"))
            return;

        Check(queue.MarkTaskInFlightForTesting(id), "C01 Quiesce 提取用例前提：必须能置为在飞");
        Check(queue.GetTaskState(id) == UploadTaskState::InFlight, "C01 Quiesce 提取用例前提：状态必须是在飞");

        const auto outcome = queue.Quiesce();
        Check(outcome == GpuUploadQueue::QuiesceOutcome::Quiesced, "C01 Quiesce 执行结果必须为 Quiesced");

        ValueArray<GpuUploadTask *> extracted;
        queue.ExtractCompletedTasks(extracted);

        Check(extracted.GetCount() == 1,
              "C01 Quiesce 提取契约：经 Quiesce 结算的在飞任务必须进入完成表并能被 ExtractCompletedTasks 提取");

        if (extracted.GetCount() > 0)
        {
            Check(extracted[0]->task_id == id, "C01 Quiesce 提取契约：提取的任务 ID 必须匹配");
            Check(extracted[0]->state == UploadTaskState::Cancelled, "C01 Quiesce 提取契约：提取的任务状态必须为 Cancelled");
            delete extracted[0];
        }

        Check(queue.GetTaskState(id) == UploadTaskState::Cancelled,
              "C01 Quiesce 状态契约：提取后查询任务状态必须为 Cancelled（不得误报为 Completed）");
    }

    void TestUploadQueueCloseAdmission()
    {
        // R1-a：关闭是**可失败操作**。静默未证明时不得释放命令缓冲/传输环/在飞任务
        // 与 staging，必须返回 BlockedNotProven 并保持未关闭；取得证明后才真正关闭。
        GpuUploadQueue queue(nullptr);
        queue.MarkDeviceIdleForTesting(false);

        GpuUploadTask *task = new GpuUploadTask();
        task->priority = UploadPriority::Normal;

        const uint64_t id = queue.Enqueue(task);
        if (!Check(id != 0, "R1-a 前提：入队必须成功"))
            return;

        if (!Check(queue.MarkTaskInFlightForTesting(id), "R1-a 前提：必须能置为在飞"))
            return;

        Check(queue.Close() == GpuUploadQueue::CloseResult::BlockedNotProven,
              "R1-a 静默未证明：Close 必须返回 BlockedNotProven，不得假装关闭成功");
        Check(!queue.IsClosed(),
              "R1-a 静默未证明：队列必须保持未关闭（设备侧对象与在飞任务不得释放）");
        Check(queue.GetRetainedNotProvenCount() == 1,
              "R1-a 静默未证明：必须计入被拒绝的关闭");

        Check(queue.Close() == GpuUploadQueue::CloseResult::BlockedNotProven,
              "R1-a 重复关闭：证据仍不足时必须继续拒绝");
        Check(queue.GetRetainedNotProvenCount() == 2,
              "R1-a 重复关闭：拒绝次数必须累加");

        queue.MarkDeviceIdleForTesting(true);

        Check(queue.Close() == GpuUploadQueue::CloseResult::Closed,
              "R1-a 取得证明：Close 必须成功关闭");
        Check(queue.IsClosed(), "R1-a 取得证明：关闭后 IsClosed 必须为真");
        Check(queue.Close() == GpuUploadQueue::CloseResult::AlreadyClosed,
              "R1-a 幂等：重复关闭必须返回 AlreadyClosed");
    }

    void TestWaitTaskLockBoundaryContract()
    {
        AnsiString queue_cpp;
        if (!Check(ReadSource(OS_TEXT("src/Scene/module/GpuUploadQueue.cpp"), queue_cpp),
                   "C01 WaitTask 源码契约：必须能读到 GpuUploadQueue.cpp"))
            return;

        const int wait_pos = queue_cpp.FindSubStringPosition(AnsiString("void GpuUploadQueue::WaitTask(uint64_t task_id)"));
        if (!Check(wait_pos >= 0, "C01 WaitTask 源码契约：必须存在 WaitTask 函数实现"))
            return;

        const int next_func = queue_cpp.FindSubStringPosition(AnsiString("GpuUploadQueue::DispatchOutcome GpuUploadQueue::DispatchTask"));
        const int wait_len = (next_func > wait_pos) ? (next_func - wait_pos) : 4000;
        const AnsiString wait_body = queue_cpp.GetSubString(wait_pos, wait_len);

        const int inflight_pos = wait_body.FindSubStringPosition(AnsiString("if (task->state == UploadTaskState::InFlight)"));
        if (!Check(inflight_pos >= 0, "C01 WaitTask 源码契约：必须处理 InFlight 状态分支"))
            return;

        const AnsiString inflight_body = wait_body.GetSubString(inflight_pos, wait_body.Length() - inflight_pos);

        // 必须在操作非线程安全的 task_scheduler / SettleTask 时加锁保护
        Check(inflight_body.FindSubStringPosition(AnsiString("MutexLock")) >= 0,
              "C01 WaitTask 锁边界契约：InFlight 结算与出在飞表分支必须持有内部互斥锁 MutexLock（防止与 Update/调度器并发读写容器崩溃）");

        // 验证出在飞表时必须已经有锁保护
        Check(OrderAfter(inflight_body, "if (task->state == UploadTaskState::InFlight)",
                         "MutexLock",
                         "task_scheduler.RemoveFromInFlight"),
              "C01 WaitTask 顺序契约：必须先获取 MutexLock 临界区再调用 task_scheduler.RemoveFromInFlight");
    }

    void TestUploadCallbackReclaimsTarget()
    {
        // 非 Completed 终态（取消/丢弃/失败）回到回调时，任务可能已带着建好的
        // 目标纹理。旧实现只 FailAsyncLoad 不销毁 ⇒ 真实 GPU 纹理泄漏。
        AnsiString src;

        if (!Check(ReadSource(OS_TEXT("src/ecs/systems/render/streaming/TextureStreamingSystem.cpp"), src),
                   "T4 源码契约：必须能读到 TextureStreamingSystem 实现"))
            return;

        Check(OrderAfter(src, "if (task->state != scene::UploadTaskState::Completed",
                         "TextureLifecycleAccess::DiscardUnpublished(*tm, task->target_texture)",
                         "asset->FailAsyncLoad"),
              "T4 非完成终态必须先销毁本趟上传的目标纹理，再置资产失败");

        // 读盘索引写入失败不得把资产标成在途：提交点必须检查返回值。
        Check(src.FindSubStringPosition(AnsiString("if (!tex_manager->MarkTextureAssetAsyncRequested")) >= 0,
              "T4 读盘提交点必须处理 MarkAsyncRequested 失败（否则资产永久停在 Loading）");
    }

    // ── T5 精灵纹理：句柄语义与失效 fail-closed（rh4-sprite-texture）────────
    void TestSpriteTextureHandleSemantics()
    {
        using namespace hgl::ecs;

        Sprite2DComponent sprite;

        Check(!sprite.HasTextureOverride(), "T5 新建精灵不得带纹理覆盖");
        Check(!sprite.GetTextureHandle().IsValid(), "T5 新建精灵句柄必须无效");

        const uint32_t gen0 = sprite.texture_generation;

        sprite.SetTextureURI(OS_TEXT("res/image/T5.Tex2D"));
        Check(sprite.HasTextureOverride(), "T5 设置 URI 后必须声明覆盖意图");
        Check(!sprite.GetTextureHandle().IsValid(), "T5 仅 URI 时句柄仍为无效（待 Sync 申请）");
        Check(sprite.texture_generation != gen0, "T5 换图必须递增代数");

        const uint32_t gen1 = sprite.texture_generation;

        // 换 URI：旧句柄必须清零（不能把上一张图的句柄当新图用）。
        sprite.SetTextureURI(OS_TEXT("res/image/T5b.Tex2D"));
        Check(!sprite.texture_generation == false, "T5 代数必须已递增");
        Check(sprite.texture_generation != gen1, "T5 再次换图必须继续递增");
        Check(!sprite.GetTextureHandle().IsValid(), "T5 换 URI 后旧句柄必须被清零");

        // 用无效句柄显式设置：等价于清除覆盖意图，且不得留下 URI。
        sprite.SetTextureHandle(hgl::TextureHandle());
        Check(sprite.GetTextureURI().IsEmpty(), "T5 设置句柄必须清掉 URI（单一意图来源）");

        const uint32_t gen2 = sprite.texture_generation;

        sprite.SetTextureHandle(hgl::TextureHandle());
        Check(sprite.texture_generation == gen2, "T5 重复设置同一（无效）句柄不得空转递增");

        sprite.ClearTextureOverride();
        Check(!sprite.HasTextureOverride(), "T5 清除后不得再有覆盖意图");

        // 失效句柄不得被当成有效覆盖：Sync 侧 fail-closed 的前提。
        const hgl::TextureHandle stale;
        sprite.SetTextureHandle(stale);
        Check(!sprite.HasTextureOverride(), "T5 失效句柄不算覆盖意图");

        // 源码契约：Sync 只经表解析句柄，失效即跳过下发。
        AnsiString src;

        if (!Check(ReadSource(OS_TEXT("src/ecs/support/hierarchy2d/Sprite2DSyncSystem.cpp"), src),
                   "T5 读取 Sprite2DSyncSystem 实现"))
            return;

        Check(OrderAfter(src, "ResolveTextureAsset(sprite->texture_handle)",
                         "if (asset)",
                         "SetTextureResource(\"base_color\", sprite->texture_handle"),
              "T5 必须先解析成功再下发句柄（失效时不写材质）");
        Check(src.FindSubStringPosition(AnsiString("纹理句柄已失效，跳过下发")) >= 0,
              "T5 失效句柄必须 fail-closed 并留诊断");
        Check(src.FindSubStringPosition(AnsiString("sprite->texture_handle = tex_manager->CreateTextureAsset")) >= 0,
              "T5 URI 路径只申请句柄，不直接解析裸纹理");
    }

    void TestMarkAsyncRequestedTransactional()
    {
        // 事务次序：先落索引、后动资产状态。旧实现先把资产标成 Loading 再写
        // 索引，索引失败仅 warning 仍返回 true ⇒ 回调永远反查不到句柄，
        // 资产永久停在 Loading。
        AnsiString src;

        if (!Check(ReadSource(OS_TEXT("src/Scene/module/TextureAssetTable.cpp"), src),
                   "T4 源码契约：必须能读到 TextureAssetTable 实现"))
            return;

        Check(OrderAfter(src, "bool TextureAssetTable::MarkAsyncRequested",
                         "async_requests.Add",
                         "asset->MarkAsyncRequested"),
              "T4 MarkAsyncRequested 必须先写入索引，再标记资产在途");

        // 行为面：失败入口不得改动资产状态（保持可重排）。
        TextureAssetTable table(nullptr);
        const TextureHandle handle = table.GetOrCreateRenderTarget(OS_TEXT("T4Tx"), OS_TEXT("color"));
        TextureAsset *asset = handle.IsValid() ? table.ResolveAsset(handle) : nullptr;

        if (!Check(nullptr != asset, "T4 事务用例前提：句柄可解析"))
            return;

        Check(!table.MarkAsyncRequested(handle, 0), "T4 请求号 0 必须拒绝");
        Check(!asset->IsAsyncRequested(), "T4 拒绝后资产不得被标成在途");
        Check(asset->GetPayloadState() == hgl::PayloadState::MetaOnly,
              "T4 拒绝后资产必须保持 MetaOnly");

        Check(table.MarkAsyncRequested(handle, 77), "T4 正常标记必须成功");
        Check(table.FindHandleByRequest(77) == handle, "T4 标记后必须可反查");

        // 换请求号：旧索引失效、新索引生效，资产请求号同步更新。
        Check(table.MarkAsyncRequested(handle, 78), "T4 换请求号必须成功");
        Check(!table.FindHandleByRequest(77).IsValid(), "T4 换号后旧请求必须失效");
        Check(table.FindHandleByRequest(78) == handle, "T4 换号后新请求必须可反查");
        Check(asset->GetAsyncRequestID() == 78, "T4 换号后资产请求号必须同步");
    }

    void TestManagerHandoffBehavior()
    {
        TextureManager manager(nullptr);
        const TextureHandle handle = manager.CreateTextureAsset(OS_TEXT("t2-manager.Tex2D"), false);
        TextureAsset *asset = manager.ResolveTextureAsset(handle);

        if (!Check(handle.IsValid() && nullptr != asset, "T2 管理器入口必须交付可解析的句柄"))
        {
            manager.Release();
            return;
        }

        ValueArray<TextureHandle> handles;

        Check(1 == manager.GetTextureAssetHandles(handles), "T2 句柄视图必须返回条数");
        Check(1 == handles.GetCount() && handles[0] == handle, "T2 句柄视图必须能取回登记时的句柄");
        Check(1 == manager.GetTextureAssetCount(), "T2 计数入口必须与在表数量一致");
        Check(handle == manager.CreateTextureAsset(OS_TEXT("t2-manager.Tex2D"), false),
              "T2 同名同参数必须命中同一句柄");
        Check(1 == manager.GetTextureAssetCount(), "T2 命中不得重复登记");

        manager.Release();

        Check(0 == manager.GetTextureAssetCount(), "T2 释放后在表数量必须归零");
        Check(0 == manager.GetTextureAssetHandles(handles), "T2 释放后句柄视图必须为空");
        Check(nullptr == manager.ResolveTextureAsset(handle), "T2 释放后旧句柄必须解析失败");
    }
    // ── T5（rh7-texture-retire）：逐资产凭据化退役 ─────────────────────────
    //
    // 缺陷：本表此前**只增不减** —— 唯一释放入口 `ReleaseAll()` 是整体关闭语义，
    // 「重载同 URI」既不替换旧句柄也不摘除旧条目，没有单资产退役的路。
    //
    // 与 T2 同理由，先用源码契约在旧实现上确定地运行失败（行为用例若直接调新
    // 签名，旧实现下整个可执行文件编译不过，红态会连带吞掉同批其它用例的证据）。
    void TestTextureRetireContract()
    {
        AnsiString table_h, table_cpp, manager_h;

        if (!Check(ReadSource(OS_TEXT("inc/hgl/scene/module/TextureAssetTable.h"), table_h),
                   "T5 源码契约：必须能读到 TextureAssetTable 头文件"))
            return;

        if (!Check(ReadSource(OS_TEXT("src/Scene/module/TextureAssetTable.cpp"), table_cpp),
                   "T5 源码契约：必须能读到 TextureAssetTable 实现"))
            return;

        if (!Check(ReadSource(OS_TEXT("inc/hgl/scene/module/TextureManager.h"), manager_h),
                   "T5 源码契约：必须能读到 TextureManager 头文件"))
            return;

        Check(table_h.FindSubStringPosition(AnsiString("DeferredRetirementQueue texture_retirement_;")) >= 0,
              "T5 表必须持有纹理退役队列");
        Check(table_h.FindSubStringPosition(AnsiString("ResourceRetirementRing<TextureAssetTag, TextureAsset> texture_retire_ring_;")) >= 0,
              "T5 表必须持有纹理退役环");
        Check(table_h.FindSubStringPosition(AnsiString("bool RetireTextureAsset(TextureHandle handle, const ::hgl::vulkan::GpuSubmissionToken &token,")) >= 0,
              "T5 必须暴露逐资产 GPU 在飞退役入口");
        Check(table_h.FindSubStringPosition(AnsiString("int PumpTextureRetirement(const ::hgl::vulkan::SubmissionCompletionOracle *oracle);")) >= 0,
              "T5 必须暴露退役泵入口");
        Check(table_h.FindSubStringPosition(AnsiString("texture_retire_ring_(slot_map, texture_retirement_, false)")) >= 0,
              "T5 环必须绑定本表槽表与队列，且按保守口径装配");

        Check(table_cpp.FindSubStringPosition(AnsiString("texture_retire_ring_.RetireDetailed(")) >= 0,
              "T5 退役必须经环受理");
        Check(table_cpp.FindSubStringPosition(AnsiString("texture_retire_ring_.PumpEnqueued(")) >= 0,
              "T5 泵必须用 PumpEnqueued 与 ReleaseAll 隔离");
        Check(table_cpp.FindSubStringPosition(AnsiString("texture_retire_ring_.Pump(")) < 0,
              "T5 泵不得走会吞 CPU 推迟载荷的 Pump");

        // 在途拒绝必须先于环受理：否则身份已失效而上传回调仍会回表。
        // c24e：判据收口到 `RetireAdmission`，两条退休路径共用。
        Check(OrderAfter(table_cpp, "bool TextureAssetTable::RetireAdmission",
                         "IsAsyncRequested()", "return true;")
           && OrderAfter(table_cpp, "bool TextureAssetTable::RetireTextureAsset",
                         "RetireAdmission(handle)", "RetireDetailed("),
              "T5 在途门禁必须先于环受理");
        // 索引摘除必须先于归还引用：Release 会抹掉在途标记与观察指针。
        Check(OrderAfter(table_cpp, "bool TextureAssetTable::RetireTextureAsset",
                         "EraseRequestOf(handle)", "asset->Release()"),
              "T5 回调索引摘除必须先于归还引用");

        Check(manager_h.FindSubStringPosition(AnsiString("bool RetireTextureAsset(TextureHandle handle, const ::hgl::vulkan::GpuSubmissionToken &token, const char *reason = nullptr);")) >= 0,
              "T5 管理器必须转发逐资产退役入口");
        Check(manager_h.FindSubStringPosition(AnsiString("int PumpTextureRetirement(const ::hgl::vulkan::SubmissionCompletionOracle *oracle);")) >= 0,
              "T5 管理器必须转发退役泵入口");
    }

    struct TextureRetireStubOracle : public SubmissionCompletionOracle
    {
        SubmissionCompletion verdict = SubmissionCompletion::Unknown;
        SubmissionCompletion Query(const GpuSubmissionToken &) const override { return verdict; }
    };

    GpuSubmissionToken MakeTextureRetireToken(const uint64 serial)
    {
        GpuSubmissionToken t;
        t.queue_instance    = 0x7E7Eu;
        t.device_generation = 3u;
        t.submit_serial     = serial;
        t.fence_index       = 1u;
        t.submitted         = 1u;
        return t;
    }

    void TestTextureRetireBehavior()
    {
        TextureAssetTable table(nullptr);

        const TextureHandle a = table.GetOrCreateRenderTarget(OS_TEXT("T5RetireA"), OS_TEXT("color"));
        const TextureHandle b = table.GetOrCreateRenderTarget(OS_TEXT("T5RetireB"), OS_TEXT("color"));

        if (!Check(a.IsValid() && b.IsValid() && nullptr != table.ResolveAsset(a),
                   "T5 用例前提：无设备也能登记两枚 RenderTarget 句柄"))
            return;

        // 1) 无效句柄 / 无凭据一律拒绝，且不改变任何状态。
        const TextureHandle absent;
        Check(!table.RetireTextureAsset(absent, MakeTextureRetireToken(1), "absent"),
              "T5 无效句柄必须拒绝退役");

        GpuSubmissionToken invalid;   // 全零 ⇒ IsValid()==false
        Check(!table.RetireTextureAsset(a, invalid, "no-token"), "T5 无有效凭据必须拒绝退役");
        Check(nullptr != table.ResolveAsset(a) && 2 == table.GetAssetCount(), "T5 拒绝后不得改变任何状态");
        Check(0u == table.PendingTextureRetirementCount(), "T5 拒绝不得留下退役记录");

        // 2) 在途拒绝：上传回调仍会按 request_id / task_id 回表取句柄。
        Check(table.MarkAsyncRequested(a, 0x5E5EULL), "T5 用例前提：标记在途");
        Check(!table.RetireTextureAsset(a, MakeTextureRetireToken(1), "in-flight"), "T5 在途资产必须拒绝退役");
        Check(0u == table.PendingTextureRetirementCount(), "T5 在途拒绝不得留下退役记录");
        Check(table.ClearAsyncRequest(a), "T5 用例前提：解除在途");

        // 3) 受理：身份立即失效、条目立即摘除、回调索引同步清空，但壳体不销毁。
        Check(table.RegisterUploadTask(0x77ULL, a), "T5 用例前提：登记一枚上传任务");
        Check(table.RetireTextureAsset(a, MakeTextureRetireToken(1), "gpu"), "T5 有凭据且无借用必须受理");
        Check(nullptr == table.ResolveAsset(a), "T5 受理后身份立即失效");
        Check(1 == table.GetAssetCount(), "T5 受理后条目必须从 assets 摘除");
        Check(!table.TakeUploadHandle(0x77ULL).IsValid(), "T5 受理后上传索引必须同步摘除");
        Check(1u == table.PendingTextureRetirementCount(), "T5 受理入队但不销毁");
        Check(0ull == table.GetTextureRetirementStats().total_released, "T5 未证明完成前不得释放");

        // 4) Unknown / Pending / 无预言机一律保留（fail-closed）。
        TextureRetireStubOracle oracle;
        oracle.verdict = SubmissionCompletion::Unknown;
        Check(0 == table.PumpTextureRetirement(&oracle), "T5 Unknown 必须保留");
        oracle.verdict = SubmissionCompletion::Pending;
        Check(0 == table.PumpTextureRetirement(&oracle), "T5 Pending 必须保留");
        Check(0 == table.PumpTextureRetirement(nullptr), "T5 无预言机必须保留");
        Check(1u == table.PendingTextureRetirementCount(), "T5 保留期间记录不丢");
        Check(0ull == table.GetTextureRetirementStats().total_released, "T5 保留期间不得释放");

        // 5) Complete：恰好销毁一次；再泵不得二次销毁。
        oracle.verdict = SubmissionCompletion::Complete;
        Check(1 == table.PumpTextureRetirement(&oracle), "T5 证明完成必须恰好释放一次");
        Check(0u == table.PendingTextureRetirementCount(), "T5 释放后记录清空");
        Check(1ull == table.GetTextureRetirementStats().total_released, "T5 释放计数必须为一");
        Check(0 == table.PumpTextureRetirement(&oracle), "T5 再泵不得二次销毁");
        Check(1ull == table.GetTextureRetirementStats().total_released, "T5 再泵不得累加释放计数");

        // 6) 与 ReleaseAll 隔离：已退役条目不在 assets 里，不会被二次 delete。
        Check(nullptr != table.ResolveAsset(b), "T5 未退役句柄必须仍可解析");
        table.ReleaseAll();
        Check(0 == table.GetAssetCount(), "T5 ReleaseAll 必须回收剩余条目");
        Check(1ull == table.GetTextureRetirementStats().total_released, "T5 ReleaseAll 不得走退役队列");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestTextureHandleLifecycle"));

    TestEmptyTableResolvesNothing();
    TestComponentSetterSemantics();
    TestUriClearsHandle();
    TestReleaseAllHoldsInFlightAsset();
    TestReleaseAllFreesSettledAssetsOnly();
    TestShutdownOrderContract();
    TestProductionEntryHandleContract();
    TestAssetTableHandleContract();
    TestTableHandoffBehavior();
    TestAsyncRequestIndexBehavior();
    TestUploadTaskIndexBehavior();
    TestCancelledQueuedUploadNotifies();
    TestDiscardedUploadNotifies();
    TestCancelledQueuedUploadReentrancyContract();
    TestCallbackLockBoundaryAndConcurrency();
    TestFailureNotificationRunsWithoutQueueLock();
    TestCloseQueuedCallbackRunsAfterRemoval();
    TestQuiesceExtractCompletedLifecycleContract();
    TestUploadQueueCloseAdmission();
    TestWaitTaskLockBoundaryContract();
    TestUploadCallbackReclaimsTarget();
    TestMarkAsyncRequestedTransactional();
    TestSpriteTextureHandleSemantics();
    TestManagerHandoffBehavior();
    TestTextureRetireContract();
    TestTextureRetireBehavior();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestTextureHandleLifecycle: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestTextureHandleLifecycle: %d 项全部通过 ===", g_passed);
    return 0;
}
