/**
 * TestTextureUseCoverageAudit —— c24b-texture-gate-tighten：bindless 纹理句柄
 * **每一个**生产消费者都必须声明「它的退休证据来源」。
 *
 * ── 为什么需要这份清单（而不是把 `Unindexed` 也收紧）─────────────────────────
 *
 * 纹理的用途证据有且只有两个可能来源：
 *   · 用途索引登记（`RecordResourceUse` / `RecordDispatchUse` / `RecordDrawReadUse`）；
 *   · 材质行可达性（`TextureManager::HasLiveMaterialTextureReferences`，见 c24d）。
 *
 * 但 bindless 采样是**着色器按句柄间接寻址**，而句柄会在若干个互不相干的地方铸造：
 * 材质资源表（最终落进材质纹理行）、HZB 归约（compute 用途）、文本图集（文本写入口），
 * 以及级联阴影深度图与天空/IBL 贴图 —— 后两者**直接塞进 push constant / env profile，
 * 不经过任何行、也不进任何用途集合**。
 *
 * 最后一类今天只有**所有权寿命**兜底（RT 由 CSM 持有到 Disable，天空贴图由资产句柄
 * 保活），没有任何用途证据。⇒ `Unindexed` 必须继续放行，否则这些纹理会永久滞留；
 * 把它们升级成真证据是 `c24c-texture-shares` 的事。
 *
 * 因此本测试不「收紧判据」，而是把清单变成可执行门禁：**新增一个铸造/消费 bindless
 * 句柄的文件却不登记它的证据来源，本测试立刻失败**。这样「以后有人加了条采样路径
 * 忘了证据」不会悄悄变成运行期 UAF。
 *
 * ── 现状（c24c 之后）────────────────────────────────────────────────────────
 *
 * 天空/IBL 贴图已改为**持纹理资产份额**（`share`），CSM 级联阴影深度图被标为
 * `non-asset`（它由 RenderTarget 拥有，根本不进纹理资产表 ⇒ 不参与该判据）。
 * 于是 `ownership-only` 不再是合法分类，TUC-3 反向断言「它一个都不能有」。
 *
 * 注意：`Unindexed` 仍然必须继续放行 —— 它表示「这一张不在用途索引里」，而材质行
 * 可达性与份额是**另外两个**独立来源；三个来源取并集才是完整判据。
 *
 * 运行要求：工作目录必须是仓库根（ctest 已设 WORKING_DIRECTORY）。
 */

#include <hgl/filesystem/FileSystem.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>

#include <cstring>

namespace
{
    using namespace hgl;

    int g_failed = 0;
    int g_checks = 0;

