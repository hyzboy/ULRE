// TestEnvironmentAssetURI.cpp —— 环境资产表（`env:` URI）的契约门禁：
//
//   1. `RegisterFromToml()` 产出的身份（名字 / resource_id）与查询口径；
//   2. `env:@Name` 按名命中；名字未注册时明确失败并给出原因（不静默当路径读盘）；
//   3. 类型段不是 `env` 时拒绝（防止把 `geo:file:x` 塞进环境槽后变成莫名的读盘失败）；
//   4. 落盘 `.env.toml` 走 `GetOrLoadURI()`：读盘一次 + 后续命中缓存（指针相等）；
//   5. 扩展名不是 `.env.toml` / `.environment.toml` 时拒绝；
//   6. `ApplyEnvironmentSpec()` 的 `Presence` 局部覆盖语义：缺键保留现值、
//      「显式写成缺省值」也算覆盖、`sh9.bands` 整组替换且不足 9 条补 0；
//   7. 跨字段业务规则（`schema` 版本、`sh9.bands` 条数）在解析层被拦下；
//   8. `SkyTechnique` 显式档位展开：重置残留 → `[base]` → 技术段，`[sun]` 纯数据承接。
//
// 需要真实的文件读写（第 4 条），但**不需要**设备 / 窗口，因此 CI 里也能跑。
#include <hgl/asset/AssetFactory.h>
#include <hgl/asset/AssetURI.h>
#include <hgl/asset/generated/EnvironmentSerialize.gen.h>
#include <hgl/ecs/systems/render/light_shadow/SkyEnvironmentConfig.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/scene/vulkan/assets/EnvironmentAssetObject.h>
#include <hgl/scene/vulkan/assets/EnvironmentAssetRegistry.h>
#include <hgl/io/FileOutputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/serialize/ArchiveFile.h>
#include <hgl/serialize/TomlCodec.h>
#include <hgl/utf.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

using namespace hgl;
using namespace hgl::asset;
using namespace hgl::scene;
using namespace hgl::ecs;

namespace
{
    int g_failed = 0;

    void Check(const bool condition, const char *what)
    {
        if (condition)
            return;

        GLogError(u8"TestEnvironmentAssetURI 失败: %s", what);
        ++g_failed;
    }

    constexpr char kNamedEnvironment[] =
        "schema = 1\n"
        "name = \"Sky34.Probe\"\n"
        "\n"
        "[visual]\n"
        "recipe = \"IBLEnvironment.Sky\"\n"
        "scale = 1.25\n"
        "\n"
        "[ambient]\n"
        "mode = \"cubemap_ibl\"\n"
        "\n"
        "[ibl]\n"
        "irradiance = \"res/image/Environments/sky_34_2k/sky_34_cubemap_2k.TexCube\"\n"
        "prefilter = \"res/image/Environments/sky_34_2k/sky_34_prefilter_2k.TexCube\"\n";

    /// 只有 `[ldr]` 一段：用于验证「缺键保留现值」
    constexpr char kPartialEnvironment[] =
        "schema = 1\n"
        "[ldr]\n"
        "exposure_base = 7.0\n";

    /// 目录用例的第二个文件：名字必须唯一，否则同目录内会撞名
    constexpr char kDirEnvironment[] =
        "schema = 1\n"
        "name = \"Sky34.ProbeDir\"\n"
        "\n"
        "[visual]\n"
        "recipe = \"IBLEnvironment.Sky\"\n";

    /// 写一个临时 `.env.toml`（内容与 `kNamedEnvironment` 相同，但故意不带 name）
    bool WriteProbeFile(const OSString &path, const char *content)
    {
        hgl::io::FileOutputStream *fos = hgl::io::CreateFileOutputStream(path);
        if (!fos)
            return false;

        const int len = static_cast<int>(hgl::strlen(content));
        const bool ok = fos->Write(content, len) == len;
        delete fos;
        return ok;
    }
}//namespace

