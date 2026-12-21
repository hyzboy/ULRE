// TestBindlessHandleOwnership.cpp —— rh5-material-runtime：bindless 句柄归属唯一化
//
// 背景：AsyncTextureUpload 流会在同一个 handle 上先注册占位纹理、上传完成后改绑
// 真实纹理。修复前 tex_cache_ 让旧主人（占位纹理）仍持有正查映射 ⇒ 占位纹理销毁
// 会把正在服务新纹理的在飞句柄 Retire；回收后同槽号再发给别的纹理即静默 ABA。
// 归属表钉住「一个句柄同一时刻只有一个主人」：顶替后旧主人查询/退休一律被拒。
//
// 本测试钉住：
//   BH-1 基本归属：SetOwner/OwnerOf/IsOwner；重复绑定同主人返回 0；清主返回旧主
//   BH-2 占位→真实重注册场景：顶替返回被换下的旧主人；旧主人不再是 Owner（不得退休）
//   BH-3 边界安全：handle=0 / 越界一律 fail-safe；max 边界可用；Clear 复位
//   BH-4 源码契约：manager 接线（SetOwner 顶替 + 摘旧映射 + IsOwner 守卫 + 槽状态
//        守卫 + Destroy 清表）与 TextureManager 完成路径对 Update 失败的处理
//
// 运行：`TestBindlessHandleOwnership`，退出码 0 = 全部通过；非零 = 失败阶段号。

#include<hgl/render/vulkan/VKBindlessHandleOwnership.h>
#include<hgl/io/FileInputStream.h>
#include<hgl/utf.h>
#include<hgl/log/Log.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;

using hgl::render::vulkan::BindlessHandleOwnership;

namespace
{
    int g_phase = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
            GLogError(u8"TestBindlessHandleOwnership 失败（阶段 %d）: %s", g_phase, what);

        return ok;
    }

    // 源码契约读取：整文件拼进 AnsiString（与 TestTargetConsumers 同一手法）
    bool ReadSourceFile(const char *path, hgl::AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream fis(hgl::ToOSString(path));
        if (!fis || fis->GetSize() <= 0)
            return false;

        char chunk[4096];
        int64_t got;
        out_text = "";
        while ((got = fis->Read(chunk, static_cast<int64_t>(sizeof(chunk)))) > 0)
            out_text.Strcat(chunk, static_cast<int>(got));

        return true;
    }

    struct SourceContract
    {
        const char *file;     // 打印用短名
        const char *path;     // 仓库相对路径
        const char *needle;   // 必须存在的接线证据
        const char *why;      // 缺失的后果
    };
}