    /// TUC-2 扫描结果（不收集路径容器：扫描时就地判定）。
    int g_scanned_bindless = 0;
    int g_unclassified     = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"[TUC] 失败: %s", what);
        }
        return ok;
    }

    bool ReadSource(const OSString &path, AnsiString &out)
    {
        hgl::io::OpenFileInputStream fis(path);
        if (!fis || fis->GetSize() <= 0)
            return false;

        char chunk[4096];
        int64 got;
        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out.Strcat(chunk, static_cast<int>(got));

        return true;
    }

    /**
     * 一条已分类的 bindless 消费者。
     *
     * `evidence` 只允许这几个值（新增取值必须同时更新下面的断言与文档 §8）：
     *   · "mint"        —— 唯一的句柄铸造点本身，不消费
     *   · "material-row"—— 句柄最终落进材质纹理行 ⇒ c24d 行可达性
     *   · "compute-use" —— compute 管线用途集合登记 ⇒ c24a
     *   · "text-use"    —— 文本统一写入口登记 ⇒ c24a
     *   · "share"       —— 消费者持纹理资产份额 ⇒ c24c
     *   · "non-asset"   —— 该纹理**根本不进纹理资产表**（如 RT 附件由 RenderTarget 拥有），
     *                      因此不参与 `RetireTextureAsset` 判据；其寿命由 RT 身份 + 借用门管
     *   · "test-bench"  —— 用例专用，不参与生产判据
     *
     * ⚠ `"ownership-only"` 已**不再允许**：它表示「资产背书的采样站点却没有证据」，
     * 正是 c24c 要消灭的形态。仍出现在清单里 ⇒ TUC-3 失败。
     */
    struct ConsumerSite
    {
        const os_char *path;          ///<仓库相对路径（`/` 分隔，后缀匹配）
        const char    *evidence;      ///<证据来源分类
        const char    *must_contain;  ///<该来源在源码里的锚点
    };

    /// 清单本体。顺序无意义；**新增条目必须同时说明证据来源**。
    const ConsumerSite kSites[] =
    {
        // ── 铸造点 ────────────────────────────────────────────────────────────
        { OS_TEXT("src/Render/Vulkan/VKBindlessTextureManager.cpp"), "mint",
          "uint32_t BindlessTextureManager::RegisterTexture(" },
        { OS_TEXT("inc/hgl/render/vulkan/VKBindlessTextureManager.h"),   "mint",
          "uint32_t RegisterTexture(Texture *tex);" },

        // ── 材质纹理行（c24d 行可达性）─────────────────────────────────────────
        // 资源表负责把「资源 ID → 句柄」缓存下来，句柄随后被写进材质纹理行。
        { OS_TEXT("src/ecs/systems/render/buffer/RenderSceneUBOSystem.cpp"), "material-row",
          "materialization_resource_handles" },
        { OS_TEXT("inc/hgl/ecs/systems/render/buffer/RenderSceneUBOSystem.h"), "material-row",
          "GetBindlessHandle" },
        { OS_TEXT("src/ecs/systems/render/collect/RenderCollect_Materialize.cpp"), "material-row",
          "WriteMaterialTextureConfiguration(" },

        // ── 用途集合登记（c24a）─────────────────────────────────────────────────
        { OS_TEXT("src/ecs/support/cull/GPUCullSystem.cpp"), "compute-use",
          "RecordComputeTextureUse(" },
        { OS_TEXT("src/ecs/support/text/TextRenderPipeline.cpp"), "text-use",
          "RecordTextResourceUse(" },

        // ── 只有所有权寿命（没有用途证据 ⇒ Unindexed 必须放行）──────────────────
        // CSM 级联阴影深度图：该纹理由 `RenderTarget` 拥有，**不进纹理资产表**，
        // 因此 `RetireTextureAsset` 的判据对它不适用；它的寿命由 RT 身份 + 借用门 +
        // 渲染目标自身的 fence 等待管（`c33-render-target`）。
        { OS_TEXT("src/ecs/systems/render/light_shadow/MainLightShadowSystem.cpp"), "non-asset",
          "btm->RegisterTexture(" },

        // 天空/IBL 贴图：句柄直接进 env profile ⇒ 由消费者**持份额**（c24c）。
        { OS_TEXT("src/ecs/systems/render/light_shadow/EnvironmentSystem.cpp"), "share",
          "AcquireTextureShare(" },

        // 双卡片阴影层目标附件（RGBA32F owner / D32F depth）：RT 附件由
        // RenderTargetManager 拥有，不进纹理资产表；这里只保存 bindless 视图句柄。
        { OS_TEXT("inc/hgl/scene/render/CardShadowLayerTargets.h"), "non-asset",
          "btm->RegisterTexture(" },

        // 实例批次纹理数组：Impostor 预烘焙通道由 ImpostorAssetLoader 的
        // channel_shares 持份额；管线只把已解析的资产注册成 bindless 句柄。
        { OS_TEXT("src/ecs/support/instance/InstanceRenderPipeline.cpp"), "share",
          "AcquireTextureShare(" },

        // ── 用例 ────────────────────────────────────────────────────────────────
        { OS_TEXT("src/ecs/tests/TestTextureRetireGPU.cpp"), "test-bench",
          "bindless->RegisterTexture(" },
        { OS_TEXT("src/ecs/tests/TestCardShadowGpuPcf.cpp"), "test-bench",
          "bindless->RegisterTexture(" },
        { OS_TEXT("src/ecs/tests/TestCardShadowProductionPcf.cpp"), "test-bench",
          "bindless->RegisterTexture(" },

        // 清单本体（本文件提到这两个令牌，因此也会被扫描命中）。
        { OS_TEXT("src/ecs/tests/TestTextureUseCoverageAudit.cpp"), "test-bench",
          "kSiteCount" },
    };

    constexpr int kSiteCount = static_cast<int>(sizeof(kSites) / sizeof(kSites[0]));

    int OsStrLen(const os_char *s)
    {
        int len = 0;
        while (s && s[len])
            ++len;
        return len;
    }

    bool OsStrEq(const os_char *a, const os_char *b)
    {
        const int la = OsStrLen(a);
        const int lb = OsStrLen(b);

        if (la != lb)
            return false;

        return std::memcmp(a, b, sizeof(os_char) * static_cast<size_t>(la)) == 0;
    }

    bool IsEvidenceClass(const char *evidence)
    {
        return std::strcmp(evidence, "mint")         == 0
            || std::strcmp(evidence, "material-row") == 0
            || std::strcmp(evidence, "compute-use")  == 0
            || std::strcmp(evidence, "text-use")     == 0
            || std::strcmp(evidence, "share")        == 0
            || std::strcmp(evidence, "non-asset")    == 0
            || std::strcmp(evidence, "test-bench")   == 0;
    }

    /// 把 OS 路径统一成 `/` 分隔，便于与清单里的仓库相对路径做后缀匹配。
    OSString NormalizePath(const os_char *full)
    {
        OSString out;
        os_char  one[2] = { 0, 0 };

        for (const os_char *p = full; p && *p; ++p)
        {
#if HGL_OS == HGL_OS_Windows
            one[0] = (*p == OS_TEXT('\\')) ? OS_TEXT('/') : *p;
#else
            one[0] = *p;
#endif
            out.Strcat(one, 1);
        }

        return out;
    }

    bool EndsWithPath(const OSString &path, const os_char *suffix)
    {
        const int pl = path.Length();
        const int sl = OsStrLen(suffix);

        if (sl <= 0 || sl > pl)
            return false;

        return std::memcmp(path.c_str() + (pl - sl), suffix,
                           sizeof(os_char) * static_cast<size_t>(sl)) == 0;
    }

    /// 该路径是否已在清单里（后缀匹配）。
    bool IsListedPath(const OSString &path)
    {
        for (int i = 0; i < kSiteCount; ++i)
            if (EndsWithPath(path, kSites[i].path))
                return true;

        return false;
    }

    bool HasBindlessToken(const AnsiString &src)
    {
        // 只认这两个入口：`RegisterTexture(` 负责铸造，`GetBindlessHandle(` 负责取用。
        // 二者覆盖了「谁把句柄塞给了着色器」的全部路径（采样侧只能拿到句柄）。
        return src.Contains("RegisterTexture(") || src.Contains("GetBindlessHandle(");
    }

    void ReportUnclassified(const OSString &path)
    {
        ++g_unclassified;
        GLogError(u8"[TUC] 未登记证据来源的 bindless 消费站点: %s",
                  (const char *)to_u8(path).c_str());
    }

    /// 递归扫描一个根目录：任何含 bindless 令牌、却不在清单里的文件 ⇒ 计入未分类。
    void ScanRoot(const OSString &root)
    {
        ValueArray<hgl::filesystem::FileInfo> infos;

        // 注意：`proc_folder` 必须是 true —— 底层枚举在 `proc_folder == false` 时直接
        // 跳过所有目录项，`sub_folder` 就永远没有机会生效（等于只扫顶层）。
        // `OnlyFileEnum` 只重写 `ProcFile`，因此目录项不会进列表。
        if (hgl::filesystem::GetFileInfoList(infos, root, true, true, true) <= 0)
            return;

        for (int i = 0; i < infos.GetCount(); ++i)
        {
            const hgl::filesystem::FileInfo &fi = infos[i];

            OSString path = NormalizePath(fi.fullname);

            // 只扫源文件；TexConv 是唯一允许用 STL 的独立工具子树，不在本清单范围。
            if (!path.Contains(OS_TEXT(".cpp")) && !path.Contains(OS_TEXT(".h")))
                continue;

            if (path.Contains(OS_TEXT("/src/Tools/TexConv/")))
                continue;

            AnsiString src;
            if (!ReadSource(OSString(fi.fullname), src))
                continue;

            if (!HasBindlessToken(src))
                continue;

            ++g_scanned_bindless;

            if (!IsListedPath(path))
                ReportUnclassified(path);
        }
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestTextureUseCoverageAudit"));

    // ── TUC-0 清单自身的完整性 ─────────────────────────────────────────────
    Check(kSiteCount > 0, "TUC-0 清单不得为空");

    for (int i = 0; i < kSiteCount; ++i)
    {
        Check(IsEvidenceClass(kSites[i].evidence),
              "TUC-0 证据来源分类必须是已登记的取值之一");

        // 路径不得重复：重复条目会让「未登记站点」判据失真。
        for (int j = i + 1; j < kSiteCount; ++j)
            Check(!OsStrEq(kSites[i].path, kSites[j].path),
                  "TUC-0 清单里不得出现重复路径");
    }

    // ── TUC-1 每个站点必须仍含有其证据来源的锚点 ───────────────────────────
    for (int i = 0; i < kSiteCount; ++i)
    {
        const ConsumerSite &site = kSites[i];

        AnsiString src;
        if (!Check(ReadSource(OSString(site.path), src),
                   "TUC-1 清单里的源文件必须可读（cwd = 仓库根）"))
            continue;

        Check(src.Contains(site.must_contain),
              "TUC-1 该站点的证据来源锚点必须仍然存在（来源被换掉就必须同步更新分类与文档）");
    }

    // ── TUC-2 反向覆盖：任何铸造/消费 bindless 句柄的文件都必须在清单里 ────
    ScanRoot(OS_TEXT("src"));
    ScanRoot(OS_TEXT("inc"));

    Check(g_scanned_bindless > 0,
          "TUC-2 扫描必须找到 bindless 消费者（0 个说明扫描根本没用，判据失效）");

    Check(g_unclassified == 0,
          "TUC-2 新增的 bindless 采样站点必须先在清单里声明证据来源"
          "（索引登记 / 行可达性 / 仅所有权寿命）");

    // ── TUC-3 结论回写：不得再出现「资产背书却没有证据」的站点 ─────────────
    //
    // `ownership-only` 已从合法分类里移除（见上），这里是它的**收口断言**：
    // 只要清单里还有人把某个资产背书的采样站点标成「仅所有权寿命」，就说明 c24c
    // 的份额改造漏了一处 —— 那时纹理退休侧对「它还在被采样」不可查，收紧判据
    // 会在 GPU 仍采样时销毁纹理。
    int ownership_only = 0;
    for (int i = 0; i < kSiteCount; ++i)
        if (std::strcmp(kSites[i].evidence, "ownership-only") == 0)
            ++ownership_only;

    Check(ownership_only == 0,
          "TUC-3 不得存在「仅所有权寿命」的资产采样站点（要么进用途集合、要么进行可达性、"
          "要么持份额；RT 拥有的纹理请标 non-asset）");

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestTextureUseCoverageAudit: %d 项全部通过"
                 u8"（%d 个站点已分类，扫描命中 %d 个文件） ===",
                 g_checks, kSiteCount, g_scanned_bindless);
        return 0;
    }

    GLogError(u8"=== TestTextureUseCoverageAudit: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