int main(int, char **)
{
    hgl::logger::InitLogger(OS_TEXT("TestEnvironmentAssetURI"));

    // ── 1+2. 内存注册 + 按名查询 ────────────────────────────────────────────
    {
        EnvironmentAssetRegistry registry;

        EnvironmentAsset *asset = registry.RegisterFromToml(
            OS_TEXT("<probe>"), kNamedEnvironment, static_cast<int>(hgl::strlen(kNamedEnvironment)));

        Check(asset != nullptr, "RegisterFromToml 应成功");
        Check(registry.GetCount() == 1, "注册后条数应为 1");

        if (asset)
        {
            Check(asset->GetEnvironmentName() == "Sky34.Probe", "资产名应来自 spec.name");
            Check(asset->GetResourceId() == U8String(u8"env:@Sky34.Probe"),
                  "有名字时 resource_id 应为 env:@<name>");
            Check(registry.FindByResourceId(asset->GetResourceId()) == asset,
                  "FindByResourceId 应命中同一句柄");
        }

        // 名字大小写不敏感（与其它资产表一致）
        Check(registry.GetOrLoadURI(OS_TEXT("env:@sky34.probe")) == asset,
              "env:@<name> 应按名命中（大小写不敏感）");

        GLogInfo(u8"[1] 内存注册 + 按名查询 OK");
    }

    // ── 2b. 名字未注册 / 类型不符 / 空 URI ──────────────────────────────────
    {
        EnvironmentAssetRegistry registry;

        Check(registry.GetOrLoadURI(OS_TEXT("env:@Missing")) == nullptr,
              "未注册的名字应失败");
        Check(registry.GetLastError().Contains("未注册"), "失败原因应指明名字未注册");

        Check(registry.GetOrLoadURI(OS_TEXT("geo:file:res/x.geo.toml")) == nullptr,
              "类型不是 env 的 URI 应被拒绝");
        Check(registry.GetLastError().Contains("类型"), "失败原因应指明类型不符");

        Check(registry.GetOrLoadURI(OS_TEXT("")) == nullptr, "空 URI 应失败");
        Check(registry.GetLastError().Contains("空 URI"), "失败原因应指明空 URI");

        GLogInfo(u8"[2] 无效 URI 拒绝 OK");
    }

    // ── 3+4. 落盘文件：读盘一次 + 缓存命中 ──────────────────────────────────
    {
        const OSString dir = OS_TEXT("build/env_uri_probe");
        const OSString path = dir + OS_TEXT("/probe.env.toml");

        hgl::filesystem::MakePath(dir);
        Check(WriteProbeFile(path, kNamedEnvironment), "临时 .env.toml 应写入成功");

        EnvironmentAssetRegistry registry;

        EnvironmentAsset *first = registry.GetOrLoadURI(path);
        Check(first != nullptr, "按路径装载应成功");
        Check(registry.GetCount() == 1, "装载后条数应为 1");

        if (first)
        {
            // 文件里写了 name，因此身份仍是名字优先
            Check(first->GetEnvironmentName() == "Sky34.Probe", "文件里的 name 应生效");
            Check(first->GetSourcePath() == path, "GetSourcePath 应回填原始路径");
            Check(registry.FindAssetByPath(path) == first, "FindAssetByPath 应命中");
        }

        // 第二次（含 `env:file:` 显式写法）必须命中缓存，不重新读盘、不产生新记录
        Check(registry.GetOrLoadURI(path) == first, "重复装载应命中缓存");
        Check(registry.GetOrLoadURI(OSString(OS_TEXT("env:file:")) + path) == first,
              "env:file: 显式写法应命中同一份缓存");
        Check(registry.GetCount() == 1, "缓存命中不应新增记录");

        GLogInfo(u8"[3] 落盘装载 + 缓存 OK");
    }

    // ── 5. 扩展名门禁 ───────────────────────────────────────────────────────
    {
        EnvironmentAssetRegistry registry;

        Check(registry.GetOrLoadURI(OS_TEXT("res/env/bogus.txt")) == nullptr,
              "非环境资产扩展名应被拒绝");
        Check(registry.GetLastError().Contains(".env"),
              "失败原因应指明需要的扩展名");

        GLogInfo(u8"[4] 扩展名门禁 OK");
    }

    // ── 6. `Presence` 局部覆盖语义 ─────────────────────────────────────────
    {
        EnvironmentAssetRegistry registry;

        EnvironmentAsset *partial = registry.RegisterFromToml(
            nullptr, kPartialEnvironment, static_cast<int>(hgl::strlen(kPartialEnvironment)));

        Check(partial != nullptr, "只有 [ldr] 的配置应注册成功");

        if (partial)
        {
            SkyEnvironmentConfig cfg;
            cfg.mode = SkyMode::CubeMapIBL;          // 文件没写 [ambient] ⇒ 必须被保留
            cfg.sky_recipe = "Preserved.Sky";        // 文件没写 [visual] ⇒ 必须被保留
            cfg.sky_scale = 2.5f;
            cfg.ldr_exposure_base = 1.0f;            // 文件写了 ⇒ 必须被覆盖

            ApplyEnvironmentSpec(partial->GetSpec(), cfg);

            Check(cfg.mode == SkyMode::CubeMapIBL, "缺键不应覆盖 mode");
            Check(cfg.sky_recipe == "Preserved.Sky", "缺键不应覆盖 sky_recipe");
            Check(cfg.sky_scale == 2.5f, "缺键不应覆盖 sky_scale");
            Check(cfg.ldr_exposure_base == 7.0f, "显式键应覆盖 ldr.exposure_base");

            // 未写的键保留 `SkyEnvironmentConfig` 的类内缺省值
            Check(cfg.ldr_sun_scale == 1.0f, "未写的键应保留类内缺省值");
        }

        // 「显式写成缺省值」与「缺键」必须可区分
        constexpr char kExplicitZero[] =
            "schema = 1\n"
            "[visual]\n"
            "scale = 0.0\n";

        EnvironmentAsset *zero = registry.RegisterFromToml(
            nullptr, kExplicitZero, static_cast<int>(hgl::strlen(kExplicitZero)));

        if (zero)
        {
            SkyEnvironmentConfig cfg;
            cfg.sky_scale = 3.0f;
            ApplyEnvironmentSpec(zero->GetSpec(), cfg);
            Check(cfg.sky_scale == 0.0f, "显式写 0 应覆盖（0 = 用内置默认）");
        }

        GLogInfo(u8"[5] Presence 局部覆盖 OK");
    }

    // ── 6b. `sh9.bands` 整组替换 + 顺序 ────────────────────────────────────
    {
        constexpr char kBands[] =
            "schema = 1\n"
            "[sh9]\n"
            "auto_generate = false\n"
            "bands = []\n";

        // 空数组 = 没写 ⇒ 保留现值（不能被清成 0）
        EnvironmentAssetRegistry registry;
        EnvironmentAsset *empty = registry.RegisterFromToml(
            nullptr, kBands, static_cast<int>(hgl::strlen(kBands)));

        Check(empty != nullptr, "bands = [] 应注册成功（等价于没写）");

        if (empty)
        {
            SkyEnvironmentConfig cfg;
            cfg.sh[0] = math::Vector4f(0.5f, 0.25f, 0.125f, 0.0f);
            ApplyEnvironmentSpec(empty->GetSpec(), cfg);
            Check(cfg.sh[0].x == 0.5f, "空 bands 不应覆盖已有系数");
        }

        // 完整 9 条：逐条按基函数顺序落位
        constexpr char kNineBands[] =
            "schema = 1\n"
            "[sh9]\n"
            "auto_generate = false\n"
            "bands = [\n"
            "  { r = 0.1, g = 0.2, b = 0.3 },\n"
            "  { r = 0.4, g = 0.5, b = 0.6 },\n"
            "  { r = 0.7, g = 0.8, b = 0.9 },\n"
            "  { r = 1.0, g = 1.1, b = 1.2 },\n"
            "  { r = 1.3, g = 1.4, b = 1.5 },\n"
            "  { r = 1.6, g = 1.7, b = 1.8 },\n"
            "  { r = 1.9, g = 2.0, b = 2.1 },\n"
            "  { r = 2.2, g = 2.3, b = 2.4 },\n"
            "  { r = 2.5, g = 2.6, b = 2.7 },\n"
            "]\n";

        EnvironmentAsset *nine = registry.RegisterFromToml(
            nullptr, kNineBands, static_cast<int>(hgl::strlen(kNineBands)));

        Check(nine != nullptr, "9 条 bands 应注册成功");

        if (nine)
        {
            SkyEnvironmentConfig cfg;
            ApplyEnvironmentSpec(nine->GetSpec(), cfg);

            bool ordered = true;
            for (int i = 0; i < 9; ++i)
            {
                const float base = 0.1f + 0.3f * static_cast<float>(i);
                ordered = ordered
                       && fabsf(cfg.sh[i].x - base) < 1.0e-5f
                       && fabsf(cfg.sh[i].y - (base + 0.1f)) < 1.0e-5f
                       && fabsf(cfg.sh[i].z - (base + 0.2f)) < 1.0e-5f;
            }

            Check(ordered, "bands 应按数组顺序逐条落到 sh[0..8]");
            Check(cfg.WantsSkySH(), "auto_generate=false 且有系数 ⇒ WantsSkySH 为真");
        }

        GLogInfo(u8"[6] sh9.bands 顺序与整组覆盖 OK");
    }

    // ── 7. 跨字段业务规则 ──────────────────────────────────────────────────
    {
        EnvironmentAssetRegistry registry;

        constexpr char kBadSchema[] = "schema = 3\n";
        Check(registry.RegisterFromToml(nullptr, kBadSchema,
                                        static_cast<int>(hgl::strlen(kBadSchema))) == nullptr,
              "schema > 2 应被拒绝");
        Check(registry.GetLastError().Contains("schema"), "失败原因应指明 schema");

        // schema 2 只写名字也必须被接受（各技术段可整体缺失）
        constexpr char kSchema2[] = "schema = 2\nname = \"Sky2.Minimal\"\n";
        Check(registry.RegisterFromToml(nullptr, kSchema2,
                                        static_cast<int>(hgl::strlen(kSchema2))) != nullptr,
              "schema 2 最小文件应被接受");

        // schema 1 装载时自动归一化：旧字段镜像进默认技术段（只填不清）
        constexpr char kLegacy[] =
            "schema = 1\n"
            "name = \"Sky34.CubeIBL\"\n"
            "[visual]\n"
            "recipe = \"IBLEnvironment.Sky\"\n"
            "[ambient]\n"
            "mode = \"cubemap_ibl\"\n"
            "[ibl]\n"
            "irradiance = \"texcube:pack(res):image/Environments/sky_34_2k/sky_34_cubemap_2k\"\n";
        EnvironmentAsset *legacy = registry.RegisterFromToml(nullptr, kLegacy,
                                        static_cast<int>(hgl::strlen(kLegacy)));
        Check(legacy != nullptr, "schema 1 旧文件仍应可装载");
        if (legacy)
        {
            const EnvironmentSpec &spec = legacy->GetSpec();
            const EnvironmentTechniqueSpec *sec =
                FindTechniqueSection(spec, SkyMode::CubeMapIBL);
            Check(sec && sec->recipe.value == "IBLEnvironment.Sky"
                  && sec->irradiance.value
                     == OS_TEXT("texcube:pack(res):image/Environments/sky_34_2k/sky_34_cubemap_2k"),
                  "注册路径应自动归一化进 [cubemap] 段");
            Check(spec.visual.recipe.present && spec.ibl.irradiance.present,
                  "归一化不得清空旧字段");
        }

        constexpr char kBadBands[] =
            "schema = 1\n"
            "[sh9]\n"
            "bands = [ { r = 1.0, g = 1.0, b = 1.0 } ]\n";

        Check(registry.RegisterFromToml(nullptr, kBadBands,
                                        static_cast<int>(hgl::strlen(kBadBands))) == nullptr,
              "bands 条数不是 9 应被拒绝");
        Check(registry.GetLastError().Contains("9"), "失败原因应指明需要 9 条");

        Check(registry.GetCount() == 2, "失败不应留下记录（只有两个成功注册）");

        GLogInfo(u8"[7] 跨字段业务规则 OK");
    }

    // ── 8. 目录入口：`env:@Name` 的前提 ────────────────────────────────────
    {
        const OSString dir = OS_TEXT("build/env_uri_dir_probe");
        hgl::filesystem::FileDelete(dir + OS_TEXT("/dir_a.env.toml"));
        hgl::filesystem::FileDelete(dir + OS_TEXT("/dir_probe.env.toml"));
        hgl::filesystem::FileDelete(dir + OS_TEXT("/dir_b.txt"));
        hgl::filesystem::MakePath(dir);

        Check(WriteProbeFile(dir + OS_TEXT("/dir_a.env.toml"), kDirEnvironment),
              "目录用例的临时文件应写入成功");
        Check(WriteProbeFile(dir + OS_TEXT("/dir_probe.env.toml"), kNamedEnvironment),
              "目录用例的第二个文件应写入成功");

        // 同一目录里再放一个非 `.env.toml` 文件：目录扫描必须跳过它
        Check(WriteProbeFile(dir + OS_TEXT("/dir_b.txt"), kNamedEnvironment),
              "干扰文件应写入成功");

        EnvironmentAssetRegistry registry;

        int loaded = 0;
        int errors = 0;
        Check(registry.LoadDirectory(dir, &loaded, &errors), "LoadDirectory 应成功");
        Check(loaded == 2, "目录里两个 .env.toml 都应装入（dir_probe.env.toml + dir_a）");
        Check(errors == 0, "目录装载不应有错误");

        // 这才是目录入口存在的理由：名字能被 `env:@Name` 命中
        Check(registry.GetOrLoadURI(OS_TEXT("env:@Sky34.Probe")) != nullptr,
              "目录装载后 env:@Name 应可解析");
        Check(registry.GetOrLoadURI(OS_TEXT("env:@Sky34.ProbeDir")) != nullptr,
              "同目录第二个环境也应可解析");

        // 不存在的目录：明确失败，且不改动已注册内容
        const int before = registry.GetCount();
        Check(!registry.LoadDirectory(OS_TEXT("build/env_uri_probe_missing")),
              "不存在的目录应失败");
        Check(registry.GetCount() == before, "失败的目录扫描不应改动已有记录");

        hgl::filesystem::FileDelete(dir + OS_TEXT("/dir_a.env.toml"));
        hgl::filesystem::FileDelete(dir + OS_TEXT("/dir_probe.env.toml"));
        hgl::filesystem::FileDelete(dir + OS_TEXT("/dir_b.txt"));

        GLogInfo(u8"[8] 目录入口 OK");
    }

    // ── 9. 二进制 .env 资产装载与自动补齐 ──────────────────────────────────────
    {
        const OSString dir = OS_TEXT("build/env_uri_bin_probe");
        hgl::filesystem::FileDelete(dir + OS_TEXT("/probe_bin.env"));
        hgl::filesystem::MakePath(dir);
        const OSString bin_path = dir + OS_TEXT("/probe_bin.env");

        EnvironmentSpec spec;
        hgl::serialize::LoadFromTomlText<EnvironmentSpec>(kNamedEnvironment, spec);
        spec.name = "Sky34.ProbeBin";

        EnvironmentAsset probe_asset(spec);
        Check(hgl::serialize::SaveAssetObjectToFile(probe_asset, bin_path,
                                                    hgl::serialize::ArchiveFormat::Auto),
              "二进制 .env 写入应成功");

        EnvironmentAssetRegistry registry;
        EnvironmentAsset *bin_asset = registry.GetOrLoadURI(bin_path);
        Check(bin_asset != nullptr, "二进制 .env 装载应成功");
        if (bin_asset)
        {
            Check(bin_asset->GetEnvironmentName() == "Sky34.ProbeBin", "二进制资产名应匹配");
            Check(bin_asset->GetSpec().ambient.mode.value == SkyMode::CubeMapIBL, "模式应匹配");
        }

        // 无扩展名自动补齐
        const OSString no_ext_path = dir + OS_TEXT("/probe_bin");
        EnvironmentAsset *cached = registry.GetOrLoadURI(no_ext_path);
        Check(cached == bin_asset, "无扩展名 URI 应能自动补齐到 .env 并命中");

        GLogInfo(u8"[9] 二进制 .env 资产与自动补齐 OK");
    }

    // ── 10. AssetFactory 加载器与外壳对象 ────────────────────────────────────
    {
        EnvironmentAssetRegistry registry;

        // 外壳按身份 + 份额持有（c52b）⇒ 加载器必须能取得份额，所以先接线。
        ResourceHolderRegistry<EnvironmentTag> holders;
        registry.SetHolders(&holders);

        EnvironmentAsset *asset = registry.RegisterFromToml(
            OS_TEXT("<mem>"), kNamedEnvironment, static_cast<int>(hgl::strlen(kNamedEnvironment)));
        Check(asset != nullptr, "注册内存配置应成功");

        Check(RegisterEnvironmentAssetLoader(&registry), "RegisterEnvironmentAssetLoader 应成功");

        const AssetURI uri = AssetURI::Parse(OS_TEXT("env:@Sky34.Probe"), AssetType::Environment);
        SharedPtr<AssetObject> obj = AssetFactory::Instance().Create(uri);
        Check(obj.get() != nullptr, "AssetFactory::Create 应返回对象");

        if (obj)
        {
            EnvironmentAssetObject *env_obj = dynamic_cast<EnvironmentAssetObject *>(obj.get());
            Check(env_obj != nullptr, "返回对象应为 EnvironmentAssetObject");
            if (env_obj)
            {
                Check(env_obj->GetEnvironmentAsset() == asset, "外壳持有的环境资产指针应匹配");
                Check(env_obj->GetHandle() == registry.HandleOf(asset),
                      "外壳持有的身份必须就是表里那一个");
                Check(env_obj->IsValid(), "外壳必须持有效身份与份额");
                Check(env_obj->GetAssetName() == "Sky34.Probe", "AssetName 应为 Sky34.Probe");
            }
        }

        UnregisterEnvironmentAssetLoader();
        GLogInfo(u8"[10] AssetFactory 集成 OK");
    }

    // ── 10b. 外壳晚于注册表析构必须 fail-closed（fix-asset-object-shells）───
    {
        // holders 声明在 obj 之前 ⇒ 逆序析构时晚于外壳，份额对象不会踩空。
        ResourceHolderRegistry<EnvironmentTag> holders;

        auto *registry = new EnvironmentAssetRegistry();
        registry->SetHolders(&holders);

        EnvironmentAsset *asset = registry->RegisterFromToml(
            OS_TEXT("<mem>"), kNamedEnvironment, static_cast<int>(hgl::strlen(kNamedEnvironment)));
        Check(asset != nullptr, "10b 注册内存配置应成功");
        Check(RegisterEnvironmentAssetLoader(registry), "10b 加载器应可注册");

        const AssetURI uri = AssetURI::Parse(OS_TEXT("env:@Sky34.Probe"), AssetType::Environment);
        SharedPtr<AssetObject> obj = AssetFactory::Instance().Create(uri);
        Check(obj.get() != nullptr, "10b AssetFactory::Create 应返回对象");

        auto *env_obj = dynamic_cast<EnvironmentAssetObject *>(obj.get());
        Check(env_obj != nullptr, "10b 返回对象应为 EnvironmentAssetObject");

        // 生产关闭序：先摘加载器，再让注册表先于外壳死亡。
        UnregisterEnvironmentAssetLoader();
        delete registry;

        if (env_obj)
        {
            Check(env_obj->GetEnvironmentAsset() == nullptr,
                  "10b 注册表析构后外壳必须确定 fail-closed（不得解引用旧指针）");
            Check(!env_obj->IsValid(),
                  "10b 注册表析构后外壳不得再自称有效");
            Check(env_obj->GetHandle().IsValid(),
                  "10b 身份本身保留（fail-closed 不等于抹掉身份）");
        }

        GLogInfo(u8"[10b] 外壳晚于注册表析构 fail-closed OK");
    }

    // ── 11. SkyTechnique 展开（todo-6：画质在资产外部选段）──────────────────
    {
        EnvironmentAssetRegistry registry;

        constexpr char kMulti[] =
            "schema = 2\n"
            "name = \"Sky34.Multi\"\n"
            "[ambient]\n"
            "mode = \"cubemap_ibl\"\n"
            "[sun]\n"
            "direction = [0.35, -0.55, 0.75]\n"
            "color = [1.0, 0.9, 0.8]\n"
            "intensity = 1.4\n"
            "[base]\n"
            "geometry = \"geo:builtin:hex_sphere_sky\"\n"
            "scale = 2.0\n"
            "[cubemap]\n"
            "recipe = \"IBLEnvironment.Sky\"\n"
            "irradiance = \"texcube:pack(res):image/Environments/sky_34_2k/irr\"\n"
            "prefilter = \"texcube:pack(res):image/Environments/sky_34_2k/pre\"\n"
            "[octahedral]\n"
            "recipe = \"OctSky.Sky\"\n"
            "geometry = \"geo:builtin:dome_64\"\n"
            "irradiance = \"tex2d:pack(res):image/Environments/oct_irr\"\n"
            "ldr_mode = \"on\"\n"
            "ldr_exposure_base = 3.0\n";

        EnvironmentAsset *multi = registry.RegisterFromToml(nullptr, kMulti,
                                        static_cast<int>(hgl::strlen(kMulti)));
        Check(multi != nullptr, "多技术段资产应装载成功");

        if (multi)
        {
            const EnvironmentSpec &spec = multi->GetSpec();

            // Default：完全沿用遗留镜像（与两参旧行为等价）
            {
                SkyEnvironmentConfig cfg;
                ApplyEnvironmentSpec(spec, cfg, SkyTechnique::Default);
                Check(cfg.mode == SkyMode::CubeMapIBL, "Default 应取 [ambient].mode");
                Check(cfg.sky_recipe == "Sky34.Multi" || cfg.sky_recipe.IsEmpty()
                      || cfg.sky_recipe == "IBLEnvironment.Sky",
                      "Default 走遗留镜像路径");
                Check(cfg.sun_present
                      && cfg.sun_direction.x == 0.35f && cfg.sun_intensity == 1.4f,
                      "[sun] 应被承接（与档位无关）");
            }

            // 显式 CubeMap：[base] scale + [cubemap] 贴图
            {
                SkyEnvironmentConfig cfg;
                ApplyEnvironmentSpec(spec, cfg, SkyTechnique::CubeMap);
                Check(cfg.mode == SkyMode::CubeMapIBL, "档位应映射到 CubeMapIBL");
                Check(cfg.sky_recipe == "IBLEnvironment.Sky", "[cubemap].recipe 应生效");
                Check(cfg.sky_geometry_uri == "geo:builtin:hex_sphere_sky",
                      "[base].geometry 应生效");
                Check(cfg.sky_scale == 2.0f, "[base].scale 应生效");
                Check(cfg.irradiance_texture
                      == OS_TEXT("texcube:pack(res):image/Environments/sky_34_2k/irr"),
                      "[cubemap].irradiance 应生效");
                Check(cfg.ldr == SkyAmbientLDR::Auto && cfg.ldr_exposure_base == 2.5f,
                      "[cubemap] 未写 ldr ⇒ 引擎缺省");
            }

            // 显式 Octahedral：技术段 geometry 覆盖 [base]，ldr 段覆盖缺省
            {
                SkyEnvironmentConfig cfg;
                cfg.sky_recipe = "STALE.Residue";   // 换形态必须清残留
                ApplyEnvironmentSpec(spec, cfg, SkyTechnique::Octahedral);
                Check(cfg.mode == SkyMode::OctahedralIBL, "档位应映射到 OctahedralIBL");
                Check(cfg.sky_recipe == "OctSky.Sky", "陈旧 recipe 应被技术段覆盖");
                Check(cfg.sky_geometry_uri == "geo:builtin:dome_64",
                      "技术段 geometry 应覆盖 [base]");
                Check(cfg.ldr == SkyAmbientLDR::On
                      && cfg.ldr_exposure_base == 3.0f, "[octahedral] 的 ldr 键应生效");
                Check(cfg.prefilter_texture.IsEmpty(),
                      "未配的 prefilter 不得从别的档位残留");
            }

            // 显式 SH9：无视觉段 ⇒ 干净空形态（贴图/recipe 全清）
            {
                SkyEnvironmentConfig cfg;
                ApplyEnvironmentSpec(spec, cfg, SkyTechnique::SH9);
                Check(cfg.mode == SkyMode::SHLightOnly, "SH9 ⇒ SHLightOnly");
                Check(cfg.sky_recipe.IsEmpty() && cfg.irradiance_texture.IsEmpty()
                      && cfg.prefilter_texture.IsEmpty(),
                      "SH9 不应带任何视觉/IBL 残留");
                Check(cfg.sky_scale == 2.0f && cfg.track_camera,
                      "[base] 仍适用于 SH9");
            }
        }

        GLogInfo(u8"[11] SkyTechnique 展开 OK");
    }

    if (g_failed)
    {
        GLogError(u8"=== TestEnvironmentAssetURI: %d 处失败 ===", g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestEnvironmentAssetURI: 全部测试通过 ===");
    return 0;
}