int main()
{
    // ── BH-1 基本归属 ─────────────────────────────────────────────────
    g_phase = 1;
    {
        BindlessHandleOwnership ownership(64);

        if (!Check(ownership.OwnerOf(7) == 0, "BH-1 未绑定的句柄应无主"))
            return 1;

        if (!Check(ownership.SetOwner(7, 1001) == 0, "BH-1 首次绑定不应返回旧主人"))
            return 1;

        if (!Check(ownership.OwnerOf(7) == 1001, "BH-1 绑定后 OwnerOf 应回读主人 id"))
            return 1;

        if (!Check(ownership.IsOwner(7, 1001), "BH-1 主人自身查询必须为真"))
            return 1;

        if (!Check(!ownership.IsOwner(7, 9999), "BH-1 外人查询必须为假"))
            return 1;

        // 重复绑定同一主人：幂等，返回 0（无顶替），主人不变
        if (!Check(ownership.SetOwner(7, 1001) == 0, "BH-1 重复绑定同主人应返回 0"))
            return 1;
        if (!Check(ownership.OwnerOf(7) == 1001, "BH-1 重复绑定后主人不得漂移"))
            return 1;

        // unique_id=0 清主：返回被清除的主人
        if (!Check(ownership.SetOwner(7, 0) == 1001, "BH-1 清主必须返回旧主人"))
            return 1;
        if (!Check(ownership.OwnerOf(7) == 0 && !ownership.IsOwner(7, 1001),
                   "BH-1 清主后句柄应无主且旧主人查询为假"))
            return 1;

        // 0 恒为无主哨兵：拿 0 查任何句柄都是假
        if (!Check(!ownership.IsOwner(7, 0), "BH-1 unique_id=0 不得充当主人"))
            return 1;
    }

    // ── BH-2 占位→真实重注册场景（缺陷复现的正解） ────────────────────
    g_phase = 2;
    {
        BindlessHandleOwnership ownership(64);

        const uint64_t placeholder_id = 0xAAAAull;
        const uint64_t target_id      = 0xBBBBull;

        // AllocateHandle(placeholder)：先立主人
        if (!Check(ownership.SetOwner(3, placeholder_id) == 0, "BH-2 占位纹理应先取得句柄 3"))
            return 2;

        // 上传完成、同句柄改绑真实纹理：顶替并报告旧主人（供摘除其正向映射）
        if (!Check(ownership.SetOwner(3, target_id) == placeholder_id,
                   "BH-2 重注册必须返回被顶替的占位主人"))
            return 2;

        // 关键断言：占位纹理销毁时（UnregisterTexture 的 IsOwner 守卫）不再是主人
        // ⇒ 无法退休这个在飞句柄 —— 修复前的 ABA 根因被钉死。
        if (!Check(!ownership.IsOwner(3, placeholder_id),
                   "BH-2 旧主人不得再被认为是句柄主人（否则占位销毁会退休在飞句柄）"))
            return 2;

        if (!Check(ownership.IsOwner(3, target_id), "BH-2 新主人对句柄的权利必须成立"))
            return 2;

        // 新主人正常注销：返回 0 清主，槽位才可退休
        if (!Check(ownership.SetOwner(3, 0) == target_id, "BH-2 新主人注销应返回自身 id"))
            return 2;
    }

    // ── BH-3 边界安全 ─────────────────────────────────────────────────
    g_phase = 3;
    {
        BindlessHandleOwnership ownership(16);

        if (!Check(ownership.SetOwner(0, 123) == 0 && ownership.OwnerOf(0) == 0
                 && !ownership.IsOwner(0, 123), "BH-3 handle=0 必须整体 fail-safe"))
            return 3;

        if (!Check(ownership.SetOwner(17, 123) == 0 && ownership.OwnerOf(17) == 0,
                   "BH-3 越界 handle 必须静默拒绝且不越界访问"))
            return 3;

        // max 边界本身合法（1-based 的 16）
        if (!Check(ownership.SetOwner(16, 456) == 0 && ownership.IsOwner(16, 456),
                   "BH-3 handle==max 是合法句柄"))
            return 3;

        ownership.Clear();
        if (!Check(ownership.OwnerOf(16) == 0 && ownership.OwnerOf(1) == 0,
                   "BH-3 Clear 必须清空全部归属"))
            return 3;

        // 容量 0 自愈为 1（与 BindlessSlotAllocator 同一约定）
        BindlessHandleOwnership tiny(0);
        if (!Check(tiny.GetMaxSlots() == 1, "BH-3 容量 0 必须自愈为 1"))
            return 3;
    }

    // ── BH-4 源码契约：manager 接线与生产路径 ─────────────────────────
    g_phase = 4;
    {
        static const SourceContract kContracts[] =
        {
            { "VKBindlessTextureManager.h", "inc/hgl/render/vulkan/VKBindlessTextureManager.h",
              "BindlessHandleOwnership handle_ownership_{kMax};",
              "manager 必须持有归属表，否则重注册无法顶替旧主人" },

            { "VKBindlessTextureManager.h", "inc/hgl/render/vulkan/VKBindlessTextureManager.h",
              "include<hgl/render/vulkan/VKBindlessHandleOwnership.h>",
              "归属类头文件必须被 manager 引入" },

            { "VKBindlessTextureManager.cpp", "src/Render/Vulkan/VKBindlessTextureManager.cpp",
              "handle_ownership_.SetOwner(tex_handle, tex->GetUniqueID());",
              "UpdateTextureHandle 写描述符成功后必须登记唯一主人" },

            { "VKBindlessTextureManager.cpp", "src/Render/Vulkan/VKBindlessTextureManager.cpp",
              "tex_cache_.DeleteByKey(displaced);",
              "被顶替旧主人的正向映射必须同步摘除（残留映射 = ABA 根因）" },

            { "VKBindlessTextureManager.cpp", "src/Render/Vulkan/VKBindlessTextureManager.cpp",
              "slot_state != BindlessSlotAllocator::State::Reserved",
              "UpdateTextureHandle 必须校验槽状态（Reserved/Live 才允许写）" },

            { "VKBindlessTextureManager.cpp", "src/Render/Vulkan/VKBindlessTextureManager.cpp",
              "if(!handle_ownership_.IsOwner(tex_handle,unique_id))",
              "UnregisterTexture 必须先验主人：非主人只摘映射不得 Retire" },

            { "VKBindlessTextureManager.cpp", "src/Render/Vulkan/VKBindlessTextureManager.cpp",
              "handle_ownership_.SetOwner(tex_handle,0);",
              "退休前必须清主，防止注销后残留归属" },

            { "VKBindlessTextureManager.cpp", "src/Render/Vulkan/VKBindlessTextureManager.cpp",
              "handle_ownership_.IsOwner(*handle, unique_id)",
              "NotifyTextureDestroyed 只能清自己名下的归属" },

            { "VKBindlessTextureManager.cpp", "src/Render/Vulkan/VKBindlessTextureManager.cpp",
              "handle_ownership_.Clear();",
              "Destroy 必须清空归属表，禁止跨设备生命周期残留" },

            { "TextureManager.cpp", "src/Scene/module/TextureManager.cpp",
              "if (!bindless_mgr->UpdateTextureHandle(task->bindless_handle, task->target_texture))",
              "上传完成路径必须处理回写失败（句柄已失效 ⇒ 目标纹理走销毁宽限）" },
        };

        for (const SourceContract &k : kContracts)
        {
            hgl::AnsiString text;
            if (!Check(ReadSourceFile(k.path, text), k.path ? k.path : "path"))
            {
                GLogError(u8"BH-4 无法读取源文件: %s", k.path);
                return 4;
            }

            if (!Check(text.Contains(k.needle), "needle"))
            {
                GLogError(u8"BH-4 源码契约断裂: %s 缺少 \"%s\" —— %s",
                          k.file, k.needle, k.why);
                return 4;
            }
        }

        GLogInfo(u8"BH-4 源码契约通过（%d 条接线证据）。",
                 static_cast<int>(sizeof(kContracts) / sizeof(kContracts[0])));
    }

    GLogInfo(u8"=== All BindlessHandleOwnership tests passed successfully! ===");
    return 0;
}
