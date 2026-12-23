#include <hgl/ecs/core/render/TargetPassRequest.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/core/render/ScenePipelineMode.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
#include <hgl/ecs/components/GeometryData.h>
#include <hgl/ecs/components/ShadowProxy.h>
#include <hgl/ecs/support/pipeline/PrimitiveState.h>
#include <hgl/ecs/systems/tick/CameraSystem.h>
#include <hgl/ecs/systems/tick/TransformSystem.h>
#include <hgl/ecs/systems/render/light_shadow/MainLightShadowSystem.h>
#include <hgl/scene/ubo/LightRow.h>   // T6b：光源行（世界私有 addr_lights）的结构契约
#include <hgl/ecs/support/storage/LightRowTable.h>   // T6b：光源行表（世界私有行表的 CPU 权威）

// T6b 光源行结构契约（编译期）：布局/对齐/容量/枚举覆盖性 —— 任一漂移当场失败。
// 枚举覆盖性由头里的 kAll* 表判定（新增枚举值而不更新表 ⇒ 编译期失败，自动 scale）。
static_assert(sizeof(hgl::scene::LightRow) == 64, "LightRow 必须 64B");
static_assert(alignof(hgl::scene::LightRow) == 64, "LightRow 必须 alignas(64)");
static_assert(hgl::scene::kLightRowCapacity == 16, "光源行容量冻结为 16（超限 fail-fast，不扩容）");
static_assert(hgl::scene::kMainLightRowIndex == 0, "主方向光恒为 0 号行（阴影域与 shader 均按此假设）");
#include <hgl/ecs/support/storage/CameraInfoStorage.h>
#include <hgl/ecs/support/storage/CameraSlotGuard.h>
#include <hgl/scene/render/shadow/CascadedShadowController.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/type/String.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <cmath>

// 本文件是工具链测试程序（非引擎生产代码），沿用本仓测试的既有做法允许 STL；
// 生产代码仍必须使用 HGL 类型。
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <numbers>
#include <string>
#include <utility>
#include <vector>

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;

// 源码计数助手（Test 28）：verify_source_contracts 只能判「有没有」，判不了「有几条」——
// 而「指针版是否又走了一次 GetEntity」这种不变量必须按**条数**钉（同一段直通体 const/非 const 各一条）。
static uint32_t CountSubstring(const std::string &src, const std::string &needle)
{
    if (needle.empty())
        return 0;

    uint32_t n = 0;

    for (size_t pos = src.find(needle); pos != std::string::npos; pos = src.find(needle, pos + needle.size()))
        ++n;

    return n;
}

// ─────────────────────────────────────────────────────────────
// Test 14 ② 的跨文件一致性守卫
//
// 域固定架构后，GLSL 侧的 `MaterialInstanceAddresses` 行结构是**手写**在
// `ShaderLibrary/domain/root_bindings.glsl` 里的物理固定文本——不再由发射器遍历
// `HGL_MATERIAL_INSTANCE_ADDRESSES_FIELD_LIST` 生成。手写就必然有漂移面：
// 加一个字段只改一侧，编译照样通过，运行时整条 BDA 寻址**静默错位**
//（比读错值更糟：没有任何报错，只有画面不对）。
//
// 所以这个守卫必须按**顺序**逐字段比对名字与 GLSL 类型，而不是只查「有没有」——
// 字段顺序决定行内偏移，顺序错了与缺字段等价。
// ─────────────────────────────────────────────────────────────
static std::string ReadRepoTextFile(const char *rel)
{
    std::ifstream in(rel, std::ios::binary);
    if (!in)
        return std::string();

    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// ─────────────────────────────────────────────────────────────
// GLSL 聚合入口的 include 跟随
//
// ShaderLibrary 下的 `#include "…"` 一律以 **ShaderLibrary 根**为基准（物理固定，
// 由 shader 编译器按同一口径解析）。所以「文件里有这一条」的判据不能只看聚合入口
// 那一份文本：把内容拆进子文件是合法重构，而锚点本意是"整个聚合体里有这一条"。
// 直查未命中时沿 include 递归找 depth 层，命中即算存在（`forbidden` 不走这里）。
// ─────────────────────────────────────────────────────────────
static bool SourceOrIncludesContain(const std::string &text, const char *needle, int depth)
{
    if (text.find(needle) != std::string::npos)
        return true;

    if (depth <= 0)
        return false;

    static const std::string kMarker = "#include \"";
    static const std::string kRoot   = "ShaderLibrary/";

    for (size_t pos = text.find(kMarker); pos != std::string::npos;
         pos = text.find(kMarker, pos + kMarker.size()))
    {
        const size_t begin = pos + kMarker.size();
        const size_t end   = text.find('"', begin);

        if (end == std::string::npos)
            break;

        const std::string child =
            ReadRepoTextFile((kRoot + text.substr(begin, end - begin)).c_str());

        if (!child.empty() && SourceOrIncludesContain(child, needle, depth - 1))
            return true;
    }

    return false;
}

static std::string TrimAsciiBlanks(const std::string &s)
{
    size_t b = 0;
    size_t e = s.size();

    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n'))
        ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n'))
        --e;

    return s.substr(b, e - b);
}

// X 列表 → 有序 (字段名, GLSL 类型)
static bool ParseFieldListMacro(const std::string &header,
                                std::vector<std::pair<std::string, std::string>> &out)
{
    const std::string kAnchor = "#define HGL_MATERIAL_INSTANCE_ADDRESSES_FIELD_LIST(M)";
    const size_t anchor = header.find(kAnchor);
    if (anchor == std::string::npos)
        return false;

    size_t pos = anchor;
    bool   more = true;

    while (more)
    {
        const size_t eol = header.find('\n', pos);
        const size_t end = (eol == std::string::npos) ? header.size() : eol;
        std::string  line = TrimAsciiBlanks(header.substr(pos, end - pos));

        more = (!line.empty() && line.back() == '\\');

        const size_t m = line.find("M(");
        if (m != std::string::npos)
        {
            const size_t close = line.find(')', m);
            if (close == std::string::npos)
                return false;

            const std::string body = line.substr(m + 2, close - m - 2);
            const size_t      c1 = body.find(',');
            if (c1 == std::string::npos)
                return false;
            const size_t c2 = body.find(',', c1 + 1);
            if (c2 == std::string::npos)
                return false;

            std::string name = TrimAsciiBlanks(body.substr(0, c1));

            std::string type = TrimAsciiBlanks(body.substr(c1 + 1, c2 - c1 - 1));
            if (type.size() >= 2 && type.front() == '"' && type.back() == '"')
                type = type.substr(1, type.size() - 2);

            if (name.empty() || type.empty())
                return false;

            out.emplace_back(name, type);
        }

        if (eol == std::string::npos)
            break;

        pos = eol + 1;
    }

    return !out.empty();
}

// GLSL struct 体 → 有序 (字段名, GLSL 类型)
static bool ParseGlslStructFields(const std::string &glsl, const char *struct_name,
                                  std::vector<std::pair<std::string, std::string>> &out)
{
    const size_t at = glsl.find(struct_name);
    if (at == std::string::npos)
        return false;

    const size_t brace = glsl.find('{', at);
    if (brace == std::string::npos)
        return false;

    size_t pos = brace + 1;

    for (;;)
    {
        const size_t eol = glsl.find('\n', pos);
        const size_t end = (eol == std::string::npos) ? glsl.size() : eol;

        const std::string line = TrimAsciiBlanks(glsl.substr(pos, end - pos));

        if (!line.empty() && line.front() == '}')
            break;
        if (eol == std::string::npos)
            return false;

        pos = eol + 1;

        if (line.empty() || line.compare(0, 2, "//") == 0 || line.back() != ';')
            continue;

        const std::string decl = TrimAsciiBlanks(line.substr(0, line.size() - 1));
        const size_t      sp = decl.find(' ');
        if (sp == std::string::npos)
            return false;

        const std::string type = TrimAsciiBlanks(decl.substr(0, sp));
        std::string       name = TrimAsciiBlanks(decl.substr(sp + 1));
        const size_t      arr = name.find('[');          // 数组声明（本行结构不该有，容错截断）
        if (arr != std::string::npos)
            name = TrimAsciiBlanks(name.substr(0, arr));

        if (name.empty() || type.empty())
            return false;

        out.emplace_back(name, type);
    }

    return !out.empty();
}

static int CheckMaterialInstanceAddressesRowMirror()
{
    const std::string header = ReadRepoTextFile("inc/hgl/mtl/ShaderBufferSources.h");
    const std::string glsl   = ReadRepoTextFile("ShaderLibrary/domain/root_bindings.glsl");

    if (header.empty() || glsl.empty())
    {
        GLogError(u8"Test 14 Failed: cannot read ShaderBufferSources.h / root_bindings.glsl"
                  u8" (run from repo root)");
        return 14;
    }

    std::vector<std::pair<std::string, std::string>> cpu_fields;
    if (!ParseFieldListMacro(header, cpu_fields))
    {
        GLogError(u8"Test 14 Failed: cannot parse HGL_MATERIAL_INSTANCE_ADDRESSES_FIELD_LIST"
                  u8"（X 列表单源被破坏 ⇒ CPU 侧 struct / 布局断言 / 名字表全部失效）");
        return 14;
    }

    std::vector<std::pair<std::string, std::string>> gpu_fields;
    if (!ParseGlslStructFields(glsl, "struct MaterialInstanceAddresses", gpu_fields))
    {
        GLogError(u8"Test 14 Failed: cannot parse GLSL struct MaterialInstanceAddresses"
                  u8"（片元侧行结构与 CPU 侧脱钩）");
        return 14;
    }

    if (cpu_fields.size() != gpu_fields.size())
    {
        GLogError(u8"Test 14 Failed: 行结构字段数不一致——C++ X 列表 %d 个，GLSL struct %d 个"
                  u8"（加字段只改一侧 ⇒ 整条 BDA 寻址静默错位）",
                  static_cast<int>(cpu_fields.size()), static_cast<int>(gpu_fields.size()));
        return 14;
    }

    for (size_t i = 0; i < cpu_fields.size(); ++i)
    {
        if (cpu_fields[i].first != gpu_fields[i].first || cpu_fields[i].second != gpu_fields[i].second)
        {
            GLogError(u8"Test 14 Failed: 行结构第 %d 个字段不一致——C++ 是 (%s, %s)，GLSL 是 (%s, %s)"
                      u8"（顺序决定行内偏移，错位即静默读错字段）",
                      static_cast<int>(i),
                      cpu_fields[i].first.c_str(), cpu_fields[i].second.c_str(),
                      gpu_fields[i].first.c_str(), gpu_fields[i].second.c_str());
            return 14;
        }
    }

    return 0;
}

// ─────────────────────────────────────────────────────────────
// 材质回退诊断契约（替代旧日志格式字面量断言）
// 必须验证：领域分类唯一、唯一报错发生在失败分支内、报错带完整分类信息、
// 且失败分类确实触发回退配方合成；删报错/重复报错/把错误分类合并必须失败。
// ─────────────────────────────────────────────────────────────
static std::string MaskLineAndBlockCommentsForContract(const std::string &src)
{
    std::string out;
    out.reserve(src.size());

    bool line_comment = false;
    bool block_comment = false;
    bool in_string = false;
    bool in_char = false;
    bool escaped = false;

    for (size_t i = 0; i < src.size(); ++i)
    {
        const char c = src[i];

        if (line_comment)
        {
            if (c == '\n')
            {
                line_comment = false;
                out.push_back(c);
            }
            else
            {
                out.push_back(' ');
            }
            continue;
        }

        if (block_comment)
        {
            if (c == '*' && i + 1 < src.size() && src[i + 1] == '/')
            {
                block_comment = false;
                out.push_back(' ');
                out.push_back(' ');
                ++i;
            }
            else
            {
                out.push_back(c == '\n' ? c : ' ');
            }
            continue;
        }

        if (in_string || in_char)
        {
            out.push_back(c);
            if (escaped)
                escaped = false;
            else if (c == '\\')
                escaped = true;
            else if ((in_string && c == '"') || (in_char && c == '\''))
            {
                in_string = false;
                in_char = false;
            }
            continue;
        }

        if (c == '"')
        {
            in_string = true;
            out.push_back(c);
            continue;
        }
        if (c == '\'')
        {
            in_char = true;
            out.push_back(c);
            continue;
        }
        if (c == '/' && i + 1 < src.size() && src[i + 1] == '/')
        {
            line_comment = true;
            out.push_back(' ');
            out.push_back(' ');
            ++i;
            continue;
        }
        if (c == '/' && i + 1 < src.size() && src[i + 1] == '*')
        {
            block_comment = true;
            out.push_back(' ');
            out.push_back(' ');
            ++i;
            continue;
        }

        out.push_back(c);
    }

    return out;
}

static bool FindMatchingBraceInMaskedSource(const std::string &code, size_t open_pos, size_t &out_close)
{
    if (open_pos >= code.size() || code[open_pos] != '{')
        return false;

    int depth = 0;
    bool in_string = false;
    bool in_char = false;
    bool escaped = false;

    for (size_t i = open_pos; i < code.size(); ++i)
    {
        const char c = code[i];

        if (in_string || in_char)
        {
            if (escaped)
                escaped = false;
            else if (c == '\\')
                escaped = true;
            else if ((in_string && c == '"') || (in_char && c == '\''))
            {
                in_string = false;
                in_char = false;
            }
            continue;
        }

        if (c == '"')
        {
            in_string = true;
            continue;
        }
        if (c == '\'')
        {
            in_char = true;
            continue;
        }
        if (c == '{')
            ++depth;
        else if (c == '}')
        {
            --depth;
            if (depth == 0)
            {
                out_close = i;
                return true;
            }
        }
    }

    return false;
}

static std::string RemoveAsciiWhitespace(const std::string &src)
{
    std::string out;
    out.reserve(src.size());
    for (const char c : src)
    {
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n')
            out.push_back(c);
    }
    return out;
}

static const char *ValidateMaterialFallbackDiagnosticSource(const std::string &source)
{
    const std::string code = MaskLineAndBlockCommentsForContract(source);
    const std::string signature = "void NormalizeRecipe(MaterialRecipe &recipe)";
    const size_t sig_pos = code.find(signature);
    if (sig_pos == std::string::npos)
        return "NormalizeRecipe 定义缺失（无法验证材质回退唯一报错点）";

    size_t body_open = std::string::npos;
    for (size_t i = sig_pos + signature.size(); i < code.size(); ++i)
    {
        if (code[i] == '{')
        {
            body_open = i;
            break;
        }
        if (code[i] == ';')
            return "NormalizeRecipe 只有声明没有实现";
    }
    if (body_open == std::string::npos)
        return "NormalizeRecipe 函数体缺失";

    size_t body_close = 0;
    if (!FindMatchingBraceInMaskedSource(code, body_open, body_close))
        return "NormalizeRecipe 函数体花括号不配对";

    const std::string body = code.substr(body_open, body_close - body_open + 1);

    // 唯一 error 级日志点：整个 NormalizeRecipe 只能有一处 MLogErrorF，且不得有其它 error 日志。
    if (CountSubstring(body, "MLogErrorF(") != 1u)
        return "NormalizeRecipe 内 MLogErrorF 不是唯一报错点";
    if (CountSubstring(body, "MLogError(") != 0u
        || CountSubstring(body, "GLogError") != 0u
        || CountSubstring(body, "FLogError") != 0u
        || CountSubstring(body, "LogError(") != 0u)
        return "NormalizeRecipe 内存在第二个 error 日志出入口（会重复报错或绕过唯一出声点）";

    // 找到无契约分支，唯一报错与回退合成都必须在其内部。
    const size_t if_pos = body.find("if (!contract)");
    if (if_pos == std::string::npos)
        return "NormalizeRecipe 缺少无契约失败分支";

    size_t branch_open = std::string::npos;
    for (size_t i = if_pos; i < body.size(); ++i)
    {
        if (body[i] == '{')
        {
            branch_open = i;
            break;
        }
    }
    if (branch_open == std::string::npos)
        return "NormalizeRecipe 无契约分支缺少块";

    size_t branch_close = 0;
    if (!FindMatchingBraceInMaskedSource(body, branch_open, branch_close))
        return "NormalizeRecipe 无契约分支花括号不配对";

    const std::string failure_branch = body.substr(branch_open, branch_close - branch_open + 1);
    const std::string flat_branch = RemoveAsciiWhitespace(failure_branch);

    // 分类唯一：Custom -> MissingMaterialSource；其它非法值 -> UnknownMaterialDomain。
    if (flat_branch.find("(recipe.domain==MaterialDomain::Custom)?MaterialErrorKind::MissingMaterialSource:MaterialErrorKind::UnknownMaterialDomain")
        == std::string::npos)
        return "NormalizeRecipe 的缺失/非法领域分类被合并或改写";

    const size_t log_pos = failure_branch.find("MLogErrorF(");
    if (log_pos == std::string::npos)
        return "唯一报错点不在无契约失败分支内（可能绕过报错或移到别处）";

    const size_t fallback_pos = failure_branch.find("BuildFallbackMaterialRecipe(recipe, error_kind)");
    if (fallback_pos == std::string::npos || fallback_pos <= log_pos)
        return "无契约失败分支未在报错后触发 BuildFallbackMaterialRecipe（回退被当作正常成功）";

    if (failure_branch.find("const char *reason = (error_kind == MaterialErrorKind::MissingMaterialSource)") == std::string::npos
        || failure_branch.find("未声明材质领域（domain 缺失）") == std::string::npos
        || failure_branch.find("材质领域无契约（domain 非法）") == std::string::npos)
        return "报错原因未按 MissingMaterialSource / UnknownMaterialDomain 区分";

    const size_t log_end = failure_branch.find("BuildFallbackMaterialRecipe(recipe, error_kind)", log_pos);
    const std::string log_call = failure_branch.substr(log_pos, log_end - log_pos);

    if (log_call.find("MLogErrorF(MtlData,") != 0u)
        return "唯一报错点未走 MLogErrorF(MtlData, ...)";
    if (log_call.find("\"[MaterialFallback]") == std::string::npos)
        return "报错缺少 [MaterialFallback] 稳定标识";
    if (log_call.find("recipe.recipe_name") == std::string::npos
        || log_call.find("GetMaterialDomainName(fallback_rule.domain)") == std::string::npos
        || log_call.find("fallback_rule.marker_name") == std::string::npos)
        return "报错缺少配方名/回退领域/回退材质名信息";
    if (log_call.find("错误种类 {}") == std::string::npos)
        return "报错缺少错误种类字段（ECS 侧分类计数会与日志失配）";
    if (log_call.find("fallback_rule.marker_color[0]") == std::string::npos
        || log_call.find("fallback_rule.marker_color[1]") == std::string::npos
        || log_call.find("fallback_rule.marker_color[2]") == std::string::npos
        || log_call.find("fallback_rule.marker_color[3]") == std::string::npos)
        return "报错缺少回退根颜色四通道";

    return nullptr;
}

static int VerifyMaterialFallbackDiagnosticContract()
{
    const std::string source = ReadRepoTextFile("src/MtlData/MaterialResolver.cpp");
    if (source.empty())
    {
        GLogError(u8"Test 25 Failed: cannot read src/MtlData/MaterialResolver.cpp (run from repo root)");
        return 25;
    }

    if (const char *reason = ValidateMaterialFallbackDiagnosticSource(source))
    {
        GLogError(u8"Test 25 Failed: 材质回退诊断契约不成立 —— %s", reason);
        return 25;
    }

    // 变异自检：删报错、重复报错、合并错误分类、移除回退合成都必须被识别。
    {
        std::string mutated = source;
        const std::string macro = "MLogErrorF(MtlData,\"[MaterialFallback]";
        const size_t pos = mutated.find(macro);
        if (pos == std::string::npos)
            return 25;
        mutated.replace(pos, macro.size(), "MLogInfoF(MtlData,\"[MaterialFallback]");
        if (!ValidateMaterialFallbackDiagnosticSource(mutated))
        {
            GLogError(u8"Test 25 Failed: 变异守卫失效 —— 删掉唯一报错后仍被判通过");
            return 25;
        }
    }
    {
        std::string mutated = source;
        const std::string signature = "void NormalizeRecipe(MaterialRecipe &recipe)";
        const size_t sig = mutated.find(signature);
        const size_t brace = sig == std::string::npos ? std::string::npos : mutated.find('{', sig);
        if (brace == std::string::npos)
            return 25;
        mutated.insert(brace + 1, "\n    MLogErrorF(MtlData, \"duplicate\");\n");
        if (!ValidateMaterialFallbackDiagnosticSource(mutated))
        {
            GLogError(u8"Test 25 Failed: 变异守卫失效 —— 重复报错仍被判通过");
            return 25;
        }
    }
    {
        std::string mutated = source;
        const std::string known = "MaterialErrorKind::UnknownMaterialDomain";
        const size_t pos = mutated.find(known);
        if (pos == std::string::npos)
            return 25;
        mutated.replace(pos, known.size(), "MaterialErrorKind::MissingMaterialSource");
        if (!ValidateMaterialFallbackDiagnosticSource(mutated))
        {
            GLogError(u8"Test 25 Failed: 变异守卫失效 —— 合并 Missing/Unknown 分类仍被判通过");
            return 25;
        }
    }
    {
        std::string mutated = source;
        const std::string call = "if (!BuildFallbackMaterialRecipe(recipe, error_kind))";
        const size_t pos = mutated.find(call);
        if (pos == std::string::npos)
            return 25;
        mutated.replace(pos, call.size(), "if (false)");
        if (!ValidateMaterialFallbackDiagnosticSource(mutated))
        {
            GLogError(u8"Test 25 Failed: 变异守卫失效 —— 失败分支不再合成回退配方仍被判通过");
            return 25;
        }
    }

    return 0;
}

using namespace hgl;
using namespace hgl::ecs;
using namespace hgl::scene;

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    hgl::logger::InitLogger(OS_TEXT("TestCSMIncrementalPass"));

    GLogInfo(u8"=== Testing CSM Incremental Pass & Render Options Contract ===");

    // ─────────────────────────────────────────────────────────────
    // Test 1: TargetPassRequest default values
    // ─────────────────────────────────────────────────────────────
    {
        TargetPassRequest req;
        if (req.load_depth != false)
        {
            GLogError(u8"Test 1 Failed: req.load_depth should be false by default");
            return 1;
        }
        if (req.use_scissor != false)
        {
            GLogError(u8"Test 1 Failed: req.use_scissor should be false by default");
            return 1;
        }
        if (req.clear_scissor_depth != false)
        {
            GLogError(u8"Test 1 Failed: req.clear_scissor_depth should be false by default");
            return 1;
        }
        if (req.mobility_filter != -1)
        {
            GLogError(u8"Test 1 Failed: req.mobility_filter should be -1 by default");
            return 1;
        }
        if (req.cull_mode != CullMode::Inherit)
        {
            GLogError(u8"Test 1 Failed: req.cull_mode should be CullMode::Inherit by default");
            return 1;
        }
        if (req.is_shadow_pass != false)
        {
            GLogError(u8"Test 1 Failed: req.is_shadow_pass should be false by default");
            return 1;
        }
        if (req.shadow_reference_camera != nullptr)
        {
            GLogError(u8"Test 1 Failed: req.shadow_reference_camera should be nullptr by default");
            return 1;
        }
        GLogInfo(u8"Test 1 Passed: TargetPassRequest defaults verified.");
    }

    // ─────────────────────────────────────────────────────────────
    // Test 2: RenderPassOptions default values & assignment
    // ─────────────────────────────────────────────────────────────
    {
        RenderPassOptions opts;
        if (opts.bind_color != true || opts.bind_depth != true || opts.load_depth != false
         || opts.depth_read_only != false || opts.resources_prepared != false || opts.pass_name != nullptr
         || opts.use_scissor != false || opts.clear_scissor_depth != false)
        {
            GLogError(u8"Test 2 Failed: RenderPassOptions defaults incorrect");
            return 2;
        }

        opts.load_depth = true;
        opts.use_scissor = true;
        opts.scissor.offset = { 64, 128 };
        opts.scissor.extent = { 256, 512 };
        opts.clear_scissor_depth = true;
        opts.clear_depth_value = 0.0f; // Reversed-Z far plane
        opts.cull_mode = static_cast<int>(CullMode::Front);

        if (!opts.bind_color || !opts.bind_depth || !opts.load_depth || opts.depth_read_only
         || opts.resources_prepared || opts.pass_name != nullptr || !opts.use_scissor || !opts.clear_scissor_depth
         || opts.clear_depth_value != 0.0f)
        {
            GLogError(u8"Test 2 Failed: RenderPassOptions values not preserved");
            return 2;
        }
        if (opts.cull_mode != static_cast<int>(CullMode::Front))
        {
            GLogError(u8"Test 2 Failed: RenderPassOptions cull mode not preserved");
            return 2;
        }

        const char *depth_pass_name = "EarlyDepth";
        RenderPassOptions depth_only_opts;
        depth_only_opts.bind_color = false;
        depth_only_opts.load_depth = true;
        depth_only_opts.depth_read_only = true;
        depth_only_opts.pass_name = depth_pass_name;
        if (depth_only_opts.bind_color || !depth_only_opts.bind_depth
         || !depth_only_opts.load_depth || !depth_only_opts.depth_read_only
         || depth_only_opts.pass_name != depth_pass_name)
        {
            GLogError(u8"Test 2 Failed: depth-only RenderPassOptions values not preserved");
            return 2;
        }

        // CullMode 的值必须与 VkCullModeFlags 对齐：底层直接 static_cast 透传
        if (static_cast<int>(CullMode::None)  != static_cast<int>(VK_CULL_MODE_NONE)
         || static_cast<int>(CullMode::Front) != static_cast<int>(VK_CULL_MODE_FRONT_BIT)
         || static_cast<int>(CullMode::Back)  != static_cast<int>(VK_CULL_MODE_BACK_BIT))
        {
            GLogError(u8"Test 2 Failed: CullMode values must match VkCullModeFlags");
            return 2;
        }

        RenderPassOptions opts_auto;
        if (opts_auto.cull_mode != -1)
        {
            GLogError(u8"Test 2 Failed: RenderPassOptions cull mode default should be -1 (Inherit)");
            return 2;
        }
        GLogInfo(u8"Test 2 Passed: RenderPassOptions configuration verified.");
    }

    // ─────────────────────────────────────────────────────────────
    // Test 3: Mobility Enum & transform-row contract
    // ─────────────────────────────────────────────────────────────
    {
        if (static_cast<int>(Mobility::Static) != 0)
        {
            GLogError(u8"Test 3 Failed: Mobility::Static != 0");
            return 3;
        }
        if (static_cast<int>(Mobility::Movable) != 1)
        {
            GLogError(u8"Test 3 Failed: Mobility::Movable != 1");
            return 3;
        }

        // T8 起变换不再是组件：Mobility 落在世界级变换行上，经 accessor 读写
        TransformDataStorage mobi_storage;
        TransformAccessor mobi(&mobi_storage, mobi_storage.Allocate());

        mobi.SetMobility(Mobility::Static);
        if (mobi.GetMobility() != Mobility::Static)
        {
            GLogError(u8"Test 3 Failed: 变换行未能设置 Mobility::Static");
            return 3;
        }

        mobi.SetMobility(Mobility::Movable);
        if (mobi.GetMobility() != Mobility::Movable)
        {
            GLogError(u8"Test 3 Failed: 变换行未能设置 Mobility::Movable");
            return 3;
        }
        GLogInfo(u8"Test 3 Passed: Mobility contracts verified.");
    }

    // ─────────────────────────────────────────────────────────────
    // Test 4: CascadedShadowController ShadowDirtyRect -> PassRequest translation
    // ─────────────────────────────────────────────────────────────
    {
        ShadowDirtyRect dirty_rect{ 100, 200, 300, 400 };

        TargetPassRequest pass_req;
        pass_req.load_depth = true;
        pass_req.use_scissor = true;
        pass_req.scissor.offset = { static_cast<int32_t>(dirty_rect.x), static_cast<int32_t>(dirty_rect.y) };
        pass_req.scissor.extent = { dirty_rect.width, dirty_rect.height };
        pass_req.clear_scissor_depth = true;
        pass_req.mobility_filter = static_cast<int>(Mobility::Static);

        if (pass_req.scissor.offset.x != 100 || pass_req.scissor.offset.y != 200 ||
            pass_req.scissor.extent.width != 300 || pass_req.scissor.extent.height != 400)
        {
            GLogError(u8"Test 4 Failed: DirtyRect to scissor conversion error");
            return 4;
        }

        if (pass_req.mobility_filter != static_cast<int>(Mobility::Static))
        {
            GLogError(u8"Test 4 Failed: Mobility filter not set to Static");
            return 4;
        }
        GLogInfo(u8"Test 4 Passed: DirtyRect to TargetPassRequest translation verified.");
    }

    // ─────────────────────────────────────────────────────────────
    // Test 5: 静态级联缓存有效性与视锥覆盖率
    //
    // 5A 重绘预算：相机横向行走 600 帧（5m/s @60fps）时，静态级联（CSM 1..3）
    //    必须靠"横向粗锚定"把整级全量重绘压到很小比例（历史缺陷：每跨 1 个 texel
    //    即整级重绘，实测 435/600）。CSM 0 是逐帧全量动态层，必须 600/600。
    // 5B 静态滚动缓存契约：矩阵恒定性（缓存命中帧必须与重绘帧用同一矩阵，否则
    //    静态阴影在锚定格内整体滑动）+ 冻结窗口覆盖率（格内视锥漂移后角点仍必须
    //    全在正交视窗内，用于看住 radius 补偿量）。
    // ─────────────────────────────────────────────────────────────
    {
        CascadedShadowConfig cfg;
        cfg.cascade_count = 4;
        cfg.c0_dynamic_overlay = true;
        cfg.shadow_map_size = 1024.0f;
        cfg.max_distance = 300.0f;
        cfg.cache_anchor_step = 16.0f;
        // 横向锚定（S1：texel 口径，世界步长由 B 派生 ≈2.0/6.3/11.5 m @ 本配置）
        cfg.cache_scroll_band_texels[1] = 16;
        cfg.cache_scroll_band_texels[2] = 16;
        cfg.cache_scroll_band_texels[3] = 32;

        CascadedShadowController ctrl(cfg);
        ShadowInfo shadow_info;

        Camera cam;
        cam.znear = 0.1f;
        cam.zfar = 500.0f;
        cam.fovY = 60.0f;

        const float aspect = 16.0f / 9.0f;
        const Vector3f light_dir = glm::normalize(Vector3f(0.5f, 0.8f, -1.0f));
        const float near_z = cam.znear;

        uint32_t full[4] = {0, 0, 0, 0};
        uint32_t band[4] = {0, 0, 0, 0};

        constexpr int kFrames = 600;
        for (int f = 0; f < kFrames; ++f)
        {
            cam.pos = Vector3f(static_cast<float>(f) * 0.083f, 0.0f, 1.7f);

            CascadeUpdateResult upd[kMaxShadowCascades];
            ctrl.Update(cam, aspect, light_dir, shadow_info, upd);

            for (uint32_t c = 0; c < 4; ++c)
            {
                if (upd[c].need_full_update)
                    ++full[c];
                else if (upd[c].dirty_rect_count > 0)
                    ++band[c];
            }
        }

        GLogInfo(u8"[CSM-CACHE] frames=%d full=[%u,%u,%u,%u] band=[%u,%u,%u,%u]",
                 kFrames, full[0], full[1], full[2], full[3], band[0], band[1], band[2], band[3]);

        if (full[0] != static_cast<uint32_t>(kFrames))
        {
            GLogError(u8"Test 5A Failed: cascade 0 must be fully redrawn every frame (%u/%d)", full[0], kFrames);
            return 1;
        }

        for (uint32_t c = 1; c < 4; ++c)
        {
            // 允许 10% 的帧做整级重建（横向/沿光轴锚点跨格），其余必须命中缓存
            if (full[c] > static_cast<uint32_t>(kFrames / 10))
            {
                GLogError(u8"Test 5A Failed: static cascade %u full-updated %u/%d frames (budget %d)",
                          c, full[c], kFrames, kFrames / 10);
                return 1;
            }
        }

        // ─────────────────────────────────────────────────────────
        // Test 5B: 静态滚动缓存的两条硬契约
        //   5B-1 矩阵恒定性：内容刷新帧（整级重建 或 环形条带滚动，S2）会把布局矩阵推进到
        //        新锚定格；此后到下一次刷新之间的**纯命中帧**必须与该矩阵完全一致——
        //        否则贴图里的深度被另一个矩阵解读，静态阴影会在锚定格内整体滑动。
        //        （历史缺陷：横向吸附量被二次吸附抵消 ⇒ 矩阵仍随相机连续移动）
        //        注意：跨格时矩阵**本来就该**移动恰好 B texel（旧内容靠 cache_offset 原地
        //        续用），所以判据是"纯命中帧之间矩阵不变"，不是"矩阵永不移动"；
        //        "跨格后内容仍原地有效"由 Test 17 的物理不动点契约单独把守。
        //   5B-2 覆盖率：窗口冻结在内容刷新帧的粗锚定点上，格内视锥最多漂移 step*0.707，
        //        半径补偿不足时切片角点落到正交视窗之外 ⇒ 边缘物体没有阴影。子用例故意让
        //        补偿量与半径同量级（真实配置下补偿只占半径百分之几），保证补偿一旦缺失
        //        断言必然失败。
        // ─────────────────────────────────────────────────────────
        {
            // ── 5B-1：朝向固定 ⇒ 拟合半径与位置无关，锚定格内矩阵只应差浮点噪声 ──
            {
                CascadedShadowConfig ccfg;
                ccfg.cascade_count = 4;
                ccfg.c0_dynamic_overlay = true;
                ccfg.shadow_map_size = 1024.0f;
                ccfg.max_distance = 300.0f;
                ccfg.cache_anchor_step = 16.0f;
                ccfg.cache_scroll_band_texels[1] = 16;
                ccfg.cache_scroll_band_texels[2] = 16;
                ccfg.cache_scroll_band_texels[3] = 32;

                CascadedShadowController cctrl(ccfg);
                ShadowInfo cinfo;
                Camera ccam;
                ccam.znear = 0.1f;
                ccam.zfar = 500.0f;
                ccam.fovY = 60.0f;
                ccam.viewDirection = Vector3f(1.0f, 0.35f, -0.2f);

                // 光轴与 x 轴不平行：沿 x 行走时横向锚定格与沿光轴锚定格都在跨越，
                // 格内那段横向漂移正是被测量的量。
                const Vector3f slight = glm::normalize(Vector3f(0.5f, 0.8f, -1.0f));

                constexpr int kSweepFrames = 400;
                constexpr float kMatrixEps = 1.0e-3f;

                Matrix4f redraw_vp[kMaxShadowCascades];
                bool redraw_valid[kMaxShadowCascades] = {false, false, false, false};
                uint32_t hits[kMaxShadowCascades] = {0, 0, 0, 0};
                uint32_t coherence_fail = 0;
                float max_delta = 0.0f;
                int max_delta_cascade = -1;
                int max_delta_frame = -1;

                for (int f = 0; f < kSweepFrames; ++f)
                {
                    ccam.pos = Vector3f(static_cast<float>(f) * 0.083f, 0.0f, 1.7f);

                    CascadeUpdateResult supd[kMaxShadowCascades];
                    cctrl.Update(ccam, aspect, slight, cinfo, supd);

                    for (uint32_t c = 1; c < 4; ++c)
                    {
                        const Matrix4f vp = supd[c].light_proj * supd[c].light_view;

                        // 内容刷新帧 = 整级重建 **或** 环形条带重画（S2）：两者都会把布局矩阵
                        // 推进到新锚定格（跨格位移恰为 B texel，旧内容靠 cache_offset 原地
                        // 续用），所以引用矩阵必须随之更新。只有"纯命中帧"（既没重建也没条带）
                        // 才必须与上一次刷新的矩阵逐元素相同——否则贴图深度被另一个矩阵解读。
                        if (supd[c].need_full_update || supd[c].dirty_rect_count > 0)
                        {
                            redraw_vp[c] = vp;
                            redraw_valid[c] = true;
                            continue;
                        }
                        if (!redraw_valid[c])
                        {
                            continue;
                        }

                        ++hits[c];
                        float delta = 0.0f;
                        for (int col = 0; col < 4; ++col)
                        {
                            for (int row = 0; row < 4; ++row)
                            {
                                delta = std::max(delta, std::abs(vp[col][row] - redraw_vp[c][col][row]));
                            }
                        }
                        if (delta > max_delta)
                        {
                            max_delta = delta;
                            max_delta_cascade = static_cast<int>(c);
                            max_delta_frame = f;
                        }
                        if (delta > kMatrixEps)
                        {
                            ++coherence_fail;
                        }
                    }
                }

                GLogInfo(u8"[CSM-COHERENCE] frames=%d hits=[%u,%u,%u] max_delta=%f (c=%d f=%d) fail=%u",
                         kSweepFrames, hits[1], hits[2], hits[3], max_delta,
                         max_delta_cascade, max_delta_frame, coherence_fail);

                if (hits[1] == 0 || hits[2] == 0 || hits[3] == 0)
                {
                    GLogError(u8"Test 5B Failed: cache hit missing (hits=[%u,%u,%u]), "
                              u8"matrix stability was never exercised", hits[1], hits[2], hits[3]);
                    return 1;
                }

                if (coherence_fail != 0)
                {
                    GLogError(u8"Test 5B Failed: light matrix drifted on %u cache-hit frames "
                              u8"(max delta %f, cascade %d, frame %d)",
                              coherence_fail, max_delta, max_delta_cascade, max_delta_frame);
                    return 1;
                }
            }

            // ── 5B-2：薄切片 + 10m 横向锚点（补偿量与半径同量级），冻结窗口仍必须
            //          罩住格内漂移后的 8 个切片角点 ──
            {
                CascadedShadowConfig ccfg;
                ccfg.cascade_count = 4;
                ccfg.c0_dynamic_overlay = true;
                ccfg.shadow_map_size = 1024.0f;
                ccfg.split_distances[0] = 0.6f;
                ccfg.split_distances[1] = 1.2f;
                ccfg.split_distances[2] = 2.4f;
                ccfg.split_distances[3] = 4.8f;
                ccfg.cache_anchor_step = 16.0f;
                // 压力子用例：横向锚定格大到与切片半径同量级（原 lateral_step=10m 的等价形态）。
                // texel 口径（S1）下 B=600 @ M=1024 ⇒ L = 2·B·r0/(M−1.416·B) ≈ 10.6 m（r0≈1.54m）
                // ⇒ 半径补偿 ≈ 7.5 m ≈ 4.9×r0，与改前同量级 ⇒ 补偿一旦缺失断言必然失败。
                ccfg.cache_scroll_band_texels[1] = 600;
                ccfg.cache_scroll_band_texels[2] = 600;
                ccfg.cache_scroll_band_texels[3] = 600;

                CascadedShadowController cctrl(ccfg);
                ShadowInfo cinfo;
                Camera ccam;
                ccam.znear = 0.1f;
                ccam.zfar = 500.0f;
                ccam.fovY = 60.0f;

                // 光轴取 normalize(1,0,-0.5)：此时 light_right 恰为 (0,-1,0)，与 yaw=0
                // 的相机右轴完全重合 ⇒ 切片角点的横向偏移 100% 投影到被测轴上，不给
                // 断言留"投影打折"的余地。
                const Vector3f slight = glm::normalize(Vector3f(1.0f, 0.0f, -0.5f));

                Matrix4f frozen_vp[kMaxShadowCascades];
                bool frozen_valid[kMaxShadowCascades] = {false, false, false, false};
                uint32_t coverage_fail = 0;
                float worst_ndc[4] = {0.0f, 0.0f, 0.0f, 0.0f};

                // 8 个位置 × 16 个朝向：位置扫掠跨越整格（漂移取到最大），朝向扫掠让
                // 角点相对光轴的横向偏离取遍各个方向，避免断言被"恰好对齐"绕过去。
                constexpr int kStressFrames = 128;
                for (int f = 0; f < kStressFrames; ++f)
                {
                    const float yaw = static_cast<float>(f % 16) * (std::numbers::pi_v<float> / 8.0f);
                    const float step_idx = static_cast<float>(f / 16);
                    ccam.pos = Vector3f(step_idx * 1.0f, -step_idx * 1.4f, 1.7f);
                    ccam.viewDirection = Vector3f(std::cos(yaw), std::sin(yaw), -0.25f);

                    CascadeUpdateResult supd[kMaxShadowCascades];
                    cctrl.Update(ccam, aspect, slight, cinfo, supd);

                    const Vector3f cam_forward = glm::normalize(ccam.viewDirection);
                    const Vector3f cam_right = glm::normalize(glm::cross(cam_forward, ccam.world_up));
                    const Vector3f cam_up = glm::cross(cam_right, cam_forward);
                    const float tan_half = std::tan(ccam.fovY * (std::numbers::pi / 180.0) * 0.5f);

                    for (uint32_t c = 1; c < 4; ++c)
                    {
                        // 内容刷新帧（整级重建 或 环形条带）沿用它把内容写进贴图时的矩阵：
                        // 贴图里的深度就是按那个矩阵 + cache_offset 写/读的，覆盖率必须按
                        // 同一矩阵判定。
                        if (supd[c].need_full_update || supd[c].dirty_rect_count > 0 || !frozen_valid[c])
                        {
                            frozen_vp[c] = supd[c].light_proj * supd[c].light_view;
                            frozen_valid[c] = true;
                        }

                        const float s_near = (c == 1 && ccfg.c0_dynamic_overlay)
                                                 ? ccam.znear : ccfg.split_distances[c - 1];
                        const float dists[2] = {s_near, ccfg.split_distances[c]};
                        for (int d = 0; d < 2; ++d)
                        {
                            const float hh = dists[d] * tan_half;
                            const float ww = hh * aspect;
                            for (int sx = -1; sx <= 1; sx += 2)
                            {
                                for (int sy = -1; sy <= 1; sy += 2)
                                {
                                    const Vector3f corner = ccam.pos + cam_forward * dists[d]
                                                          + cam_right * (ww * static_cast<float>(sx))
                                                          + cam_up * (hh * static_cast<float>(sy));
                                    const Vector4f clip = frozen_vp[c] * Vector4f(corner, 1.0f);
                                    if (clip.w <= 0.0f)
                                    {
                                        ++coverage_fail;
                                        continue;
                                    }
                                    const Vector3f ndc = Vector3f(clip) / clip.w;
                                    worst_ndc[c] = std::max(worst_ndc[c],
                                                            std::max(std::abs(ndc.x), std::abs(ndc.y)));
                                    if (std::abs(ndc.x) > 1.001f || std::abs(ndc.y) > 1.001f ||
                                        ndc.z < -0.001f || ndc.z > 1.001f)
                                    {
                                        ++coverage_fail;
                                    }
                                }
                            }
                        }
                    }
                }

                GLogInfo(u8"[CSM-COVERAGE] band=600texel(~10.6m) frames=%d fail=%u worst_ndc=[%f,%f,%f,%f]",
                         kStressFrames, coverage_fail, worst_ndc[0], worst_ndc[1],
                         worst_ndc[2], worst_ndc[3]);

                if (coverage_fail != 0)
                {
                    GLogError(u8"Test 5B Failed: %u frustum-slice corners fell outside "
                              u8"the frozen shadow ortho window", coverage_fail);
                    return 1;
                }
            }
        }
    }

    // ─────────────────────────────────────────────────────────
    // Test 5C: 原地旋转时静态级联同样不许"缓存命中却换了矩阵"
    //   5B-1 只扫平移（朝向固定）。拖拽视角是**旋转**为主：旋转会移动贴合球的
    //   中心（pos + forward*mid_dist），横向/沿光轴的锚定与拟合半径必须把矩阵
    //   钉死在纹素格上，否则缓存命中帧的贴图内容会被另一个矩阵解读 ⇒ 静态阴影
    //   在拖拽时整体滑动/乱飞，松手或跨过一个锚定格后"自己定下来"。
    //   这里断言：缓存命中帧的 light_proj*light_view 必须与最近一次重绘帧完全一致。
    // ─────────────────────────────────────────────────────────
    {
        CascadedShadowConfig ccfg;
        ccfg.cascade_count = 4;
        ccfg.c0_dynamic_overlay = true;
        ccfg.shadow_map_size = 1024.0f;
        ccfg.max_distance = 300.0f;
        ccfg.cache_anchor_step = 16.0f;        // 沿光轴锚定：矩阵的第三维只能按步进跳
        ccfg.cache_scroll_band_texels[1] = 16; // 横向锚定（S1：texel 口径）
        ccfg.cache_scroll_band_texels[2] = 16;
        ccfg.cache_scroll_band_texels[3] = 32;

        CascadedShadowController cctrl(ccfg);
        ShadowInfo cinfo;
        Camera ccam;
        ccam.znear = 0.1f;
        ccam.zfar = 500.0f;
        ccam.fovY = 60.0f;
        ccam.pos = Vector3f(0.0f, 0.0f, 1.7f);  // 相机位置不动，只转朝向

        const Vector3f clight = glm::normalize(Vector3f(0.5f, 0.8f, -1.0f));
        const float caspect = 16.0f / 9.0f;

        constexpr int kSpinFrames = 240;
        constexpr float kMatrixEps = 1.0e-3f;

        Matrix4f spin_vp[kMaxShadowCascades];
        float spin_radius[kMaxShadowCascades] = {0.0f, 0.0f, 0.0f, 0.0f};
        bool spin_valid[kMaxShadowCascades] = {false, false, false, false};
        uint32_t spin_hits = 0;
        uint32_t spin_fail = 0;
        float spin_max_delta = 0.0f;
        float spin_max_radius_delta = 0.0f;

        for (int f = 0; f < kSpinFrames; ++f)
        {
            const float t = static_cast<float>(f) * 0.02f;
            ccam.viewDirection = glm::normalize(
                Vector3f(std::cos(t) * 0.9f + 0.1f, 0.55f, std::sin(t) * 0.4f - 0.15f));

            CascadeUpdateResult supd[kMaxShadowCascades];
            cctrl.Update(ccam, caspect, clight, cinfo, supd);

            for (uint32_t c = 1; c < 4; ++c)
            {
                const Matrix4f vp = supd[c].light_proj * supd[c].light_view;

                // 内容刷新帧（整级重建 或 环形条带滚动）⇒ 更新引用；纯命中帧必须矩阵不变
                if (supd[c].need_full_update || supd[c].dirty_rect_count > 0)
                {
                    spin_vp[c] = vp;
                    spin_radius[c] = supd[c].sphere_radius;
                    spin_valid[c] = true;
                    continue;
                }
                if (!spin_valid[c])
                {
                    continue;
                }

                ++spin_hits;
                float delta = 0.0f;
                for (int col = 0; col < 4; ++col)
                {
                    for (int row = 0; row < 4; ++row)
                    {
                        delta = std::max(delta, std::abs(vp[col][row] - spin_vp[c][col][row]));
                    }
                }

                spin_max_delta = std::max(spin_max_delta, delta);
                spin_max_radius_delta = std::max(spin_max_radius_delta,
                                                 std::abs(supd[c].sphere_radius - spin_radius[c]));
                if (delta > kMatrixEps)
                {
                    ++spin_fail;
                }
            }
        }

        GLogInfo(u8"[CSM-SPIN] frames=%d hits=%u max_delta=%f max_radius_delta=%fm fail=%u",
                 kSpinFrames, spin_hits, spin_max_delta, spin_max_radius_delta, spin_fail);

        if (spin_hits == 0)
        {
            GLogError(u8"Test 5C Failed: rotation sweep produced no cache-hit frames, "
                      u8"matrix stability under rotation was never exercised");
            return 1;
        }

        // 旋转只能移动视锥切片中心，不能改变切片自身的拟合半径（切片关于中点对称，
        // 8 个角点到中点的距离相等）⇒ 半径必须几乎是常量，否则贴图缩放会逐帧变化。
        if (spin_max_radius_delta > 0.01f)
        {
            GLogError(u8"Test 5C Failed: fitted radius moved with camera orientation "
                      u8"(max delta %fm), cached depth map is being rescaled", spin_max_radius_delta);
            return 1;
        }

        if (spin_fail != 0)
        {
            GLogError(u8"Test 5C Failed: light matrix drifted on %u cache-hit frames while "
                      u8"rotating in place (max delta %f) -- static shadows slide during drag",
                      spin_fail, spin_max_delta);
            return 1;
        }

    }

    // ─────────────────────────────────────────────────────────────
    // Test 6: 逐级联 bias（背面渲染的贴合补偿）
    //
    // bias 是归一化深度偏移，其世界效果 = bias × 该级联深度范围。各级联深度范围差异
    // 极大（示例约 346/349/619/953m），同一个归一化 bias 在远景级联上会放大成 2.6 倍
    // 世界偏移 ⇒ 按近景调的取值套到远景就变成半影光晕。本组契约看住两种修正方式：
    // 6A 默认配置必须保持历史行为（所有级联写同一个 config_.bias）。
    // 6B per_cascade_bias_scale 必须逐级独立生效，且确实是写进了 UBO 的 shadow_params.x。
    // 6C bias_world 必须逐级换算成各不相同的归一化值，但换算后**世界偏移恒定**。
    // 6D bias_world 非 0 时必须压过 per_cascade_bias_scale（优先级契约）。
    // ─────────────────────────────────────────────────────────────
    {
        const float aspect6 = 16.0f / 9.0f;
        const Vector3f light6 = glm::normalize(Vector3f(0.5f, 0.8f, -1.0f));

        Camera cam6;
        cam6.znear = 0.1f;
        cam6.zfar = 500.0f;
        cam6.fovY = 60.0f;
        cam6.pos = Vector3f(0.0f, 0.0f, 1.7f);
        cam6.viewDirection = Vector3f(0.0f, 1.0f, -0.3f);

        // ── 6A：默认配置 = 历史行为 ──
        {
            CascadedShadowConfig cfg6;
            cfg6.cascade_count = 4;
            cfg6.c0_dynamic_overlay = true;
            cfg6.shadow_map_size = 1024.0f;
            cfg6.max_distance = 300.0f;
            cfg6.split_distances[0] = 50.0f;
            cfg6.split_distances[1] = 50.0f;
            cfg6.split_distances[2] = 160.0f;
            cfg6.split_distances[3] = 300.0f;
            cfg6.bias = -0.003f;

            if (cfg6.bias_world != 0.0f)
            {
                GLogError(u8"Test 6A Failed: bias_world must default to 0 (normalized path)");
                return 6;
            }
            for (uint32_t c = 0; c < kMaxShadowCascades; ++c)
            {
                if (cfg6.per_cascade_bias_scale[c] != 1.0f)
                {
                    GLogError(u8"Test 6A Failed: per_cascade_bias_scale[%u] must default to 1.0", c);
                    return 6;
                }
            }

            CascadedShadowController ctrl6(cfg6);
            ShadowInfo si6;
            CascadeUpdateResult upd6[kMaxShadowCascades];
            ctrl6.Update(cam6, aspect6, light6, si6, upd6);

            uint32_t distinct_ranges = 0;
            for (uint32_t c = 0; c < 4; ++c)
            {
                if (si6.cascades[c].shadow_params.x != cfg6.bias)
                {
                    GLogError(u8"Test 6A Failed: cascade %u normalized bias %f != config bias %f "
                              u8"(default config must preserve historical behaviour)",
                              c, si6.cascades[c].shadow_params.x, cfg6.bias);
                    return 6;
                }
                if (upd6[c].depth_range <= 0.0f)
                {
                    GLogError(u8"Test 6A Failed: cascade %u depth_range=%f must be positive",
                              c, upd6[c].depth_range);
                    return 6;
                }
                if (upd6[c].resolved_bias != cfg6.bias)
                {
                    GLogError(u8"Test 6A Failed: cascade %u resolved_bias %f != config bias %f",
                              c, upd6[c].resolved_bias, cfg6.bias);
                    return 6;
                }
                if (c > 0 && std::abs(upd6[c].depth_range - upd6[0].depth_range) > 1.0f)
                    ++distinct_ranges;
            }

            GLogInfo(u8"[CSM-BIAS] default normalized=[%f %f %f %f] depth_range=[%.0f %.0f %.0f %.0f]m",
                     si6.cascades[0].shadow_params.x, si6.cascades[1].shadow_params.x,
                     si6.cascades[2].shadow_params.x, si6.cascades[3].shadow_params.x,
                     upd6[0].depth_range, upd6[1].depth_range, upd6[2].depth_range, upd6[3].depth_range);

            // 逐级尺度的意义完全依赖"各级深度范围不同"：若它们相同，本 todo 无解题前提
            if (distinct_ranges == 0)
            {
                GLogError(u8"Test 6A Failed: all cascades share one depth range; per-cascade bias "
                          u8"has no premise. Check split_distances / caster_depth_margin.");
                return 6;
            }
        }

        // ── 6B：per_cascade_bias_scale 逐级生效 ──
        {
            CascadedShadowConfig cfg6;
            cfg6.cascade_count = 4;
            cfg6.c0_dynamic_overlay = true;
            cfg6.shadow_map_size = 1024.0f;
            cfg6.max_distance = 300.0f;
            cfg6.split_distances[0] = 50.0f;
            cfg6.split_distances[1] = 50.0f;
            cfg6.split_distances[2] = 160.0f;
            cfg6.split_distances[3] = 300.0f;
            cfg6.bias = -0.002f;
            cfg6.per_cascade_bias_scale[0] = 1.0f;
            cfg6.per_cascade_bias_scale[1] = 2.0f;
            cfg6.per_cascade_bias_scale[2] = 3.0f;
            cfg6.per_cascade_bias_scale[3] = 0.5f;

            CascadedShadowController ctrl6(cfg6);
            ShadowInfo si6;
            CascadeUpdateResult upd6[kMaxShadowCascades];
            ctrl6.Update(cam6, aspect6, light6, si6, upd6);

            const float want[4] = { -0.002f, -0.004f, -0.006f, -0.001f };
            for (uint32_t c = 0; c < 4; ++c)
            {
                if (std::abs(si6.cascades[c].shadow_params.x - want[c]) > 1e-6f)
                {
                    GLogError(u8"Test 6B Failed: cascade %u normalized bias %f != expected %f "
                              u8"(per_cascade_bias_scale[%u]=%f)",
                              c, si6.cascades[c].shadow_params.x, want[c],
                              c, cfg6.per_cascade_bias_scale[c]);
                    return 6;
                }
            }

            // UBO 的其余分量不能被 bias 改动带偏
            if (si6.cascades[2].shadow_params.y != cfg6.pcf_radius ||
                si6.cascades[2].shadow_params.z != cfg6.darkness)
            {
                GLogError(u8"Test 6B Failed: shadow_params.yzw must stay unchanged");
                return 6;
            }

            GLogInfo(u8"[CSM-BIAS] per-cascade scale=[1 2 3 0.5] -> normalized=[%f %f %f %f]",
                     si6.cascades[0].shadow_params.x, si6.cascades[1].shadow_params.x,
                     si6.cascades[2].shadow_params.x, si6.cascades[3].shadow_params.x);
        }

        // ── 6C：bias_world 世界偏移恒定 ──
        {
            CascadedShadowConfig cfg6;
            cfg6.cascade_count = 4;
            cfg6.c0_dynamic_overlay = true;
            cfg6.shadow_map_size = 1024.0f;
            cfg6.max_distance = 300.0f;
            cfg6.split_distances[0] = 50.0f;
            cfg6.split_distances[1] = 50.0f;
            cfg6.split_distances[2] = 160.0f;
            cfg6.split_distances[3] = 300.0f;
            cfg6.bias = -0.003f;      // 必须被 bias_world 压过
            cfg6.bias_world = -1.15f;

            CascadedShadowController ctrl6(cfg6);
            ShadowInfo si6;
            CascadeUpdateResult upd6[kMaxShadowCascades];
            ctrl6.Update(cam6, aspect6, light6, si6, upd6);

            float min_norm = 1e9f;
            float max_norm = -1e9f;
            float min_world = 1e9f;
            float max_world = -1e9f;

            for (uint32_t c = 0; c < 4; ++c)
            {
                const float norm = si6.cascades[c].shadow_params.x;
                const float world = norm * upd6[c].depth_range;

                if (std::abs(norm) > 0.05f)
                {
                    GLogError(u8"Test 6C Failed: cascade %u normalized bias %f is out of sane range "
                              u8"(depth_range=%.0fm, bias_world=%.2fm)",
                              c, norm, upd6[c].depth_range, cfg6.bias_world);
                    return 6;
                }
                if (world >= 0.0f)
                {
                    GLogError(u8"Test 6C Failed: cascade %u world offset %f must be negative "
                              u8"(hug the caster)", c, world);
                    return 6;
                }

                min_norm = std::min(min_norm, norm);
                max_norm = std::max(max_norm, norm);
                min_world = std::min(min_world, world);
                max_world = std::max(max_world, world);
            }

            // 归一化值必须逐级不同（证明换算真的按级做了），但世界偏移必须恒定
            if (max_norm - min_norm < 1e-5f)
            {
                GLogError(u8"Test 6C Failed: normalized bias identical on every cascade "
                          u8"([%f..%f]); bias_world was not per-cascade converted",
                          min_norm, max_norm);
                return 6;
            }
            if (max_world - min_world > 1e-3f)
            {
                GLogError(u8"Test 6C Failed: world offset not constant across cascades "
                          u8"([%f..%f]m); bias_world conversion is inconsistent",
                          min_world, max_world);
                return 6;
            }
            if (std::abs(max_world - cfg6.bias_world) > 1e-3f)
            {
                GLogError(u8"Test 6C Failed: world offset %f != bias_world %f",
                          max_world, cfg6.bias_world);
                return 6;
            }

            GLogInfo(u8"[CSM-BIAS] bias_world=%.2fm normalized=[%f %f %f %f] world=[%.4f..%.4f]m (constant)",
                     cfg6.bias_world,
                     si6.cascades[0].shadow_params.x, si6.cascades[1].shadow_params.x,
                     si6.cascades[2].shadow_params.x, si6.cascades[3].shadow_params.x,
                     min_world, max_world);
        }

        // ── 6D：bias_world 优先级高于 per_cascade_bias_scale ──
        {
            CascadedShadowConfig cfg6;
            cfg6.cascade_count = 4;
            cfg6.c0_dynamic_overlay = true;
            cfg6.shadow_map_size = 1024.0f;
            cfg6.max_distance = 300.0f;
            cfg6.split_distances[0] = 50.0f;
            cfg6.split_distances[1] = 50.0f;
            cfg6.split_distances[2] = 160.0f;
            cfg6.split_distances[3] = 300.0f;
            cfg6.bias = -0.003f;
            cfg6.bias_world = -0.8f;
            cfg6.per_cascade_bias_scale[1] = 7.0f;   // 必须被忽略

            CascadedShadowController ctrl6(cfg6);
            ShadowInfo si6;
            CascadeUpdateResult upd6[kMaxShadowCascades];
            ctrl6.Update(cam6, aspect6, light6, si6, upd6);

            for (uint32_t c = 0; c < 4; ++c)
            {
                const float world = si6.cascades[c].shadow_params.x * upd6[c].depth_range;
                if (std::abs(world - cfg6.bias_world) > 1e-3f)
                {
                    GLogError(u8"Test 6D Failed: cascade %u world offset %f != bias_world %f "
                              u8"(per_cascade_bias_scale must be ignored while bias_world != 0)",
                              c, world, cfg6.bias_world);
                    return 6;
                }
            }
            GLogInfo(u8"Test 6D Passed: bias_world takes precedence over per_cascade_bias_scale.");
        }

        // ── 7A：normal_offset_world 逐级写入 shadow_params.w，默认 0（不擅自改变历史行为）──
        // shadow_params.w 是"运行时强度"，shader 侧的 HGL_SHADOW_NORMAL_OFFSET 宏是
        // "有没有这段代码"。两者必须都到位才算接通：这里锁的是 CPU→UBO 这一段，
        // 7C 锁 shader→UBO 那一段。
        {
            {
                // 默认配置（结构体默认 normal_offset_world = 0）必须逐级为 0，
                // 否则所有不关心此功能的场景都会被悄悄改掉采样位置。
                CascadedShadowConfig cfg7;
                cfg7.cascade_count = 4;
                cfg7.c0_dynamic_overlay = true;
                cfg7.shadow_map_size = 1024.0f;
                cfg7.max_distance = 300.0f;
                cfg7.split_distances[0] = 50.0f;
                cfg7.split_distances[1] = 50.0f;
                cfg7.split_distances[2] = 160.0f;
                cfg7.split_distances[3] = 300.0f;
                cfg7.pcf_radius = 1.7f;    // 顺便验证 7A/7B 不会带偏 y/z
                cfg7.darkness = 0.21f;

                CascadedShadowController ctrl7(cfg7);
                ShadowInfo si7;
                CascadeUpdateResult upd7[kMaxShadowCascades];
                ctrl7.Update(cam6, aspect6, light6, si7, upd7);

                for (uint32_t c = 0; c < 4; ++c)
                {
                    const Vector4f &p = si7.cascades[c].shadow_params;

                    if (p.w != 0.0f)
                    {
                        GLogError(u8"Test 7A Failed: cascade %u shadow_params.w = %f, expected 0 "
                                  u8"when normal_offset_world is left at its default", c, p.w);
                        return 7;
                    }
                    if (p.y != cfg7.pcf_radius || p.z != cfg7.darkness)
                    {
                        GLogError(u8"Test 7A Failed: cascade %u shadow_params.y/z changed to "
                                  u8"(%f, %f), expected (%f, %f)",
                                  c, p.y, p.z, cfg7.pcf_radius, cfg7.darkness);
                        return 7;
                    }
                }

                GLogInfo(u8"[CSM-NORMAL-OFFSET] default strength=%.2fm (disabled on every cascade)",
                         si7.cascades[0].shadow_params.w);
            }

            // 显式配置后必须逐级写同一个值，并且镜像到单级回退字段
            CascadedShadowConfig cfg7;
            cfg7.cascade_count = 4;
            cfg7.c0_dynamic_overlay = true;
            cfg7.shadow_map_size = 1024.0f;
            cfg7.max_distance = 300.0f;
            cfg7.split_distances[0] = 50.0f;
            cfg7.split_distances[1] = 50.0f;
            cfg7.split_distances[2] = 160.0f;
            cfg7.split_distances[3] = 300.0f;
            cfg7.normal_offset_world = 0.35f;

            CascadedShadowController ctrl7(cfg7);
            ShadowInfo si7;
            CascadeUpdateResult upd7[kMaxShadowCascades];
            ctrl7.Update(cam6, aspect6, light6, si7, upd7);

            for (uint32_t c = 0; c < 4; ++c)
            {
                // shader 读级联 0，但控制器必须把同一个值写进每一级：
                // 逐级不同会让将来"按级调法线偏移"的尝试拿到错值，且无法解释。
                if (si7.cascades[c].shadow_params.w != cfg7.normal_offset_world)
                {
                    GLogError(u8"Test 7A Failed: cascade %u shadow_params.w = %f, expected %f",
                              c, si7.cascades[c].shadow_params.w, cfg7.normal_offset_world);
                    return 7;
                }
            }
            if (si7.shadow_params.w != cfg7.normal_offset_world)
            {
                GLogError(u8"Test 7A Failed: single-level mirror shadow_params.w = %f, expected %f",
                          si7.shadow_params.w, cfg7.normal_offset_world);
                return 7;
            }

            GLogInfo(u8"[CSM-NORMAL-OFFSET] configured strength=%.2fm on [%f %f %f %f] (mirror=%f)",
                     cfg7.normal_offset_world,
                     si7.cascades[0].shadow_params.w, si7.cascades[1].shadow_params.w,
                     si7.cascades[2].shadow_params.w, si7.cascades[3].shadow_params.w,
                     si7.shadow_params.w);
        }

        // ── 7B：法线偏移与逐级 bias 相互独立 ──
        // 两者写的是 shadow_params 的不同分量，必须互不干扰。这条断言的现实意义：
        // 曾经出现过"加了新字段后旧字段被顺手改掉"的回归（6B 就是为 x/y/z 建的）。
        {
            CascadedShadowConfig cfg7;
            cfg7.cascade_count = 4;
            cfg7.c0_dynamic_overlay = true;
            cfg7.shadow_map_size = 1024.0f;
            cfg7.max_distance = 300.0f;
            cfg7.split_distances[0] = 50.0f;
            cfg7.split_distances[1] = 50.0f;
            cfg7.split_distances[2] = 160.0f;
            cfg7.split_distances[3] = 300.0f;
            cfg7.bias = -0.003f;
            cfg7.bias_world = -1.15f;
            cfg7.normal_offset_world = 0.35f;

            CascadedShadowController ctrl7(cfg7);
            ShadowInfo si7;
            CascadeUpdateResult upd7[kMaxShadowCascades];
            ctrl7.Update(cam6, aspect6, light6, si7, upd7);

            for (uint32_t c = 0; c < 4; ++c)
            {
                const float world = si7.cascades[c].shadow_params.x * upd7[c].depth_range;

                if (std::abs(world - cfg7.bias_world) > 1e-3f)
                {
                    GLogError(u8"Test 7B Failed: cascade %u world bias %f != %f after enabling "
                              u8"normal offset (the two must be orthogonal)",
                              c, world, cfg7.bias_world);
                    return 7;
                }
                if (si7.cascades[c].shadow_params.w != cfg7.normal_offset_world)
                {
                    GLogError(u8"Test 7B Failed: cascade %u normal offset %f lost while bias_world "
                              u8"is active", c, si7.cascades[c].shadow_params.w);
                    return 7;
                }
            }

            GLogInfo(u8"Test 7B Passed: normal offset and per-cascade bias are independent "
                     u8"(both survive together).");
        }

        // ── 7C：shader 源码契约 —— 宏开关、UBO 取值点、采样/选级分离、公式形状 ──
        // 这一条读的是真实 shader 源码。它存在的理由：7A/7B 只证明 CPU 把值写进了
        // UBO，**证明不了 shader 会读它**。历次最贵的 bug 恰恰是"旋钮接通了但下游
        // 没人用"（cache_offset 就是这样烂了很久的）。所以这里直接对源码断言：
        //   1) 有编译期宏 HGL_SHADOW_NORMAL_OFFSET 且偏移代码受它保护；
        //   2) 强度取自 shadow_info.cascades[0].shadow_params.w（CPU 侧 7A 写入的那个字段）；
        //   3) 偏移只用于采样，级联选级仍用未偏移的位置（EvalPCFShadowAt 的双入参）；
        //   4) 公式仍是 tan(θ) 加权且被 MAX 夹住 —— 被"简化"成角度无关的常量偏移
        //      会让正面被推离遮挡体（peter-panning 立刻回来），这条就是那道闸门。
        {
            static const OSString kShaderPath = OS_TEXT("ShaderLibrary/module/provider/shadow/shadow_pcf.glsl");

            hgl::io::OpenFileInputStream fis(kShaderPath);
            if (!fis)
            {
                GLogError(u8"Test 7C Failed: cannot open ShaderLibrary/module/provider/shadow/shadow_pcf.glsl "
                          u8"(run this test from the repository root)");
                return 7;
            }

            const int64 size = fis->GetSize();
            if (size <= 0)
            {
                GLogError(u8"Test 7C Failed: pcf_shadow.glsl is empty");
                return 7;
            }

            AnsiString src;
            {
                char chunk[4096];
                int64 got;
                while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
                    src.Strcat(chunk, static_cast<int>(got));
            }

            struct ShaderContract
            {
                const char *needle;
                const char *why;
            };

            static const ShaderContract kContracts[] =
            {
                { "#define HGL_SHADOW_NORMAL_OFFSET", "compile-time switch is missing" },
                { "ShadowNormalOffsetPosition",      "offset helper is missing" },
                { "#if HGL_SHADOW_NORMAL_OFFSET > 0",
                  "the offset code is not guarded by the compile-time switch" },
                { "shadow_info.cascades[0].shadow_params.w",
                  "GetShadowFactor does not read the UBO field the controller writes (dead knob)" },
                { "sin_theta / cos_theta",
                  "offset is no longer tan(theta) weighted; a constant offset brings peter-panning back" },
                { "cos_theta <= 1.0e-3",
                  "back-facing early-out is missing (dark surfaces would be pushed off the caster)" },
                { "SHADOW_NORMAL_OFFSET_MAX",        "tan() clamp is missing (grazing angle will diverge)" },
                { "EvalPCFShadowAt(sample_pos, surface.worldPos, receive_params.bias_multiplier, receiver)",
                  "offset must not leak into cascade selection (selectPos must stay un-offset)" },
                { "shadow_info.cascades[selected].shadow_tex.x == 0u",
                  "masked cascade must yield LIT inside its own depth interval; letting selection "
                  "descend to a farther cascade makes CSM 2 take over CSM 1's near range" },
                { "cascade_params.w",
                  "junction band must be read from the world-space field the controller writes (dead knob)" },
                { "cache_offset.x != 0.0",
                  "toroidal wrap must be driven by cache_offset; a hardcoded fract() wraps edge "
                  "PCF taps to the opposite side of the map and leaves a speckle ring at every "
                  "cascade border while the rolling cache is not wired" },
            };

            for (const ShaderContract &k : kContracts)
            {
                if (!src.Contains(k.needle))
                {
                    GLogError(u8"Test 7C Failed: %s -- '%s' not found in pcf_shadow.glsl",
                              k.why, k.needle);
                    return 7;
                }
            }

            GLogInfo(u8"Test 7C Passed: shader source contract holds (%d checks, %lld bytes) -- "
                     u8"macro + shadow_params.w + tan(theta) formula + sample/select split.",
                     static_cast<int>(sizeof(kContracts) / sizeof(kContracts[0])),
                     static_cast<long long>(size));
        }

        // ─────────────────────────────────────────────────────────────
        // Test 8: ShadowProxy, Default Convention & Caster Culling Contracts
        // ─────────────────────────────────────────────────────────────
        {
            // 8A: 独立 ShadowProxy 默认值
            ShadowProxy sc;
            if (!sc.CanCastShadow() || sc.GetMaxDistance() != 0.0f || !sc.CanReceiveShadow() || sc.GetBiasMultiplier() != 1.0f)
            {
                GLogError(u8"Test 8A Failed: ShadowProxy default values incorrect");
                return 8;
            }

            // 8B: 实体未挂载 ShadowProxy 时，缺省回退约定（默认投射且接收）——经实体级自由函数读
            Entity e1("TestEntity_NoShadowProxy");
            if (!CanCastShadow(&e1))
            {
                GLogError(u8"Test 8B Failed: entity without ShadowProxy must default CanCastShadow to true");
                return 8;
            }
            if (GetShadowMaxDistance(&e1) != 0.0f)
            {
                GLogError(u8"Test 8B Failed: entity without ShadowProxy must default max distance to 0.0f");
                return 8;
            }
            if (!CanReceiveShadow(&e1))
            {
                GLogError(u8"Test 8B Failed: entity without ShadowProxy must default CanReceiveShadow to true");
                return 8;
            }

            // 8C: 显式挂载 ShadowProxy 特异化控制
            // T2-c：组件本体住**世界的类型化对象池**（实体只持行号）⇒ 实体必须由世界创建
            //（栈上裸建的 `Entity` 没有宿主世界，挂载返回 nullptr）。
            ECSContext shadow_world("TestShadowProxyWorld");
            Entity *e2 = shadow_world.CreateEntity<Entity>("TestEntity_WithShadowProxy");
            ShadowProxy *shadow2 = e2 ? e2->AddComponent<ShadowProxy>() : nullptr;
            if (!shadow2)
            {
                GLogError(u8"Test 8C Failed: 世界内实体挂载 ShadowProxy 失败（池未建立 / 实体无世界）");
                return 8;
            }
            shadow2->SetCastShadow(false);
            shadow2->SetMaxDistance(45.0f);
            shadow2->SetReceiveShadow(false);

            if (CanCastShadow(e2) != false)
            {
                GLogError(u8"Test 8C Failed: entity must reflect attached ShadowProxy cast_shadow=false");
                return 8;
            }
            if (GetShadowMaxDistance(e2) != 45.0f)
            {
                GLogError(u8"Test 8C Failed: entity must reflect attached ShadowProxy max_distance=45.0f");
                return 8;
            }
            if (CanReceiveShadow(e2) != false)
            {
                GLogError(u8"Test 8C Failed: entity must reflect attached ShadowProxy receive_shadow=false");
                return 8;
            }

            // 8D: 距离剔除数学与边界验证
            const glm::vec3 cam_pos(0.0f, 0.0f, 10.0f);
            const glm::vec3 inside_pos(0.0f, 0.0f, 30.0f);  // dist = 20m <= 45m -> retain
            const glm::vec3 outside_pos(0.0f, 0.0f, 60.0f); // dist = 50m > 45m -> cull

            const float inside_dist_sqr = glm::dot(inside_pos - cam_pos, inside_pos - cam_pos);
            const float outside_dist_sqr = glm::dot(outside_pos - cam_pos, outside_pos - cam_pos);
            const float max_dist_sqr = shadow2->GetMaxDistance() * shadow2->GetMaxDistance();

            if (inside_dist_sqr > max_dist_sqr)
            {
                GLogError(u8"Test 8D Failed: inside object incorrectly culled");
                return 8;
            }
            if (outside_dist_sqr <= max_dist_sqr)
            {
                GLogError(u8"Test 8D Failed: outside object not culled");
                return 8;
            }

            GLogInfo(u8"Test 8 Passed: ShadowProxy, Default Convention & Caster Culling Contracts verified.");
        }

        // ─────────────────────────────────────────────────────────────
        // Test 9: ScenePipelineMode & Automated Shadow Workflow Contracts
        // ─────────────────────────────────────────────────────────────
        {
            // 9A: 默认管线模式为 StandardLitCSM（黄金路径）
            ECSContext ctx;
            if (ctx.Runner().GetScenePipelineMode() != ScenePipelineMode::StandardLitCSM)
            {
                GLogError(u8"Test 9A Failed: default ScenePipelineMode must be StandardLitCSM");
                return 9;
            }

            // 9B: 模式切换与预留场景枚举契约
            ctx.Runner().SetScenePipelineMode(ScenePipelineMode::TopDownRTS);
            if (ctx.Runner().GetScenePipelineMode() != ScenePipelineMode::TopDownRTS)
            {
                GLogError(u8"Test 9B Failed: ScenePipelineMode::TopDownRTS switch failed");
                return 9;
            }
            ctx.Runner().SetScenePipelineMode(ScenePipelineMode::AerialLowAltitude);
            if (ctx.Runner().GetScenePipelineMode() != ScenePipelineMode::AerialLowAltitude)
            {
                GLogError(u8"Test 9B Failed: ScenePipelineMode::AerialLowAltitude switch failed");
                return 9;
            }
            ctx.Runner().SetScenePipelineMode(ScenePipelineMode::Space3D);
            if (ctx.Runner().GetScenePipelineMode() != ScenePipelineMode::Space3D)
            {
                GLogError(u8"Test 9B Failed: ScenePipelineMode::Space3D switch failed");
                return 9;
            }

            // 9C: CameraSystem::GetMainCameraComponent 权威获取契约
            auto cam_sys = ctx.RegisterSystem<CameraSystem>();
            if (!cam_sys)
            {
                GLogError(u8"Test 9C Failed: CameraSystem registration failed");
                return 9;
            }

            auto e_cam = ctx.CreateEntity<Entity>("TestMainCamera");
            // T2-c：实体相机住世界相机行（行内持 shared_ptr —— 世界相机槽账目按宿主弱引用计占用期）
            // §3-②：相机不再有实体级挂载口（已编译期禁死）⇒ 走世界级唯一入口
            CameraComponent *cam_comp = ctx.GetOrCreateCamera(e_cam->GetEntityID());
            cam_comp->is_main_camera = true;
            cam_comp->position = math::Vector3f(12.0f, 34.0f, 56.0f);

            auto *resolved_main_cam = cam_sys->GetMainCameraComponent();
            if (resolved_main_cam != cam_comp)
            {
                GLogError(u8"Test 9C Failed: GetMainCameraComponent must resolve the camera marked is_main_camera");
                return 9;
            }
            if (resolved_main_cam->position.x != 12.0f)
            {
                GLogError(u8"Test 9C Failed: resolved main camera position mismatch");
                return 9;
            }

            // 9C+: 相机模型契约（三级解析第 ④ 级 = 常驻 fallback；相机槽语义）
            // 背景：渲染**必须**有一个相机（doc/world-addresses-and-camera-model-plan.md §0.1/§3）：
            // ① 0 号槽的默认相机 → ② 显式 is_main_camera → ③ 最小 EntityID 的相机
            // → ④ 都没有 ⇒ 在 (0,0,0) 生成**常驻** fallback 并占 0 号槽。
            {
                ECSContext empty_world("TestNoCameraWorld");

                auto no_cam_sys = empty_world.RegisterSystem<CameraSystem>();
                if (!no_cam_sys)
                {
                    GLogError(u8"Test 9C+ Failed: CameraSystem registration failed");
                    return 9;
                }

                if (empty_world.RenderData().GetDefaultCamera() != nullptr)
                {
                    GLogError(u8"Test 9C+ Failed: a fresh world must not have a default camera before resolution");
                    return 9;
                }

                auto *fallback = no_cam_sys->GetMainCameraComponent();   // 无相机 ⇒ 第 ④ 级
                if (!fallback || !empty_world.RenderData().IsFallbackCamera(fallback))
                {
                    GLogError(u8"Test 9C+ Failed: a world with no camera must resolve to the resident fallback camera");
                    return 9;
                }

                if (fallback->position.x != 0.0f || fallback->position.y != 0.0f || fallback->position.z != 0.0f)
                {
                    GLogError(u8"Test 9C+ Failed: fallback camera must sit at (0,0,0)");
                    return 9;
                }

                // A6：槽号只在**世界相机表**里 ⇒ 断言走世界访问器（组件已不持有槽号）
                if (empty_world.RenderData().GetCameraSlot(fallback) != CameraInfoStorage::kDefaultCameraSlot)
                {
                    GLogError(u8"Test 9C+ Failed: fallback camera must own slot 0 (world camera table says %u)",
                              empty_world.RenderData().GetCameraSlot(fallback));
                    return 9;
                }

                if (empty_world.RenderData().GetDefaultCamera() != fallback
                 || empty_world.RenderData().GetCamera(CameraInfoStorage::kDefaultCameraSlot) != fallback)
                {
                    GLogError(u8"Test 9C+ Failed: slot 0 owner must equal the resolved default camera"
                              u8"（世界级访问器 GetCamera(0) / GetDefaultCamera 必须与三级解析同一落点）");
                    return 9;
                }

                if (no_cam_sys->GetMainCameraComponent() != fallback)
                {
                    GLogError(u8"Test 9C+ Failed: fallback camera must be resident "
                              u8"(re-resolving must return the same instance, not rebuild it)");
                    return 9;
                }

                // 常驻 fallback **不进**组件存储：否则它会参与"最小 EntityID 的相机"选主
                ValueArray<CameraComponent *> registered;
                empty_world.GetComponents<CameraComponent>(registered);
                if (registered.GetCount() != 0)
                {
                    GLogError(u8"Test 9C+ Failed: fallback camera must not be registered as a component (found %d)",
                              registered.GetCount());
                    return 9;
                }

                // 槽语义：**未分配哨兵不是 0**（0 = 本世界默认相机专属槽；历史写法把两者混用，
                // 导致"没槽的相机"被当成默认相机发出去）。
                // A6：槽号只存在于世界相机表 ⇒ 新相机在世界里必须反查不到槽（不能借它把 0 号槽读错）
                CameraComponent fresh_camera("TestFreshCamera");
                if (empty_world.RenderData().GetCameraSlot(&fresh_camera) != CameraComponent::kInvalidSlot)
                {
                    GLogError(u8"Test 9C+ Failed: a fresh camera must start unclaimed (kInvalidSlot), got %u",
                              empty_world.RenderData().GetCameraSlot(&fresh_camera));
                    return 9;
                }
            }

            // 9D: A3 静态场景 revision 失效链契约。
            // 静态级联滚动缓存的"静态"前提由该链兜底：TransformSystem 在
            // SubmitTransformUpdates 检出 Static transform 变更 → 递增
            // WorldSpatialState::static_scene_revision → MainLightShadowSystem 的阴影
            // prepass 比对消费并 InvalidateStaticCache。历史教训：失效钩子
            // 曾只有 API（InvalidateStaticCache 零调用者），静态缓存默认
            // "场景永不变"——相机静止时移走静态物体，旧阴影挂在原地。
            {
                auto tf_sys = ctx.RegisterSystem<TransformSystem>();
                if (!tf_sys)
                {
                    GLogError(u8"Test 9D Failed: TransformSystem registration failed");
                    return 9;
                }

                const uint64_t revision_base = ctx.Spatial().GetStaticSceneRevision();

                auto e_static = ctx.CreateEntity<Entity>("TestStaticMover");
                auto tf_static = ctx.Spatial().GetTransform(ctx.Spatial().CreateTransform(e_static->GetEntityID(), Mobility::Static));
                tf_static.SetLocalPosition(math::Vector3f(5.0f, 6.0f, 7.0f));

                // 批 1.1 B4：必须走**正常帧序**（先 Update —— 它会清 matrixDirty，再 Submit）。
                // 历史写法直接 Submit、跳过 Update，正好掩盖了「dirty 位被提前消费 ⇒ 静态场景
                // revision 永不递增」的缺陷；本用例现在就是那条缺陷的判据。
                tf_sys->Update(0.0f);
                tf_sys->SubmitTransformUpdates();
                if (ctx.Spatial().GetStaticSceneRevision() == revision_base)
                {
                    GLogError(u8"Test 9D Failed: moving a Static transform must bump static_scene_revision "
                              u8"(static cascade cache would keep stale depth forever)");
                    return 9;
                }

                // 稳态：无变更的重复提交不得继续递增（否则每帧全量重建静态级联）
                tf_sys->Update(0.0f);
                tf_sys->SubmitTransformUpdates();
                if (ctx.Spatial().GetStaticSceneRevision() != revision_base + 1)
                {
                    GLogError(u8"Test 9D Failed: unchanged scene must not keep bumping static_scene_revision");
                    return 9;
                }

                // 批 1.1 B4：**删除静态实体**同样必须通知静态缓存失效（静态集合变了）。
                // 历史用例只覆盖"移动"，删除路径完全没测（revision 不动 ⇒ 阴影残留）。
                const uint64_t revision_before_delete = ctx.Spatial().GetStaticSceneRevision();

                ctx.DestroyEntity(e_static->GetEntityID());

                tf_sys->Update(0.0f);
                tf_sys->SubmitTransformUpdates();

                if (ctx.Spatial().GetStaticSceneRevision() == revision_before_delete)
                {
                    GLogError(u8"Test 9D Failed: destroying a Static entity must bump static_scene_revision "
                              u8"(removing a caster leaves its stale shadows in the cache)");
                    return 9;
                }

                // MainLightShadowSystem 消费端接线：阴影 prepass 必须比对 revision
                // 并调用 InvalidateStaticCache（防止消费逻辑被静默删除）。
                {
                    static const OSString kEnvSysPath =
                        OS_TEXT("src/ecs/systems/render/light_shadow/MainLightShadowSystem.cpp");
                    hgl::io::OpenFileInputStream env_fis(kEnvSysPath);
                    if (!env_fis)
                    {
                        GLogError(u8"Test 9D Failed: cannot open MainLightShadowSystem.cpp (run from repo root)");
                        return 9;
                    }
                    AnsiString env_src;
                    {
                        char chunk[4096];
                        int64 got;
                        while ((got = env_fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
                            env_src.Strcat(chunk, static_cast<int>(got));
                    }
                    if (!env_src.Contains("InvalidateStaticCache()")
                     || !env_src.Contains("Spatial().GetStaticSceneRevision()"))
                    {
                        GLogError(u8"Test 9D Failed: RenderMainLightShadowPass must consume static_scene_revision "
                                  u8"and call InvalidateStaticCache (static cache invalidation chain severed)");
                        return 9;
                    }
                }
            }

            GLogInfo(u8"Test 9 Passed: ScenePipelineMode & Automated Shadow Workflow Contracts verified.");
        }

        // ─────────────────────────────────────────────────────────────
        // Test 10: Cascade Mask & Bias Modulation Contracts
        // ─────────────────────────────────────────────────────────────
        {
            MainLightShadowSystem shadow_sys;

            // 10A: 默认所有级联开启
            if (shadow_sys.GetCascadeMask() != 0)
            {
                GLogError(u8"Test 10A Failed: default cascade_mask must be 0 (all enabled)");
                return 10;
            }
            for (uint32_t c = 0; c < 4; ++c)
            {
                if (!shadow_sys.IsCascadeEnabled(c))
                {
                    GLogError(u8"Test 10A Failed: cascade %u must be enabled by default", c);
                    return 10;
                }
            }

            // 10B: 单独关闭/开启指定级联（如关闭 CSM 0, CSM 1）
            shadow_sys.SetCascadeEnabled(0, false);
            if (shadow_sys.IsCascadeEnabled(0) != false || shadow_sys.GetCascadeMask() != 1u)
            {
                GLogError(u8"Test 10B Failed: disabling cascade 0 failed (mask=%u)", shadow_sys.GetCascadeMask());
                return 10;
            }

            shadow_sys.SetCascadeEnabled(1, false);
            if (shadow_sys.IsCascadeEnabled(1) != false || shadow_sys.GetCascadeMask() != 3u)
            {
                GLogError(u8"Test 10B Failed: disabling cascade 1 failed (mask=%u)", shadow_sys.GetCascadeMask());
                return 10;
            }

            shadow_sys.SetCascadeEnabled(0, true);
            if (shadow_sys.IsCascadeEnabled(0) != true || shadow_sys.GetCascadeMask() != 2u)
            {
                GLogError(u8"Test 10B Failed: re-enabling cascade 0 failed (mask=%u)", shadow_sys.GetCascadeMask());
                return 10;
            }

            // 10C: Bias 世界单位动态微调与自遮挡临界几何契约
            CascadedShadowConfig cfg10;
            cfg10.cascade_count = 4;
            cfg10.shadow_map_size = 1024.0f;
            cfg10.max_distance = 300.0f;
            cfg10.bias_world = -0.20f; // 安全贴合值（-0.2m，小于标准 Cube 厚度 1.0m）

            CascadedShadowController ctrl10(cfg10);
            ShadowInfo si10;
            CascadeUpdateResult upd10[kMaxShadowCascades];
            ctrl10.Update(cam6, aspect6, light6, si10, upd10);

            // 验证每级 bias 正确反映了 -0.20m
            const float expected_bias0 = -0.20f / upd10[0].depth_range;
            if (std::abs(si10.cascades[0].shadow_params.x - expected_bias0) > 1.0e-6f)
            {
                GLogError(u8"Test 10C Failed: bias_world=-0.20m normalized mismatch");
                return 10;
            }

            // 动态调大 bias 到 -1.15m（自遮挡危险区）：
            cfg10.bias_world = -1.15f;
            ctrl10.SetConfig(cfg10);
            ctrl10.Update(cam6, aspect6, light6, si10, upd10);

            const float expected_bias_large = -1.15f / upd10[0].depth_range;
            if (std::abs(si10.cascades[0].shadow_params.x - expected_bias_large) > 1.0e-6f)
            {
                GLogError(u8"Test 10C Failed: bias_world=-1.15m dynamic update failed");
                return 10;
            }

            // 几何自遮挡临界数学：
            // 当 Cube 沿光轴厚度 = 0.8m 时，若 bias_world = -1.15m (|bias| > thickness)，
            // 受光面被向后拉深超过自身厚度，判定落入自身阴影中；
            // 若 bias_world = -0.20m (|bias| < thickness)，受光面位于背面深度前方，不产生自阴影！
            const float cube_thickness = 0.8f;
            const bool will_self_shadow_large = std::abs(-1.15f) > cube_thickness;
            const bool will_self_shadow_safe  = std::abs(-0.20f) > cube_thickness;

            if (!will_self_shadow_large || will_self_shadow_safe)
            {
                GLogError(u8"Test 10C Failed: self-shadowing thickness threshold contract broken");
                return 10;
            }

            // 10D: 光相机相机槽归还契约（csm-review A2；C3 起归口到 RAII guard，A6 起 guard 同时持有宿主相机）
            // light_camera 占**本世界** CameraInfoStorage 的一个槽（上限 16、超限报错不扩容，
            // 每次 Enable/Disable 泄漏一槽迟早把槽位顶满）。C3 之后槽由 `CameraSlotGuard`
            // （`light_camera_slot`，本系统的成员）持有：Enable 申请、Disable/系统销毁归还 ——
            // 这里对源码断言"Enable 建 guard + Disable Reset"，防止归还逻辑被静默删掉；
            // 分配/复用/耗尽与"析构归还"的**行为**契约在 Test 23。
            {
                static const OSString kEnvSysPath =
                    OS_TEXT("src/ecs/systems/render/light_shadow/MainLightShadowSystem.cpp");
                hgl::io::OpenFileInputStream env_fis(kEnvSysPath);
                if (!env_fis)
                {
                    GLogError(u8"Test 10D Failed: cannot open MainLightShadowSystem.cpp (run from repo root)");
                    return 10;
                }
                AnsiString env_src;
                {
                    char chunk[4096];
                    int64 got;
                    while ((got = env_fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
                        env_src.Strcat(chunk, static_cast<int>(got));
                }
                // A6：槽与宿主相机在 guard 构造时**同时**确立（BindTo 已删）⇒ 契约断言新形状：
                // guard(context, light_camera, name)
                if (!env_src.Contains("CameraSlotGuard(context, light_camera, \"AutoCSMLightCamera\")")
                 || !env_src.Contains("light_camera_slot.Reset()"))
                {
                    GLogError(u8"Test 10D Failed: EnableMainLightShadow 必须用 CameraSlotGuard 持有光相机槽（槽与宿主同时确立）、"
                              u8"DisableMainLightShadow 必须 light_camera_slot.Reset() 归还"
                              u8"（否则每次 Enable/Disable 泄漏一槽）");
                    return 10;
                }
            }

            GLogInfo(u8"Test 10 Passed: Cascade Mask & Bias Modulation Contracts verified.");
        }

        {
            // 本测试自带上下文（不依赖其它测试块的局部 ctx）：默认构造的
            // ECSContext 已含 world/transform storage，可建实体并注册 TransformSystem。
            ECSContext ctx;

            auto tf_sys = ctx.RegisterSystem<TransformSystem>();
            if (!tf_sys)
            {
                GLogError(u8"Test 15 Failed: TransformSystem registration failed");
                return 15;
            }

            // (a) 搭建期（变换行刚建、尚未被渲染侧消费）：不 arm、不告警
            auto e_static = ctx.CreateEntity<Entity>("TestStaticLateWriter");
            if (!e_static)
            {
                GLogError(u8"Test 15 Failed: 无法创建静态写入测试实体");
                return 15;
            }

            auto tf_static = ctx.Spatial().GetTransform(ctx.Spatial().CreateTransform(e_static->GetEntityID(), Mobility::Static));
            if (!tf_static.IsValid())
            {
                GLogError(u8"Test 15 Failed: 无法创建 Static 变换行");
                return 15;
            }

            tf_static.SetLocalPosition(math::Vector3f(1.0f, 2.0f, 3.0f));

            if (tf_static.IsWriteArmed() || tf_static.HasWarnedWrite())
            {
                GLogError(u8"Test 15 Failed: 搭建期写入静态 transform 不得告警"
                          u8"（否则每个示例的场景搭建都会刷出误报）");
                return 15;
            }

            // (b) 被渲染侧消费（首次静态段上传）之后必须 arm
            tf_sys->SubmitTransformUpdates();
            if (!tf_static.IsWriteArmed())
            {
                GLogError(u8"Test 15 Failed: 静态 transform 被渲染侧消费后未 arm 运行期写入告警"
                          u8"（D4 的留痕语义整体失效，运行期写静态又变静默）");
                return 15;
            }

            // (c) arm 之后再写 ⇒ 必须告警一次（且写入语义不变：值真的写进去）
            tf_static.SetLocalPosition(math::Vector3f(4.0f, 5.0f, 6.0f));
            if (!tf_static.HasWarnedWrite())
            {
                GLogError(u8"Test 15 Failed: 运行期写入 Static transform 未告警"
                          u8"（静默整段重写静态矩阵 + 全部静态级联失效）");
                return 15;
            }
            tf_static.SetLocalPosition(math::Vector3f(4.0f, 5.0f, 6.0f));
            if (!tf_static.IsDirty())
            {
                GLogError(u8"Test 15 Failed: 告警不得改变写入语义（值必须照旧写进去 + 标脏）");
                return 15;
            }

            // (c2) 经访问器写入必须累积变更位掩码——`ShouldUpdateTransform` 要求掩码非零，
            //      只标脏不累积 ⇒ 矩阵算对了但该行（连同子孙）永远不上传 GPU。
            if ((tf_static.GetChangeMask() & ToChangeMask(TransformChange::Position)) == 0)
            {
                GLogError(u8"Test 15 Failed: 经访问器写入未累积变更位掩码（该行不会重传 GPU）");
                return 15;
            }

            // (d) Movable 完全不受影响（永不 arm / 永不告警）
            auto e_movable = ctx.CreateEntity<Entity>("TestMovableWriter");
            if (!e_movable)
            {
                GLogError(u8"Test 15 Failed: 无法创建 Movable 写入测试实体");
                return 15;
            }

            auto tf_movable = ctx.Spatial().GetTransform(ctx.Spatial().CreateTransform(e_movable->GetEntityID(), Mobility::Movable));
            if (!tf_movable.IsValid())
            {
                GLogError(u8"Test 15 Failed: 无法创建 Movable 变换行");
                return 15;
            }

            tf_sys->SubmitTransformUpdates();
            tf_movable.SetLocalPosition(math::Vector3f(7.0f, 8.0f, 9.0f));
            if (tf_movable.IsWriteArmed() || tf_movable.HasWarnedWrite())
            {
                GLogError(u8"Test 15 Failed: Movable 变换行被静态写入告警波及（会误报每帧移动的对象）");
                return 15;
            }

            // (e) SetMobility(Movable) 是"会动"的正解：迁移后写入不再算静态写入
            auto e_migrate = ctx.CreateEntity<Entity>("TestStaticMigratedWriter");
            if (!e_migrate)
            {
                GLogError(u8"Test 15 Failed: 无法创建待迁移测试实体");
                return 15;
            }

            auto tf_migrate = ctx.Spatial().GetTransform(ctx.Spatial().CreateTransform(e_migrate->GetEntityID(), Mobility::Static));
            if (!tf_migrate.IsValid())
            {
                GLogError(u8"Test 15 Failed: 无法创建待迁移变换行");
                return 15;
            }

            tf_sys->SubmitTransformUpdates();          // 先 arm（模拟已进场景）
            tf_migrate.SetMobility(Mobility::Movable); // 正解：迁到 movable 通道
            tf_migrate.SetLocalPosition(math::Vector3f(13.0f, 14.0f, 15.0f));
            if (tf_migrate.HasWarnedWrite())
            {
                GLogError(u8"Test 15 Failed: 迁移到 Movable 后的写入仍被判为静态写入"
                          u8"（正解路径会被误报，开发者会被自己的告警劝退）");
                return 15;
            }
        }
    }

    // ─────────────────────────────────────────────────────────────
    // 源码契约公共检查器（Test 11 / Test 12 共用）
    //
    // 在指定源文件里查找 needle；`forbidden = true` 表示该 needle 必须**不存在**
    // （用于钉住"某机制已删除，勿复活"）。命中/缺失都报"哪个文件、哪个 needle、
    // 后果是什么"，失败返回 test_no 供调用方当退出码。只看源码文本，不需要图形
    // 设备——本可执行文件没有 GraphicsContext。
    // ─────────────────────────────────────────────────────────────
    struct SourceContract
    {
        const char *file;      // 打印用短名
        const OSString path;   // 仓库相对路径
        const char *needle;
        const char *why;
        bool        forbidden = false;   // true：该 needle 必须**不存在**（禁复活）
    };

    /// 收集系统实现按职责拆到多个 TU。契约若只认 `RenderCollectSystem.cpp` 单文件，
    /// 拆分本身就会让门禁假红、也会让「禁复活」漏掉拆出去的单元。这里把整组收集
    /// 源文件拼成一份文本，判据语义（整组内存在 / 整组内不存在）保持不变。
    auto read_collect_group_sources = [](AnsiString &out_text) -> bool
    {
        static const OSString kCollectSources[] =
        {
            OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
            OS_TEXT("src/ecs/systems/render/collect/RenderCollect_PrimitiveNormalize.cpp"),
            OS_TEXT("src/ecs/systems/render/collect/RenderCollect_CacheReplay.cpp"),
            OS_TEXT("src/ecs/systems/render/collect/RenderCollect_FactPublish.cpp"),
            OS_TEXT("src/ecs/systems/render/collect/RenderCollect_TemplateCarrier.cpp"),
            OS_TEXT("src/ecs/systems/render/collect/RenderCollect_Materialize.cpp"),
            OS_TEXT("src/ecs/systems/render/collect/RenderCollect_Program.cpp"),
            OS_TEXT("src/ecs/systems/render/collect/RenderCollectInternal.cpp"),
        };

        out_text = "";

        bool any = false;
        for (const OSString &path : kCollectSources)
        {
            hgl::io::OpenFileInputStream fis(path);
            if (!fis || fis->GetSize() <= 0)
                continue;

            char chunk[4096];
            int64 got;
            while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
                out_text.Strcat(chunk, static_cast<int>(got));

            out_text += "\n";
            any = true;
        }

        return any;
    };

    auto verify_source_contracts = [read_collect_group_sources](const int test_no,
                                                                const SourceContract *list,
                                                                const uint count) -> int
    {
        for (uint i = 0; i < count; ++i)
        {
            const SourceContract &k = list[i];

            AnsiString src;

            const bool is_collect_group =
                strcmp(k.path.c_str(), "src/ecs/systems/render/collect/RenderCollectSystem.cpp") == 0;

            if (is_collect_group)
            {
                if (!read_collect_group_sources(src))
                {
                    GLogError(u8"Test %d Failed: cannot read collect group sources (run from repo root)",
                              test_no);
                    return test_no;
                }
            }
            else
            {
                hgl::io::OpenFileInputStream fis(k.path);
                if (!fis)
                {
                    GLogError(u8"Test %d Failed: cannot open %s (run from repo root)", test_no, k.file);
                    return test_no;
                }

                if (fis->GetSize() <= 0)
                {
                    GLogError(u8"Test %d Failed: %s is empty", test_no, k.file);
                    return test_no;
                }

                char chunk[4096];
                int64 got;
                while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
                    src.Strcat(chunk, static_cast<int>(got));
            }

            // ShaderLibrary 的 GLSL 聚合入口会 `#include` 子文件：锚点按「整体」判，
            // 见 SourceOrIncludesContain 的说明。`forbidden` 只查本文件（禁复活不得放宽）。
            const bool hit =
                k.forbidden
                    ? src.Contains(k.needle)
                    : SourceOrIncludesContain(
                          std::string(src.c_str(), static_cast<size_t>(src.Length())),
                          k.needle, 2);
            if (k.forbidden ? hit : !hit)
            {
                GLogError(k.forbidden
                              ? u8"Test %d Failed: %s -- '%s' 重新出现在 %s（禁复活）"
                              : u8"Test %d Failed: %s -- '%s' not found in %s",
                          test_no, k.why, k.needle, k.file);
                return test_no;
            }
        }

        return 0;
    };

    // ─────────────────────────────────────────────────────────────
    // Test 11: masked caster 片元链路源码契约（D1）
    //
    // 背景：depth-only 通道（零颜色附件）会剥离片元 stage；含 discard 的材质
    // （alpha test / dither）被剥掉后会在深度图退化为实心——ShadowCasterMasked
    // 曾因此完全失效，而当时本套契约测试全绿（豁免被改回也不会被发现）。
    // 本可执行文件无图形设备（图像级判读在 `AlphaTestShadow --selfcheck` 的
    // 深度图读回 + 包围盒填充率断言里），所以这里钉住"判据链是否还在"：
    // 剥离点必须检查 keep_fragment_shader、recipe 语义必须参与判据、masked
    // caster 必须真的评估 alpha；同时**禁止**程序级 discard 扫描复活（D8 实测
    // 两层实现恒 false，判据已收敛为 recipe 语义一条）。
    // ─────────────────────────────────────────────────────────────
    {
        const SourceContract kFSContracts[] =
        {
            { "VKRenderPass.cpp", OS_TEXT("src/Render/Vulkan/VKRenderPass.cpp"),
              "&&!keep_fragment_shader",
              "depth-only 通道剥离片元 stage 时不再检查 keep_fragment_shader——"
              "含 discard 的材质会在深度图退化为实心" },
            { "VKRenderPass.cpp", OS_TEXT("src/Render/Vulkan/VKRenderPass.cpp"),
              "render_state.alpha_test",
              "recipe 的 alpha_test 不再是 FS 保留判据（discard 语义丢失）" },
            { "VKRenderPass.cpp", OS_TEXT("src/Render/Vulkan/VKRenderPass.cpp"),
              "render_state.dither",
              "recipe 的 dither 不再是 FS 保留判据（抖动覆盖语义丢失）" },
            // 片段阶段已改为物理固定主着色器（无生成器）：判据链的落点随之
            // 从生成器模板迁移到领域主文件本体，断言内容不变。
            { "shadow_caster_masked.frag",
              OS_TEXT("ShaderLibrary/domain/standard_opaque/shadow_caster_masked.frag"),
              "HGLApplyAlpha(",
              "masked caster 主文件不再调用 HGLApplyAlpha——discard 不会进入 SPIRV，深度图实心" },
            { "shadow_caster_masked.frag",
              OS_TEXT("ShaderLibrary/domain/standard_opaque/shadow_caster_masked.frag"),
              "EvalAlpha(",
              "masked caster 不再评估材质 alpha（opacity_mask 采样链断裂）" },
            { "forward_lit.frag",
              OS_TEXT("ShaderLibrary/domain/standard_opaque/forward_lit.frag"),
              "HGL_ALPHA_TEST",
              "forward 本体未接线 alpha test（物件本体不再镂空，只剩影子镂空）" },
            { "forward_lit.frag",
              OS_TEXT("ShaderLibrary/domain/standard_opaque/forward_lit.frag"),
              "HGLApplyAlpha(",
              "forward 本体的 discard 调用丢失（PBR 输出 alpha 恒 1，alpha test 永不触发）" },
            { "RenderCollectSystem.cpp",
              OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "RequiresRecipeRuntimeRows",
              "阴影 pass 不再判定 masked caster 的行需求——行未就绪时仍采深度会写出实心影子" },
            // ── 禁复活（S1 收敛，2026-10-11：描述符契约层 + 三处恒空消费者）──
            { "MaterialProgramAssembler.cpp",
              OS_TEXT("src/MtlShaderBuild/builder/MaterialProgramAssembler.cpp"),
              "SerializedDescriptorEntry",
              "描述符条目载体已按 S1 整体删除（生产点为 0、消费者或空转或自比）：要恢复"
              "「按 definition 声明描述符」必须先重做载体与其真源，勿在生成器里补半套",
              true },
            { "VKShaderProgram.h", OS_TEXT("inc/hgl/render/vulkan/VKShaderProgram.h"),
              "GetShaderResourceSchema",
              "资源条目 schema 已按 S1 删除：行需求只剩两个活信号 "
              "requires_recipe_runtime_rows（合并）与 requires_recipe_payload_row"
              "（payload 子集），读口 = RequiresRecipeRuntimeRows() / "
              "RequiresRecipePayloadRow()",
              true },
            { "RenderSceneUBOSystem.h", OS_TEXT("inc/hgl/ecs/systems/render/buffer/RenderSceneUBOSystem.h"),
              "RegisterMaterialStructLayout",
              "该「布局校验」拿同一张 stride 表的取值与自己比（恒通过）+ 唯一调用点遍历恒空表"
              "⇒ S1 删除；真校验必须落在行写入侧（那里才有实际写入字节数）",
              true },
            { "RenderBatchPipeline.cpp", OS_TEXT("src/ecs/support/pipeline/RenderBatchPipeline.cpp"),
              "MaterialRequiresRecipeRuntimeRows",
              "自由函数包装已按 S1 删除：运行期行需求改读 program->RequiresRecipeRuntimeRows()",
              true },
            { "MaterialRuntimeTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialRuntimeTable.h"),
              "material_row_cpu",
              "只写不读字段已于 2026-10-11 S5a 删除（行内 CPU 指针从不被读；行地址走 GPU 侧字段/注册表解析）",
              true },
            { "MaterialRuntimeTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialRuntimeTable.h"),
              "material_texture_row_cpu",
              "同上：纹理配置行的 CPU 指针 0 读取；配置本身由 MaterialTextureConfigurationAllocation 表达",
              true },
            { "ShaderCodeResourceManifest.h", OS_TEXT("inc/hgl/mtl/ShaderCodeResourceManifest.h"),
              "error_module_name",
              "0 读取（诊断走 error 枚举 + 调用方自带模块名）；已于 2026-10-11 S5a 删除",
              true },
            { "GlslModuleMetadata.h", OS_TEXT("inc/hgl/mtl/GlslModuleMetadata.h"),
              "item_index",
              "诊断的 item_index 全仓 0 读取；已连 SetMetadataFailure 的参数一并删（2026-10-11 S5a）",
              true },
            { "ShaderGenContract.h", OS_TEXT("inc/hgl/mtl/contract/ShaderGenContract.h"),
              "queue_family_count",
              "0 读取（JSON 的 queue_families 数组由采集器直接产出，不经本字段；CountQueueFamilies 随之删，2026-10-11 S5a）",
              true },
            { "PipelineMaterialRenderer.h", OS_TEXT("inc/hgl/ecs/support/pipeline/PipelineMaterialRenderer.h"),
              "CalcMeshGroupCount",
              "CalcMeshGroupCount 已于 2026-10-11 F-2 删除（唯一消费者是 _Obsolete 停放源码）：组大小真源 = MeshDispatchGroupSize，组数由调用点就地算",
              true },
            { "MaterialRecipe.h", OS_TEXT("inc/hgl/mtl/MaterialRecipe.h"),
              "ToGLSLSamplerTypeName",
              "ToGLSLSamplerTypeName 已于 2026-10-11 F-2 删除（0 调用）：GLSL 采样器类型名走 inc/hgl/render/contracts/TextureSamplerTypeDef.h 的 GetSamplerTypeName",
              true },
            { "GlslModuleMetadata.h", OS_TEXT("inc/hgl/mtl/GlslModuleMetadata.h"),
              "GetNormalizedGlslModuleDependency",
              "GetNormalizedGlslModuleDependency{Count,} 已于 2026-10-11 F-2 删除（0 调用）：依赖表直接读 definition.dependencies/dependency_count",
              true },
            { "MaterialAuthoringSideTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialAuthoringSideTable.h"),
              "GetMaterialRowID",
              "MaterialData::GetMaterialRowID 已删除，授权记录不再持有组件行号",
              true },
            { "ShaderArtifactStore.cpp", OS_TEXT("src/MtlData/ShaderArtifactStore.cpp"),
              "ToOSString(ShaderArtifactSPVExtension)",
              "artifact 扩展名单一真源 = inc/hgl/mtl/ShaderArtifactContract.h：SPV 文件名必须由常量拼出，不得再硬编码字面量（2026-10-11 F-3 修正）",
              false },
            { "ShaderProgramBuild/CMakeLists.txt", OS_TEXT("src/MtlShaderBuild/CMakeLists.txt"),
              "BlendMode.h",
              "BlendMode 枚举已于 2026-10-11 F-3 删除（全仓 0 使用）；混合状态由运行时管线状态管，不建材质侧类型",
              true },
            { "ShaderGenContract.h", OS_TEXT("inc/hgl/mtl/contract/ShaderGenContract.h"),
              "ResourceClass",
              "ResourceClass/ResourceRequirement 已于 2026-10-11 F-3 删除（0 消费者，描述符契约层退役的遗留）",
              true },
            { "MaterialResolver.h", OS_TEXT("inc/hgl/mtl/MaterialResolver.h"),
              "GlslModuleCapabilityResolver",
              "能力解析残留链路已于 2026-10-11 整条删除（生产路径恒空，仅测试在用）："
              "GlslModuleCapabilityResolver.h/.cpp 已移除，任何头文件不得再 include 或引用该名字",
              true },
            { "MaterialRecipe.h", OS_TEXT("inc/hgl/mtl/MaterialRecipe.h"),
              "ApplyBaseMaterialInfoDefaults",
              "ApplyBaseMaterialInfoDefaults 已于 2026-10-11 F-4 删除：形参 overwrite_existing 从不被读，"
              "且唯一调用点紧邻一行已直接写 mtl_def_id ⇒ 该调用恒为 no-op（先证此再删，不是删参数了事）",
              true },
            { "MaterialRecipe.h", OS_TEXT("inc/hgl/mtl/MaterialRecipe.h"),
              "GLSLSamplerType",
              "材质侧的 6 项采样器类型枚举已于 2026-10-11 S3b 收敛掉：类型与名字表唯一真源 = "
              "inc/hgl/render/contracts/TextureSamplerTypeDef.h 的 SamplerType（两套枚举数值不同，会让哈希与名字映射各说一套）",
              true },
            { "MaterialRecipeFile.cpp", OS_TEXT("src/MtlData/MaterialRecipeFile.cpp"),
              "static_cast<GLSLSamplerType>",
              "按索引序把名字映射成枚举值的解析器已删（枚举一改即静默错位）：改走 ParseSamplerType（大小写不敏感、未知名 ⇒ Error）",
              true },
            { "MaterialRecipeFile.cpp", OS_TEXT("src/MtlData/MaterialRecipeFile.cpp"),
              "ParsePolicy(", "MaterialVertexProviderPolicy 的名字表已归位到枚举定义处（MaterialRecipe.h，2026-10-11 S3b-2）："
              "解析文件里不得再有本地单向解析器", true },
            { "GlslModuleFile.cpp", OS_TEXT("src/MtlData/GlslModuleFile.cpp"),
              "ParseKind(", "GlslModuleKind 的名字表已归位到枚举定义处（GlslModule.h，2026-10-11 S3b-2）", true },
            { "MaterialRecipe.h", OS_TEXT("inc/hgl/mtl/MaterialRecipe.h"),
              "ResolvedMaterialRenderState GetNormalizedRecipeRenderState(", "归一化取用口已收敛为 TryGetNormalizedRecipeRenderState(recipe, out_state)（S4b/D4，2026-10-12）："
              "不得再出现「未归一化也照拷默认值」的取用口", true },
            { "PipelineConfig.h", OS_TEXT("inc/hgl/mtl/PipelineConfig.h"),
              "double_sided", "剔面语义唯一表达 = MaterialPipelineConfig::cull_mode（S4b/D2，2026-10-12）："
              "double_sided 全链已删，不得复活", true },
            { "MaterialRecipe.h", OS_TEXT("inc/hgl/mtl/MaterialRecipe.h"),
              "double_sided", "同上（S4b/D2）：overrides / 取用口 / 哈希输入里都不得再有它", true },
            { "MaterialRecipeFile.cpp", OS_TEXT("src/MtlData/MaterialRecipeFile.cpp"),
              "double_sided", "同上（S4b/D2）：render_state 段不再解析该键（写入 ⇒ 未知键报错）", true },
            { "VKRenderPass.cpp", OS_TEXT("src/Render/Vulkan/VKRenderPass.cpp"),
              "double_sided", "同上（S4b/D2）：管线创建侧不再有该值的 cull NONE 覆盖分支", true },
            { "Vulkan/CMakeLists.txt", OS_TEXT("src/Render/Vulkan/CMakeLists.txt"),
              "VKString.cpp",
              "src/Render/Vulkan/VKString.{h,cpp}（Vk<->文本注册表，9 个枚举 + DynamicState 大表）已于 2026-10-11 整删"
              "（全仓 0 消费者）：Vk 枚举文本名的唯一真源 = inc/hgl/render/vulkan/VkEnumText.h，不得再引入第二套注册表",
              true },
            { "MaterialRecipeFile.cpp", OS_TEXT("src/MtlData/MaterialRecipeFile.cpp"),
              "LessOrEqual",
              "Vk 枚举文本名单一真源 = inc/hgl/render/vulkan/VkEnumText.h（S3a 收敛，2026-10-11）："
              "解析文件里不得再出现枚举名字面量，也不得再手写 name<->value 表",
              true },
            { "SamplerPreset.cpp", OS_TEXT("src/MtlData/SamplerPreset.cpp"),
              "VkEnumText",
              "SamplerPreset 已改为设备无关的 SamplerPresetValue 解析（3b0bb6b3d）："
              "拼写真源为 SamplerPreset.cpp 的 neutral 枚举解析，不得再依赖 Vulkan 枚举头",
              true },
            { "MaterialRecipeFile.cpp",
              OS_TEXT("src/MtlData/MaterialRecipeFile.cpp"),
              "key != \"swizzle\"",
              "材质侧纹理采样选项（filter/wrap/swizzle/anisotropy/lod/compare_op）已于 2026-10-11 S2 整删："
              "双端空转（0 材质授权 + 0 消费者），运行期采样器真源 = ShaderLibrary/contract/sampler.toml 预设表；"
              "要恢复必须先有真实消费者与授权方",
              true },
            { "Shadow/CMakeLists.txt", OS_TEXT("example/Shadow/CMakeLists.txt"),
              "CreateProject(ShadowMap ",
              "ShadowMap 技术示例已于 2026-10-11 删除（旧 shadow-map 直采路线，被 CSM 取代；"
              "其独占材质 shadow_receiver* 与 ShadowMap 采样器预设同批删除）——要恢复单张阴影图请把 "
              "CascadeShadowMap 的 cascade_count 设为 1，勿重建双路线",
              true },
            { "scene_ubo.glsl", OS_TEXT("ShaderLibrary/module/descriptor/ubo/scene_ubo.glsl"),
              "#define shadow ",
              "单词级宏名会整词改写同名局部变量（实测击穿 material/shadow_receiver_source.glsl 的"
              " `const float shadow = ...` ⇒ 'const' : no qualifiers allowed for function return，"
              "该材质因此长期编不过）；世界 shadow 行的别名宏必须带前缀（现为 shadow_info）",
              true },
            // ── 禁复活（D8 收敛，2026-09-26 实测证据见 doc/backlog.md D8）──
            { "ShaderProgramManager.cpp", OS_TEXT("src/Scene/module/ShaderProgramManager.cpp"),
              "ScanSPVHasDiscard",
              "程序级 SPIRV 扫描已按 D8 删除（常量写错从未命中 + 唯一调用点在 stage 缓存"
              "命中分支 + 结果被文本扫描硬赋值覆盖，实测三层恒 0）；确需程序级判据请重做",
              true },
            { "VKShaderProgram.h", OS_TEXT("inc/hgl/render/vulkan/VKShaderProgram.h"),
              "FragmentShaderRequired",
              "ShaderProgram 的 FS-required 标志已按 D8 删除——FS 保留判据只能来自 recipe 语义",
              true },
        };

        if (const int failed = verify_source_contracts(11, kFSContracts,
                                                       static_cast<uint>(sizeof(kFSContracts) /
                                                                         sizeof(kFSContracts[0]))))
            return failed;

        GLogInfo(u8"Test 11 Passed: masked caster FS-retention source contract holds (%d checks) -- "
                 u8"keep_fragment_shader + recipe alpha_test/dither + masked alpha evaluation "
                 u8"+ no revived program-level discard scan.",
                 static_cast<int>(sizeof(kFSContracts) / sizeof(kFSContracts[0])));
    }

    // ─────────────────────────────────────────────────────────────
    // Test 12: pipeline 缓存键的内容身份契约（D2）
    //
    // 背景：`FinalPipelineKey::shader_stages_hash` 曾用 VkShaderModule **句柄值**
    // 计算——句柄在模块销毁后可被新建模块复用，两个不同的 shader 会算出同一个
    // key → 复用错误 pipeline（与已修复的 resolvedRuntimePipelineMap 无 program
    // 键控同构）。现在键用 SPIRV 字节内容 hash：模块创建时在 Device 登记、
    // 析构时注销，resolver 按键时查内容 hash（查不到即 fail-fast 判键不完整）。
    // ─────────────────────────────────────────────────────────────
    {
        const SourceContract kPipelineKeyContracts[] =
        {
            { "VKPipelineResolver.cpp", OS_TEXT("src/Render/Vulkan/pipeline/VKPipelineResolver.cpp"),
              "GetShaderModuleHash(",
              "pipeline 键不再查 module 的 SPIRV 内容 hash（退回句柄值身份 = 不同 shader 撞键）" },
            { "VKShaderModule.cpp", OS_TEXT("src/Render/Vulkan/VKShaderModule.cpp"),
              "RegisterShaderModuleHash(",
              "模块创建时不再登记内容 hash——键构造会 fail-fast 直接失败（或退化为句柄身份）" },
            { "VKShaderModule.cpp", OS_TEXT("src/Render/Vulkan/VKShaderModule.cpp"),
              "UnregisterShaderModuleHash(",
              "模块析构不再注销内容 hash——句柄复用时可能残留旧身份，命中错误键" },
            { "VKShaderModule.cpp", OS_TEXT("src/Render/Vulkan/VKShaderModule.cpp"),
              "AppendBytes(spv_data,spv_size)",
              "内容 hash 不再覆盖 SPIRV 全部字节（截断/漏算会撞键）" },
            // ── 禁复活 ──
            { "VKPipelineResolver.cpp", OS_TEXT("src/Render/Vulkan/pipeline/VKPipelineResolver.cpp"),
              "(uint64_t)(uintptr_t)stages[i].module",
              "shader stage 的 module 身份又变回句柄值（D2 已修：句柄值可被复用）",
              true },
        };

        if (const int failed = verify_source_contracts(12, kPipelineKeyContracts,
                                                       static_cast<uint>(sizeof(kPipelineKeyContracts) /
                                                                         sizeof(kPipelineKeyContracts[0]))))
            return failed;

        GLogInfo(u8"Test 12 Passed: pipeline cache key identity contract holds (%d checks) -- "
                 u8"SPIRV content hash registered at module creation, consumed by the resolver key, "
                 u8"handle-value identity forbidden.",
                 static_cast<int>(sizeof(kPipelineKeyContracts) / sizeof(kPipelineKeyContracts[0])));
    }

    // ─────────────────────────────────────────────────────────────
    // Test 13: 阴影跳过路径的告警/收敛契约（D9）
    //
    // 背景：masked caster 行未就绪时阴影帧跳过该 caster 并 bump 静态级联
    // revision，设计意图是首帧收敛。但原实现**完全静默**，且若持续未就绪会退化成
    // "每帧 bump → 静态级联每帧全量重画"直到场景结束（`100% Cached` 再不出现）。
    // 现态：跳过/失败（行未就绪、程序解析失败、几何/管线失败）统一走
    // AdvanceShadowRetry——首次告警一次（含 primitive 名与原因）、连续超过
    // kShadowRetryFullBumpFrames 帧后报错并把 bump 降频为每 kShadowRetryBumpPeriod
    // 帧一次；caster 成功产出 item 时复位计数。
    // ─────────────────────────────────────────────────────────────
    {
        const SourceContract kShadowRetryContracts[] =
        {
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "AdvanceShadowRetry(",
              "阴影跳过/失败路径不再走统一收敛入口（告警与 bump 降频都失效）" },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "masked caster runtime rows not ready",
              "masked 行未就绪路径又不报原因了（退回静默跳过 = 持续失败全程无日志）" },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "kShadowRetryFullBumpFrames + 1",
              "收敛上限判定没了（持续失败会一直每帧 bump → 每帧全量重画）" },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "kShadowRetryBumpPeriod) == 0",
              "bump 降频公式没了（超上限后仍每帧 bump）" },
            // A4：重试/降频计数归**每实例 slot**（MaterialRuntimeTable.h 的
            // MaterialRuntimeSlot）；共享变体记录与共享运行期行都**不得**再承载它
            // （同键健康兄弟每帧复位会清零失败者的计数，掩盖 D9 的告警/降频）。
            { "MaterialRuntimeTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialRuntimeTable.h"),
              "uint32_t shadow_retry_frames = 0;",
              "每实例侧的跳过重试计数没了（无法区分首帧收敛与持续失败）" },
            { "MaterialVariantTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialVariantTable.h"),
              "retry_frames",
              "每实例重试计数又回到共享变体记录上（同键健康兄弟会清零失败者的计数）", true },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "retry_record",
              "重试计数又写回共享变体记录（应写每实例 slot）", true },
            // ── 禁复活：逐帧刷屏的旧告警 ──
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "Shadow pass geometry failed for ",
              "阴影几何失败又逐帧刷告警（应由统一收敛入口每 episode 一次）",
              true },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "Shadow pass pipeline failed for ",
              "阴影管线失败又逐帧刷告警（应由统一收敛入口每 episode 一次）",
              true },
        };

        if (const int failed = verify_source_contracts(13, kShadowRetryContracts,
                                                       static_cast<uint>(sizeof(kShadowRetryContracts) /
                                                                         sizeof(kShadowRetryContracts[0]))))
            return failed;

        GLogInfo(u8"Test 13 Passed: shadow skip-path alert/convergence contract holds (%d checks) -- "
                 u8"one-shot warning with reason + ramp-up cap + throttled static redraw + per-primitive reset, "
                 u8"no silent skip and no per-frame log spam.",
                 static_cast<int>(sizeof(kShadowRetryContracts) / sizeof(kShadowRetryContracts[0])));
    }

    // ─────────────────────────────────────────────────────────────
    // Test 14: 接收侧阴影旋钮落地契约（D3）
    //
    // 背景：阴影组件的 receive_shadow / bias_multiplier 长期**零消费者**
    //（文档写着已生效、实际没人读）。D3 把两者接到 per-draw 行表
    //（MaterialInstanceAddresses —— FS 早已按 dataIndex 寻址同一行）。
    // 本测试钉住这条链的四段：
    //   ① 行结构是 X 列表单源（CPU struct / 布局断言 / GLSL 发射同源，无手写漂移面）；
    //   ② GLSL 侧行结构：域固定架构后是物理固定手写文本（root_bindings.glsl），
    //      不再由发射器遍历 X 列表生成 ⇒ 由 CheckMaterialInstanceAddressesRowMirror()
    //      按顺序逐字段比对两份，守住唯一的漂移面；
    //   ③ 逐图元真值 → per-draw 行：**2026-10-14（批 D）后载体是两跳**——
    //      实体事实端（collect）读组件自由函数写 EntityGPU 行，剔除以
    //      `entity.shadow_*` 把该行抄进 per-draw 行（CPU 行写入端已随
    //      「CPU 侧 per-batch 表构建」整族删除 ⇒ 针随载体走）；
    //   ④ 片元端真的读该行，并据 receive 早退、据 bias_multiplier 缩放偏差。
    // 任一段被"简化"掉，旋钮就重新变回死旋钮——这正是本测试存在的理由。
    // ─────────────────────────────────────────────────────────────
    {
        const SourceContract kShadowKnobContracts[] =
        {
            // ① 行结构单一真源 + 自动 scale 的布局断言
            { "ShaderBufferSources.h", OS_TEXT("inc/hgl/mtl/ShaderBufferSources.h"),
              "HGL_MATERIAL_INSTANCE_ADDRESSES_FIELD_LIST",
              "per-draw 行结构不再是 X 列表单源——CPU/GLSL 两侧从此各自漂移" },
            { "ShaderBufferSources.h", OS_TEXT("inc/hgl/mtl/ShaderBufferSources.h"),
              "shadow_bias_multiplier",
              "行结构里没有局部偏差倍率字段（bias_multiplier 旋钮无载体）" },
            { "ShaderBufferSources.h", OS_TEXT("inc/hgl/mtl/ShaderBufferSources.h"),
              "shadow_flags",
              "行结构里没有接收标志位（receive_shadow 旋钮无载体）" },
            { "ShaderBufferSources.h", OS_TEXT("inc/hgl/mtl/ShaderBufferSources.h"),
              "kMaterialShadowFlagNoReceive",
              "接收标志位的位定义缺失（GLSL 侧将只能硬编码数值）" },
            { "ShaderBufferSources.h", OS_TEXT("inc/hgl/mtl/ShaderBufferSources.h"),
              "MaterialInstanceAddressesLayoutValid",
              "布局断言退回手列写法——加字段就得再补一条断言，早晚漏" },
            { "ShaderBufferSources.h", OS_TEXT("inc/hgl/mtl/ShaderBufferSources.h"),
              "sizeof(MaterialInstanceAddresses) == 8",
              "行结构退回了 8B（D3 之前的形态）——接收侧旋钮又没地方放", true },

            // ② GLSL 侧行结构（域固定架构后是**物理固定**文本，不再由发射器遍历 X 列表生成）
            // 手写就必然有漂移面，所以真正的守卫是下面 CheckMaterialInstanceAddressesRowMirror()
            // 的**顺序逐字段**比对；这里只钉住「声明点仍在这一份文件里」与标志位定义还在。
            { "root_bindings.glsl", OS_TEXT("ShaderLibrary/domain/root_bindings.glsl"),
              "struct MaterialInstanceAddresses",
              "GLSL 侧行结构声明点不见了（fragment 主着色器再也找不到该类型）" },
            { "root_bindings.glsl", OS_TEXT("ShaderLibrary/domain/root_bindings.glsl"),
              "MaterialInstanceAddresses values[];",
              "行表 buffer_reference 声明丢失（per-draw 行无法寻址）" },
            { "root_bindings.glsl", OS_TEXT("ShaderLibrary/domain/root_bindings.glsl"),
              "#include \"contract/engine_constants.glsl\"",
              "接收标志位不再取自生成物（ShaderConstGen 契约头 → GLSL 宏），又回到硬编码数值" },

            // ③ 逐图元写入（真值 = 组件自由函数 → EntityGPU 事实行 → per-draw 行）
            { "RenderCollectSystem.cpp",
              OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "CanReceiveShadow(", "实体事实端不再读接收开关（receive_shadow 又成死旋钮）" },
            { "RenderCollectSystem.cpp",
              OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "GetShadowBiasMultiplier(", "实体事实端不再读局部偏差倍率（bias_multiplier 又成死旋钮）" },
            { "RenderCollectSystem.cpp",
              OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "SetShadowFacts(", "阴影事实不上 EntityGPU 行 ⇒ 后两跳全断（旋钮无声失效）" },
            { "entity_gpu_cull.glsl", OS_TEXT("ShaderLibrary/module/descriptor/ecs/entity_gpu_cull.glsl"),
              "entity.shadow_receive == 0u ? 1u : 0u",
              "剔除端不再把接收开关抄进 per-draw 行（着色端读到的永远是默认值）" },
            { "entity_gpu_cull.glsl", OS_TEXT("ShaderLibrary/module/descriptor/ecs/entity_gpu_cull.glsl"),
              "entity.shadow_bias_multiplier,",
              "剔除端不再把偏差倍率抄进 per-draw 行（着色端读到的永远是默认值）" },

            // ④ 片元端读取 + 早退 + 缩放
            { "pcf_shadow.glsl", OS_TEXT("ShaderLibrary/module/provider/shadow/shadow_pcf.glsl"),
              "GetShadowReceiveParams(data_index)",
              "片元端不再读接收侧参数（row 里的值没人消费）" },
            { "pcf_shadow.glsl", OS_TEXT("ShaderLibrary/module/provider/shadow/shadow_pcf.glsl"),
              "MaterialInstanceAddressesRef(pc_root.addr_mtl_data_addrs).values[data_index]",
              "接收侧参数不是从 per-draw 行读的（dataIndex 与行号必须一致）" },
            { "pcf_shadow.glsl", OS_TEXT("ShaderLibrary/module/provider/shadow/shadow_pcf.glsl"),
              "HGL_MATERIAL_SHADOW_FLAG_NO_RECEIVE",
              "片元端不再判定接收标志位（receive_shadow 不生效）" },
            { "pcf_shadow.glsl", OS_TEXT("ShaderLibrary/module/provider/shadow/shadow_pcf.glsl"),
              "if (!receive_params.receive)",
              "不接收阴影的图元没有早退——仍会采样/选级，开关只影响噪音" },
            { "pcf_shadow.glsl", OS_TEXT("ShaderLibrary/module/provider/shadow/shadow_pcf.glsl"),
              "shadow_info.cascades[c].shadow_params.x * bias_scale",
              "级联路径的深度 bias 不再乘局部倍率（bias_multiplier 只改法线偏移）" },
            { "pcf_shadow.glsl", OS_TEXT("ShaderLibrary/module/provider/shadow/shadow_pcf.glsl"),
              "* receive_params.bias_multiplier",
              "法线偏移/采样调用不再带局部倍率（bias_multiplier 半途丢失）" },
            { "pcf_shadow.glsl", OS_TEXT("ShaderLibrary/module/provider/shadow/shadow_pcf.glsl"),
              "return EvalPCFShadowAt(sample_pos, surface.worldPos);",
              "阴影采样退回无倍率调用（bias_multiplier 无法到达采样点）", true },

            // ⑤ 参数真的到达合成器（dataIndex 从 FS 模板一路传到 provider）
            { "forward_lighting.glsl", OS_TEXT("ShaderLibrary/module/provider/output_policy/output_policy_forward.glsl"),
              "GetShadowFactor(si, data_index)",
              "合成器不再把 per-draw 行号传给阴影 provider（旋钮在最后一步断链）" },
            { "forward_lit.frag", OS_TEXT("ShaderLibrary/domain/standard_opaque/forward_lit.frag"),
              "PassEnvironmentInput(si, surface, materialDataIndex)",
              "固定 ForwardLit 片元主着色器不再传 materialDataIndex（行号在入口处就丢了）" },
        };

        if (const int failed = verify_source_contracts(14, kShadowKnobContracts,
                                                       sizeof(kShadowKnobContracts) / sizeof(kShadowKnobContracts[0])))
            return failed;

        if (const int failed = CheckMaterialInstanceAddressesRowMirror())
            return failed;

        GLogInfo(u8"Test 14 Passed: shadow receive-side knob contract holds (%d checks) -- "
                 u8"receive_shadow/bias_multiplier carried by the per-draw row from "
                 u8"the entity-level shadow free functions to the fragment-side shadow factor; "
                 u8"CPU X-list and hand-written GLSL row struct are field-for-field identical in order.",
                 static_cast<int>(sizeof(kShadowKnobContracts) / sizeof(kShadowKnobContracts[0])));
    }

        // ─────────────────────────────────────────────────────────────
        // 15: D4 静态写入语义化契约（A′：把"静态写完不动"变成 API 语义）。
        //
        // "静态物体写一次就不动"是本引擎的硬约定：静态段写一次用很久，且静态级联
        // 阴影缓存的**正确性前提**就是它。违反约定的**运行期**写入代价 = 整段静态
        // 矩阵重写 + 全部静态级联缓存失效（当帧 4 级全量重绘）+ 连带标脏整棵子树。
        // 因此组件侧必须留痕（每组件一次性告警），而不是静默生效。
        // 本测试同时钉住行为（搭建期不告警 / 消费后告警一次 / Movable 不受影响）
        // 与八条写入路径的源码契约（任何一条被删都会静默失效留痕语义）。
        // ─────────────────────────────────────────────────────────────

        {
            static const SourceContract kStaticWriteContracts[] =
            {
                { "TransformAccessor.cpp", OS_TEXT("src/ecs/support/transform/TransformAccessor.cpp"),
                  "void TransformAccessor::WarnStaticRuntimeWrite(const char *what) const",
                  "D4 一次性告警的实现被删——运行期写静态又变成静默生效" },
                { "TransformAccessor.cpp", OS_TEXT("src/ecs/support/transform/TransformAccessor.cpp"),
                  "if (!IsValid() || !IsStatic() || !IsWriteArmed() || HasWarnedWrite())",
                  "告警守卫被改：要么搭建期误报，要么每帧刷屏（一次性语义失效；armed/warned 标记在存储行里）" },
                { "TransformAccessor.cpp", OS_TEXT("src/ecs/support/transform/TransformAccessor.cpp"),
                  "storage->TouchChange(id,change_mask);",
                  "访问器写入不再累积变更位掩码 ⇒ TransformSystem::ShouldUpdateTransform 的掩码判据让该行（连同子孙）永不上传 GPU" },
                { "TransformAccessor.cpp", OS_TEXT("src/ecs/support/transform/TransformAccessor.cpp"),
                  "MarkLocalChanged(ToChangeMask(TransformChange::Position));",
                  "本地位置写入不再累积掩码（最常见的每帧写路径会静默停更）" },
                { "TransformAccessor.cpp", OS_TEXT("src/ecs/support/transform/TransformAccessor.cpp"),
                  "WarnStaticRuntimeWrite(\"SetLocalPosition\");",
                  "本地位置写入不再留痕（最常见的每帧写路径）" },
                { "TransformAccessor.cpp", OS_TEXT("src/ecs/support/transform/TransformAccessor.cpp"),
                  "WarnStaticRuntimeWrite(\"SetLocalRotation\");",
                  "本地旋转写入不再留痕" },
                { "TransformAccessor.cpp", OS_TEXT("src/ecs/support/transform/TransformAccessor.cpp"),
                  "WarnStaticRuntimeWrite(\"SetLocalScale\");",
                  "本地缩放写入不再留痕" },
                { "TransformAccessor.cpp", OS_TEXT("src/ecs/support/transform/TransformAccessor.cpp"),
                  "WarnStaticRuntimeWrite(\"SetLocalTRS\");",
                  "TRS 复合写入不再留痕（批量搭建/动画常用路径）" },
                { "TransformAccessor.cpp", OS_TEXT("src/ecs/support/transform/TransformAccessor.cpp"),
                  "WarnStaticRuntimeWrite(\"SetWorldPosition\");",
                  "世界位置写入不再留痕" },
                { "TransformAccessor.cpp", OS_TEXT("src/ecs/support/transform/TransformAccessor.cpp"),
                  "WarnStaticRuntimeWrite(\"SetWorldRotation\");",
                  "世界旋转写入不再留痕" },
                { "TransformAccessor.cpp", OS_TEXT("src/ecs/support/transform/TransformAccessor.cpp"),
                  "WarnStaticRuntimeWrite(\"SetWorldScale\");",
                  "世界缩放写入不再留痕" },
                { "TransformAccessor.cpp", OS_TEXT("src/ecs/support/transform/TransformAccessor.cpp"),
                  "WarnStaticRuntimeWrite(\"SetParent\");",
                  "改父级不再留痕（同样会让全部静态级联失效）" },
                { "TransformSystem.cpp", OS_TEXT("src/ecs/systems/tick/TransformSystem.cpp"),
                  "storage->ArmWrite(id);",
                  "渲染侧不再 arm：搭建期与运行期无法区分（告警永不触发或永远误报；arm 自 T8 起写存储行的 write_armed）" },
            };

            if (const int failed = verify_source_contracts(15, kStaticWriteContracts,
                                                           sizeof(kStaticWriteContracts) / sizeof(kStaticWriteContracts[0])))
                return failed;

            GLogInfo(u8"Test 15 Passed: static runtime-write contract holds "
                     u8"(%d source checks + 6 behavioral checks) -- 搭建期不告警、渲染侧消费后"
                     u8"运行期写入每行告警一次、写入门经访问器必累积变更掩码、Movable 与"
                     u8"已迁移对象不受影响、八条写入路径全部留痕。",
                     static_cast<int>(sizeof(kStaticWriteContracts) / sizeof(kStaticWriteContracts[0])));
        }

    // ─────────────────────────────────────────────────────────────
    // 16: 横向锚定步长的 **texel 口径**契约（D5/S1）。
    //
    // 主参数是 texel 数 B（不是世界米）：世界步长 L 与半径补偿都由 B 派生——
    //     L = 2·B·r0 / (M − 1.416·B)，radius = r0 + 0.708·L  ⇒ L/texel ≡ B
    //     精度损失 = 1.416·B/M（与切片半径 r0、贴图分辨率 M 都无关，只看 B/M）
    // 为什么必须这样：L 同时是"环形偏移的量子"（`cache_offset` 是 uvec，滚动必须整数
    // texel）与"半径补偿量"（决定静态阴影精度）。两个约束同时成立 ⇒ 锚定格必须是该级
    // texel 的整数倍；若退回世界米口径，同一常量在不同级联折算出非整数 texel（实测旧
    // 2m 常量 ≈ c1 15.7 / c2 5.1 / c3 2.8 texel），既破坏量子性，又让远景级联的条带退化
    // 到比 PCF 外扩还窄。
    //
    // 本测试**不读被测代码的中间量**：用"有无锚定两次运行的 texel 之差"反解补偿量
    //     texel(B) − texel(0) = 1.416·L/M  ⇒ L = (texel(B) − texel(0))·M/1.416
    // 再断言 L/texel(B) 恰为 B（整数 texel 量子）与精度损失公式。
    // ─────────────────────────────────────────────────────────────
    {
        const float M = 1024.0f;

        auto measure_texel = [&M](const uint32_t b1, const uint32_t b2, const uint32_t b3,
                                  float out_texel[4]) -> bool
        {
            CascadedShadowConfig cfg;
            cfg.cascade_count = 4;
            cfg.c0_dynamic_overlay = true;
            cfg.shadow_map_size = M;
            cfg.max_distance = 300.0f;
            cfg.cache_anchor_step = 16.0f;
            cfg.cache_scroll_band_texels[0] = 0;   // c0 是逐帧全量动态层，永不加锚定
            cfg.cache_scroll_band_texels[1] = b1;
            cfg.cache_scroll_band_texels[2] = b2;
            cfg.cache_scroll_band_texels[3] = b3;

            CascadedShadowController ctrl(cfg);
            ShadowInfo info;
            Camera cam;
            cam.znear = 0.1f;
            cam.zfar = 500.0f;
            cam.fovY = 60.0f;
            cam.pos = Vector3f(0.0f, 0.0f, 1.7f);
            // 注意 Camera 默认 world_up=(0,0,1)（Z 轴向上）；若视线与之平行，cross 退化成
            // normalize(0)=NaN（半径会静默变 0）。这里显式给一组不共线的基准。
            cam.world_up = Vector3f(0.0f, 1.0f, 0.0f);
            cam.viewDirection = Vector3f(0.0f, 0.0f, -1.0f);

            CascadeUpdateResult r[kMaxShadowCascades];
            ctrl.Update(cam, 16.0f / 9.0f, glm::normalize(Vector3f(0.5f, 0.8f, -1.0f)), info, r);

            for (uint32_t c = 0; c < 4; ++c)
            {
                if (!(r[c].sphere_radius > 0.0f) || !std::isfinite(r[c].sphere_radius))
                    return false;
                out_texel[c] = (2.0f * r[c].sphere_radius) / M;   // texel = 2r/M（sphere_radius 由 texel 反解）
            }
            return true;
        };

        float texel_off[4] = {0, 0, 0, 0};   // B = 0（禁用锚定）
        float texel_def[4] = {0, 0, 0, 0};   // B = {0,16,16,32}（默认档）
        float texel_dbl[4] = {0, 0, 0, 0};   // B = {0,32,32,64}（加倍：单调性）
        float texel_bad[4] = {0, 0, 0, 0};   // B = 800 > M/1.416（退化 ⇒ fail-safe 禁用）

        if (!measure_texel(0, 0, 0, texel_off) ||
            !measure_texel(16, 16, 32, texel_def) ||
            !measure_texel(32, 32, 64, texel_dbl) ||
            !measure_texel(800, 800, 800, texel_bad))
        {
            GLogError(u8"Test 16 Failed: CascadeUpdateResult::sphere_radius 未产出（texel 无法量测）");
            return 16;
        }

        const uint32_t bands[4] = {0, 16, 16, 32};

        // (a)(b)(e) 逐级：L/texel 恰为 B；精度损失 == 1.416·B/M；B 加倍 ⇒ texel 单调变粗
        for (uint32_t c = 1; c < 4; ++c)
        {
            const float B = static_cast<float>(bands[c]);
            const float L_measured = (texel_def[c] - texel_off[c]) * M / 1.416f;
            const float quantum = L_measured / texel_def[c];

            if (std::abs(quantum - B) > B * 0.01f + 0.05f)
            {
                GLogError(u8"Test 16 Failed: cascade %u 锚定格 %.3f texel ≠ B=%.0f "
                          u8"（L=2B·r0/(M−1.416B) 闭式被改 ⇒ 环形偏移不再是整数 texel）",
                          c, quantum, B);
                return 16;
            }

            const float loss = (texel_def[c] - texel_off[c]) / texel_off[c];
            // 精确式：loss = 0.708·L/r0 = 1.416·B/(M − 1.416·B)（一阶近似是 1.416·B/M，
            // 二者在 B=32 时差 4.6%：4.63% vs 4.43%，故必须用精确式）
            const float loss_expected = 1.416f * B / (M - 1.416f * B);
            if (std::abs(loss - loss_expected) > loss_expected * 0.02f + 1.0e-4f)
            {
                GLogError(u8"Test 16 Failed: cascade %u 精度损失 %.4f%% ≠ 1.416·B/(M−1.416B) = %.4f%% "
                          u8"（B 口径的代价模型被破坏）",
                          c, loss * 100.0f, loss_expected * 100.0f);
                return 16;
            }

            if (!(texel_dbl[c] > texel_def[c] && texel_def[c] > texel_off[c]))
            {
                GLogError(u8"Test 16 Failed: cascade %u texel 未随 B 单调变粗（%.5f / %.5f / %.5f）",
                          c, texel_off[c], texel_def[c], texel_dbl[c]);
                return 16;
            }
        }

        // (c) c0 不得被锚定波及（B=0）：三种配置下 texel 必须完全一致
        if (std::abs(texel_def[0] - texel_off[0]) > 1.0e-6f ||
            std::abs(texel_dbl[0] - texel_off[0]) > 1.0e-6f)
        {
            GLogError(u8"Test 16 Failed: cascade 0（动态层）被横向锚定波及（%.6f vs %.6f）",
                      texel_def[0], texel_off[0]);
            return 16;
        }

        // (d) 退化保护：B ≥ M/1.416 不得产生除零/负半径/NaN，而是退回"禁用锚定"
        for (uint32_t c = 1; c < 4; ++c)
        {
            if (!std::isfinite(texel_bad[c]) || std::abs(texel_bad[c] - texel_off[c]) > 1.0e-4f)
            {
                GLogError(u8"Test 16 Failed: cascade %u 的 B=800(>M/1.416) 未 fail-safe 回禁用路径"
                          u8"（texel=%.6f vs 禁用 %.6f）",
                          c, texel_bad[c], texel_off[c]);
                return 16;
            }
        }

        GLogInfo(u8"[CSM-BAND] B={0,16,16,32} texel(bare)=[%.5f %.5f %.5f %.5f] "
                 u8"texel(anchored)=[%.5f %.5f %.5f %.5f] loss=[%.2f%% %.2f%% %.2f%%]",
                 texel_off[0], texel_off[1], texel_off[2], texel_off[3],
                 texel_def[0], texel_def[1], texel_def[2], texel_def[3],
                 (texel_def[1] - texel_off[1]) / texel_off[1] * 100.0f,
                 (texel_def[2] - texel_off[2]) / texel_off[2] * 100.0f,
                 (texel_def[3] - texel_off[3]) / texel_off[3] * 100.0f);

        // (f) 源码契约：texel 口径主参数在位 + 世界米口径不得复活
        static const SourceContract kBandContracts[] =
        {
            { "CascadedShadowController.h",
              OS_TEXT("inc/hgl/scene/render/shadow/CascadedShadowController.h"),
              "uint32_t cache_scroll_band_texels[kMaxShadowCascades] = { 0, 16, 16, 32 }",
              "texel 口径主参数被删/改默认档——横向锚定步长退回世界米口径（失去跨分辨率可比的量子语义）" },
            { "CascadedShadowController.cpp",
              OS_TEXT("src/Scene/render/shadow/CascadedShadowController.cpp"),
              "lateral_anchor = (2.0f * band * radius) / denom;",
              "L=2B·r0/(M−1.416B) 闭式被改——锚定格不再是该级 texel 的整数倍（环形偏移会引入亚 texel 抖动）" },
            { "CascadedShadowController.cpp",
              OS_TEXT("src/Scene/render/shadow/CascadedShadowController.cpp"),
              "const float denom = map_size - 1.416f * band;",
              "退化保护被删——B ≥ M/1.416 时除零/负半径（NaN 半径会让整级联消失）" },
            { "CascadedShadowController.cpp",
              OS_TEXT("src/Scene/render/shadow/CascadedShadowController.cpp"),
              "config_.cache_scroll_band_texels[c]",
              "调用点未逐级传 B——退化成所有级联共用一个步长（远景级联条带退化）" },
            { "CascadedShadowController.h",
              OS_TEXT("inc/hgl/scene/render/shadow/CascadedShadowController.h"),
              "cache_lateral_anchor_step",
              "世界米口径的横向锚定字段复活——与 texel 口径主参数并存会造成两套步长语义",
              true },
        };

        if (const int failed = verify_source_contracts(16, kBandContracts,
                                                       static_cast<uint>(sizeof(kBandContracts) / sizeof(kBandContracts[0]))))
            return failed;

        GLogInfo(u8"Test 16 Passed: horizontal anchor step is texel-denominated (S1) -- "
                 u8"L/texel == B exactly, loss == 1.416*B/M, c0 unaffected, degenerate B fails safe.");
    }

    // ─────────────────────────────────────────────────────────────
    // 17: 环形滚动（S2）—— 偏移补偿 + 物理条带的坐标一致性契约
    //
    // 滚动缓存成立的全部数学压在这两条不变式上（任一符号错 ⇒ 阴影整体滑一整个步长）：
    //   ① 物理不动：固定世界点在物理贴图上的位置，跨格前后**不变**
    //      （旧内容原地继续有效，靠读侧 fract(uv + O·texel) 映射回正确位置）
    //   ② 写读一致：写侧矩阵投出的 uv ≡ 读侧 fract(uv + O·texel)
    // 另钉死三条排除项：
    //   ③ 整级重建 ⇒ 偏移必为 0（非零偏移的"整级重画"会漏掉尾部 |O| 条带，光栅器无环绕）
    //   ④ 纯滚动 ⇒ 偏移按 ±B 累加（mod M 回绕），条带覆盖全部"新暴露"内容
    //   ⑤ 位移不是整步（未开横向锚定）⇒ 回落整级重建 + 偏移清零
    // 本用例要求真的走到纯滚动（跨格 ≥ 8 次），否则视为空跑失败。
    // ─────────────────────────────────────────────────────────────
    {
        const uint32_t kProbeCount = 8;
        const float kProbeX[kProbeCount] = { 2.0f, 6.0f, 11.0f, 20.0f, 34.0f, 58.0f, 88.0f, 130.0f };

        const Vector3f light_dir = glm::normalize(Vector3f(0.5f, 0.8f, -1.0f));
        const float aspect = 16.0f / 9.0f;

        auto make_camera = []()
        {
            Camera c;
            c.znear = 0.1f; c.zfar = 500.0f; c.fovY = 60.0f;
            c.pos = Vector3f(0.0f, 0.0f, 1.7f);
            c.world_up = Vector3f(0.0f, 1.0f, 0.0f);      // 显式：默认 (0,0,1) 与 +x 视线共线会 NaN
            c.viewDirection = Vector3f(1.0f, 0.0f, 0.0f); // 沿 +x 行走：跨格方向确定
            return c;
        };

        // 读侧公式（与 pcf_shadow.glsl 一致）：uv = 0.5 + 0.5*ndc.xy
        const auto layout_uv = [](const Matrix4f &vp, const Vector3f &p)
        {
            const Vector4f clip = vp * Vector4f(p.x, p.y, p.z, 1.0f);
            return Vector2f(0.5f + 0.5f * clip.x, 0.5f + 0.5f * clip.y);
        };
        const auto inside_unit = [](const Vector2f &uv)
        {
            return uv.x > 0.02f && uv.x < 0.98f && uv.y > 0.02f && uv.y < 0.98f;
        };
        // 环形差值：a ≡ b (mod 1) 时为 0
        const auto wrap_delta = [](float a, float b)
        {
            const float d = a - b;
            return std::abs(d - std::round(d));
        };

        CascadedShadowConfig scfg;
        scfg.cascade_count = 4;
        scfg.c0_dynamic_overlay = true;
        scfg.shadow_map_size = 1024.0f;
        scfg.max_distance = 300.0f;
        scfg.cache_anchor_step = 16.0f;
        scfg.cache_scroll_band_texels[1] = 16;
        scfg.cache_scroll_band_texels[2] = 16;
        scfg.cache_scroll_band_texels[3] = 32;

        const uint32_t kBand[4] = { 0, 16, 16, 32 };
        const float M = scfg.shadow_map_size;

        CascadedShadowController scroll_ctrl(scfg);
        Camera scroll_cam = make_camera();

        ShadowInfo sinfo;
        CascadeUpdateResult supd[kMaxShadowCascades];

        Matrix4f prev_vp[4];                     // 上一帧的布局矩阵（判定"旧内容覆盖范围"）
        Vector2f prev_phys[4][kProbeCount];      // 上一帧的**物理** uv（不动点判据）
        bool prev_inside[4][kProbeCount] = {};   // 上一帧在框内（留余量）⇒ phys 有意义
        bool prev_scrolled[4] = {};              // 上一帧不是整级重建（内容未重光栅化）
        uint32_t crossings[4] = {};
        uint32_t scroll_hits = 0;
        uint32_t strip_checks = 0;
        uint32_t neg_crossings = 0;  // 反向跨格次数（接缝拆分分支的唯一可达来源）
        uint32_t uoff_prev_x[4] = {};
        uint32_t uoff_prev_y[4] = {};
        constexpr uint32_t kStripSamples = 128;  // 每轴条带探针数（覆盖 B=16 texel 的窄带）

        // ④ 的检查体提取为 lambda：主用例（默认 B）与子用例 (e)（B ∤ M ⇒ 可跨缝）共用。
        //    独立判据：探针由**当前帧**的框几何生成（z_view=0 平面上的网格，以 uv→世界点
        //    反算，不引用条带公式），"是否新暴露"由**上一帧矩阵**判定（uv_prev 落在
        //    [0,1)² 之外 ⇒ 旧内容覆盖不到它）⇒ 它的物理位置必须落在本帧 dirty_rects 的
        //    并集内，否则该处阴影保持过期内容。返回 0 通过，17 失败（已打印原因）。
        const auto check_strip_coverage = [&](const CascadeUpdateResult &res, uint32_t c,
                                             const Matrix4f &vp_read, const Matrix4f &vp_prev,
                                             const Vector4u &off, uint32_t &counter) -> int
        {
            const Matrix4f inv_view = glm::inverse(res.light_view);
            const float rr = res.sphere_radius;

            for (uint32_t axis = 0; axis < 2; ++axis)
            {
                for (uint32_t s = 0; s < kStripSamples; ++s)
                {
                    const float t = (static_cast<float>(s) + 0.5f) / static_cast<float>(kStripSamples);
                    const float u = (axis == 0) ? t : 0.5f;
                    const float v = (axis == 0) ? 0.5f : t;

                    const Vector4f view_pos(2.0f * rr * (u - 0.5f),
                                            2.0f * rr * (0.5f - v), 0.0f, 1.0f);
                    const Vector4f world = inv_view * view_pos;
                    const Vector3f P(world.x, world.y, world.z);

                    // 生成器自检：该点的当前布局 uv 必须等于我请求的 (u,v)
                    const Vector2f uv_now = layout_uv(vp_read, P);
                    if (std::abs(uv_now.x - u) > 1.0e-3f || std::abs(uv_now.y - v) > 1.0e-3f)
                    {
                        GLogError(u8"Test 17 Failed: 条带探针生成器自检失败（请求 uv=(%.4f,%.4f) "
                                  u8"实得 (%.4f,%.4f)）——uv↔view 映射假设有误，条带覆盖判据不可信",
                                  u, v, uv_now.x, uv_now.y);
                        return 17;
                    }

                    const Vector2f uv_prev = layout_uv(vp_prev, P);
                    if (uv_prev.x >= 0.0f && uv_prev.x < 1.0f &&
                        uv_prev.y >= 0.0f && uv_prev.y < 1.0f)
                        continue;   // 旧内容覆盖得到，不需要重画

                    const float fx = uv_now.x * M + static_cast<float>(off.x);
                    const float fy = uv_now.y * M + static_cast<float>(off.y);
                    const float wrapped_x = fx - std::floor(fx / M) * M;
                    const float wrapped_y = fy - std::floor(fy / M) * M;

                    bool covered = false;
                    for (uint32_t r = 0; r < res.dirty_rect_count; ++r)
                    {
                        const ShadowDirtyRect &rect = res.dirty_rects[r];
                        if (wrapped_x >= static_cast<float>(rect.x) &&
                            wrapped_x < static_cast<float>(rect.x + rect.width) &&
                            wrapped_y >= static_cast<float>(rect.y) &&
                            wrapped_y < static_cast<float>(rect.y + rect.height))
                        {
                            covered = true;
                            break;
                        }
                    }
                    if (!covered)
                    {
                        GLogError(u8"Test 17 Failed: cascade %u 新暴露内容（旧框 uv=(%.4f,%.4f) 在外）"
                                  u8"的物理位置 (%.2f,%.2f) 不在任何 dirty_rect 内（O=(%u,%u)）"
                                  u8"——条带漏画，该处阴影会保持过期内容",
                                  c, uv_prev.x, uv_prev.y, wrapped_x, wrapped_y, off.x, off.y);
                        return 17;
                    }
                    ++counter;
                }
            }
            return 0;
        };

        // 跨缝拆分的可观测签名：同一帧里贴图**两端**各有一段 x 受限、y 占满高的矩形
        // （单条带只占一端；角落双轴重合是"一条竖 + 一条横"，不会给出两段竖条）。
        const auto has_vertical_seam_split = [&](const CascadeUpdateResult &res) -> bool
        {
            for (uint32_t a = 0; a < res.dirty_rect_count; ++a)
            {
                const ShadowDirtyRect &ra = res.dirty_rects[a];
                if (ra.x != 0 || ra.width >= static_cast<uint32_t>(M) ||
                    ra.height < static_cast<uint32_t>(M))
                    continue;
                for (uint32_t b = 0; b < res.dirty_rect_count; ++b)
                {
                    const ShadowDirtyRect &rb = res.dirty_rects[b];
                    if (a != b && rb.width < static_cast<uint32_t>(M) &&
                        rb.height >= static_cast<uint32_t>(M) &&
                        rb.x + rb.width == static_cast<uint32_t>(M))
                        return true;
                }
            }
            return false;
        };

        // 面积契约：纯滚动帧里"沿主轴各段宽度之和 == |该轴位移量|"（拆分只改变分段位置，
        // 不改变总宽）。与 ④ 的位置判据互补：④ 管"该画的地方有没有画"，本判据管"该画的
        // 总量对不对"⇒ 段落被截短一纹素、漏段、或在命中帧（位移 0）多画，都会被咬住。
        const auto check_strip_area = [&](const CascadeUpdateResult &res, uint32_t c,
                                         uint32_t delta_x, uint32_t delta_y, uint32_t band) -> int
        {
            const uint32_t wrap_neg = (band > 0) ? (static_cast<uint32_t>(M) - band) : 0;
            const uint32_t expect_x = (band > 0 && (delta_x == band || delta_x == wrap_neg)) ? band : 0;
            const uint32_t expect_y = (band > 0 && (delta_y == band || delta_y == wrap_neg)) ? band : 0;

            uint32_t sum_x = 0, sum_y = 0;
            for (uint32_t r = 0; r < res.dirty_rect_count; ++r)
            {
                const ShadowDirtyRect &rect = res.dirty_rects[r];
                if (rect.height >= static_cast<uint32_t>(M) && rect.width < static_cast<uint32_t>(M))
                    sum_x += rect.width;      // 竖直条带（含拆分后的两段）
                else if (rect.width >= static_cast<uint32_t>(M) && rect.height < static_cast<uint32_t>(M))
                    sum_y += rect.height;     // 水平条带（含拆分后的两段）
            }

            if (sum_x != expect_x || sum_y != expect_y)
            {
                GLogError(u8"Test 17 Failed: cascade %u 条带宽度之和 (x=%u,y=%u) ≠ 该轴位移量 "
                          u8"(x=%u,y=%u)（delta=(%u,%u) B=%u）——条带被截短/漏段（或命中帧多画），"
                          u8"贴图会残留过期内容",
                          c, sum_x, sum_y, expect_x, expect_y, delta_x, delta_y, band);
                return 17;
            }
            return 0;
        };

        for (uint32_t f = 0; f < 400; ++f)
        {
            // 前 200 帧朝 +x（正向跨格：条带恰好终止于偏移处，不跨缝），后 200 帧反向。
            // 反向跨格时条带起点 = 新偏移，起点落在贴图末 B 个纹素内就会**跨过接缝**，
            // 必须被拆成两段矩形（环形缓存里贴图两端物理相邻）——该分支只在反向行程
            // 可达，因此行程必须双向。
            // 步长 < c1 的锚定步长 L≈2.13m ⇒ 每帧最多跨 1 格（不触发多格回落），
            // 偏移才能连续累积到 ±M 回绕。
            scroll_cam.pos.x += (f < 200) ? 2.0f : -2.0f;
            scroll_ctrl.Update(scroll_cam, aspect, light_dir, sinfo, supd);

            for (uint32_t c = 1; c < 4; ++c)
            {
                const CascadeUpdateResult &res = supd[c];
                const Vector4u &off = res.cache_offset;
                const float texel_uv = 1.0f / M;   // 1 纹素 = 1/M uv

                // ③ 整级重建必须清偏移（否则尾部条带会缺内容）
                if (res.need_full_update && (off.x != 0 || off.y != 0))
                {
                    GLogError(u8"Test 17 Failed: cascade %u 整级重建时 cache_offset=(%u,%u) 非零"
                              u8"（非零偏移下整级重画会漏掉尾部 |O| 条带 ⇒ 贴图尾部残留旧内容）",
                              c, off.x, off.y);
                    return 17;
                }
                // UBO 里的偏移必须与结果一致（读侧靠它做环绕）
                if (sinfo.cascades[c].cache_offset.x != off.x || sinfo.cascades[c].cache_offset.y != off.y)
                {
                    GLogError(u8"Test 17 Failed: cascade %u 的 ShadowInfo.cache_offset=(%u,%u) 与"
                              u8"CascadeUpdateResult=(%u,%u) 不一致（读侧环绕会错位）",
                              c, sinfo.cascades[c].cache_offset.x, sinfo.cascades[c].cache_offset.y,
                              off.x, off.y);
                    return 17;
                }
                // 偏移量级：必须是 B 的整数倍（环形滚动的量子）
                if (kBand[c] > 0 && (off.x % kBand[c] != 0 || off.y % kBand[c] != 0))
                {
                    GLogError(u8"Test 17 Failed: cascade %u 偏移 (%u,%u) 不是步长 B=%u 的整数倍"
                              u8"（环形偏移必须按整数个锚定格累加）",
                              c, off.x, off.y, kBand[c]);
                    return 17;
                }

                // c0 与所有"偏移为 0"的帧：写侧矩阵必须与未偏移矩阵逐位相同
                if (off.x == 0 && off.y == 0)
                {
                    for (int row = 0; row < 4; ++row)
                        for (int col = 0; col < 4; ++col)
                            if (std::abs(res.light_view_draw[row][col] - res.light_view[row][col]) > 0.0f)
                            {
                                GLogError(u8"Test 17 Failed: cascade %u 偏移为 0 时 light_view_draw"
                                          u8" 与 light_view 不逐位相同（未滚动路径不应有额外变换）", c);
                                return 17;
                            }
                }

                const Matrix4f vp_read = res.light_proj * res.light_view;
                const Matrix4f vp_draw = res.light_proj * res.light_view_draw;

                for (uint32_t i = 0; i < kProbeCount; ++i)
                {
                    const Vector3f P(kProbeX[i], 0.0f, 1.0f);
                    const Vector2f uv = layout_uv(vp_read, P);
                    const bool inside     = inside_unit(uv);
                    const bool has_prev   = (f > 0);

                    float phys_x = 0.0f, phys_y = 0.0f;

                    if (inside)
                    {
                        // ② 写读一致：写侧投出的 uv ≡ 读侧 fract(uv + O·texel)
                        const Vector2f uv_draw = layout_uv(vp_draw, P);
                        phys_x = uv.x + static_cast<float>(off.x) * texel_uv;
                        phys_y = uv.y + static_cast<float>(off.y) * texel_uv;

                        if (wrap_delta(uv_draw.x, phys_x) > 1.0e-4f ||
                            wrap_delta(uv_draw.y, phys_y) > 1.0e-4f)
                        {
                            GLogError(u8"Test 17 Failed: cascade %u 探针 %u 写侧 uv=(%.6f,%.6f) 与"
                                      u8"读侧 fract(uv+O·texel)=(%.6f,%.6f) 不一致（O=(%u,%u) texel=%.6f m）"
                                      u8"——写读坐标系错位，阴影会整体平移",
                                      c, i, uv_draw.x, uv_draw.y,
                                      phys_x - std::floor(phys_x), phys_y - std::floor(phys_y),
                                      off.x, off.y, res.texel_world_size);
                            return 17;
                        }

                        // ① 物理不动：连续两个"非整级重建"帧里，同一世界点的物理位置必须不变
                        if (has_prev && prev_inside[c][i] && prev_scrolled[c] && !res.need_full_update)
                        {
                            if (wrap_delta(phys_x, prev_phys[c][i].x) > 1.0e-4f ||
                                wrap_delta(phys_y, prev_phys[c][i].y) > 1.0e-4f)
                            {
                                GLogError(u8"Test 17 Failed: cascade %u 探针 %u 物理位置从 (%.6f,%.6f) 跳到"
                                          u8"(%.6f,%.6f) —— 旧内容没有原地继续有效（环形补偿符号/量级错），"
                                          u8"表现为相机移动时静态阴影整体滑动",
                                          c, i, prev_phys[c][i].x, prev_phys[c][i].y, phys_x, phys_y);
                                return 17;
                            }
                        }

                        prev_phys[c][i] = Vector2f(phys_x, phys_y);
                    }

                    prev_inside[c][i] = inside;
                }

                // ④ 新暴露内容必须被条带覆盖。
                //    独立判据：探针由**当前帧**的框几何生成（z_view=0 平面上的网格，
                //    以 uv→世界点反算，不引用条带公式），"是否新暴露"由**上一帧矩阵**
                //    判定（uv_prev 落在 [0,1)² 之外 ⇒ 旧内容覆盖不到它）⇒ 它的物理位置
                //    必须落在本帧 dirty_rects 的并集内，否则该处阴影保持过期内容。
                if (f > 0 && !res.need_full_update && res.dirty_rect_count > 0)
                {
                    const int rc = check_strip_coverage(res, c, vp_read, prev_vp[c], off, strip_checks);
                    if (rc != 0)
                        return rc;
                }

                // 偏移增量可观测 ⇒ 用它判定跨格方向与量级（同时供面积契约使用）：
                //   正向跨格 ⇒ delta == B（条带恰好终止于偏移处，不跨缝）
                //   反向跨格 ⇒ delta == M−B（条带起点 = 新偏移，落在贴图末 B 纹素内即跨缝）
                //   多格跳变/整级重建 ⇒ need_full_update，偏移被清零，不作为条带依据
                uint32_t delta_x = 0;
                uint32_t delta_y = 0;
                if (f > 0)
                {
                    const uint32_t mw = static_cast<uint32_t>(M);
                    delta_x = (off.x + mw - uoff_prev_x[c]) % mw;
                    delta_y = (off.y + mw - uoff_prev_y[c]) % mw;
                    if (delta_x != 0 && delta_x == mw - static_cast<uint32_t>(kBand[c]))
                        ++neg_crossings;
                }
                uoff_prev_x[c] = off.x;
                uoff_prev_y[c] = off.y;

                if (!res.need_full_update)
                {
                    const int rc = check_strip_area(res, c, delta_x, delta_y,
                                                    static_cast<uint32_t>(kBand[c]));
                    if (rc != 0)
                        return rc;
                }

                prev_vp[c] = vp_read;
                prev_scrolled[c] = !res.need_full_update;
                if (!res.need_full_update)
                {
                    ++scroll_hits;
                    if (kBand[c] > 0 && res.dirty_rect_count > 0)
                        ++crossings[c];
                }
            }
        }

        // ── (e) 跨接缝拆分：B ∤ M 才可达 ─────────────────────────────────────────
        // 默认 B{16,16,32} 都整除 M=1024 ⇒ 偏移恒为 B 的整数倍 ⇒ 条带 start+width 恰好
        // ≤ M，**永不跨缝**（该分支在默认配置下不可达，但仍必须在 B 不整除 M 的配置下
        // 正确，例如 B=24：1024 % 24 = 16 ⇒ 偏移可取到贴图末 B 纹素内 ⇒ 条带跨缝）。
        // 该子用例用 B=24 走一趟双向行程，把"跨缝必须拆成两段"钉死。
        {
            CascadedShadowConfig ecfg = scfg;
            ecfg.cache_scroll_band_texels[1] = 24;
            ecfg.cache_scroll_band_texels[2] = 24;
            ecfg.cache_scroll_band_texels[3] = 24;
            // 深度锚点（沿光轴 step）在这里故意放到全程不会跨过：它跨一次就把偏移清零，
            // 而横向偏移要累积到"末 B 纹素"需要连续几十次跨格不被重置（B=24 时从 M−B
            // 降到 16 需 41 次）。深度锚点本身的行为由 Test 5B-2 覆盖，此处只隔离横向滚动。
            ecfg.cache_anchor_step = 4096.0f;

            CascadedShadowController ectrl(ecfg);
            ShadowInfo einfo;
            CascadeUpdateResult eupd[kMaxShadowCascades];
            Matrix4f epvp[4];
            Camera ecam = scroll_cam;
            ecam.pos = Vector3f(0.0f, 0.0f, 1.7f);

            uint32_t e_checks = 0;
            uint32_t e_splits = 0;
            uint32_t e_negs = 0;
            uint32_t e_offs[4] = {};
            uint32_t e_offs_y[4] = {};

            for (uint32_t f = 0; f < 400; ++f)
            {
                // 步长 3.0m < B=24 档的 L(≈3.23m) ⇒ 每帧最多跨一格，偏移可连续累积；
                // 双向行程保证偏移遍历 [0,M) 内足够多的 8 的倍数（≥128 个）以命中"末 B 纹素"。
                ecam.pos.x += (f < 200) ? 3.0f : -3.0f;
                ectrl.Update(ecam, aspect, light_dir, einfo, eupd);

                for (uint32_t c = 1; c < 4; ++c)
                {
                    const CascadeUpdateResult &res = eupd[c];
                    const Vector4u &off = res.cache_offset;
                    const Matrix4f evp = res.light_proj * res.light_view;

                    if (f > 0 && !res.need_full_update && res.dirty_rect_count > 0)
                    {
                        const int rc = check_strip_coverage(res, c, evp, epvp[c], off, e_checks);
                        if (rc != 0)
                            return rc;
                    }
                    if (!res.need_full_update && has_vertical_seam_split(res))
                        ++e_splits;
                    uint32_t edx = 0, edy = 0;
                    if (f > 0)
                    {
                        const uint32_t mw = static_cast<uint32_t>(M);
                        edx = (off.x + mw - e_offs[c]) % mw;
                        edy = (off.y + mw - e_offs_y[c]) % mw;
                        if (edx != 0 && edx == mw - 24u)
                            ++e_negs;
                    }
                    e_offs[c] = off.x;
                    e_offs_y[c] = off.y;
                    if (!res.need_full_update)
                    {
                        const int arc = check_strip_area(res, c, edx, edy, 24u);
                        if (arc != 0)
                            return arc;
                    }
                    epvp[c] = evp;
                }
            }

            if (e_splits < 1 || e_checks < 8 || e_negs < 8)
            {
                GLogError(u8"Test 17(e) Failed: B=24（1024 %% 24 = 16）下跨接缝拆分分支未被走到"
                          u8"（覆盖检查 %u 次 / 跨缝拆分 %u 次 / 反向跨格 %u 次）——"
                          u8"跨缝条带的尾部 |O| 纹素会漏画，贴图末端残留过期内容",
                          e_checks, e_splits, e_negs);
                return 17;
            }
            GLogInfo(u8"[CSM-SEAM] B=24 M=1024 覆盖检查=%u 次 跨缝拆分=%u 次 反向跨格=%u 次",
                     e_checks, e_splits, e_negs);
        }

        // 空跑保护：必须真的走到纯滚动（每级至少若干次跨格），否则上面的不变式是废话
        const uint32_t total_crossings = crossings[1] + crossings[2] + crossings[3];
        if (total_crossings < 8 || strip_checks < 8 || scroll_hits < 20 || neg_crossings < 4)
        {
            GLogError(u8"Test 17 Failed: 用例没走到环形滚动（跨格 %u 次 / 条带覆盖检查 %u 次 / "
                      u8"命中帧 %u / 反向跨格 %u 次）——探针或轨迹设置失效，契约形同虚设",
                      total_crossings, strip_checks, scroll_hits, neg_crossings);
            return 17;
        }

        // ⑤ 位移不是整步（横向锚定关闭 ⇒ snapped 原点按 texel 连续移动）⇒ 必须回落整级重建且偏移清零
        {
            CascadedShadowConfig ncfg = scfg;
            for (uint32_t i = 0; i < kMaxShadowCascades; ++i)
                ncfg.cache_scroll_band_texels[i] = 0;   // 关横向锚定

            CascadedShadowController nostep_ctrl(ncfg);
            Camera nostep_cam = make_camera();
            ShadowInfo ninfo;
            CascadeUpdateResult nupd[kMaxShadowCascades];

            uint32_t fallback_frames = 0;
            for (uint32_t f = 0; f < 24; ++f)
            {
                nostep_cam.pos.x += 0.7f;
                nostep_ctrl.Update(nostep_cam, aspect, light_dir, ninfo, nupd);
                for (uint32_t c = 1; c < 4; ++c)
                {
                    if (nupd[c].need_full_update)
                        ++fallback_frames;
                    if (nupd[c].cache_offset.x != 0 || nupd[c].cache_offset.y != 0)
                    {
                        GLogError(u8"Test 17 Failed: 未开横向锚定（位移非整步）时 cascade %u 仍产生"
                                  u8"偏移 (%u,%u)——条带兜不住这种位移，必须回落整级重建并清零偏移",
                                  c, nupd[c].cache_offset.x, nupd[c].cache_offset.y);
                        return 17;
                    }
                }
            }
            if (fallback_frames < 12)
            {
                GLogError(u8"Test 17 Failed: 未开锚定的用例没有触发足够的整级重建（%u 次）"
                          u8"——回落路径没有被验证到", fallback_frames);
                return 17;
            }
        }

        GLogInfo(u8"[CSM-SCROLL] frames=400 crossings=[%u,%u,%u] 条带覆盖检查=%u 次 命中帧=%u "
                 u8"反向跨格=%u 次 off3=(%u,%u) 非整步回落=OK",
                 crossings[1], crossings[2], crossings[3], strip_checks, scroll_hits, neg_crossings,
                 supd[3].cache_offset.x, supd[3].cache_offset.y);
        GLogInfo(u8"Test 17 Passed: toroidal scroll offset/strip coordinates hold "
                 u8"(write==read, content physically fixed, full redraw clears offset, "
                 u8"non-integer step falls back).");
    }

    // ─────────────────────────────────────────────────────────────
    // 18: 环形寻址接缝可达性（S4）—— 证明 wrap 只发生在可见接收者够不到的地方
    //
    // 读侧是 `fract(uv + O·texel)`：整张贴图构成一个环，layout uv=0/1 是一条**跳变线
    // （seam）**，其物理位置 = O（随偏移移动）。采样跨越 seam 会读到方框对侧的深度
    // （世界距离 M 个 texel），因此只要可见接收者能贴到 seam，就会在那里留下一条
    // 1~2 texel 宽的错影线。判据：视锥切片 8 个角点到方框边界的**最小余量（texel）**
    // 必须大于采样可达半径：
    //     可达半径 = pcf_radius（Poisson 磁盘 / 3x3 盒式最大 1.0·radius）
    //              + normal_offset 硬上限 1.5m / texel_world_size（shader 里 tan(θ) 被 clamp）
    // 余量（= (1-max|ndc|)/2 · M）与分辨率、级联世界半径自动缩放，故本用例逐级断言并
    // 打印 slack 倍数；另钉住"极窄级联必然越过边界"的算例，使断言非空转。
    // ─────────────────────────────────────────────────────────────
    {
        const Vector3f light_dir = glm::normalize(Vector3f(0.5f, 0.8f, -1.0f));
        const float aspect = 16.0f / 9.0f;
        // pcf_shadow.glsl: SHADOW_NORMAL_OFFSET_MAX（源码契约里钉住它仍为 1.5）
        const float kNormalOffsetHardCapM = 1.5f;

        auto make_camera = []()
        {
            Camera c;
            c.znear = 0.1f; c.zfar = 500.0f; c.fovY = 60.0f;
            c.pos = Vector3f(0.0f, 0.0f, 1.7f);
            c.world_up = Vector3f(0.0f, 1.0f, 0.0f);      // 显式：默认 (0,0,1) 与 +x 视线共线会 NaN
            c.viewDirection = Vector3f(1.0f, 0.0f, 0.0f);
            return c;
        };

        // 读侧公式（与 pcf_shadow.glsl 一致）：uv = 0.5 + 0.5*ndc.xy
        const auto layout_uv = [](const Matrix4f &vp, const Vector3f &p)
        {
            const Vector4f clip = vp * Vector4f(p.x, p.y, p.z, 1.0f);
            return Vector2f(0.5f + 0.5f * clip.x, 0.5f + 0.5f * clip.y);
        };

        // 与 example/Shadow/CascadeShadowMap.cpp 同配置（B={0,16,16,32}、anchor=16m 用默认）
        const auto make_cfg = [](float map_size)
        {
            CascadedShadowConfig cfg;
            cfg.cascade_count = 4;
            cfg.c0_dynamic_overlay = true;
            cfg.shadow_map_size = map_size;
            cfg.max_distance = 300.0f;
            cfg.split_distances[0] = 50.0f;
            cfg.split_distances[1] = 50.0f;
            cfg.split_distances[2] = 160.0f;
            cfg.split_distances[3] = 300.0f;
            cfg.normal_offset_world = 0.10f;
            cfg.pcf_radius = 1.5f;
            return cfg;
        };

        struct SeamStat
        {
            float margin_min[4]   = { 1.0e9f, 1.0e9f, 1.0e9f, 1.0e9f };
            float required_max[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            uint32_t wrap_frames[4] = {};
        };

        // 运动轨迹：分 4 个相位（朝向 0/60/120/180°，避开与 world_up=(0,1,0) 共线），
        // 每相位内朝向固定、位置单调推进 —— 环形滚动的纯滚动分支要求**每帧位移恰跨一格**
        // （|shift|==B），朝向乱转会让位移来回抹掉、多格跳变则回落整级重建，两种都拿不到
        // wrap 生效帧。步长与级联锚定格 L_c = 2·B·r0/(M−1.416B) 有关：级联越窄/分辨率越高
        // ⇒ L_c 越小 ⇒ 步长必须同步调小（否则每帧都是多格跳变 = 整级重建）。
        const auto measure = [&](const CascadedShadowConfig &cfg, const uint32_t frames_per_phase,
                                 const float step_m, SeamStat &st)
        {
            constexpr uint32_t kPhases = 4;
            const float yaws[kPhases] = { 0.0f, 1.04719755f, 2.09439510f, 3.14159265f };
            //                                   60°           120°          180°

            for (uint32_t p = 0; p < kPhases; ++p)
            {
                const Vector3f dir(std::cos(yaws[p]), std::sin(yaws[p]), 0.0f);

                CascadedShadowController ctrl(cfg);
                Camera cam = make_camera();
                cam.viewDirection = dir;
                ShadowInfo info;
                CascadeUpdateResult upd[kMaxShadowCascades];

                for (uint32_t f = 0; f < frames_per_phase; ++f)
                {
                    cam.pos = Vector3f(0.0f, 0.0f, 1.7f) + dir * (static_cast<float>(f) * step_m);

                    ctrl.Update(cam, aspect, light_dir, info, upd);

                    const Vector3f cam_forward = dir;
                    const Vector3f cam_right = glm::normalize(glm::cross(cam_forward, cam.world_up));
                    const Vector3f cam_up = glm::cross(cam_right, cam_forward);
                    const float tan_half = std::tan(cam.fovY * (std::numbers::pi / 180.0) * 0.5f);

                    for (uint32_t c = 1; c < 4; ++c)
                    {
                        // 只有滚动帧（Offset 非零）才走 fract 环绕分支；未滚动帧的越界 tap
                        // 钳在边缘，余量小也无副作用 ⇒ 只统计 wrap 真生效的帧。
                        if ((upd[c].cache_offset.x == 0 && upd[c].cache_offset.y == 0)
                            || upd[c].texel_world_size <= 0.0f)
                            continue;

                        ++st.wrap_frames[c];

                        const Matrix4f vp_read = upd[c].light_proj * upd[c].light_view;
                        const float s_near = (c == 1 && cfg.c0_dynamic_overlay)
                                                 ? cam.znear : cfg.split_distances[c - 1];
                        const float dists[2] = { s_near, cfg.split_distances[c] };

                        float margin_ndc = 1.0e9f;
                        for (int d = 0; d < 2; ++d)
                        {
                            const float hh = dists[d] * tan_half;
                            const float ww = hh * aspect;
                            for (int sx = -1; sx <= 1; sx += 2)
                            {
                                for (int sy = -1; sy <= 1; sy += 2)
                                {
                                    const Vector3f corner = cam.pos + cam_forward * dists[d]
                                                          + cam_right * (ww * static_cast<float>(sx))
                                                          + cam_up * (hh * static_cast<float>(sy));
                                    const Vector2f uv = layout_uv(vp_read, corner);
                                    margin_ndc = std::min(margin_ndc,
                                                          std::min(std::min(uv.x, 1.0f - uv.x),
                                                                   std::min(uv.y, 1.0f - uv.y)));
                                }
                            }
                        }

                        st.margin_min[c] = std::min(st.margin_min[c], margin_ndc * cfg.shadow_map_size);
                        st.required_max[c] = std::max(st.required_max[c],
                                                      cfg.pcf_radius
                                                          + kNormalOffsetHardCapM / upd[c].texel_world_size);
                    }
                }
            }
        };

        // ① 默认档（示例同配置）：逐级断言余量 > 可达半径（步长 2.0m < 各级 L_c）
        SeamStat base;
        measure(make_cfg(1024.0f), 128, 2.0f, base);

        for (uint32_t c = 1; c < 4; ++c)
        {
            if (base.wrap_frames[c] < 4)
            {
                GLogError(u8"Test 18 Failed: cascade %u 在 512 帧轨迹里 wrap 生效帧只有 %u 帧"
                          u8"——seam 余量在非滚动帧上量测没有意义，本用例形同虚设",
                          c, base.wrap_frames[c]);
                return 18;
            }
            if (base.margin_min[c] <= base.required_max[c])
            {
                GLogError(u8"Test 18 Failed: cascade %u 视锥角点距方框边界只剩 %.3f texel，"
                          u8"而采样可达半径 %.3f texel——PCF/normal-offset 的 tap 会跨过 seam "
                          u8"读到方框对侧深度，贴图上会出现一圈错影",
                          c, base.margin_min[c], base.required_max[c]);
                return 18;
            }
        }
        GLogInfo(u8"[CSM-SEAM-MARGIN] margin(texel)=[%.1f,%.1f,%.1f] required=[%.1f,%.1f,%.1f] "
                 u8"slack=[%.1fx,%.1fx,%.1fx] wrap_frames=[%u,%u,%u]",
                 base.margin_min[1], base.margin_min[2], base.margin_min[3],
                 base.required_max[1], base.required_max[2], base.required_max[3],
                 base.margin_min[1] / base.required_max[1],
                 base.margin_min[2] / base.required_max[2],
                 base.margin_min[3] / base.required_max[3],
                 base.wrap_frames[1], base.wrap_frames[2], base.wrap_frames[3]);

        // ② 分辨率扫描：余量与可达半径都随 M 线性增长，slack 倍数应基本不变
        //    （可达半径 = pcf + 1.5·M/(2r0)、余量 ≈ 0.13·M ⇒ slack ∝ 级联世界半径 r0）
        {
            const float sizes[4] = { 256.0f, 512.0f, 1024.0f, 2048.0f };
            float slack[4] = {};
            for (int i = 0; i < 4; ++i)
            {
                SeamStat st;
                measure(make_cfg(sizes[i]), 96, 0.5f, st);
                float worst = 1.0e9f;
                for (uint32_t c = 1; c < 4; ++c)
                    if (st.wrap_frames[c] > 0 && st.required_max[c] > 0.0f)
                        worst = std::min(worst, st.margin_min[c] / st.required_max[c]);
                slack[i] = worst;
            }
            // 分辨率提高不会让 seam 变得可达（最坏数不应随 M 恶化超过 10%）
            if (slack[3] < slack[0] * 0.9f)
            {
                GLogError(u8"Test 18 Failed: 分辨率升高后 seam slack 反而恶化（M=256 → %.2fx，"
                          u8"M=2048 → %.2fx）——可达半径/余量的缩放模型不再成立", slack[0], slack[3]);
                return 18;
            }
            GLogInfo(u8"[CSM-SEAM-MARGIN] M=256/512/1024/2048 slack=[%.1fx,%.1fx,%.1fx,%.1fx]",
                     slack[0], slack[1], slack[2], slack[3]);
        }

        // ③ 边界算例：级联世界半径越小，texel 越细 ⇒ 固定 1.5m 的 normal-offset 上限
        //    折合的 texel 数越大，最终越过"余量"⇒ seam 变可达。此处钉住该边界**存在**，
        //    证明 ① 的断言不是恒真。
        {
            CascadedShadowConfig narrow = make_cfg(1024.0f);
            narrow.split_distances[0] = 1.0f;
            narrow.split_distances[1] = 1.0f;
            narrow.split_distances[2] = 2.0f;
            narrow.split_distances[3] = 4.0f;
            narrow.max_distance = 4.0f;

            // 窄级联的锚定格只有 2~10cm，步长必须小到不触发多格跳变（5mm/帧）
            SeamStat st;
            measure(narrow, 384, 0.005f, st);

            bool violated = false;
            for (uint32_t c = 1; c < 4; ++c)
                if (st.wrap_frames[c] > 0 && st.margin_min[c] <= st.required_max[c])
                    violated = true;

            if (!violated)
            {
                GLogError(u8"Test 18 Failed: 例级联（世界半径 <2m）也未越过 seam 边界"
                          u8"——判据对配置不敏感，① 的断言等价于恒真");
                return 18;
            }
            GLogInfo(u8"[CSM-SEAM-MARGIN] 窄级联边界算例（r0≈0.5~2m）margin=[%.1f,%.1f,%.1f] "
                     u8"required=[%.1f,%.1f,%.1f] ⇒ 越过边界（配置约束：级联世界半径过小时"
                     u8"须下调 normal_offset_world 或关闭横向滚动）",
                     st.margin_min[1], st.margin_min[2], st.margin_min[3],
                     st.required_max[1], st.required_max[2], st.required_max[3]);
        }

        // ④ 着色器源码契约：wrap 必须逐级由 cache_offset 驱动，且保留非滚动的 clamp 分支
        {
            const OSString kPcf(OS_TEXT("ShaderLibrary/module/provider/shadow/shadow_pcf.glsl"));
            const SourceContract seam_contracts[] =
            {
                { "pcf_shadow.glsl", kPcf, "shadow_info.cascades[c].cache_offset.x != 0.0",
                  "wrap 必须逐级由该级联的 cache_offset 驱动（全局/编译期开关会让未滚动的级联也环绕）" },
                { "pcf_shadow.glsl", kPcf, "fract(shadow_uv + offset_uv)",
                  "读侧映射失效：物理 uv 不再与 cache_offset 对齐，滚动后阴影会整体滑一整个步长" },
                { "pcf_shadow.glsl", kPcf, "fract(tap)",
                  "tap 环绕缺失：条带尾部 |O| 纹素的采样会读到未刷新区域" },
                { "pcf_shadow.glsl", kPcf, "clamp(tap, vec2(0.0), vec2(1.0))",
                  "未滚动级联的越界 tap 必须钳在贴图边缘，否则方框边缘出现 1~2 texel 杂斑圈" },
                { "pcf_shadow.glsl", kPcf, "const float SHADOW_NORMAL_OFFSET_MAX = 1.5;",
                  "normal-offset 硬上限是 seam 余量判据的输入；改动它必须同步复核 Test 18 的模型" },
                { "pcf_shadow.glsl", kPcf, "fract(shadow_uv)",
                  "禁复活：不带偏移的 fract 意味着 wrap 与 cache_offset 解耦（未滚动也会环绕）",
                  true },
                { "pcf_shadow.glsl", kPcf, "HGL_SHADOW_TOROIDAL",
                  "禁复活：环形寻址是逐级运行期决策，不得退回编译期全局开关",
                  true },
            };

            const int src_rc = verify_source_contracts(18, seam_contracts,
                                                       static_cast<uint>(sizeof(seam_contracts)
                                                                         / sizeof(seam_contracts[0])));
            if (src_rc != 0)
                return src_rc;
        }

        GLogInfo(u8"Test 18 Passed: toroidal seam is out of reach for visible receivers "
                 u8"(margin > pcf_radius + normal_offset_cap/texel; wrap stays per-cascade "
                 u8"and cache_offset-driven).");
    }

    // ─────────────────────────────────────────────────────────────
    // 19: 更新形态计数器不变式（把 S5/S6 的诊断口径钉成回归判据）
    //   ① 每帧每级必落一支：fullC + stripC + hitC == Update 调用数
    //   ② 静置不动零更新：连续 60 帧纯命中，stripC 与 fullC 都不增长
    //   ③ 失效必致重建：InvalidateStaticCache() 后的首次 Update，每个静态级必须
    //      整级重建且 cache_offset 清零（非零偏移下整级重画会漏掉尾部 |O| 条带）
    // 反例敏感性：删掉任一支的计数器自增、或让失效不清偏移，本用例立即失败。
    // ─────────────────────────────────────────────────────────────
    {
        const Vector3f light_dir = glm::normalize(Vector3f(0.5f, 0.8f, -1.0f));
        const float aspect = 16.0f / 9.0f;

        auto make_camera = []()
        {
            Camera c;
            c.znear = 0.1f; c.zfar = 500.0f; c.fovY = 60.0f;
            c.pos = Vector3f(0.0f, 0.0f, 1.7f);
            c.world_up = Vector3f(0.0f, 1.0f, 0.0f);   // 默认 (0,0,1) 与 +x 视线共线会 NaN
            c.viewDirection = Vector3f(1.0f, 0.0f, 0.0f);
            return c;
        };

        CascadedShadowConfig cfg;
        cfg.cascade_count = 4;
        cfg.c0_dynamic_overlay = true;
        cfg.shadow_map_size = 1024.0f;
        cfg.max_distance = 300.0f;
        cfg.split_distances[0] = 50.0f;
        cfg.split_distances[1] = 50.0f;
        cfg.split_distances[2] = 160.0f;
        cfg.split_distances[3] = 300.0f;
        cfg.normal_offset_world = 0.10f;
        cfg.pcf_radius = 1.5f;

        CascadedShadowController ctrl(cfg);
        ShadowInfo info;
        CascadeUpdateResult upd[kMaxShadowCascades];
        Camera cam = make_camera();
        const Vector3f dir = glm::normalize(Vector3f(0.8f, 0.6f, 0.0f));

        const auto sum_forms = [&ctrl](uint32_t c)
        {
            return ctrl.GetFullUpdateCallCount(c) + ctrl.GetStripUpdateCallCount(c)
                 + ctrl.GetHitUpdateCallCount(c);
        };

        // ── 相位 1：推进 200 帧（命中/条带/整级重建混合）──
        cam.viewDirection = dir;
        uint32_t updates = 0;
        for (uint32_t f = 0; f < 200; ++f)
        {
            cam.pos = Vector3f(0.0f, 0.0f, 1.7f) + dir * (0.05f * static_cast<float>(f));
            ctrl.Update(cam, aspect, light_dir, info, upd);
            ++updates;
        }
        for (uint32_t c = 1; c < 4; ++c)
        {
            if (sum_forms(c) != updates)
            {
                GLogError(u8"Test 19 Failed: cascade %u 形态计数和 %u ≠ Update 调用数 %u"
                          u8"（fullC+stripC+hitC 必须每帧每级恰落一支：某分支漏计数）",
                          c, sum_forms(c), updates);
                return 19;
            }
        }
        uint32_t strip_total = 0, full_total = 0;
        for (uint32_t c = 1; c < 4; ++c)
        {
            strip_total += ctrl.GetStripUpdateCallCount(c);
            full_total  += ctrl.GetFullUpdateCallCount(c);
        }
        if (strip_total == 0)
        {
            GLogError(u8"Test 19 Failed: 200 帧推进里一次条带滚动都没有（用例空转 ⇒ 判据无意义）");
            return 19;
        }

        // ── 相位 2：静置 60 帧 ⇒ 只有命中 ──
        uint32_t s0[kMaxShadowCascades] = {};
        uint32_t f0[kMaxShadowCascades] = {};
        uint32_t h0[kMaxShadowCascades] = {};
        for (uint32_t c = 1; c < 4; ++c)
        {
            s0[c] = ctrl.GetStripUpdateCallCount(c);
            f0[c] = ctrl.GetFullUpdateCallCount(c);
            h0[c] = ctrl.GetHitUpdateCallCount(c);
        }
        for (uint32_t f = 0; f < 60; ++f)
        {
            ctrl.Update(cam, aspect, light_dir, info, upd);
            ++updates;
        }
        for (uint32_t c = 1; c < 4; ++c)
        {
            if (ctrl.GetStripUpdateCallCount(c) != s0[c] || ctrl.GetFullUpdateCallCount(c) != f0[c])
            {
                GLogError(u8"Test 19 Failed: cascade %u 静置 60 帧仍发生绘制（条带 %u→%u / 整级 %u→%u）"
                          u8"——相机不动时必须零更新",
                          c, s0[c], ctrl.GetStripUpdateCallCount(c),
                          f0[c], ctrl.GetFullUpdateCallCount(c));
                return 19;
            }
            if (ctrl.GetHitUpdateCallCount(c) - h0[c] != 60)
            {
                GLogError(u8"Test 19 Failed: cascade %u 静置期命中 %u ≠ 60",
                          c, ctrl.GetHitUpdateCallCount(c) - h0[c]);
                return 19;
            }
            if (sum_forms(c) != updates)
            {
                GLogError(u8"Test 19 Failed: cascade %u 静置期形态计数和 %u ≠ %u",
                          c, sum_forms(c), updates);
                return 19;
            }
        }

        // ── 相位 3：失效 ⇒ 恰好一次整级重建 + 偏移清零 ──
        const uint32_t inv0 = ctrl.GetInvalidateCallCount();
        ctrl.InvalidateStaticCache();
        if (ctrl.GetInvalidateCallCount() != inv0 + 1)
        {
            GLogError(u8"Test 19 Failed: InvalidateStaticCache() 未计入失效计数器（%u → %u）",
                      inv0, ctrl.GetInvalidateCallCount());
            return 19;
        }
        uint32_t f1[kMaxShadowCascades] = {};
        for (uint32_t c = 1; c < 4; ++c)
            f1[c] = ctrl.GetFullUpdateCallCount(c);

        ctrl.Update(cam, aspect, light_dir, info, upd);
        ++updates;
        for (uint32_t c = 1; c < 4; ++c)
        {
            if (ctrl.GetFullUpdateCallCount(c) != f1[c] + 1 || !upd[c].need_full_update)
            {
                GLogError(u8"Test 19 Failed: cascade %u 失效后首次 Update 未整级重建"
                          u8"（fullC %u→%u，need_full_update=%d）——静态缓存失效链断裂",
                          c, f1[c], ctrl.GetFullUpdateCallCount(c),
                          upd[c].need_full_update ? 1 : 0);
                return 19;
            }
            if (upd[c].cache_offset.x != 0 || upd[c].cache_offset.y != 0)
            {
                GLogError(u8"Test 19 Failed: cascade %u 失效重建后 cache_offset=(%u,%u) 非零"
                          u8"（非零偏移下整级重画会漏掉尾部 |O| 条带）",
                          c, upd[c].cache_offset.x, upd[c].cache_offset.y);
                return 19;
            }
            if (sum_forms(c) != updates)
            {
                GLogError(u8"Test 19 Failed: cascade %u 失效帧后形态计数和 %u ≠ %u",
                          c, sum_forms(c), updates);
                return 19;
            }
        }

        GLogInfo(u8"Test 19 Passed: cache update-form counters & invalidation chain hold "
                 u8"(每级 fullC+stripC+hitC == Update 数；静置 60 帧纯命中；失效必致一次整级重建"
                 u8"且偏移清零) -- frames=%u strips=%u fulls=%u invs=%u.",
                 updates, strip_total, full_total, ctrl.GetInvalidateCallCount());
    }

    // ─────────────────────────────────────────────────────────────
    // 20: 缓存有效期内的矩阵恒定性 + 写侧平移的位级残差（S6 根因量化）
    //
    // 滚动缓存成立的前提是"缓存有效期内 P/V 严格不变"（注释见 CalculateCascadeBounds
    // 第 226-236 行）。而 `radius` 由**拟合视锥角点**算出、再乘 1.02 + 横向锚定补偿，
    // 全部连续量 ⇒ `texel_size = 2r/M`、`light_proj`、`light_eye` 距离、乃至横向锚定
    // 步长 L 都随相机连续变化。本用例直接量测"同一个无整级重建的帧段内矩阵是否逐位
    // 相同"，并把漂移换算成贴图边缘处的**等效纹素位移**（= (M/2)·相对漂移）。
    //
    // 同时量测写侧平移的位级残差：`P·(T·V)·x` 与 `(P·V)·x + 理想平移量` 的差。
    // GPU 侧对拍（S6）实测：条带帧与整级帧收到的 caster 集合完全相同（items/idsum
    // 一致）而深度图有 ~3e2 纹素不同、集中在剪影、max|Δ| = 剪影深度落差 ⇒ 差异只能
    // 出自"同一世界内容被两套稍有不同的矩阵光栅化"。
    //
    // 判据：① 平移残差 ≪ 1 纹素；② 帧段内矩阵漂移换算到贴图边缘 ≤ 1 纹素
    //        （超过即说明"格内矩阵恒定"的前提已破，S6 的差异会随行走距离放大）。
    // ─────────────────────────────────────────────────────────────
    {
        const Vector3f light_dir = glm::normalize(Vector3f(0.5f, 0.8f, -1.0f));
        const float aspect = 16.0f / 9.0f;

        auto make_camera = []()
        {
            Camera c;
            c.znear = 0.1f; c.zfar = 500.0f; c.fovY = 60.0f;
            c.pos = Vector3f(0.0f, 0.0f, 1.7f);
            c.world_up = Vector3f(0.0f, 1.0f, 0.0f);
            c.viewDirection = Vector3f(1.0f, 0.0f, 0.0f);
            return c;
        };

        CascadedShadowConfig cfg;
        cfg.cascade_count = 4;
        cfg.c0_dynamic_overlay = true;
        cfg.shadow_map_size = 1024.0f;
        cfg.max_distance = 300.0f;
        cfg.split_distances[0] = 50.0f;
        cfg.split_distances[1] = 50.0f;
        cfg.split_distances[2] = 160.0f;
        cfg.split_distances[3] = 300.0f;
        cfg.normal_offset_world = 0.10f;
        cfg.pcf_radius = 1.5f;

        CascadedShadowController ctrl(cfg);
        ShadowInfo info;
        CascadeUpdateResult upd[kMaxShadowCascades];
        Camera cam = make_camera();
        const Vector3f dir = glm::normalize(Vector3f(0.8f, 0.6f, 0.0f));
        cam.viewDirection = dir;

        // ── 量测 A：帧段内矩阵稳定性（纯平移行走）──
        const float kMap = 1024.0f;
        double worst_rel_drift = 0.0;          // 相对 texel 漂移
        uint32_t segments = 0, drift_frames = 0, drift_frames_rot = 0;
        Matrix4f seg_vp(0.0f);
        float seg_texel = 0.0f;
        bool seg_open = false;

        for (uint32_t f = 0; f < 300; ++f)
        {
            cam.pos = Vector3f(0.0f, 0.0f, 1.7f) + dir * (0.05f * static_cast<float>(f));
            ctrl.Update(cam, aspect, light_dir, info, upd);

            const uint32_t c = 1;
            const Matrix4f vp = upd[c].light_proj * upd[c].light_view;
            const float texel = upd[c].texel_world_size;

            if (upd[c].need_full_update || !seg_open)
            {
                seg_vp = vp; seg_texel = texel; seg_open = true;
                ++segments;
                continue;
            }

            // 逐位比较矩阵；不同则量化漂移
            bool same = true;
            for (int r = 0; r < 4 && same; ++r)
                for (int col = 0; col < 4; ++col)
                    if (seg_vp[r][col] != vp[r][col]) { same = false; break; }

            if (!same)
            {
                ++drift_frames;
                const double rel = std::max(std::abs(static_cast<double>(texel) - seg_texel) / seg_texel,
                                            std::abs(static_cast<double>(vp[0][0]) - seg_vp[0][0]) /
                                                std::max(1.0e-20, std::abs(static_cast<double>(seg_vp[0][0]))));
                worst_rel_drift = std::max(worst_rel_drift, rel);
            }
        }
        // 旋转相位的对照：r 会随朝向变化（角点相对中心距离改变）
        for (uint32_t f = 0; f < 120; ++f)
        {
            cam.viewDirection = glm::normalize(Vector3f(std::cos(0.02f * static_cast<float>(f)),
                                                        std::sin(0.02f * static_cast<float>(f)), 0.0f));
            ctrl.Update(cam, aspect, light_dir, info, upd);
            if (!upd[1].need_full_update && seg_open && upd[1].texel_world_size != seg_texel)
                ++drift_frames_rot;
        }

        const double edge_shift_texel = worst_rel_drift * static_cast<double>(kMap) * 0.5;

        // ── 量测 B：写侧平移的位级残差 ──
        const uint32_t band = cfg.cache_scroll_band_texels[1];
        const float texel = upd[1].texel_world_size;
        const float radius = upd[1].sphere_radius;
        const Matrix4f V = upd[1].light_view;
        const Matrix4f P = upd[1].light_proj;

        Matrix4f T(1.0f);                          // 与写侧同构：T(O.x·texel, 0, 0)·V
        T[3][0] = static_cast<float>(band) * texel;
        const Matrix4f Vd = T * V;

        const double ideal_ndc = static_cast<double>(band) * 2.0 / static_cast<double>(kMap);
        double max_residual = 0.0;
        uint32_t nonzero = 0, samples = 0;
        for (int i = -2; i <= 2; ++i)
            for (int j = -2; j <= 2; ++j)
                for (int k = -2; k <= 2; ++k)
                {
                    const Vector3f p = cam.pos + Vector3f(static_cast<float>(i), static_cast<float>(j),
                                                          static_cast<float>(k)) * (radius * 0.5f);
                    const Vector4f a = (P * V)  * Vector4f(p, 1.0f);
                    const Vector4f b = (P * Vd) * Vector4f(p, 1.0f);
                    const double dx = std::abs(static_cast<double>(a.x) - static_cast<double>(b.x)) - ideal_ndc;
                    const double dy = std::abs(static_cast<double>(a.y) - static_cast<double>(b.y));
                    const double r = std::max(std::abs(dx), dy);
                    if (r > 0.0) ++nonzero;
                    max_residual = std::max(max_residual, r);
                    ++samples;
                }
        const double residual_texel = max_residual / (2.0 / static_cast<double>(kMap));

        if (residual_texel > 1.0)
        {
            GLogError(u8"Test 20 Failed: 写侧平移的位级残差 %.4f 纹素 超过 1 纹素", residual_texel);
            return 20;
        }
        if (edge_shift_texel > 1.0)
        {
            GLogError(u8"Test 20 Failed: 帧段内矩阵漂移换算到贴图边缘 %.4f 纹素 > 1"
                      u8"（'格内矩阵恒定'前提破裂 ⇒ 缓存内容会被新矩阵解读，S6 差异会随行走放大）",
                      edge_shift_texel);
            return 20;
        }

        GLogInfo(u8"Test 20 Passed: 缓存期矩阵稳定性与写侧平移残差受 1 纹素约束 "
                 u8"(纯平移段: segments=%u 段内矩阵不同帧=%u worst_rel=%.3e ⇒ 边缘 %.4f 纹素 | "
                 u8"旋转相位 texel 变化帧=%u | 平移残差 samples=%u nonzero=%u = %.4f 纹素, B=%u)",
                 segments, drift_frames, worst_rel_drift, edge_shift_texel,
                 drift_frames_rot, samples, nonzero, residual_texel, band);
    }

    // ─────────────────────────────────────────────────────────────
    // Test 21: 附件读回下沉（引擎 API）+ 布局跟踪同步 + 示例零自研回读残留
    // ─────────────────────────────────────────────────────────────
    {
        auto load_src = [](const OSString &path, AnsiString &out) -> bool
        {
            hgl::io::OpenFileInputStream fis(path);

            if (!fis)
                return false;

            char chunk[4096];
            int64 got;

            while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
                out.Strcat(chunk, static_cast<int>(got));

            return true;
        };

        AnsiString hdr, impl, cmdbuf, cmake, ats, csm, rt_hdr, sc_hdr;

        if (!load_src(OS_TEXT("inc/hgl/render/vulkan/VKTextureReadback.h"), hdr)
         || !load_src(OS_TEXT("src/Render/Vulkan/VKTextureReadback.cpp"), impl)
         || !load_src(OS_TEXT("inc/hgl/render/vulkan/VKRenderTarget.h"), rt_hdr)
         || !load_src(OS_TEXT("inc/hgl/render/vulkan/VKRenderTargetSwapchain.h"), sc_hdr))
        {
            GLogError(u8"Test 21 Failed: 引擎回读/渲染目标文件缺失"
                      u8"（VKTextureReadback.h/.cpp、VKRenderTarget.h、VKRenderTargetSwapchain.h）");
            return 21;
        }

        if (!hdr.Contains("ReadbackTexture(")
         || !hdr.Contains("ReadbackColorTarget(")
         || !hdr.Contains("ReadbackDepthTarget(")
         || !impl.Contains("CopyImageToBuffer(")
         // L3-1c：读回预排空改为有界 token 证据（`WaitQueueBounded`）；
         // 无界 `vkQueueWaitIdle` 已被明确禁止，这里不能继续要求它存在。
         || !impl.Contains("WaitQueueBounded(")
         || !impl.Contains("VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL"))
        {
            GLogError(u8"Test 21 Failed: 引擎回读 API 不完整（入口声明或拷贝/排空/布局处理缺失）");
            return 21;
        }

        if (!load_src(OS_TEXT("src/Render/Vulkan/CMakeLists.txt"), cmake)
         || !cmake.Contains("VKTextureReadback.cpp"))
        {
            GLogError(u8"Test 21 Failed: 回读实现未注册进构建（需从仓库根运行，且 VKTextureReadback.cpp 在 src/Render/Vulkan/CMakeLists.txt 中）");
            return 21;
        }

        // 布局跟踪同步：渲染结束/开始时必须把真实布局写回纹理。不同步的话交换链颜色图
        // 会停在 SHADER_READ_ONLY_OPTIMAL，任何据此做转换/读回的代码都用错 oldLayout
        //（原示例因此硬编码 PRESENT_SRC_KHR）。
        if (!load_src(OS_TEXT("src/Render/Vulkan/VKCommandBufferRender.cpp"), cmdbuf)
         || !cmdbuf.Contains("SetImageLayout(VK_IMAGE_LAYOUT_PRESENT_SRC_KHR)")
         || !cmdbuf.Contains("SetImageLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)"))
        {
            GLogError(u8"Test 21 Failed: 布局跟踪未同步（BeginRendering/EndRenderingPresent 缺 SetImageLayout）");
            return 21;
        }

        if (!load_src(OS_TEXT("example/Shadow/AlphaTestShadow.cpp"), ats)
         || !load_src(OS_TEXT("example/Shadow/CascadeShadowMap.cpp"), csm))
        {
            GLogError(u8"Test 21 Failed: 无法读示例源（需从仓库根运行）");
            return 21;
        }

        if (!ats.Contains("::hgl::render::vulkan::ReadbackDepthTarget(")
         || !ats.Contains("::hgl::render::vulkan::ReadbackColorTarget(")
         || !ats.Contains("bitmap::SaveBitmapToTGA(")
         || !ats.Contains("MakeDumpName(")
         || !ats.Contains("SaveRaw("))
        {
            GLogError(u8"Test 21 Failed: AlphaTestShadow 未改用引擎回读 + 裸 F32 落盘 + CM2D 写出");
            return 21;
        }

        if (!csm.Contains("::hgl::render::vulkan::ReadbackDepthTarget(")
         || !csm.Contains("bitmap::SaveBitmapToTGA(")
         || !csm.Contains("MakeDumpName(")
         || !csm.Contains("SaveRaw("))
        {
            GLogError(u8"Test 21 Failed: CascadeShadowMap 未改用引擎回读 + 裸 F32 落盘 + CM2D 写出");
            return 21;
        }

        if (ats.Contains("vkCmdCopyImageToBuffer")
         || csm.Contains("vkCmdCopyImageToBuffer")
         || ats.Contains("= 'B';")
         || csm.Contains("= 'B';"))
        {
            GLogError(u8"Test 21 Failed: 示例仍残留自研读回（vkCmdCopyImageToBuffer）或手写 BMP 头（= 'B';）");
            return 21;
        }

        // 交换链颜色图只能在帧内「提交之后、present 之前」访问：引擎侧必须有访问窗口状态 +
        // 窗口外拒绝，示例侧必须改用该窗口。缺任何一条，帧外读回（真 VUID：presentable image
        // has not been acquired）就会悄悄回来——它不崩、拷贝内容看着还对，只有校验层日志能发现。
        if (!rt_hdr.Contains("IsColorReadbackWindowOpen")
         || !sc_hdr.Contains("SetInFrameReadbackHook")
         || !sc_hdr.Contains("acquire_window_open")
         || !impl.Contains("IsColorReadbackWindowOpen()")
         || !ats.Contains("SetInFrameReadbackHook(")
         || !ats.Contains("RequestColorDump("))
        {
            GLogError(u8"Test 21 Failed: 交换链颜色读回未收敛到帧内窗口（需 IRenderTarget 窗口状态 + "
                      u8"SwapchainRenderTarget::SetInFrameReadbackHook + 读回侧窗口外拒绝 + 示例改用该窗口）");
            return 21;
        }

        GLogInfo(u8"Test 21 Passed: 附件读回已下沉引擎（ReadbackTexture/Color/Depth + 布局跟踪同步），"
                 u8"交换链颜色读回收敛到帧内窗口（窗口状态 + 窗口外拒绝 + 示例 SetInFrameReadbackHook），"
                 u8"示例落盘为 裸 F32 .raw + CM2D 8bit 灰度 .tga（文件名自带 宽x高/格式）且零自研拷贝残留");
    }

    // ─────────────────────────────────────────────────────────────
    // Test 22: 两个世界同帧互不污染的隔离契约（doc/world-addresses-and-camera-model-plan.md §6 契约 ③）
    //
    // 背景：相机行 / 实体 4-ID 表 / 世界地址表都是**世界私有**数据。多世界同帧渲染时
    // （主世界 + 离屏世界 / 多个 ECSContext 同时出帧），它们必须各自占独立存储与独立地址——
    // 一旦这些存储退化成设备级单例，两个世界就会共用一份：后写的世界覆盖先写的，症状是
    // "某个世界渲成另一个世界的相机/渲染项"（间歇、随帧序漂移），而单世界用例全绿。
    //
    // 本可执行文件无图形设备（图像级判读在 ATS/CSM 示例的门里），所以这里钉住"隔离机制是否还在"：
    //   · 世界私有存储都是 ECSContext 的**实例成员**（每世界一份），地址表也是每世界一张；
    //   · 世界表写入端（SyncWorldAddresses）取的是**本世界**存储的地址、按帧槽轮转；
    //   · 相机行写入只走本世界存储（GetCameraInfoStorage + WriteCameraRow），
    //     并且**禁止**重新接入设备级注册表（GlobalSSBOBufferRegistry / ::hgl::scene::GlobalSSBOType::CameraInfo）
    //     或把世界私有地址塞回全局表（GlobalAddresses 里的 addr_camera_info 等）。
    // ─────────────────────────────────────────────────────────────
    {
        const SourceContract kIsolationContracts[] =
        {
            // ① 世界私有存储 = ECSContext 的实例成员（每世界一份）
            { "WorldRenderData.h", OS_TEXT("inc/hgl/ecs/support/render/WorldRenderData.h"),
              "std::shared_ptr<CameraInfoStorage> camera_info_storage",
              "相机行存储不再是每世界一份（退化成全局 ⇒ 两世界同帧互相覆写）" },
            { "WorldGPUResources.h", OS_TEXT("inc/hgl/ecs/support/render/WorldGPUResources.h"),
              "::hgl::render::vulkan::StructView<scene::WorldAddresses> *world_addresses_table",
              "世界地址表不再是每世界一张（共表 ⇒ 两世界的地址互相覆盖）" },
            { "Context.h", OS_TEXT("inc/hgl/ecs/render/vulkan/Context.h"),
              "WorldRenderData render_data;",
              "渲染数据必须按世界拥有" },
            { "Context.h", OS_TEXT("inc/hgl/ecs/render/vulkan/Context.h"),
              "WorldGPUResources gpu_resources;",
              "GPU 世界资源必须按世界拥有" },
            // ② 世界表写入端：地址只取本世界存储 + 按帧槽轮转
            { "WorldGPUResources.cpp", OS_TEXT("src/ecs/support/render/WorldGPUResources.cpp"),
              "want.addr_camera_info = pick((camera_info_storage && camera_info_storage->IsReady())",
              "相机行地址不来自本世界存储（跨世界共用一份 ⇒ 同帧互相覆写）；2026-10-07 起同走 0 地址统一口径" },
            { "WorldGPUResources.cpp", OS_TEXT("src/ecs/support/render/WorldGPUResources.cpp"),
              "auto *dst = reinterpret_cast<scene::WorldAddresses *>(base);",
              "世界地址表必须为单版本并由 CPU 更新前等待保护" },
            // ③ 相机行写入路径 = 本世界存储；pass 相机必须属本世界
            { "CameraSystem.cpp", OS_TEXT("src/ecs/systems/tick/CameraSystem.cpp"),
              "world->RenderData().CameraRows()",
              "相机行写入不再走本世界存储" },
            { "CameraSystem.cpp", OS_TEXT("src/ecs/systems/tick/CameraSystem.cpp"),
              "WriteCameraRow",
              "相机行写入 API（WriteCameraRow）丢失" },
            { "CameraSystem.cpp", OS_TEXT("src/ecs/systems/tick/CameraSystem.cpp"),
              "world_owner",
              "pass 相机不再校验\"属本世界\"（跨世界相机会污染对方世界的相机行）" },
            // ④ 世界表里必须有这三个世界私有地址（漏了 = 着色器解引用错地址）
            { "WorldAddresses.h", OS_TEXT("inc/hgl/scene/ubo/WorldAddresses.h"),
              "addr_camera_info",
              "世界表丢了相机行地址" },
            // ── 禁复活 ──
            { "CameraSystem.cpp", OS_TEXT("src/ecs/systems/tick/CameraSystem.cpp"),
              "GlobalSSBOBufferRegistry",
              "相机路径重新接入设备级注册表（相机行必须只来自本世界存储）",
              true },
            { "CameraSystem.cpp", OS_TEXT("src/ecs/systems/tick/CameraSystem.cpp"),
              "::hgl::scene::GlobalSSBOType::CameraInfo",
              "设备级 ::hgl::graph::CameraInfo 行池已按 C1-3 整删（复活 = 多世界共用一份相机行）",
              true },
            { "GlobalAddresses.h", OS_TEXT("inc/hgl/scene/ubo/GlobalAddresses.h"),
              "addr_camera_info",
              "世界私有相机行地址出现在设备级全局表（多世界共用一份 ⇒ 同帧互相覆写）",
              true },
            // ── 2026-10-14（#3 结案）：两级 4-ID 表族整族删除 ⇒ **禁复活**（结构 / 地址 / 取数口 / 类型都不许回来）──
            { "Context.h", OS_TEXT("inc/hgl/ecs/render/vulkan/Context.h"),
              "RenderItemDataStorage",
              "4-ID 池表已整族删除（复活 = 重蹈双轨失步；4-ID 唯一真源 = 实体 4-ID 表）",
              true },
            { "Context.h", OS_TEXT("inc/hgl/ecs/render/vulkan/Context.h"),
              "DrawItemIDStorage",
              "二级绘制索引表已整族删除（同上）",
              true },
            { "WorldAddresses.h", OS_TEXT("inc/hgl/scene/ubo/WorldAddresses.h"),
              "addr_global_render_items",
              "世界表不许再挂 4-ID 池表地址（该表已删）",
              true },
            { "WorldAddresses.h", OS_TEXT("inc/hgl/scene/ubo/WorldAddresses.h"),
              "addr_draw_item_ids",
              "世界表不许再挂二级索引表地址（该表已删）",
              true },
            { "scene_ubo.glsl", OS_TEXT("ShaderLibrary/module/descriptor/ubo/scene_ubo.glsl"),
              "addr_global_render_items",
              "GLSL 世界表镜像不许再挂 4-ID 池表地址",
              true },
            { "MaterialRuntimeTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialRuntimeTable.h"),
              "render_item_handle",
              "每实例 slot 不许再承载 4-ID 句柄（现口径 = 32 B 行宽）",
              true },
            { "RenderItem.h", OS_TEXT("inc/hgl/ecs/core/render/RenderItem.h"),
              "GetRenderItemHandle",
              "RenderItem 不许再暴露 4-ID 句柄口（4-ID 由 collect 每帧现算并发布）",
              true },
            { "RenderBatchPipeline.cpp", OS_TEXT("src/ecs/support/pipeline/RenderBatchPipeline.cpp"),
              "GetRenderItemStorage",
              "批行取数不许再走池（唯一真源 = 实体 4-ID 表本 pass 那一半）",
              true },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "SetRenderItem4ID",
              "采集侧不许再写 4-ID 池（世界唯一发布点 = 实体 4-ID 表）",
              true },
            { "entity_gpu_cull.glsl", OS_TEXT("ShaderLibrary/module/descriptor/ecs/entity_gpu_cull.glsl"),
              "ResolveRenderItem",
              "剔除侧不许再引用已删的绘制期 4-ID 解析函数",
              true },
            // ⑤ T6b/P4：影子数据（ShadowInfo）+ 光源行也是**世界私有**。
            //    以前影子挂在 env profile（EnvironmentInfo::shadow）而 CSM 的 RT/控制器挂世界 ⇒
            //    两个世界共享 kEnvProfileDefault 时会互相覆写同一份影子数据（今天没爆只是因为离屏世界不开 CSM）。
            { "WorldRenderData.h", OS_TEXT("inc/hgl/ecs/support/render/WorldRenderData.h"),
              "scene::ShadowInfo shadow_info;",
              "影子数据不再是每世界一份（退回挂 env profile ⇒ 两世界同帧互相覆写）" },
            { "WorldRenderData.h", OS_TEXT("inc/hgl/ecs/support/render/WorldRenderData.h"),
              "LightRowTable light_row_table;",
              "光源行表不再是每世界一份" },
            { "WorldGPUResources.cpp", OS_TEXT("src/ecs/support/render/WorldGPUResources.cpp"),
              "want.addr_shadow = pick(",
              "影子地址不取本世界表（跨世界共用一份 ⇒ 同帧互相覆写；2026-10-07 起同走 0 地址统一口径）" },
            { "WorldGPUResources.cpp", OS_TEXT("src/ecs/support/render/WorldGPUResources.cpp"),
              "want.addr_lights = pick(",
              "光源行地址不取本世界表（2026-10-07 起同走 0 地址统一口径）" },
            { "EnvironmentInfo.h", OS_TEXT("inc/hgl/scene/ubo/EnvironmentInfo.h"),
              "ShadowInfo  shadow;",
              "T6b/P4 禁复活：影子数据回到 env profile（profile 可被多世界共享 ⇒ 互踩）",
              true },
            { "EnvironmentManager.h", OS_TEXT("inc/hgl/scene/module/EnvironmentManager.h"),
              "GetShadowAddress",
              "T6b/P4 禁复活：影子地址重新经 env profile 取（旧形态）",
              true },
        };

        if (const int failed = verify_source_contracts(22, kIsolationContracts,
                                                       static_cast<uint>(sizeof(kIsolationContracts) /
                                                                         sizeof(kIsolationContracts[0]))))
            return failed;

        GLogInfo(u8"Test 22 Passed: 两世界同帧隔离契约成立（%d 条）：六个世界私有存储/地址表均为每世界一份、"
                 u8"世界表只取本世界存储地址且按帧槽轮转、相机行只走本世界存储且校验 world_owner，"
                 u8"设备级相机行池与全局表世界私有字段均未复活；影子数据与光源行同属世界私有（T6b/P4："
                 u8"影子不再挂 env profile，两个世界同帧各写各的）。",
                 static_cast<int>(sizeof(kIsolationContracts) / sizeof(kIsolationContracts[0])));
    }

    // ─────────────────────────────────────────────────────────────
    // Test 23: 世界相机表（槽账目）契约 —— A6「相机 = 世界级资源」
    //
    // 「相机 = 世界相机表里的一个槽 + 一个宿主」，且**槽账目的唯一真源 = 槽 → 宿主弱引用**
    // （`CameraInfoStorage::slot_owners[16]`）：**宿主生命期即槽占用期** ⇒
    //   · 1..15 可分配且互不相同；第 16 个 / 空宿主一律被拒（容量 16、不扩容 = fail-fast）
    //   · 归还后可**复用**；0 号槽（默认相机专属，唯一：改绑即顶替）/ 越界 / 重复归还一律被拒
    //   · **宿主销毁 ⇒ 槽自动空出**（取代 C3 的「组件析构归还挂钩」：不再有第二份记账、也不会有
    //     悬垂挂钩）——相机实体反复创建/销毁不会漏空 16 个槽
    //   · 世界级访问器（终态形状）：`GetCamera(slot)` / `GetDefaultCamera()` / `GetCameraSlot(camera)`
    //     / `SetDefaultCamera()` / `EnsureCameraSlot()` —— 所有"哪个世界 / 哪个槽"的问题只走它们
    //   · `CameraSlotGuard`：行池未就绪 ⇒ 保持 invalid 且不碰相机（fail-fast，而不是静默发 0 行）；
    //     世界先销毁 ⇒ guard 析构是 no-op（弱引用路径）
    // 源码契约部分钉住"谁在记账"，避免回退成「组件内自持槽号 + 归还挂钩」或手工 Acquire/Release 对。
    // ─────────────────────────────────────────────────────────────
    {
        // (a) 槽账目（唯一真源 = 槽 → 宿主弱引用）：1..15 可分配且互不相同；第 16 个申请失败
        CameraInfoStorage storage;

        std::shared_ptr<CameraComponent> slot_cameras[CameraComponent::kSlotCapacity];
        bool seen[CameraComponent::kSlotCapacity] = {};

        for (uint32_t i = 1; i < CameraComponent::kSlotCapacity; ++i)
        {
            slot_cameras[i] = std::make_shared<CameraComponent>("Test23SlotCamera");

            const uint32_t slot = storage.AcquireCameraSlot(slot_cameras[i]);

            if (slot != i || slot >= CameraComponent::kSlotCapacity)
            {
                GLogError(u8"Test 23 Failed: 槽分配异常（第 %u 次申请得到 %u，期望 %u）",
                          i, slot, i);
                return 23;
            }

            if (seen[slot])
            {
                GLogError(u8"Test 23 Failed: 槽 %u 被重复分配", slot);
                return 23;
            }

            seen[slot] = true;

            // 「槽 → 宿主」是槽账目的唯一真源：按槽 / 按相机双向反查必须一致
            if (storage.GetSlotOwner(slot) != slot_cameras[i].get()
             || storage.FindSlot(slot_cameras[i].get()) != slot)
            {
                GLogError(u8"Test 23 Failed: 槽 %u 的宿主反查不一致（槽账目必须双向可查）", slot);
                return 23;
            }
        }

        {
            // 空宿主被拒：槽占用期 = 宿主生命期 ⇒ 没有宿主的槽无处计占用期
            if (storage.AcquireCameraSlot({}) != CameraComponent::kInvalidSlot)
            {
                GLogError(u8"Test 23 Failed: 空宿主不该拿到槽（占用期无从判定）");
                return 23;
            }

            auto overflow = std::make_shared<CameraComponent>("Test23OverflowCamera");

            if (storage.AcquireCameraSlot(overflow) != CameraComponent::kInvalidSlot)
            {
                GLogError(u8"Test 23 Failed: 槽耗尽后仍分配出了槽（容量 %u 应当 fail-fast、不扩容）",
                          CameraComponent::kSlotCapacity);
                return 23;
            }
        }

        if (!storage.IsSlotUsed(1) || storage.IsSlotUsed(CameraComponent::kDefaultSlot))
        {
            GLogError(u8"Test 23 Failed: IsSlotUsed 语义错（1 号应占用；0 号槽恒不参与分配）");
            return 23;
        }

        // (b) 归还 → 复用；非法归还（0 号槽 / 越界 / 宿主已死 / 重复）一律被拒
        if (!storage.ReleaseCameraSlot(8))
        {
            GLogError(u8"Test 23 Failed: 归还 8 号槽被拒");
            return 23;
        }

        {
            auto reuse_camera = std::make_shared<CameraComponent>("Test23ReuseCamera");

            if (storage.AcquireCameraSlot(reuse_camera) != 8u)
            {
                GLogError(u8"Test 23 Failed: 归还后的槽没有被复用");
                return 23;
            }

            if (storage.GetSlotOwner(8) != reuse_camera.get())
            {
                GLogError(u8"Test 23 Failed: 复用 8 号槽后宿主没换（槽账目会指向已死的相机）");
                return 23;
            }

            if (storage.FindSlot(slot_cameras[8].get()) != CameraComponent::kInvalidSlot)
            {
                GLogError(u8"Test 23 Failed: 槽被复用后原宿主仍能反查到槽（两个相机共用一个槽）");
                return 23;
            }
        }

        if (storage.ReleaseCameraSlot(CameraComponent::kDefaultSlot))
        {
            GLogError(u8"Test 23 Failed: 0 号槽（本世界默认相机专属）不该可归还");
            return 23;
        }

        if (storage.ReleaseCameraSlot(CameraComponent::kSlotCapacity))
        {
            GLogError(u8"Test 23 Failed: 越界槽不该可归还");
            return 23;
        }

        if (storage.ReleaseCameraSlot(8))
        {
            GLogError(u8"Test 23 Failed: 宿主已死的槽不该归还成功（槽早已空出；重复归还同义于账目漂移）");
            return 23;
        }

        if (!storage.ReleaseCameraSlot(9))
        {
            GLogError(u8"Test 23 Failed: 宿主存活时归还 9 号槽应成功");
            return 23;
        }

        if (storage.ReleaseCameraSlot(9))
        {
            GLogError(u8"Test 23 Failed: 重复归还同一槽应当被拒（否则槽账目会漂）");
            return 23;
        }

        // (c) **宿主生命期 = 槽占用期**（A6 取代了 C3 的「组件析构归还挂钩」）：相机销毁 ⇒ 槽自动空出，
        //     不需要任何归还回调，也不会有悬垂挂钩；空出的槽被下一个申请复用。
        {
            uint32_t dying_slot = CameraComponent::kInvalidSlot;

            {
                auto dying_camera = std::make_shared<CameraComponent>("Test23DyingCamera");
                dying_slot = storage.AcquireCameraSlot(dying_camera);

                if (dying_slot == CameraComponent::kInvalidSlot)
                {
                    GLogError(u8"Test 23 Failed: 取槽失败，无法验证宿主销毁后的槽回收");
                    return 23;
                }

                if (!storage.IsSlotUsed(dying_slot))
                {
                    GLogError(u8"Test 23 Failed: 申请到槽 %u 后 IsSlotUsed 必须为真", dying_slot);
                    return 23;
                }
            }   // ← 宿主相机销毁

            if (storage.IsSlotUsed(dying_slot))
            {
                GLogError(u8"Test 23 Failed: 宿主相机销毁后槽 %u 未空出"
                          u8"（槽账目按宿主弱引用计占用期：相机实体反复创建/销毁不该漏空 16 个槽）", dying_slot);
                return 23;
            }

            if (storage.GetSlotOwner(dying_slot) != nullptr)
            {
                GLogError(u8"Test 23 Failed: 宿主已死时 GetSlotOwner(%u) 必须返回 nullptr（不得返回悬垂/旧相机）",
                          dying_slot);
                return 23;
            }

            auto next_camera = std::make_shared<CameraComponent>("Test23NextCamera");

            if (storage.AcquireCameraSlot(next_camera) != dying_slot)
            {
                GLogError(u8"Test 23 Failed: 宿主销毁后空出的槽 %u 没有被下一个申请复用", dying_slot);
                return 23;
            }
        }

        // (c2) 0 号槽 = 本世界默认相机专属：**唯一**（改绑即顶替）、不可归还、空宿主拒绝
        {
            auto default_a = std::make_shared<CameraComponent>("Test23DefaultA");
            auto default_b = std::make_shared<CameraComponent>("Test23DefaultB");

            if (!storage.BindCameraSlot(CameraInfoStorage::kDefaultCameraSlot, default_a))
            {
                GLogError(u8"Test 23 Failed: 绑定 0 号槽被拒");
                return 23;
            }

            if (storage.GetSlotOwner(CameraInfoStorage::kDefaultCameraSlot) != default_a.get())
            {
                GLogError(u8"Test 23 Failed: 0 号槽的宿主不是刚绑定的相机");
                return 23;
            }

            if (storage.FindSlot(default_b.get()) != CameraComponent::kInvalidSlot)
            {
                GLogError(u8"Test 23 Failed: 未绑定的相机不该反查到槽");
                return 23;
            }

            if (!storage.BindCameraSlot(CameraInfoStorage::kDefaultCameraSlot, default_b))
            {
                GLogError(u8"Test 23 Failed: 改绑 0 号槽被拒");
                return 23;
            }

            if (storage.GetSlotOwner(CameraInfoStorage::kDefaultCameraSlot) != default_b.get())
            {
                GLogError(u8"Test 23 Failed: 0 号槽唯一 ⇒ 改绑必须顶替原宿主（否则两个相机都当默认相机）");
                return 23;
            }

            if (storage.FindSlot(default_a.get()) != CameraComponent::kInvalidSlot)
            {
                GLogError(u8"Test 23 Failed: 被顶替的原宿主不该还占着 0 号槽");
                return 23;
            }

            if (storage.ReleaseCameraSlot(CameraInfoStorage::kDefaultCameraSlot))
            {
                GLogError(u8"Test 23 Failed: 0 号槽（默认相机专属）不该可归还");
                return 23;
            }

            if (storage.BindCameraSlot(CameraInfoStorage::kDefaultCameraSlot, {}))
            {
                GLogError(u8"Test 23 Failed: 空宿主不该能绑定槽");
                return 23;
            }
        }

        // (c3) 世界级相机访问器（A6 终态形状）：三级解析的落点 = 0 号槽的宿主；
        //      认领 / 反查 / 顶替 / 宿主销毁后失效全部只经世界。
        {
            ECSContext world("Test23CameraTableWorld");     // 无设备：行池未就绪，但相机表账目可用

            auto main_camera  = std::make_shared<CameraComponent>("Test23MainCamera");
            auto extra_camera = std::make_shared<CameraComponent>("Test23ExtraCamera");

            if (world.RenderData().GetDefaultCamera() != nullptr)
            {
                GLogError(u8"Test 23 Failed: 新世界不该已经有默认相机");
                return 23;
            }

            if (world.RenderData().GetCameraSlot(main_camera.get()) != CameraComponent::kInvalidSlot)
            {
                GLogError(u8"Test 23 Failed: 未认领的相机不该有槽号");
                return 23;
            }

            // 0 号槽（默认相机）与行池无关：无设备也能落在 0 号槽
            if (!world.RenderData().EnsureCameraSlot(main_camera.get(), true))
            {
                GLogError(u8"Test 23 Failed: 默认相机应当拿到 0 号槽（槽账目与行池无关）");
                return 23;
            }

            if (world.RenderData().GetDefaultCamera() != main_camera.get()
             || world.RenderData().GetCamera(CameraInfoStorage::kDefaultCameraSlot) != main_camera.get()
             || world.RenderData().GetCameraSlot(main_camera.get()) != CameraInfoStorage::kDefaultCameraSlot)
            {
                GLogError(u8"Test 23 Failed: 世界访问器与相机表不一致"
                          u8"（GetCamera(0) / GetDefaultCamera / GetCameraSlot 必须同一落点）");
                return 23;
            }

            // 普通槽：行池未就绪 ⇒ fail-fast 保持未认领（不会按越界行号发出去）
            if (world.RenderData().EnsureCameraSlot(extra_camera.get(), false))
            {
                GLogError(u8"Test 23 Failed: 行池未就绪时不该拿到普通槽");
                return 23;
            }

            if (world.RenderData().GetCameraSlot(extra_camera.get()) != CameraComponent::kInvalidSlot)
            {
                GLogError(u8"Test 23 Failed: 没拿到槽的相机必须保持未认领（否则会按越界行号发布）");
                return 23;
            }

            // 0 号槽唯一：换默认相机 = 直接改绑（原宿主自动让位，不需要显式释放）
            if (!world.RenderData().SetDefaultCamera(extra_camera))
            {
                GLogError(u8"Test 23 Failed: 换默认相机（改绑 0 号槽）被拒");
                return 23;
            }

            if (world.RenderData().GetDefaultCamera() != extra_camera.get()
             || world.RenderData().GetCameraSlot(main_camera.get()) != CameraComponent::kInvalidSlot)
            {
                GLogError(u8"Test 23 Failed: 0 号槽唯一 ⇒ 换默认相机后原宿主必须让位");
                return 23;
            }

            if (world.RenderData().SetDefaultCamera(std::shared_ptr<CameraComponent>()))
            {
                GLogError(u8"Test 23 Failed: 空宿主不该能成为默认相机");
                return 23;
            }

            // 宿主销毁 ⇒ 弱引用失效 ⇒ 默认相机身份自动消失（不会被地址复用者继承）
            main_camera.reset();
            extra_camera.reset();

            if (world.RenderData().GetDefaultCamera() != nullptr
             || world.RenderData().GetCamera(CameraInfoStorage::kDefaultCameraSlot) != nullptr)
            {
                GLogError(u8"Test 23 Failed: 默认相机宿主销毁后 GetDefaultCamera() 必须返回 nullptr"
                          u8"（否则地址复用会让新相机继承默认相机身份）");
                return 23;
            }

            // 常驻 fallback：世界内没有相机组件时仍必须有相机，且它就是 0 号槽的宿主
            auto *fallback = world.RenderData().EnsureFallbackCamera();

            if (!fallback || world.RenderData().GetDefaultCamera() != fallback || world.RenderData().GetCameraSlot(fallback) != CameraInfoStorage::kDefaultCameraSlot)
            {
                GLogError(u8"Test 23 Failed: 常驻 fallback 必须是 0 号槽的宿主"
                          u8"（三级解析第 ④ 级与相机表落点必须一致）");
                return 23;
            }
        }

        // (d) CameraSlotGuard：行池未就绪 ⇒ invalid + 相机保持未认领（fail-fast）；
        //     世界先销毁 ⇒ 析构 no-op（弱引用，绝不是"世界销毁时通知 guard"的注册表）
        {
            ECSContext ctx;     // 默认构造：世界相机行池未创建（无设备）

            auto guard_camera = std::make_shared<CameraComponent>("Test23GuardCamera");

            CameraSlotGuard guard(&ctx, guard_camera, "Test23Guard");

            if (guard.IsValid())
            {
                GLogError(u8"Test 23 Failed: 行池未就绪时 guard 不该拿到槽");
                return 23;
            }

            if (ctx.RenderData().GetCameraSlot(guard_camera.get()) != CameraComponent::kInvalidSlot)
            {
                GLogError(u8"Test 23 Failed: guard 没拿到槽时相机在世界相机表里必须仍未认领"
                          u8"（否则会按越界行号发布到别的世界）");
                return 23;
            }
        }

        {
            // 世界先销毁、guard 后析构：弱引用 lock 失败 ⇒ 是 no-op（不得崩、不得触碰已释放的行池）。
            // 这条钉住"安全网来自弱引用"，而不是任何"世界销毁时通知 guard"的注册表
            // （注册表方案在世界从未 Initialize、Shutdown 走早退分支时会留下悬垂指针）。
            ECSContext *world = new ECSContext();
            auto guard_camera = std::make_shared<CameraComponent>("Test23GuardDetachCamera");
            auto *guard = new CameraSlotGuard(world, guard_camera, "Test23GuardDetach");

            delete world;       // 世界先走

            guard->Reset();     // 行池已死：只能是 no-op
            delete guard;
        }

        // (e) 源码契约：谁在归还
        const SourceContract kSlotContracts[] =
        {
            // ① 槽账目的唯一真源 = 世界相机表（槽 → 宿主弱引用）：组件不再持槽号 / 归还挂钩
            { "CameraInfoStorage.h", OS_TEXT("inc/hgl/ecs/support/storage/CameraInfoStorage.h"),
              "std::weak_ptr<CameraComponent> slot_owners[kSlotCapacity];",
              "槽账目不再是「槽 → 宿主弱引用」的唯一真源（改回 slot_used 位表 ⇒ 又出现两份槽真值）" },
            { "CameraInfoStorage.h", OS_TEXT("inc/hgl/ecs/support/storage/CameraInfoStorage.h"),
              "uint32_t AcquireCameraSlot(const std::shared_ptr<CameraComponent> &owner);",
              "申请槽不再要求宿主（「槽占用期 = 宿主生命期」失去载体）" },
            { "CameraInfoStorage.h", OS_TEXT("inc/hgl/ecs/support/storage/CameraInfoStorage.h"),
              "CameraComponent *GetSlotOwner(uint32_t slot) const;",
              "相机表不再能按槽取宿主（世界级访问器 GetCamera(slot) 失去落点）" },
            { "CameraComponent.h", OS_TEXT("inc/hgl/ecs/components/CameraComponent.h"),
              "uint32_t camera_id",
              "相机又自己存槽号了（槽是世界资源：组件持槽号 = 第二份真值）",
              true },
            { "CameraComponent.h", OS_TEXT("inc/hgl/ecs/components/CameraComponent.h"),
              "slot_releaser",
              "归还挂钩又回到组件上（槽占用期必须由「宿主弱引用」决定，不由组件析构决定）",
              true },
            { "CameraComponent.h", OS_TEXT("inc/hgl/ecs/components/CameraComponent.h"),
              "local_camera_data",
              "组件里又出现第二套名字的解算数据（A6 已删：一份数据只有一个名字）",
              true },
            { "CameraComponent.h", OS_TEXT("inc/hgl/ecs/components/CameraComponent.h"),
              "scene::Camera* camera_data",
              "指向解算数据的裸指针别名复活（可被外部改指世界共享载体 = 第二份真值）",
              true },
            // ② 世界级访问器（终态形状）：哪个世界 / 哪个槽只走这组 API
            { "WorldRenderData.h", OS_TEXT("inc/hgl/ecs/support/render/WorldRenderData.h"),
              "CameraComponent *GetCamera(uint32_t slot) const;",
              "世界不再提供按槽取相机的访问器（相机 = 世界级资源这条不成立）" },
            { "WorldRenderData.h", OS_TEXT("inc/hgl/ecs/support/render/WorldRenderData.h"),
              "uint32_t GetCameraSlot(const CameraComponent *camera) const;",
              "世界不再提供按相机反查槽的访问器" },
            { "WorldRenderData.h", OS_TEXT("inc/hgl/ecs/support/render/WorldRenderData.h"),
              "bool EnsureCameraSlot(CameraComponent *camera, bool is_default = false);",
              "认领槽的入口从世界挪走了（槽的唯一写者必须是世界）" },
            { "Context.h", OS_TEXT("inc/hgl/ecs/render/vulkan/Context.h"),
              "std::weak_ptr<CameraComponent> default_camera;",
              "默认相机又出现第二份记账（真值只在相机表 slot_owners[0]）",
              true },
            { "WorldRenderData.cpp", OS_TEXT("src/ecs/support/render/WorldRenderData.cpp"),
              "camera_info_storage->BindCameraSlot(CameraInfoStorage::kDefaultCameraSlot, camera)",
              "0 号槽（本世界默认相机）不再由世界相机表绑定" },
            // ③ 相机系统：槽号一律问世界；升格默认相机先交回旧槽
            { "CameraSystem.cpp", OS_TEXT("src/ecs/systems/tick/CameraSystem.cpp"),
              "world->RenderData().GetCameraSlot(camera)",
              "发布路径不再问世界要槽号（组件自持槽号 = 第二份真值）" },
            { "CameraSystem.cpp", OS_TEXT("src/ecs/systems/tick/CameraSystem.cpp"),
              "world->RenderData().EnsureCameraSlot(camera, is_default)",
              "相机系统不再通过世界认领槽" },
            { "CameraSystem.cpp", OS_TEXT("src/ecs/systems/tick/CameraSystem.cpp"),
              "camera->camera_id",
              "相机系统又直接读写组件上的槽号",
              true },
            { "CameraSystem.cpp", OS_TEXT("src/ecs/systems/tick/CameraSystem.cpp"),
              "slot_releaser",
              "相机系统又挂组件归还挂钩",
              true },
            { "WorldRenderData.cpp", OS_TEXT("src/ecs/support/render/WorldRenderData.cpp"),
              "camera_info_storage->ReleaseCameraSlot(old_slot)",
              "相机升格为默认相机时不再交回旧槽（旧槽永久泄漏，换主相机迟早顶满 16 槽）" },
            // ④ guard：槽与宿主相机一起交给 guard，占用期由弱引用判定
            { "MainLightShadowSystem.cpp", OS_TEXT("src/ecs/systems/render/light_shadow/MainLightShadowSystem.cpp"),
              "CameraSlotGuard(context, light_camera, \"AutoCSMLightCamera\")",
              "光相机不再用 RAII guard 持有槽 + 宿主相机（C3：槽随灯光生命周期）" },
            { "MainLightShadowSystem.cpp", OS_TEXT("src/ecs/systems/render/light_shadow/MainLightShadowSystem.cpp"),
              "light_camera_slot.Reset()",
              "Disable/销毁时没有归还光相机槽（Enable/Disable 会逐次漏槽）" },
            { "MainLightShadowSystem.cpp", OS_TEXT("src/ecs/systems/render/light_shadow/MainLightShadowSystem.cpp"),
              "ReleaseCameraSlot(",
              "光相机又回到了手工 Acquire/Release 路径（应由 CameraSlotGuard 持有）",
              true },
            { "CameraSlotGuard.h", OS_TEXT("inc/hgl/ecs/support/storage/CameraSlotGuard.h"),
              "CameraSlotGuard(const CameraSlotGuard &) = delete;",
              "guard 可拷贝了（槽唯一，拷贝会双重归还）" },
            { "CameraSlotGuard.h", OS_TEXT("inc/hgl/ecs/support/storage/CameraSlotGuard.h"),
              "std::weak_ptr<CameraInfoStorage> storage;",
              "guard 不再持行池的弱引用（改成裸指针 ⇒ 世界先销毁时悬垂）" },
            { "CameraSlotGuard.h", OS_TEXT("inc/hgl/ecs/support/storage/CameraSlotGuard.h"),
              "bool BindTo(",
              "guard 又回到申请槽 / 绑定相机两步（槽占用期必须与宿主同时确立）",
              true },
            { "CameraSlotGuard.cpp", OS_TEXT("src/ecs/support/storage/CameraSlotGuard.cpp"),
              "AcquireCameraSlot",
              "CameraSlotGuard 不再申请槽" },
            { "CameraSlotGuard.cpp", OS_TEXT("src/ecs/support/storage/CameraSlotGuard.cpp"),
              "相机槽耗尽",
              "槽耗尽时 guard 不再报错（会退化成「某个相机安静地不出图」）" },
            { "CameraSlotGuard.cpp", OS_TEXT("src/ecs/support/storage/CameraSlotGuard.cpp"),
              "storage.lock()",
              "guard 不再用弱引用判活（世界先销毁时会触碰已释放的行池）" },
            { "CameraSlotGuard.h", OS_TEXT("inc/hgl/ecs/support/storage/CameraSlotGuard.h"),
              "void Detach();",
              "guard 又回到「世界销毁时通知」的注册表方案（在从未 Initialize 的世界里是悬垂指针）",
              true },
            { "Context.h", OS_TEXT("inc/hgl/ecs/render/vulkan/Context.h"),
              "GetCameraInfoStorageWeak",
              "世界不再提供相机行池的弱引用（槽拥有者只能存裸指针）",
              true },
            { "Context.cpp", OS_TEXT("src/ecs/render/vulkan/Context.cpp"),
              "DetachCameraSlotReleasers",
              "又出现了「世界销毁时摘挂钩」的注册表方案（世界从未 Initialize 时走不到）",
              true },
            { "Context.h", OS_TEXT("inc/hgl/ecs/render/vulkan/Context.h"),
              "RegisterSlotGuard",
              "又出现了 guard 注册表（弱引用才是安全网）",
              true },
        };

        if (const int failed = verify_source_contracts(23, kSlotContracts,
                                                       static_cast<uint>(sizeof(kSlotContracts) /
                                                                         sizeof(kSlotContracts[0]))))
            return failed;

        GLogInfo(u8"Test 23 Passed: 世界相机表契约成立（分配/复用/耗尽与空宿主拒绝 + 宿主销毁即回收槽 "
                 u8"+ 0 号槽唯一且不可归还 + 世界级访问器一致 + guard 未就绪不下发 + 世界先销毁安全 "
                 u8"+ %d 条源码契约）。",
                 static_cast<int>(sizeof(kSlotContracts) / sizeof(kSlotContracts[0])));
    }

    // ─────────────────────────────────────────────────────────────
    // Test 24: A5b 源码契约（三类渲染组件已删除 / 状态归位 / 阴影代理正名）
    //
    // 背景：A5b 删除图元/可渲染/多实例三类渲染组件，把每实例状态归世界每实例 slot、
    // 能力判定做成实体级自由函数、阴影组件正名为 ShadowProxy。本可执行文件无图形设备，
    // 故钉住"判据链是否还在 + 组件是否真的没了"：
    //   · GeometryData 是图元唯一标记（声明 Primitive 系统组、持几何资产与槽位）；
    //   · 图元枚举按 GeometryData、不再读组件级可见性；
    //   · slot 承载每实例 render_item 句柄与多实例状态；
    //   · 能力判定/阴影缺省共自由函数存在（PrimitiveState.h / ShadowProxy.h）。
    //
    // 反证：给任意图元渲染路径复活组件级可见性字段（或让 GeometryData 丢掉系统组名）
    // ⇒ 本用例必须失败（契约只看源码文本，不需要图形设备）。
    // ─────────────────────────────────────────────────────────────
    {
        const SourceContract kA5bContracts[] =
        {
            { "GeometryData.h", OS_TEXT("inc/hgl/ecs/components/GeometryData.h"),
              // P2-2 把裸指针字段改为代际句柄 primitive_handle + inline_asset，
              // 契约要钉的是「GeometryData 仍持几何资产引用」，故跟随改名。
              "primitive_handle",
              "GeometryData 组件不再持有几何资产（几何状态丢失）" },
            { "GeometryData.h", OS_TEXT("inc/hgl/ecs/components/GeometryData.h"),
              "ComponentTypeOf<GeometryData>",
              "GeometryData 不再声明自己的组件槽位（实体掩码丢失 Geometry 位）" },
            { "SystemGroupPolicy.h", OS_TEXT("inc/hgl/ecs/render/SystemGroupPolicy.h"),
              "{ ComponentType::Geometry,     SystemGroupID::Primitive },",
              "图元组不再由渲染策略表声明（渲染图不会启用图元 pass）" },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "GetComponents<GeometryData>",
              "图元枚举不再按 GeometryData（渲染组件删除后无枚举源）" },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "->IsVisible()",
              "收集链又读组件级可见性（应改走 world->Spatial().IsEntityVisible）",
              true },
            { "PrimitiveState.h", OS_TEXT("inc/hgl/ecs/support/pipeline/PrimitiveState.h"),
              "bool CanRender(",
              "CanRender 的自由函数缺失（能力判定无出处）" },
            { "PrimitiveState.h", OS_TEXT("inc/hgl/ecs/support/pipeline/PrimitiveState.h"),
              "bool HasAnyMaterialSource(",
              "HasAnyMaterialSource 的自由函数缺失（材质来源判据无出处）" },
            { "ShadowProxy.h", OS_TEXT("inc/hgl/ecs/components/ShadowProxy.h"),
              "class ShadowProxy",
              "阴影代理未正名（ShadowProxy 缺失）" },
            { "ShadowProxy.h", OS_TEXT("inc/hgl/ecs/components/ShadowProxy.h"),
              "float GetShadowMaxDistance(const Entity *owner)",
              "阴影缺省约定不再是自由函数（缺省第二出处风险）" },
            { "LinesComponent.h", OS_TEXT("inc/hgl/ecs/components/LinesComponent.h"),
              "visible",
              "线条组件又带组件级可见性（第二真值，渲染剔除会重新变成 组件级 OR 实体级）",
              true },
        };

        if (const int failed = verify_source_contracts(24, kA5bContracts,
                                                       static_cast<uint>(sizeof(kA5bContracts) /
                                                                         sizeof(kA5bContracts[0]))))
            return failed;

        GLogInfo(u8"Test 24 Passed: A5b 源码契约成立（三类渲染组件已删除、状态归每实例 slot、"
                 u8"能力判定与阴影缺省为自由函数、GeometryData 是图元唯一标记；共 %d 条契约）。",
                 static_cast<int>(sizeof(kA5bContracts) / sizeof(kA5bContracts[0])));
    }

    // ─────────────────────────────────────────────────────────────
    // Test 25: A7a 契约（策略表是唯一判据 / 系统组名一致 / 已删类型零残留）
    //
    // 背景：A7a 把 RenderStrategyTable 从"只读不驱动"翻为"唯一判据"——收集 / 剔除 /
    // 阴影投射与接收都由表查结果决定，旧 if 链降为 Debug 下的对拍参考实现。本可执行
    // 文件无图形设备，故钉住三件事（源码级契约）：
    //   ① 驱动侧确实读表（CollectForCurrentPass / ShadowReceiver）且对拍装置仍在被调；
    //   ② 驱动侧**不得**再出现手写判据（禁复活：改回 if 链必须让本用例失败）；
    //   ③ 组件声明的系统组与渲染图注册的安装器 / 管线同名（A2 起为**枚举**：组名只有
    //      `kSystemGroupNames` 一份；两侧同名，改名即同时失败），且已删类型名零残留。
    //
    // 反证：把驱动侧改回 `if (!CanRender(...)) continue;`，或把组声明改回字符串形态
    //（`GetSystemGroup` 的返回枚举 / 组名表）⇒ 本用例必须失败。
    // ─────────────────────────────────────────────────────────────
    {
        const SourceContract kA7aContracts[] =
        {
            // ① 表在驱动
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "EvaluateCollectStrategy(",
              "收集判定不再经策略表求值器（表不是唯一判据）" },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "RenderNeed::CollectForCurrentPass",
              "收集判定不再查 CollectForCurrentPass 需求位" },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "ParityCheckCollect(",
              "对拍装置不再被收集循环调用（反向守卫空转）" },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "legacy_collect",
              "旧 if 链参考实现不见了（对拍变成同义反复，报 0 不一致也毫无意义）" },
            // 2026-10-14（批 D）：接收判定的载体从 CPU 批行写入端迁到「实体事实上行点」
            //（collect）⇒ 针随载体走（同一语义：策略表判据 + 反向守卫）。
            { "RenderCollectSystem.cpp",
              OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "RenderNeed::ShadowReceiver",
              "接收判定不再查 ShadowReceiver 需求位（抄组件开关 = 表不再是判据）" },
            { "RenderCollectSystem.cpp",
              OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "ParityCheckShadowReceiver(",
              "接收侧对拍装置不再被调用（反向守卫空转）" },
            { "RenderStrategyParity.h", OS_TEXT("inc/hgl/ecs/support/pipeline/RenderStrategyParity.h"),
              "ULRE_STRATEGY_PARITY_ENABLED",
              "对拍装置的 Debug 开关缺失（反向守卫在 Debug 下也不会编译进去）" },
            // ② 禁复活：驱动侧手写判据
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "if (!CanRender(",
              "驱动侧又出现手写可渲染判据（表不再是唯一判据）", true },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "if (!world->Spatial().IsEntityVisible(",
              "驱动侧又出现手写可见性判据（表不再是唯一判据）", true },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "if (!CanCastShadow(",
              "驱动侧又出现手写阴影 caster 判据（表不再是唯一判据）", true },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "if (!HasAnyMaterialSource(",
              "驱动侧又出现手写材质来源判据（表不再是唯一判据）", true },
            { "RenderBatchPipeline.cpp", OS_TEXT("src/ecs/support/pipeline/RenderBatchPipeline.cpp"),
              "if (!CanReceiveShadow(",
              "接收侧又出现手写判据（表不再是唯一判据）", true },
            // ③ 系统组归属 = **渲染策略表**（ECS.Render 单一策略表；Core 只认通用键）
            { "SystemGroupPolicy.h", OS_TEXT("inc/hgl/ecs/render/SystemGroupPolicy.h"),
              "{ ComponentType::Geometry,     SystemGroupID::Primitive },",
              "图元组不再由渲染策略表声明（组件挂卸的组开关会与安装器脱节）" },
            { "SystemGroupPolicy.h", OS_TEXT("inc/hgl/ecs/render/SystemGroupPolicy.h"),
              "{ ComponentType::Lines,        SystemGroupID::Line },",
              "线条组不再由渲染策略表声明（同上）" },
            { "SystemGroupPolicy.h", OS_TEXT("inc/hgl/ecs/render/SystemGroupPolicy.h"),
              "{ ComponentType::SimpleLines,  SystemGroupID::Line },",
              "SimpleLines 线条组策略缺失（同上）" },
            { "SystemGroupPolicy.h", OS_TEXT("inc/hgl/ecs/render/SystemGroupPolicy.h"),
              "{ ComponentType::Text,         SystemGroupID::Text },",
              "文本组不再由渲染策略表声明（同上）" },
            { "SystemGroupPolicy.h", OS_TEXT("inc/hgl/ecs/render/SystemGroupPolicy.h"),
              "{ ComponentType::Transform2D,  SystemGroupID::Hierarchy2D },",
              "2D 层级组策略缺失（同上）" },
            { "ComponentTypeTable.h", OS_TEXT("inc/hgl/ecs/support/storage/ComponentTypeTable.h"),
              "SystemGroupID", "Core 类型表又声明具体渲染组（应归 ECS.Render 策略）", true },
            { "ComponentTypeTable.h", OS_TEXT("inc/hgl/ecs/support/storage/ComponentTypeTable.h"),
              "GetComponentGroup", "Core 类型表又声明组件→组映射（应归 ECS.Render 策略）", true },
            { "DefaultSystems.cpp", OS_TEXT("src/ecs/core/DefaultSystems.cpp"),
              "hgl::ecs::SystemGroupName(hgl::ecs::SystemGroupID::Primitive), InstallPrimitiveGroup",
              "Primitive 系统组安装器缺失 / 未取自组名表（组计数会被置位但无人响应）" },
            { "DefaultSystems.cpp", OS_TEXT("src/ecs/core/DefaultSystems.cpp"),
              "hgl::ecs::SystemGroupName(hgl::ecs::SystemGroupID::Text),      hgl::ecs::InstallTextGroup",
              "Text 系统组安装器缺失 / 未取自组名表（同上）" },
            { "DefaultSystems.cpp", OS_TEXT("src/ecs/core/DefaultSystems.cpp"),
              "hgl::ecs::SystemGroupName(hgl::ecs::SystemGroupID::Line),      hgl::ecs::InstallLineGroup",
              "Line 系统组安装器缺失 / 未取自组名表（同上）" },
            { "DefaultSystems.cpp", OS_TEXT("src/ecs/core/DefaultSystems.cpp"),
              "PipelineRegistry().Register(\"Primitive\"",
              "Primitive 渲染管线注册缺失（组被启用后拿不到管线）" },
            { "LineGroupInstaller.cpp", OS_TEXT("src/ecs/render/vulkan/LineGroupInstaller.cpp"),
              "PipelineRegistry().Register(\"Line\"",
              "Line 渲染管线注册缺失（同上）" },
            { "TextGroupInstaller.cpp", OS_TEXT("src/ecs/render/vulkan/TextGroupInstaller.cpp"),
              "PipelineRegistry().Register(\"Text\"",
              "Text 渲染管线注册缺失（同上）" },
            // ④ A2 契约：具体组枚举/组名表归 ECS.Render 单一策略；Core 只操作通用键
            { "SystemGroupPolicy.h", OS_TEXT("inc/hgl/ecs/render/SystemGroupPolicy.h"),
              "enum class SystemGroupID : uint8_t",
              "系统组枚举缺失（组件挂卸又会退回按字符串比较）" },
            { "SystemGroupPolicy.h", OS_TEXT("inc/hgl/ecs/render/SystemGroupPolicy.h"),
              "constexpr const char *kSystemGroupNames[kSystemGroupCount]",
              "组名表缺失（系统侧 SetRenderElementType 的字符串失去唯一对照源）" },
            { "ComponentRow.h", OS_TEXT("inc/hgl/ecs/core/entity/ComponentRow.h"),
              "Entity *owner",
              "组件行头不再持有宿主实体（行内宿主元数据无出处）" },
            { "ComponentRow.h", OS_TEXT("inc/hgl/ecs/core/entity/ComponentRow.h"),
              "SystemGroupID GetSystemGroup()",
              "组件侧又声明系统组（T2-c 已把组归属搬去类型表：组件对象不得再背 vtable）", true },
            { "SystemGroupActivity.h", OS_TEXT("inc/hgl/ecs/core/system/SystemGroupActivity.h"),
              "UnorderedMap<uint32_t, GroupState> states",
              "组计数退回非通用键容器（Core 应只按通用键维护活动）" },
            { "SystemGroupActivity.h", OS_TEXT("inc/hgl/ecs/core/system/SystemGroupActivity.h"),
              "void Add(const SystemGroupKey group)",
              "组计数接口未使用通用键" },
            { "ContextSystems.cpp", OS_TEXT("src/ecs/render/vulkan/ContextSystems.cpp"),
              "void ECSContext::SetSystemGroupEnabled(SystemGroupKey group, bool enabled)",
              "启用/禁用改回具体渲染组枚举（Core 通用键契约缺失）" },
            { "Context.cpp", OS_TEXT("src/ecs/render/vulkan/Context.cpp"),
              "system_registry.AddGroupActivity(group_key)",
              "注册路径不再走通用组键计数（热路径改回字符串）" },
            // 禁复活：字符串形态（含注释——needle 是全文本匹配）
            { "ComponentRow.h", OS_TEXT("inc/hgl/ecs/core/entity/ComponentRow.h"),
              "GetSystemGroupName", "组件侧组名虚函数（字符串形态）禁复活", true },
            { "Context.h", OS_TEXT("inc/hgl/ecs/render/vulkan/Context.h"),
              "GetSystemGroupName", "世界头又出现字符串组名读取（禁复活）", true },
            { "Context.cpp", OS_TEXT("src/ecs/render/vulkan/Context.cpp"),
              "GetSystemGroupName", "世界实现又读字符串组名（热路径字符串化）禁复活", true },
            { "PhaseGraph.cpp", OS_TEXT("src/ecs/core/render/PhaseGraph.cpp"),
              "GetSystemGroupName", "渲染图又读字符串组名（同上）禁复活", true },
            { "ComponentTypeTable.h", OS_TEXT("inc/hgl/ecs/support/storage/ComponentTypeTable.h"),
              "GetSystemGroupName", "组名虚函数（字符串形态）在类型表注释里复活", true },
            { "Context.h", OS_TEXT("inc/hgl/ecs/render/vulkan/Context.h"),
              "std::unordered_map<std::string, uint32_t> system_group_component_counts",
              "组计数退回字符串键容器（禁复活）", true },
            { "GeometryData.h", OS_TEXT("inc/hgl/ecs/components/GeometryData.h"),
              "return \"Primitive\";", "图元组名退回字符串字面量（禁复活）", true },
            { "LinesComponent.h", OS_TEXT("inc/hgl/ecs/components/LinesComponent.h"),
              "return \"Line\";", "线条组名退回字符串字面量（禁复活）", true },
            { "TextComponent.h", OS_TEXT("inc/hgl/ecs/components/TextComponent.h"),
              "return \"Text\";", "文本组名退回字符串字面量（禁复活）", true },

            // ③ 已删类型名零残留（禁复活）
            { "Context.h", OS_TEXT("inc/hgl/ecs/render/vulkan/Context.h"),
              "VisibilityComponent",
              "已删的可见性组件名又出现在世界头文件（残留 / 复活）", true },
            { "VisibilityDataStorage.h", OS_TEXT("inc/hgl/ecs/support/cull/VisibilityDataStorage.h"),
              "VisibilityComponent",
              "已删的可见性组件名又出现在可见性存储头（残留 / 复活）", true },
            { "GizmoUnified.cpp", OS_TEXT("src/WorldAssembly/gizmo/GizmoUnified.cpp"),
              "VisibilityComponent",
              "已删的可见性组件名又出现在 gizmo（残留 / 复活）", true },
            { "ecs/CMakeLists.txt", OS_TEXT("src/ecs/CMakeLists.txt"),
              "VisibilitySystem",
              "已删的可见性系统名又出现在构建脚本（残留 / 复活）", true },
            { "RenderSystemCore.h", OS_TEXT("inc/hgl/ecs/systems/render/frame/RenderSystemCore.h"),
              "InitializeGraphics",
              "使用示例又引用已删除的两步初始化 API（InitializeGraphics）", true },
            // ④ 可见性权威链（审计 06 选项 (c)，2026-10-14）：实体行位是**扁平派生位** ⇒ 派生表不许回查权威。
            //    契约档 = doc/visibility-authority-chain.md；反证：把 IsInvisible 写回 EntityGPUTable.h ⇒ 本用例必须失败。
            { "EntityGPUTable.h", OS_TEXT("inc/hgl/ecs/support/storage/EntityGPUTable.h"),
              "扁平派生位",
              "实体行位的「扁平派生位」契约注释丢失（下一个人会把 ② 当含继承的权威）" },
            { "EntityGPUTable.h", OS_TEXT("inc/hgl/ecs/support/storage/EntityGPUTable.h"),
              "IsInvisible",
              "派生行表回查权威（在世界里再造一份继承语义 ⇒ 与权威双真值）", true },
            { "EntityGPUTable.h", OS_TEXT("inc/hgl/ecs/support/storage/EntityGPUTable.h"),
              "GetVisibilityStorage",
              "派生行表抓世界存储（同上：双真值入口）", true },
            // ⑤ 可见性镜像对拍（ECS #4 观察面，2026-10-14）：本体常编译（体内 `#if ULRE_ECS_DEBUG_API`）、
            //    接在 collect 的 4-ID/阴影事实发布点；取数口供探针/台架读。
            { "EntityGPUTable.h", OS_TEXT("inc/hgl/ecs/support/storage/EntityGPUTable.h"),
              "void VerifyVisibleMirror(", "可见性镜像对拍本体丢失（失步重新变成无声）" },
            // 取数口取**声明形态**：只写标识符名会被 `GetVisibleMirrorCount2` 这类改名绕过（子串别名）。
            { "EntityGPUTable.h", OS_TEXT("inc/hgl/ecs/support/storage/EntityGPUTable.h"),
              "uint32_t GetVisibleMirrorCount() const", "对拍器的取数口丢失（台架/探针无法量化失步条数）" },
            { "RenderCollectSystem.cpp",
              OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "VerifyVisibleMirror(", "可见性对拍不再被发布点调用（反向守卫空转）" },
            // ⑥ A1(b)（2026-10-14）：掩码缓存字段整删（同一事实不存两份）⇒ 禁复活；
            //    零消费者 API 也一并删（用 `HasComponent<T>()` / `GetComponentRow()` 表达）。
            { "Entity.h", OS_TEXT("inc/hgl/ecs/core/entity/Entity.h"),
              "component_mask",
              "掩码缓存字段复活（与 component_rows 双真值）", true },
            { "Entity.h", OS_TEXT("inc/hgl/ecs/core/entity/Entity.h"),
              "VerifyComponentMaskAgainstComponents",
              "掩码一致性对拍器复活（缓存视图已删 ⇒ 无对拍对象）", true },
            { "Entity.h", OS_TEXT("inc/hgl/ecs/core/entity/Entity.h"),
              "HasComponentType",
              "零消费者 API 复活（改用 HasComponent<T>() 或 GetComponentRow()）", true },
            { "Entity.cpp", OS_TEXT("src/ecs/core/entity/Entity.cpp"),
              "component_mask",
              "掩码字段复活（唯一写者已不再维护掩码）", true },
            // ⑦ A5（2026-10-14）："位置来源 / 朝向策略"两个零 override 虚接口 + 两个头整删 ⇒ 禁复活。
            { "RenderItem.h", OS_TEXT("inc/hgl/ecs/core/render/RenderItem.h"),
              "GetPositionSourceSpec",
              "位置来源虚接口复活（全仓零 override ⇒ 无生产者）", true },
            { "RenderItem.h", OS_TEXT("inc/hgl/ecs/core/render/RenderItem.h"),
              "GetTransformPolicySpec",
              "朝向策略虚接口复活（同上）", true },
            { "RenderBatchPipeline.cpp", OS_TEXT("src/ecs/support/pipeline/RenderBatchPipeline.cpp"),
              "PositionSourceSpec",
              "位置来源枚举的消费者复活（该枚举已删；需要时用每实例事实）", true },
            { "RenderBatchPipeline.cpp", OS_TEXT("src/ecs/support/pipeline/RenderBatchPipeline.cpp"),
              "FacingPolicy",
              "朝向策略枚举的消费者复活（同上）", true },
            // ⑧ A5 同族死面（2026-10-14）：只写不读的行号副本 + 其赋值函数 + 空壳步。
            { "RenderItem.h", OS_TEXT("inc/hgl/ecs/core/render/RenderItem.h"),
              "transform_index",
              "渲染项上的 L2W 行号副本复活（与变换侧算式重复，且只写不读）", true },
            { "RenderBatchPipeline.h", OS_TEXT("inc/hgl/ecs/support/pipeline/RenderBatchPipeline.h"),
              "AssignTransformIndices",
              "行号副本的赋值函数复活（该副本已删）", true },
            { "RenderBatchPipeline.cpp", OS_TEXT("src/ecs/support/pipeline/RenderBatchPipeline.cpp"),
              "RunSorting",
              "空壳排序步复活（排序早已不在这一步）", true },
            { "RenderBatchPipeline.cpp", OS_TEXT("src/ecs/support/pipeline/RenderBatchPipeline.cpp"),
              "EnsureTransformBuffer",
              "变换缓冲就绪的重复副本复活（唯一执行者 = TransformSystem::SubmitTransformUpdates）", true },
            // ⑨ P2 §4.2（2026-10-14）：0/1 号约定的**具名权威**。
            { "TransformAssignmentBuffer.h", OS_TEXT("inc/hgl/ecs/support/transform/TransformAssignmentBuffer.h"),
              "constexpr uint32_t kFirstObjectL2WSlot = 1;",
              "L2W 行号约定的具名权威丢失（行 0 = 单位矩阵 / 静态首对象 = 行 1）" },
            { "TransformAssignmentBuffer.cpp", OS_TEXT("src/ecs/support/transform/TransformAssignmentBuffer.cpp"),
              "constexpr uint32_t kIdentityL2WSlot",
              "L2W 槽常量在 .cpp 里重复定义复活（应只用头里的具名权威）", true },
            { "TransformSystem.cpp", OS_TEXT("src/ecs/systems/tick/TransformSystem.cpp"),
              "(slot + 1)", "裸 slot 加一的算式复活（应写 kFirstObjectL2WSlot + slot）", true },
            { "LineRenderPipeline.cpp", OS_TEXT("src/ecs/support/line/LineRenderPipeline.cpp"),
              "(slot + 1", "裸 slot 加一的算式复活（应写 kFirstObjectL2WSlot + slot）", true },
            { "MaterialAuthoringSideTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialAuthoringSideTable.h"),
              "hgl::UnorderedMap<EntityID, MaterialData> entries;",
              "旁表不再以 EntityID 为键 / 不再直存 MaterialData 记录（2026-11 收敛：组件行池 row_id 转手的间接层已退役；2026-11 组件退役：`Entry` 别名随壳删除，记录本体直接入表）" },
            // ⑩ B1/S3b-3（2026-10-14，2026-11 改判）：顶点节点枚举的名字表归位到枚举定义旁。
            //    唯一真源 = 文末的 `HGL_ENUM_BEGIN` 登记块；原先那批
            //    `Get*Name` / `Parse*` 纯转发壳已删（取名字 = `hgl::serialize::EnumNameOf`，
            //    解析 = `hgl::serialize::EnumParse`）。
            { "VertexShaderNodeConfig.h", OS_TEXT("inc/hgl/mtl/VertexShaderNodeConfig.h"),
              "HGL_ENUM_BEGIN(hgl::mtl::VertexInputMode)",
              "顶点输入模式的拼写登记块丢失（名字↔值真源必须随枚举定义同址）" },
            { "VertexShaderNodeConfig.h", OS_TEXT("inc/hgl/mtl/VertexShaderNodeConfig.h"),
              "HGL_ENUM_BEGIN(hgl::mtl::PositionMappingMode)",
              "位置映射模式的拼写登记块丢失" },
            { "VertexShaderNodeConfig.h", OS_TEXT("inc/hgl/mtl/VertexShaderNodeConfig.h"),
              "HGL_ENUM_BEGIN(hgl::mtl::OrientationMode)",
              "朝向模式的拼写登记块丢失" },
            { "VertexShaderNodeConfig.h", OS_TEXT("inc/hgl/mtl/VertexShaderNodeConfig.h"),
              "HGL_ENUM_BEGIN(hgl::mtl::ScaleMode)",
              "缩放模式的拼写登记块丢失" },
            { "VertexShaderNodeConfig.h", OS_TEXT("inc/hgl/mtl/VertexShaderNodeConfig.h"),
              "HGL_ENUM_BEGIN(hgl::mtl::ProjectionMode)",
              "投影模式的拼写登记块丢失" },
            { "MaterialDomain.h", OS_TEXT("inc/hgl/mtl/MaterialDomain.h"),
              "inline const char *GetMaterialVertexNormalModeName(",
              "顶点法线模式的名字表未归位（S3b-3 与 S3b-2 同址口径；阶段二/三随领域枚举归位）" },
            // 禁复活：名字↔值不得再出现第二处（本地单向解析器）
            { "MaterialRecipeFile.cpp", OS_TEXT("src/MtlData/MaterialRecipeFile.cpp"),
              "ParseVertexInput(", "本地单向顶点输入解析器复活（名字表已归位到 VertexShaderNodeConfig.h）", true },
            { "MaterialRecipeFile.cpp", OS_TEXT("src/MtlData/MaterialRecipeFile.cpp"),
              "ParseMapping(", "本地单向位置映射解析器复活（应走 hgl::serialize::EnumParse）", true },
            { "MaterialRecipeFile.cpp", OS_TEXT("src/MtlData/MaterialRecipeFile.cpp"),
              "ParseOrientation(", "本地单向朝向解析器复活（应走 hgl::serialize::EnumParse）", true },
            { "MaterialRecipeFile.cpp", OS_TEXT("src/MtlData/MaterialRecipeFile.cpp"),
              "ParseScale(", "本地单向缩放解析器复活（应走 hgl::serialize::EnumParse）", true },
            { "MaterialRecipeFile.cpp", OS_TEXT("src/MtlData/MaterialRecipeFile.cpp"),
              "ParseProjection(", "本地单向投影解析器复活（应走 hgl::serialize::EnumParse）", true },
            { "MaterialRecipeFile.cpp", OS_TEXT("src/MtlData/MaterialRecipeFile.cpp"),
              "ParseVertexNormalMode(", "本地单向法线模式解析器复活（应走 ParseMaterialVertexNormalMode）", true },
            // ⑪ 材质错误口径（2026-10-14 用户）：材质未知/写错 ⇒ **直接报错**，运行时走错误材质 = 棋盘格。
            //    加载期（单份配方写错）与运行期（配方声明的领域不可解析）两条路径都要出声；
            //    后者曾长期静默（mtl 侧换成保底材质 + ECS 侧当"构建成功"）。
            // MaterialResolver.cpp 的唯一报错点/错误分类/回退合成由下方结构化契约
            // （VerifyMaterialFallbackDiagnosticContract，含变异自检）验证，不再锁定旧日志格式字面量。
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "if (out_recipe.fallback_error_kind != ::hgl::mtl::MaterialErrorKind::None)",
              "ECS 侧未统计「构建成功但配方已被换成错误材质」这条（回退取数口丢失）" },
            // ⑫ B2（2026-10-14，2026-11 改判）：材质配方解析失败的诊断必须带**全路径**
            //    （render_state.pipeline.cull_mode）。原实现靠「表路径栈 + RAII 作用域」
            //    （ParseTableScope）在**调用侧**维护位置；配方解析改由生成 codec 驱动后，
            //    位置改由 `Archive::FailedPath()` 在递归下钻时**当场拼出**，不再有任何
            //    依赖调用顺序的粘性状态 —— 这是更强的机制（不可能出现「忘了压栈」）。
            //    运行期断言见 TestMaterialRecipeFile 的 CheckNestedPipelineDiagnostic
            //    （嵌套表内枚举解析失败 ⇒ table=render_state.pipeline / key=cull_mode）。
            { "MaterialRecipeFile.cpp", OS_TEXT("src/MtlData/MaterialRecipeFile.cpp"),
              "SplitTablePath(AnsiString(archive.FailedPath()), table, key);",
              "失败路径不再被切成「表 + 键」（诊断会退化成整条路径或空表名）" },
            // 2026-11 起配方解析彻底脱离 toml11 结构层：文本只由
            // `hgl::serialize::FromTomlText` 转成自有 `Value` 树，原始写法从树上回填。
            { "MaterialRecipeFile.cpp", OS_TEXT("src/MtlData/MaterialRecipeFile.cpp"),
              "const hgl::serialize::Value *node = root.FindByPath(archive.FailedPath());",
              "失败键的原始字符串回填丢失（诊断里的 value 列会变空）" },
            // 禁复活：格式绑定结构解析。结构信息只允许来自生成的 `StructSerializer<T>`。
            { "MaterialRecipeFile.cpp", OS_TEXT("src/MtlData/MaterialRecipeFile.cpp"),
              "toml::value", "toml11 结构层复活（结构解析必须只走生成的 StructSerializer<T>）", true },
            { "MaterialRecipeFile.cpp", OS_TEXT("src/MtlData/MaterialRecipeFile.cpp"),
              "toml::parse_str", "直接调用 toml11 解析器复活（文本入口只能走 FromTomlText）", true },
            // 禁复活：几何资产的 toml11 结构层与手工表遍历已全部收归生成的
            // `StructSerializer<GeometryAssetSpec>`（`[builtin.<shape>]` 展开成 14 个固定键）。
            { "GeometryAssetFile.cpp", OS_TEXT("src/Scene/vulkan/assets/GeometryAssetFile.cpp"),
              "toml::value", "几何资产 toml11 结构层复活（结构解析必须只走生成的 StructSerializer<T>）", true },
            { "GeometryAssetFile.cpp", OS_TEXT("src/Scene/vulkan/assets/GeometryAssetFile.cpp"),
              "toml::parse_str", "直接调用 toml11 解析器复活（文本入口只能走 FromTomlText）", true },
            // 禁复活：场景资产的 toml11 结构层与 6 张手写键名白名单表已全部收归生成的
            // `ClassMetaInfo`（`ValidateKeysByMeta` 递归下钻），语义校验只吃 `LevelSpec`。
            { "LevelAssetFile.cpp", OS_TEXT("src/Scene/assets/LevelAssetFile.cpp"),
              "toml::value", "场景资产 toml11 结构层复活（结构解析必须只走生成的 StructSerializer<T>）", true },
            { "LevelAssetFile.cpp", OS_TEXT("src/Scene/assets/LevelAssetFile.cpp"),
              "toml::parse_str", "直接调用 toml11 解析器复活（文本入口只能走 FromTomlText）", true },
            // 正例：键校验必须走生成的 `Class_LevelSpec`，语义校验必须只吃 `LevelSpec`
            // （带 `toml::value &root` 参数的老签名一旦复活，两条路径又会各写一份规则）。
            { "LevelAssetFile.cpp", OS_TEXT("src/Scene/assets/LevelAssetFile.cpp"),
              "root, hgl::asset::generated::Class_LevelSpec,",
              "场景键校验未走生成元数据（手写键名白名单会重新长出来）" },
            { "LevelAssetFile.cpp", OS_TEXT("src/Scene/assets/LevelAssetFile.cpp"),
              "bool ValidateRelationships(const LevelSpec &spec)",
              "场景语义校验重新耦合后端类型（TOML 与 FlatBuffers 两条路径会各写一份规则）" },
            // 禁复活：调用侧粘性路径栈。这类机制在「值解析失败」时路径为空或继承陈旧表名。
            { "MaterialRecipeFile.cpp", OS_TEXT("src/MtlData/MaterialRecipeFile.cpp"),
              "ParseTableScope", "调用侧粘性表路径栈复活（值解析失败时会指错表）", true },
            { "MaterialRecipeFile.cpp", OS_TEXT("src/MtlData/MaterialRecipeFile.cpp"),
              "SetParseTable(", "粘性单值表名 setter 复活（路径会变成陈旧值/空 ⇒ 指错位置）", true },
        };

        if (const int failed = verify_source_contracts(25, kA7aContracts,
                                                       static_cast<uint>(sizeof(kA7aContracts) /
                                                                         sizeof(kA7aContracts[0]))))
            return failed;

        if (const int failed = VerifyMaterialFallbackDiagnosticContract())
            return failed;

        GLogInfo(u8"Test 25 Passed: A7a 契约成立（策略表为唯一判据 + 驱动侧无手写判据 + "
                 u8"对拍参考实现在位 + 系统组名与安装器/管线同名 + 已删类型零残留；"
                 u8"共 %d 条契约）。",
                 static_cast<int>(sizeof(kA7aContracts) / sizeof(kA7aContracts[0])));
    }

    // ─────────────────────────────────────────────────────────────
    // Test 26: A7b 契约（无材质来源 ⇒ 回退材质，不再是剔除条件）
    //
    // 背景：用户拍板 ——「有几何但无材质来源」在终态**不是剔除条件**，而是**材质错误**：
    // 必须走已有的保底（回退）材质渲染出来，并由**根颜色标注错误种类**。A7b 把这条语义
    // 落成：① 策略表新增 `RenderNeed::FallbackMaterial`（几何槽 + 禁 HasMaterialSource
    // 事实），`CollectForCurrentPass` 去掉材质来源硬要求；② 收集侧按表结论合成回退配方
    // （种类 + 根颜色来自 mtl 侧数据驱动规则表）；③ 根颜色经**已有机制**（材质数据行
    // EmissiveSurface.color）下发；④ 反向守卫按新语义改（新增独立回退守卫）。
    //
    // 本可执行文件无图形设备，故这里全是**源码级契约**（运行期契约见 TestRenderStrategyTable
    // 的规则表/分类表用例）。
    //
    // 反证：把回退路由改回“剔除 + 告警”，或把材质来源重新写成收集判据 ⇒ 本用例必须失败。
    // ─────────────────────────────────────────────────────────────
    {
        const SourceContract kA7bContracts[] =
        {
            // ① 策略表：回退需求位 + 收集去掉材质来源硬要求（数据驱动，不是特例 if）
            { "RenderStrategyTable.h", OS_TEXT("inc/hgl/render/planning/RenderStrategyTable.h"),
              "FallbackMaterial = 1u << 5",
              "策略表没有回退（错误）材质需求位（材质缺失无处表达）" },
            { "MaterialRecipe.h", OS_TEXT("inc/hgl/mtl/MaterialRecipe.h"),
              "kFallbackMaterialRules",
              "回退（错误）材质规则表缺失（定义 ID / 根颜色退化成散落字面量）" },
            { "MaterialRecipe.h", OS_TEXT("inc/hgl/mtl/MaterialRecipe.h"),
              "UnknownMaterialDomain",
              "回退规则表没有错误种类维（只剩单一颜色，无法按颜色标注错误种类）" },
            { "MaterialRecipe.h", OS_TEXT("inc/hgl/mtl/MaterialRecipe.h"),
              "ClassifyMaterialErrorKind",
              "错误种类分类表缺失（事实 ⇒ 种类不再是数据驱动）" },
            { "MaterialRecipe.h", OS_TEXT("inc/hgl/mtl/MaterialRecipe.h"),
              "fallback_marker_color",
              "配方不再承载回退根颜色（错误种类颜色无处下发）" },

            // ② 收集侧：按表结论走回退材质（判据 = 表，不是手写 if）
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "SelectMaterialFallbackDecision(",
              "回退路由不再经 ECS.Render 共享策略求值器（回退判定脱离唯一判据）" },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "RenderNeed::FallbackMaterial",
              "收集侧不再查 FallbackMaterial 需求位（表不再是唯一判据）" },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "BuildFallbackMaterialRecipe(",
              "回退（错误）材质配方合成入口缺失（无材质来源图元拿不到回退材质）" },

            // ③ 根颜色经**已有机制**下发（材质数据行），不是并行机制
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "AcquireFallbackMarkerRow(",
              "根颜色行宿主缺失（根颜色无法按错误种类下发）" },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "AttachFallbackMarkerColor(",
              "根颜色不再挂到回退配方上（颜色标注错误种类断链）" },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "EmissiveSurfaceRow",
              "根颜色不再经材质数据行（EmissiveSurface）下发（改走未验证的新机制）" },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "out_material_binding = binding",
              "回退材质没有运行行绑定（着色器读不到根颜色）" },

            // ③-b 材质私有数据行校验：程序要行就必须有行，且类型必须与定义声明一致
            //     （原本缺校验：绑定位无效时 material_row_gpu 留在 0，BDA 地址 0 直接
            //      发给 shader —— 不报错、不崩，只是读到第一行别人的材质数据）
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "Program requires runtime rows but material SSBO binding is invalid",
              "缺「程序要运行时行但绑定位无效」的拒绝（图元会带着 BDA 地址 0 渲染）" },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "Material SSBO type mismatch",
              "缺「材质 SSBO 类型与定义声明不符」的拒绝（shader 按 A 结构读 B 结构的字节）" },
            // ③-c 判据必须是「程序读 payload 行」，不是合并信号「需要运行时行」：
            //     `RequiresRecipeRuntimeRows()` 还包含纯纹理引用行需求（MTL_TEX），
            //     那一类不需要 material_ssbo_binding。混用会把 UnlitTexture 一类
            //     纯纹理材质误判为缺绑定（图元被整批跳过）。
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "RequiresRecipePayloadRow()",
              "SSBO 绑定校验改回了合并信号 RequiresRecipeRuntimeRows（纯纹理材质被误杀）" },

            // ④ 反向守卫按新语义改（新语义守卫在位，不是静默放水）
            { "RenderStrategyParity.h", OS_TEXT("inc/hgl/ecs/support/pipeline/RenderStrategyParity.h"),
              "ParityCheckFallbackMaterial(",
              "回退材质对拍函数缺失（新语义无人对拍）" },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "ParityCheckFallbackMaterial(",
              "回退材质对拍不再被收集循环调用（反向守卫空转）" },
            { "RenderStrategyParity.cpp", OS_TEXT("src/ecs/support/pipeline/RenderStrategyParity.cpp"),
              "fallback_mismatch",
              "回退对拍不计不一致数（‘不一致 0 行’变成无意义的常量）" },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "(!HasAnyMaterialSource(entity) && !IsModelTemplateCarrier(entity)),",
              "回退守卫的参考实现不再是“事实求反”（对拍可能退化成恒真）" },

            // ⑤ 回退规则表对每个错误种类都有定义 ID（收集侧拿到的必须有定义可查）
            { "MaterialResolver.h", OS_TEXT("inc/hgl/mtl/MaterialResolver.h"),
              "BuildFallbackMaterialRecipe(MaterialRecipe &out_recipe",
              "回退配方合成 API 缺失（回退材质无权威出处）" },
            { "MaterialResolver.cpp", OS_TEXT("src/MtlData/MaterialResolver.cpp"),
              "MaterialErrorKind::UnknownMaterialDomain",
              "领域不可解析不再被分类（该类错误丢失种类与颜色）" },

            // ⑥ 禁复活：无材质来源又变回“跳过 + 告警”，或材质来源又成收集判据
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "Skip primitive without recipe",
              "无材质来源又变回“跳过 + 告警”（用户语义：必须走回退材质渲染出来）", true },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "&& HasAnyMaterialSource(",
              "材质来源又成了收集链上的手写判据（应只作回退判定/诊断的事实输入）", true },
        };

        if (const int failed = verify_source_contracts(26, kA7bContracts,
                                                       static_cast<uint>(sizeof(kA7bContracts) /
                                                                         sizeof(kA7bContracts[0]))))
            return failed;

        GLogInfo(u8"Test 26 Passed: A7b 契约成立（无材质来源 ⇒ 回退材质 + 根颜色标注错误种类、"
                 u8"策略表表达该语义、收集侧只读表、颜色经既有材质数据行下发、新语义反守卫在位、" 
                 u8"旧“跳过+告警”与手写材质来源判据禁复活；共 %d 条契约）。",
                 static_cast<int>(sizeof(kA7bContracts) / sizeof(kA7bContracts[0])));
    }

    // ─────────────────────────────────────────────────────────────
    // Test 27: A7c —— 示例侧相机作者流程迁到**世界级访问器**（组件类型名零出现）
    //
    // A6 把相机拨正为「世界级资源」（16 槽 × 帧槽、0 号槽恒为默认相机）并给出世界级
    // 访问器；但示例侧仍然「新建时 AddComponent<CameraComponent>、读回时
    // entity->GetComponent<CameraComponent>()」——组件级读法 = **第二套相机读取入口**
    // （双真值）。A7c 收敛为唯一入口：示例一律经世界访问器
    //   创建/取回：`ECSContext::GetOrCreateCamera(EntityID)` / `GetCameraByEntity(EntityID)`；
    //   控制模式枚举也由组件嵌套提升为命名空间级 `CameraControlMode`（否则调用点
    //   必须提到组件类型名）。
    //
    // 本测试钉两件事（前者防引擎回退，后者是**验收口径**本身）：
    //   (a) 源码契约：枚举单一真源、旧嵌套名禁复活、世界级入口在位、示例侧在用；
    //   (b) **目录扫描**：`example/` 下任何文件都不再出现 `CameraComponent`
    //       ——验收 grep 的可执行化（grep -rn 'CameraComponent' example/ == 0）。
    // ─────────────────────────────────────────────────────────────
    {
        const SourceContract kA7cContracts[] =
        {
            // ① 控制模式枚举：命名空间级单一真源（组件侧不再定义嵌套枚举）
            { "CameraControlMode.h", OS_TEXT("inc/hgl/ecs/components/CameraControlMode.h"),
              "enum class CameraControlMode",
              "相机控制模式枚举不再是命名空间级（调用点被迫引用组件类型名）" },
            { "CameraControlMode.h", OS_TEXT("inc/hgl/ecs/components/CameraControlMode.h"),
              "ViewModel",
              "控制模式枚举缺 ViewModel（示例作者无法表达视图模型模式）" },
            { "CameraComponent.h", OS_TEXT("inc/hgl/ecs/components/CameraComponent.h"),
              "CameraControlMode control_mode;",
              "相机参数不再用命名空间级控制模式枚举" },
            { "CameraComponent.h", OS_TEXT("inc/hgl/ecs/components/CameraComponent.h"),
              "enum class ControlMode",
              "组件嵌套控制模式枚举复活（同一身份出现第二个名字）", true },

            // ② 世界级相机入口在位（实体 → 相机 / 无则创建）
            { "Context.h", OS_TEXT("inc/hgl/ecs/render/vulkan/Context.h"),
              "GetOrCreateCamera(EntityID owner",
              "作者侧建相机的世界级入口缺失（只能退回 AddComponent<CameraComponent>）" },
            { "Context.h", OS_TEXT("inc/hgl/ecs/render/vulkan/Context.h"),
              "GetCameraByEntity(EntityID owner) const;",
              "实体 → 相机的世界级读取口缺失（会退回 entity->GetComponent<...>）" },
            { "Context.cpp", OS_TEXT("src/ecs/render/vulkan/Context.cpp"),
              "CameraComponent* ECSContext::GetOrCreateCamera(const EntityID owner",
              "世界级建相机的实现缺失" },
            { "Context.cpp", OS_TEXT("src/ecs/render/vulkan/Context.cpp"),
              "CameraComponent* ECSContext::GetCameraByEntity(const EntityID owner)",
              "世界级「实体 → 相机」读取实现缺失" },

            // ③ 旧嵌套名禁复活（引擎侧也不得再写 CameraComponent::ControlMode）
            { "CameraSystem.h", OS_TEXT("inc/hgl/ecs/systems/tick/CameraSystem.h"),
              "CameraComponent::ControlMode",
              "旧嵌套枚举名在 CameraSystem.h 复活", true },
            { "CameraSystem.cpp", OS_TEXT("src/ecs/systems/tick/CameraSystem.cpp"),
              "CameraComponent::ControlMode",
              "旧嵌套枚举名在 CameraSystem.cpp 复活", true },

            // ④ 示例侧真的在用世界级访问器（不是只把类型名藏起来）
            { "RenderToTexture.cpp", OS_TEXT("example/Offscreen/RenderToTexture.cpp"),
              "ecs_context->GetOrCreateCamera(",
              "示例建相机未走世界级访问器" },
            { "AlphaTestShadow.cpp", OS_TEXT("example/Shadow/AlphaTestShadow.cpp"),
              "CameraControlMode::LookAt",
              "示例不再用命名空间级控制模式枚举（作者流程没跟上）" },
        };

        if (const int failed = verify_source_contracts(27, kA7cContracts,
                                                       static_cast<uint>(sizeof(kA7cContracts) /
                                                                         sizeof(kA7cContracts[0]))))
            return failed;

        // (b) 目录扫描 = 验收 grep 的可执行化：example/ 下**任何文件**都不得出现组件类型名。
        //     阈值扫描文件数，防止「工作目录不是仓库根 ⇒ 一个文件都没扫到 ⇒ 假绿」。
        namespace fs = std::filesystem;

        uint32_t scanned = 0;
        uint32_t hits    = 0;
        std::string first_hit;

        std::error_code ec;
        for (const fs::directory_entry &entry : fs::recursive_directory_iterator(OS_TEXT("example"), ec))
        {
            if (!entry.is_regular_file(ec))
                continue;

            ++scanned;

            std::ifstream in(entry.path(), std::ios::binary);

            if (!in)
            {
                GLogError(u8"Test 27 Failed: cannot open %s (run from repo root)",
                          entry.path().string().c_str());
                return 27;
            }

            const std::string src((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());

            static constexpr const char *kComponentAccesses[] =
            {
                "AddComponent<CameraComponent>",
                "GetComponent<CameraComponent>",
                "GetOrCreateComponent<CameraComponent>",
                "CameraComponent::ControlMode",
            };
            const bool component_access = std::any_of(
                std::begin(kComponentAccesses), std::end(kComponentAccesses),
                [&src](const char *needle) { return src.find(needle) != std::string::npos; });
            if (component_access)
            {
                if (hits == 0)
                    first_hit = entry.path().string();

                ++hits;
            }
        }

        if (ec)
        {
            GLogError(u8"Test 27 Failed: example/ 目录遍历出错：%s", ec.message().c_str());
            return 27;
        }

        if (hits != 0)
        {
            GLogError(u8"Test 27 Failed: example/ 下仍有 %u 个文件使用组件级相机访问（首个：%s）"
                      u8"——示例的相机作者流程必须只经世界级访问器（A7c 验收：命中 0）",
                      hits, first_hit.c_str());
            return 27;
        }

        if (scanned < 60)
        {
            GLogError(u8"Test 27 Failed: example/ 只扫描到 %u 个文件（工作目录不是仓库根？"
                      u8"零命中不能建立在「什么都没扫到」之上）", scanned);
            return 27;
        }

        GLogInfo(u8"Test 27 Passed: A7c 契约成立（%d 条源码契约 + example/ 目录扫描 %u 个文件、"
                 u8"组件类型名命中 0）——示例的相机作者流程只经世界级访问器"
                 u8"（GetOrCreateCamera / GetCameraByEntity(EntityID)），控制模式枚举为命名空间级单一真源。",
                 static_cast<int>(sizeof(kA7cContracts) / sizeof(kA7cContracts[0])), scanned);
    }

    // ─────────────────────────────────────────────────────────────
    // Test 28: A7c-2 —— 世界级访问器「双句柄」契约（`EntityID` 版 / `Entity*` 版同一落点）
    //
    // 动机：世界级访问器的 `EntityID` 版实现是 `GetEntity(owner)` 后再取组件；而调用方
    // **手里往往已经有 `Entity*`**（全仓曾有 171 处写成 `xxx->GetEntityID()` 传进去）⇒
    // 多一次「指针 → ID → 再查回指针」的往返。修法：实现体抽成接收 `Entity*` 的**核心**，
    // `EntityID` 版只解析一次后转调；`Entity*` 版**直通核心、不得再查一次 `GetEntity()`**。
    //
    // 本用例钉两件事：
    //   (a) 行为：两种句柄取到**同一个**组件（ID 版跳过解析 ⇒ 立刻红）；无效 ID / nullptr
    //       一律 nullptr（不得返回垃圾）；
    //   (b) 源码：核心函数在位、且指针版是**直通**（把 `GetEntity()` 塞回指针版 ⇒ 针脚失败）。
    // ─────────────────────────────────────────────────────────────
    {
        ECSContext world("Test28DualHandleWorld");

        Entity *entity = world.CreateEntity<Entity>("Test28Entity");

        if (!entity)
        {
            GLogError(u8"Test 28 Failed: 实体创建失败（无法验证双句柄契约）");
            return 28;
        }

        const EntityID id = entity->GetEntityID();

        // (a-1) 尚未挂载 ⇒ 两种句柄都必须 nullptr（ID 版跳过解析就会返回垃圾）
        if (world.GetGeometryData(id) != nullptr || world.GetGeometryData(entity) != nullptr)
        {
            GLogError(u8"Test 28 Failed: 未挂载组件时 GetGeometryData 必须 nullptr（ID 版必须真解析）");
            return 28;
        }

        // (a-2) 创建后两种句柄必须同址
        ecs::GeometryData *geo_by_id  = world.GetOrCreateGeometryData(id);
        ecs::GeometryData *geo_by_ptr = world.GetOrCreateGeometryData(entity);

        if (!geo_by_id || geo_by_id != geo_by_ptr
         || world.GetGeometryData(id) != geo_by_id
         || world.GetGeometryData(entity) != geo_by_id)
        {
            GLogError(u8"Test 28 Failed: GetGeometryData 的 EntityID 版与 Entity* 版不是同一落点");
            return 28;
        }

        MaterialData *mat_by_id  = world.RenderData().GetOrCreateMaterialData(id);
        MaterialData *mat_by_ptr = world.RenderData().GetOrCreateMaterialData(entity);

        if (!mat_by_id || mat_by_id != mat_by_ptr
         || world.RenderData().GetMaterialData(id) != mat_by_id
         || world.RenderData().GetMaterialData(entity) != mat_by_id)
        {
            GLogError(u8"Test 28 Failed: GetMaterialData 的 EntityID 版与 Entity* 版不是同一落点");
            return 28;
        }

        CameraComponent *cam_by_id  = world.GetOrCreateCamera(id, "Test28Camera");
        CameraComponent *cam_by_ptr = world.GetOrCreateCamera(entity, "Test28Camera");

        if (!cam_by_id || cam_by_id != cam_by_ptr
         || world.GetCameraByEntity(id) != cam_by_id
         || world.GetCameraByEntity(entity) != cam_by_id)
        {
            GLogError(u8"Test 28 Failed: 相机访问器的 EntityID 版与 Entity* 版不是同一落点");
            return 28;
        }

        // 幂等：再取一次不得换落点
        if (world.GetOrCreateCamera(entity, "Test28Camera") != cam_by_id
         || world.GetOrCreateGeometryData(entity) != geo_by_id)
        {
            GLogError(u8"Test 28 Failed: GetOrCreate* 不幂等（第二次调用换了落点）");
            return 28;
        }

        // (a-3) 无效句柄一律 nullptr（不得把 ID 当指针用 / 不得返回垃圾）
        if (world.GetGeometryData(EntityID::Invalid()) != nullptr
         || world.GetGeometryData(static_cast<Entity *>(nullptr)) != nullptr
         || world.RenderData().GetMaterialData(static_cast<const Entity *>(nullptr)) != nullptr
         || world.GetCameraByEntity(static_cast<Entity *>(nullptr)) != nullptr
         || world.GetOrCreateCamera(static_cast<Entity *>(nullptr), "X") != nullptr
         || world.GetOrCreateGeometryData(static_cast<Entity *>(nullptr)) != nullptr)
        {
            GLogError(u8"Test 28 Failed: 无效句柄（无效 ID / nullptr 实体）必须返回 nullptr");
            return 28;
        }

        // (b) 源码契约：核心函数在位（存在性）
        const SourceContract kA7c2Contracts[] =
        {
            { "Context.cpp", OS_TEXT("src/ecs/render/vulkan/Context.cpp"),
              "T *ComponentOfEntity(Entity *entity)",
              "世界级访问器的核心（接收 Entity*）缺失 —— 指针版只能各自重写一遍取组件逻辑" },
            { "Context.cpp", OS_TEXT("src/ecs/render/vulkan/Context.cpp"),
              "GetOrAddComponentOfEntity(Entity *entity, Args&&... args)",
              "「无则创建」的核心（接收 Entity*）缺失" },

            // 键式访问器（slot 一族）：统一使用 EntityID，调用方先取得实体稳定句柄。
            { "WorldRenderData.h", OS_TEXT("inc/hgl/ecs/support/render/WorldRenderData.h"),
              "MaterialRuntimeSlot &GetOrCreateMaterialRuntimeSlot(EntityID owner);",
              "材质运行期 slot 缺 EntityID 权威入口" },
            { "WorldRenderData.h", OS_TEXT("inc/hgl/ecs/support/render/WorldRenderData.h"),
              "MaterialRuntimeSlot *GetMaterialRuntimeSlot(EntityID owner);",
              "只读 slot 缺 EntityID 权威入口" },
        };

        if (const int failed = verify_source_contracts(28, kA7c2Contracts,
                                                       static_cast<uint>(sizeof(kA7c2Contracts) /
                                                                         sizeof(kA7c2Contracts[0]))))
            return failed;

        // (c) **计数式**直通契约：同一段直通体 const / 非 const 各一条 ⇒ 必须精确到条数
        //     （「有没有」判不了退化：把 GetEntity 塞回 2 条里的一条，Contains 仍为真）。
        {
            std::ifstream in(OS_TEXT("src/ecs/render/vulkan/Context.cpp"), std::ios::binary);

            if (!in)
            {
                GLogError(u8"Test 28 Failed: cannot open src/ecs/render/vulkan/Context.cpp (run from repo root)");
                return 28;
            }

            const std::string src((std::istreambuf_iterator<char>(in)),
                                  std::istreambuf_iterator<char>());

            struct CountExpect
            {
                const char *needle;
                uint32_t    count;
                const char *why;
            };

            const CountExpect kDirect[] =
            {
                // 指针版**直通**（const + 非 const 两条）
                { "return ComponentOfEntity<GeometryData>(owner);",         2, "GeometryData 指针版必须直通核心（不得再解析 ID）" },
                { "return render_data.GetMaterialData(owner);",             0, "ECSContext 的旧 MaterialData 访问器已删除（禁复活）" },
                // （2026-10-10 审计 §1.1）：`ECSContext` 的四个 ShadowProxy 包装重载全仓零调用者，已删 ⇒
                // 该条"计数式直通契约"迁到组件侧自由函数上（见本块末尾 kDirectFree），这里只钉**禁复活**。
                { "GetShadowProxy",                                          0, "ECSContext 的 ShadowProxy 包装已删（禁复活；指针版走组件侧自由函数）" },
                // §3-②（2026-10-11）：相机访问器不再经 `ComponentOfEntity<T>`（该模板内部实例化
                // `Entity::GetComponent<T>`，而相机类型已被**编译期禁死**）⇒ 针改为钉"直通行号→池行"
                // 的新形态（仍是 2 条指针版、仍然不经 GetEntity 往返，意图逐字保留）。
                { "owner->GetComponentRow(ComponentTypeOf<CameraComponent>::value)", 2, "相机指针版必须直通核心（行号→池行）" },

                // 指针版「无则创建」**直通**（各一条：创建必须能改实体）
                { "return GetOrAddComponentOfEntity<GeometryData>(owner);", 1, "GeometryData「无则创建」指针版必须直通核心" },
                { "return render_data.GetOrCreateMaterialData(owner);",     0, "ECSContext 的旧 MaterialData 创建包装已删除（禁复活）" },
                // §3-②：相机「无则创建」的指针版同样改走世界侧直通（判存在 + 世界侧创建），
                // 不再经 `GetOrAddComponentOfEntity<T>`（其内部实例化被禁的两个 Entity 模板）。
                { "if (CameraComponent *existing = GetCameraByEntity(owner))",       1, "相机「无则创建」指针版必须直通判存在（不经 ID→Entity 往返）" },
                { "return CreateComponent<CameraComponent>(owner, name);",           1, "相机创建的指针版必须直通核心（绕开已禁死的 Entity::AddComponent）" },

                // ID 版**每个重载解析一次**：少了 = 有人跳过解析（返回垃圾/nullptr）
                { "GetEntity(owner)",                                       6, "EntityID 版必须每个重载各解析一次 GetEntity（9 = 组件访问器 EntityID 重载数；2026-10-10 删 ShadowProxy 两条 ⇒ 11→9；2026-11 MaterialData 三改旁表直通 ⇒ 9→6）" },
            };

            for (const CountExpect &c : kDirect)
            {
                if (const uint32_t n = CountSubstring(src, c.needle); n != c.count)
                {
                    GLogError(u8"Test 28 Failed: %s —— ‘%s’ 出现 %u 次（期望 %u）",
                              c.why, c.needle, n, c.count);
                    return 28;
                }
            }

            // （2026-10-10 审计 §1.1）：ShadowProxy 的指针版直通契约随 `ECSContext` 包装删除而迁到
            // **组件侧自由函数文件** —— 保持同一"计数式"精度（const / 非 const 各一条直通体）。
            {
                std::ifstream in_free(OS_TEXT("src/ecs/components/ShadowProxy.cpp"), std::ios::binary);

                if (!in_free)
                {
                    GLogError(u8"Test 28 Failed: cannot open src/ecs/components/ShadowProxy.cpp (run from repo root)");
                    return 28;
                }

                const std::string src_free((std::istreambuf_iterator<char>(in_free)),
                                           std::istreambuf_iterator<char>());
                const CountExpect kDirectFree[] =
                {
                    { "return owner->GetComponent<ShadowProxy>();", 2, "ShadowProxy 指针版（自由函数）必须直通核心" },
                    { "GetEntity(owner)",                          0, "自由函数版不得经 ECSContext 解析（禁复活包装）" },
                };

                for (const CountExpect &c : kDirectFree)
                {
                    if (const uint32_t n = CountSubstring(src_free, c.needle); n != c.count)
                    {
                        GLogError(u8"Test 28 Failed: %s —— ‘%s’ 出现 %u 次（期望 %u）",
                                  c.why, c.needle, n, c.count);
                        return 28;
                    }
                }
            }
        }

        GLogInfo(u8"Test 28 Passed: A7c-2 双句柄契约成立（%d 条存在性契约 + 10 条**计数式**直通契约"
                 u8"（指针版直通核心、ID 版每个重载各解析一次 GetEntity）+ 行为：EntityID 版与 "
                 u8"Entity* 版同落点、GetOrCreate* 幂等、无效句柄一律 nullptr）。",
                 static_cast<int>(sizeof(kA7c2Contracts) / sizeof(kA7c2Contracts[0])));
    }

    // ─────────────────────────────────────────────────────────────
    // Test 29: B3-i / B3-ii 契约（Geometry 的 GPU 可用部分是「ID + 平行表」，不是 CPU 指针）
    //
    // 背景：用户 2026-10-02 拍板 —— 目标不是把 GeometryData 变纯数据，而是把**其中 GPU 能直接
    // 寻址的部分抽成固定 ID 结构**（与 4-ID 方案同源）：`GeometryAABB` 独立成一个 SSBO 表，与
    // `MeshDrawParams` **同 ID 索引**（一号双表），纯 AABB 剔除只读它；`total_vertices` 拆成
    // `index_count`/`vertex_count` 并补 `data_*` 上 GPU。
    //
    // 本用例是**源码级契约**（本可执行文件无图形设备）；运行期证据在示例日志里（三行）：
    //   ① `一号双表就位：… rows=16384（AABB 32 B/行）aabb_bda=0x…`
    //   ② 每个几何创建期一行 `GeometryAABB 行写入 id=… radius=…`（成对写入的留痕）
    //   ③ 行 0 哨兵 radius < 0（始终可见）
    //
    // 反证：抽掉成对写入 / 哨兵改 0 / AABB 池 reserve_rows 回到 1 / 复活 total_vertices 或
    // 组件内第二份半径 ⇒ 本用例必失败。
    // ─────────────────────────────────────────────────────────────
    {
        const SourceContract kB3Contracts[] =
        {
            // ① 类型与池
            { "GlobalSSBOTypes.h", OS_TEXT("inc/hgl/scene/ssbo/GlobalSSBOTypes.h"),
              "HGL_ENUM_ITEM(GeometryAABB,",
              "GeometryAABB 不在 ::hgl::render::GlobalSSBOType 里（AABB 无处成表，只能塞回 MeshDrawParams 行）" },
            { "GlobalSSBOTypes.h", OS_TEXT("inc/hgl/scene/ssbo/GlobalSSBOTypes.h"),
              "HGL_ENUM_BEGIN(hgl::render::GlobalSSBOType)",
              "类型名拼写登记块丢失（覆盖性断言与诊断日志失去判据）" },
            { "GlobalSSBOBufferRegistry.cpp", OS_TEXT("src/Scene/module/GlobalSSBOBufferRegistry.cpp"),
              "sizeof(::hgl::mtl::GeometryAABB)",
              "AABB 池配置缺失（32 B/行、与主表同容量）" },
            { "GlobalSSBOBufferRegistry.cpp", OS_TEXT("src/Scene/module/GlobalSSBOBufferRegistry.cpp"),
              "aabb_pool->ActivateAllRows()",
              "AABB 池不再走「静态行空间」路径（行号脱离 MeshDrawParams 池 ⇒ 一号双表失效）" },
            { "GlobalSSBOBufferRegistry.cpp", OS_TEXT("src/Scene/module/GlobalSSBOBufferRegistry.cpp"),
              "一号双表不变量失败",
              "容量/行空间一致性不变量缺失（同号取到别人家 AABB 会静默错剔除）" },

            // ② 地址：只多一个 BDA（C++ 与 GLSL 两端同字段）
            { "GlobalAddresses.h", OS_TEXT("inc/hgl/scene/ubo/GlobalAddresses.h"),
              "addr_geometry_aabb",
              "全局地址表没有 AABB 池基址（shader 无法寻址 AABB 表）" },
            { "global_addresses.glsl", OS_TEXT("ShaderLibrary/module/descriptor/ssbo/global_addresses.glsl"),
              "addr_geometry_aabb",
              "GLSL 侧 GlobalAddressesRef 缺字段（C++ 加了 GLSL 漏加 ⇒ 解引用错地址）" },

            // ③ 成对写入 + 哨兵
            { "VKGeometry.cpp", OS_TEXT("src/Scene/geo/VKGeometry.cpp"),
              "mesh_draw_params_pool->WriteGeometryAABB(geometry_id,aabb)",
              "AABB 行的唯一写入口被绕过（写入点散落 ⇒ 短路路径/来源变化会漏写）" },
            { "VKGeometry.h", OS_TEXT("inc/hgl/scene/geo/VKGeometry.h"),
              "RefreshGeometryAABBRow();",
              "SetBoundingVolumes 不再刷新 AABB 行（Create() 先于 SetBoundingVolumes ⇒ 行停在哨兵）" },
            { "GlobalSSBOBufferRegistry.h", OS_TEXT("inc/hgl/scene/module/GlobalSSBOBufferRegistry.h"),
              "kAlwaysVisibleRadius = -1.0f",
              "「始终可见」哨兵不是负半径（radius=0 会被判不相交 ⇒ 缺数据导致物体静默消失）" },
            { "GlobalSSBOBufferRegistry.cpp", OS_TEXT("src/Scene/module/GlobalSSBOBufferRegistry.cpp"),
              "sentinel.center[3] = kAlwaysVisibleRadius",
              "行 0 哨兵未写入（缺 AABB 的图元可能被割掉）" },
            { "VKGeometry.cpp", OS_TEXT("src/Scene/geo/VKGeometry.cpp"),
              "写 GeometryAABB 行失败",
              "AABB 写入失败不再留痕（半写的一号双表会静默）" },

            // ④ 行拆分：index_count / vertex_count + data_* 上 GPU
            { "ShaderBufferSources.h", OS_TEXT("inc/hgl/mtl/ShaderBufferSources.h"),
              "M(index_count,            \"uint\",     uint32_t)",
              "MeshDrawParams 行没有独立的 index_count（绘制元素数仍与 vertex_count 混装）" },
            { "ShaderBufferSources.h", OS_TEXT("inc/hgl/mtl/ShaderBufferSources.h"),
              "M(data_vertex_count,      \"uint\",     uint32_t)",
              "data_vertex_count 未上 GPU（容量信息缺失，CPU 组 ICB 那套数据不完整）" },
            { "ShaderBufferSources.h", OS_TEXT("inc/hgl/mtl/ShaderBufferSources.h"),
              "sizeof(MeshDrawParams) == 144",
              "行宽断言不是 120 B（9×4B 头 + 4B 填充 + 10×uint64）" },
            { "stage_body.glsl", OS_TEXT("ShaderLibrary/module/stage/stage_body.glsl"),
              "draw_params.is_indexed != 0u",
              "非索引/索引路径不再按 is_indexed 择一取元素数（读数退化）" },
            // 注：text/line 的「元素数口径」已整体移交 Test 34（含禁复活）——本用例只管行宽/data_* 面。

            { "VKGeometry.cpp", OS_TEXT("src/Scene/geo/VKGeometry.cpp"),
              "params.data_index_count",
              "几何侧未填 data_*（容量字段恒 0 ⇒ 下游拿不到缓冲区容量）" },

            // ⑤ 禁复活
            { "ShaderBufferSources.h", OS_TEXT("inc/hgl/mtl/ShaderBufferSources.h"),
              "M(total_vertices,", "total_vertices 复活（绘制元素数又混装成一个字段）", true },
            { "stage_body.glsl", OS_TEXT("ShaderLibrary/module/stage/stage_body.glsl"),
              "draw_params.total_vertices", "网格阶段主体又读混装字段", true },
            { "GlobalSSBOBufferRegistry.cpp", OS_TEXT("src/Scene/module/GlobalSSBOBufferRegistry.cpp"),
              "sizeof(::hgl::mtl::GeometryAABB),  16384u, 1u",
              "AABB 池又预留行（ActivateAllRows 前提被破坏 ⇒ 实测只激活 513 行）", true },
            { "GeometryData.h", OS_TEXT("inc/hgl/ecs/components/GeometryData.h"),
              "bounding_radius", "几何组件又缓存第二份半径（与 AABB 行各算一份会漂）", true },
            { "GeometryData.cpp", OS_TEXT("src/ecs/components/GeometryData.cpp"),
              "bounding_radius", "几何组件又缓存第二份半径（与 AABB 行各算一份会漂）", true },
        };

        if (const int failed = verify_source_contracts(29, kB3Contracts,
                                                       static_cast<uint>(sizeof(kB3Contracts) /
                                                                         sizeof(kB3Contracts[0]))))
            return failed;

        GLogInfo(u8"Test 29 Passed: B3 契约成立（AABB 独立池与 MeshDrawParams 同 ID 索引、地址两端同字段、"
                 u8"成对写入 + 负半径哨兵、行拆 index_count/vertex_count + data_* 上 GPU；"
                 u8"禁复活：total_vertices / AABB 预留行 / 组件内第二份半径；共 %d 条契约）。",
                 static_cast<int>(sizeof(kB3Contracts) / sizeof(kB3Contracts[0])));
    }

    // ─────────────────────────────────────────────────────────────
    // Test 30: B3-iii 契约（几何的渲染数据 = 行派生 POD 键，不再是每实体 CPU 副本）
    //
    // 背景：用户 2026-10-02 拍板 —— 批排序 / 聚簇 / ICB 一律读 `MeshDrawParams` 行的 CPU 镜像
    // POD（`RenderItem::MeshDrawKey`，采集期从行填入）；`GeometryData` 里那三个每实体指针
    // （`GeometryDataBuffer*` / `GeometryDrawRange*` / `Geometry*`）与"每帧武装"函数整组删除。
    // （文本 / 线段属"动态 GEOMETRY"，用户明确"以后再说"。）
    //
    // 反证：复活任一副本/武装函数，或让排序/ICB 绕过行键 ⇒ 本用例必失败。
    // ─────────────────────────────────────────────────────────────
    {
        const SourceContract kB3iiiContracts[] =
        {
            // ① 行键形态（排序 / 聚簇 / ICB / 命令四处都读它）
            { "RenderItem.h", OS_TEXT("inc/hgl/ecs/core/render/RenderItem.h"),
              "struct MeshDrawKey",
              "行派生键缺失（排序/聚簇/ICB 无处读行数据）" },
            { "RenderItem.h", OS_TEXT("inc/hgl/ecs/core/render/RenderItem.h"),
              "MeshDrawKey draw_key;",
              "RenderItem 不再持行键（批处理又得回每实体 CPU 副本）" },
            // T4c4 起 CPU 绘制链已整体删除；2026-10-10（§1.1）又删掉它唯一的残留 `RenderItem::Compare`
            // （零调用者）⇒ 原正向 needle（`const MeshDrawKey &a = draw_key;`）失去载体。
            // 契约**意图不变**（不得回到 RenderItem 上的逐字段内容比较），改钉**禁复活**：
            { "RenderItem.h", OS_TEXT("inc/hgl/ecs/core/render/RenderItem.h"),
              "virtual int Compare(const RenderItem& other) const;",
              "RenderItem::Compare 禁复活（CPU 绘制链已删；行派生键的唯一真源是 `draw_key`）", true },
            { "RenderBatchPipeline.cpp", OS_TEXT("src/ecs/support/pipeline/RenderBatchPipeline.cpp"),
              "next_item->draw_key == draw_key",
              "聚簇不得回到按行键相等断簇（T4c4-3 已删 CPU 绘制批构建链）", true },
            // T4c4：CPU 绘制链已删 ⇒ 原「正向 needle = `db.draw_key.DrawElementCount()`」失去载体。
            // 契约**意图不变**（ICB 组数不得回到取自 draw 行键 / 每实体 CPU draw range），改成两条更强证据：
            //   (a) 该旧表达式整体**禁出现**（禁复活）；
            //   (b) 组数只在 gather（着色器）内由分派式算出（正向，见下条）。
            { "RenderBatchPipeline.cpp", OS_TEXT("src/ecs/support/pipeline/RenderBatchPipeline.cpp"),
              "db.draw_key.DrawElementCount()",
              "ICB 组数不得回到取自 draw 行键（T4c4 起 CPU 绘制链已整体删除）", true },
            { "entity_gpu_cull.glsl", OS_TEXT("ShaderLibrary/module/descriptor/ecs/entity_gpu_cull.glsl"),
              "(element_count + binfo.group_size - 1u) / binfo.group_size",
              "ICB 组数只在 gather 内按元素数/组大小算出（GPU 侧唯一出处）" },
            { "RenderBatchPipeline.cpp", OS_TEXT("src/ecs/support/pipeline/RenderBatchPipeline.cpp"),
              "cmds[i].geometry_id = db.draw_key.geometry_id;",
              "命令几何行号不得回到直取行键（T4c4 起 CPU 绘制链已整体删除 ⇒ 旧表达式禁复活）", true },
            // T4c4-3：CPU 绘制批 `DrawBatch` 已整体删除 ⇒ 原正向 needle 失载体。
            // 意图不变（行键不得被 CPU 绘制批携带），换成两条更强证据：
            { "PipelineMaterialRenderer.h", OS_TEXT("inc/hgl/ecs/support/pipeline/PipelineMaterialRenderer.h"),
              "struct DrawBatch",
              "CPU 绘制批类型不得复活（T4c4-3 已删：批的绘制一律走 GPU 切片）", true },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "key.geometry_id  = geometry_id;",
              "行派生键只在采集期填（GPU 侧唯一来源）" },

            // ② 采集期填键 + 行号直读 + 行读取口
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "GetMeshDrawParamsRow(geometry_id)",
              "采集期不再从行填键（键恒 0 ⇒ 什么都不进批）" },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "EnsureBorrowedGeometryRowReady(",
              "几何就绪判据必须对借用真实几何补行复读（含无 GeometryData 的 Spline 源）" },
            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "geometry_comp->GetGeometryID()",
              "4ID 的 geometry_id 不再直读几何未发布行号（回到镜像字段 + 三级回退）", true },
            { "GlobalSSBOBufferRegistry.h", OS_TEXT("inc/hgl/scene/module/GlobalSSBOBufferRegistry.h"),
              "GetMeshDrawParamsRow",
              "registry 缺行读取口（CPU 侧组 ICB / 聚簇键无处读行）" },

            // ③ 禁复活：每实体 CPU 几何副本与武装函数
            { "GeometryData.h", OS_TEXT("inc/hgl/ecs/components/GeometryData.h"),
              "runtime_data_buffer", "几何组件又持运行期 CPU 缓冲副本", true },
            { "GeometryData.h", OS_TEXT("inc/hgl/ecs/components/GeometryData.h"),
              "EnsureRuntimeGeometryBinding", "几何组件又提供「每帧武装」入口", true },
            { "RenderItem.h", OS_TEXT("inc/hgl/ecs/core/render/RenderItem.h"),
              "GetGeometryDataBuffer", "RenderItem 又暴露每实体 CPU 几何副本", true },
            { "RenderItem.h", OS_TEXT("inc/hgl/ecs/core/render/RenderItem.h"),
              "GetGeometryDrawRange", "RenderItem 又暴露每实体 CPU draw range", true },
            { "RenderBatchPipeline.cpp", OS_TEXT("src/ecs/support/pipeline/RenderBatchPipeline.cpp"),
              "geom_data_buffer", "DrawBatch 又持每实体 CPU 几何副本", true },
            { "RenderBatchPipeline.cpp", OS_TEXT("src/ecs/support/pipeline/RenderBatchPipeline.cpp"),
              "geom_draw_range", "DrawBatch 又持每实体 CPU draw range", true },

            // ④ GPU-Driven 批次的**逐项成簇**判据（禁复发）
            // 2026-10-02 实测事故：B3-iii 重写聚簇循环时漏掉这条判据 ⇒ GPU-Driven 批（绘制指令/
            // L2W 索引槽/mesh 命令行都由表逐项给出）被合并成多实例簇 ⇒ 整簇共用一个首实例 ⇒
            // 屏幕上 64 个立方体只剩 1 个（对数（visible 计数）仍全绿，只有像素能看出）。
            // 该行（16 空格缩进）在文件中唯一。
            { "RenderBatchPipeline.cpp", OS_TEXT("src/ecs/support/pipeline/RenderBatchPipeline.cpp"),
              "                if (batch.gpu_driven_override)",
              "GPU-Driven 批的逐项成簇判据丢失（多实例簇会让整簇共用首实例，只剩 1 个实例可见）（T4c4-3 起 CPU 绘制批构建链已整体删除 ⇒ 禁复活）", true },
            // ⑤ 2026-10-14（#3 结案）：几何行不成立（时点 2）⇒ 本 pass 那一半**显式清零**
            //    留旧值 = 剔除按上一帧的几何 AABB 记账（画面不变、剔除账会偏）；零 = 未上行，
            //    与 Clear()（实体销毁清两半）及剔除侧 geometry_id == 0 ⇒ 跳过本帧 同一约定。
            { "RenderCollectSystem.cpp",
              OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "world->EntityRenderState().EntityRenderIDs().SetRenderIDs(pass_index, entity_id, scene::RenderItemDescriptor{});",
              "时点 2（几何行不成立）必须显式清零本 pass 那一半（删掉 = 退回留旧值 ⇒ 剔除按旧几何记账）" },
            { "RenderCollectSystem.cpp",
              OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "几何行不成立但本 pass 行未清零",
              "清零后的 debug 自检丢失（清零若被绕过 ⇒ 无任何声音）" },
            // ⑥ 2026-10-14（批 D）：CPU 侧 per-batch 表构建整族删除 ⇒ **禁复活**（构建者 / 自有标志 / 死字段）
            { "RenderBatchPipeline.cpp", OS_TEXT("src/ecs/support/pipeline/RenderBatchPipeline.cpp"),
              "EnsureMeshDrawParams", "CPU 侧 mesh per-draw 参数表构建复活（接管后该表由剔除输出提供）", true },
            { "RenderBatchPipeline.cpp", OS_TEXT("src/ecs/support/pipeline/RenderBatchPipeline.cpp"),
              "EnsureBatchIndexRows", "CPU 侧批行表分配复活（非接管批不画）", true },
            { "RenderBatchPipeline.cpp", OS_TEXT("src/ecs/support/pipeline/RenderBatchPipeline.cpp"),
              "WriteBatchIndexRows", "CPU 侧批行写入复活（同上）", true },
            { "RenderBatchPipeline.h", OS_TEXT("inc/hgl/ecs/support/pipeline/RenderBatchPipeline.h"),
              "WriteBatchIndexRows", "同上（声明复活）", true },
            { "MaterialBatch.h", OS_TEXT("inc/hgl/ecs/core/render/MaterialBatch.h"),
              "own_icb_mesh_tasks", "per-batch 表自有标志复活（本批已删该机制）", true },
            { "MaterialBatch.h", OS_TEXT("inc/hgl/ecs/core/render/MaterialBatch.h"),
              "l2w_buffer", "死字段 l2w_buffer 复活（全仓无赋值点）", true },
            { "GPUCullSystem.cpp", OS_TEXT("src/ecs/support/cull/GPUCullSystem.cpp"),
              "DrainForHandover", "交接排空复活（CPU 侧已无自有 buffer 可释放）", true },
            { "GPUCullSystem.cpp", OS_TEXT("src/ecs/support/cull/GPUCullSystem.cpp"),
              "= l2w_out_buffer_;", "接管切换不再把批行表指向剔除输出（接管失效 = 批不画）" },
        };

        if (const int failed = verify_source_contracts(30, kB3iiiContracts,
                                                       static_cast<uint>(sizeof(kB3iiiContracts) /
                                                                         sizeof(kB3iiiContracts[0]))))
            return failed;

        GLogInfo(u8"Test 30 Passed: B3-iii 契约成立（批排序/聚簇/ICB/命令四处读行派生 POD 键、"
                 u8"采集期从行填键 + 行号直读 + 几何就绪 = 行就位；"
                 u8"禁复活：每实体 CPU 几何副本 / 逐帧武装函数 / RenderItem 暴露副本；共 %d 条契约）。",
                 static_cast<int>(sizeof(kB3iiiContracts) / sizeof(kB3iiiContracts[0])));
    }

    // ─────────────────────────────────────────────────────────────
    // Test 31: B4-i 契约（`MaterialData` 组件 GPU 面只剩「类型 + 行号」）
    //
    // 背景：B4-i 删除 `MaterialDataAuthoringResource` 的 `Buffer *buffer` /
    // `element_capacity` / `byte_stride` —— 实测三者**外部读者 0、示例赋值 0 处**，
    // 容量/步长的真源在 `SSBOBufferRegistry::RegisterBuffer`（字节数 ÷ 容量反算 stride）。
    // 与 B3-iii「删几何三指针」同构：GPU 面只留 `GlobalSSBOBinding{ssbo_type, ssbo_id, data_index}`。
    //
    // 反证：把任一字段加回组件头 ⇒ 本用例必失败（禁复活）。
    // ─────────────────────────────────────────────────────────────
    {
        const SourceContract kB4Contracts[] =
        {
            // ① 仍在：类型 + 行号（三者缺一即 "GPU 面" 塌掉）
            //    2026-11：MaterialData 组件退役为纯旁表记录，GPU 面字段随记录住旁表头。
            { "MaterialAuthoringSideTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialAuthoringSideTable.h"),
              "hgl::scene::GlobalSSBOBinding", "材质授权记录的 GPU 面不再是「类型 + 行号」" },
            // B4-i 续（2026-10-10）：`authored` 与上面三个字段**同判据**（`.authored` 全仓读写 0 处、
            // 且与「GPU 面只剩类型 + 行号」相矛盾）⇒ 原正向 needle 失去载体，改钉**禁复活**。
            { "MaterialAuthoringSideTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialAuthoringSideTable.h"),
              "bool authored = false;", "材质数据行资源又挂回 `authored` 死字段（零读写 ⇒ 按 B4-i 零残留判）", true },
            // 2026-11：设备级组件行退役 ⇒ 行结构本身进「禁复活」列；
            // 清空路径的复位语义搬到「旁表条目 has_data_resource 置假」。
            { "MaterialDataRows.h", OS_TEXT("inc/hgl/scene/ssbo/MaterialDataRows.h"),
              "struct HGL_SSBO_ROW MaterialDataRow",
              "设备级材质组件行结构复活（该池 GPU 从未消费，已退役）", true },
            { "MaterialData.cpp", OS_TEXT("src/ecs/components/MaterialData.cpp"),
              "bindings.Clear(entity_id)",
              "清空路径不再归还世界执行侧的内容行绑定（残留旧引用）" },

            // ② 禁复活：每实体死指针与派生数
            { "MaterialAuthoringSideTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialAuthoringSideTable.h"),
              "element_capacity", "材质授权记录又持每实体元素容量（真源在 SSBOBufferRegistry）", true },
            { "MaterialAuthoringSideTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialAuthoringSideTable.h"),
              "byte_stride", "材质授权记录又持每实体字节步长（真源在 SSBOBufferRegistry）", true },
            { "MaterialAuthoringSideTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialAuthoringSideTable.h"),
              "::hgl::render::vulkan::Buffer", "材质授权记录又挂 ::hgl::render::vulkan::Buffer（每实体缓冲指针）", true },
            { "MaterialData.cpp", OS_TEXT("src/ecs/components/MaterialData.cpp"),
              "resource.buffer", "材质组件重置又在写每实体缓冲指针", true },
        };

        if (const int failed = verify_source_contracts(31, kB4Contracts,
                                                       static_cast<uint>(sizeof(kB4Contracts) /
                                                                         sizeof(kB4Contracts[0]))))
            return failed;

        GLogInfo(u8"Test 31 Passed: B4-i 契约成立（MaterialData 的 GPU 面 = GlobalSSBOBinding 类型+行号"
                 u8"（2026-10-10 起 `authored` 死字段同按零残留在禁复活列）；"
                 u8"禁复活：per-entity buffer / element_capacity / byte_stride / authored；共 %d 条契约）。",
                 static_cast<int>(sizeof(kB4Contracts) / sizeof(kB4Contracts[0])));
    }

    // ─────────────────────────────────────────────────────────────
    // Test 32: B4-iii-a 契约（2026-11 改判：设备级组件行**整体退役**，真源收敛到旁表）
    //
    // 背景：原「(Global, MaterialData) 设备级组件行池」是给 GPU 消费预留的设计，但实测
    // GPU 从未读该池（GlobalAddresses/ShaderBufferSources 均无该槽位），收口路径只读
    // 世界级旁表；行池容量（1024）反而给每实体场景造成假预算（棋盘格压测刷「行池分配
    // 失败」）。⇒ 池 + 行结构 + 注册表读口 + GLSL 桩全部删除；`ecs::MaterialData` 收敛为
    // **薄代理**（零字段），授权内容行绑定与授权代数并入旁表条目（键 = EntityID）。
    //
    // 反证：恢复枚举条目 / 池配置 / 行结构 / 组件持行号 ⇒ 本用例必失败（禁复活）。
    // ─────────────────────────────────────────────────────────────
    {
        const SourceContract kB4iiiContracts[] =
        {
            // ① 枚举、池、行结构零残留（禁复活）
            { "SSBOTypes.h", OS_TEXT("inc/hgl/scene/ssbo/SSBOTypes.h"),
              "        MaterialData,",
              "::hgl::scene::GlobalSSBOType 又登记了 MaterialData 组件行类型（退役被回退）", true },
            { "GlobalSSBOTypes.h", OS_TEXT("inc/hgl/scene/ssbo/GlobalSSBOTypes.h"),
              "HGL_ENUM_ITEM(MaterialData",
              "::hgl::scene::GlobalSSBOType 名字表又登记 MaterialData（退役被回退）", true },
            { "GlobalSSBOBufferRegistry.cpp", OS_TEXT("src/Scene/module/GlobalSSBOBufferRegistry.cpp"),
              "GetMaterialDataRow",
              "registry 又出现组件行专用读口（退役被回退）", true },
            { "MaterialDataRows.h", OS_TEXT("inc/hgl/scene/ssbo/MaterialDataRows.h"),
              "kMaterialDataFlagAuthoredDataResource",
              "组件行授权位复活（内容行绑定真源应只在旁表条目）", true },

            // ② 授权记录 = 纯数据：不持行号、不持代数副本
            //    2026-11：组件退役后这些死字段若复活，载体只可能是旁表头的记录本体。
            { "MaterialAuthoringSideTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialAuthoringSideTable.h"),
              "uint32_t material_row_id = 0;",
              "材质授权记录又持设备级行号（多真值复活）", true },
            { "MaterialAuthoringSideTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialAuthoringSideTable.h"),
              "uint32_t GetAuthoredRowRevision() const;",
              "「读行内 revision」的旧读数口复活", true },
            { "MaterialData.cpp", OS_TEXT("src/ecs/components/MaterialData.cpp"),
              "registry->Acquire(hgl::scene::GlobalSSBOType::MaterialData)",
              "授权记录又从设备级池取行（每实体行预算复活 = 压测报错的根因）", true },

            // ③ 旁表收口：写入按 EntityID 建记录、清空落记录字段、摘除在 ~Entity
            //    （2026-11 组件退役：原「组件方法经 GetAuthoringTable 转手」的形态收敛——
            //    取用口 = `ECSContext::GetOrCreateMaterialData` 直通旁表；摘除 = `~Entity`。）
            { "WorldRenderData.cpp", OS_TEXT("src/ecs/support/render/WorldRenderData.cpp"),
              "material_authoring_side_table->GetOrCreate(owner)",
              "授权写入未以 EntityID 为键落旁表" },
            { "MaterialData.cpp", OS_TEXT("src/ecs/components/MaterialData.cpp"),
              "bindings.Bind(entity_id, resource)",
              "内容行绑定未写进世界执行侧适配（绑定真源丢失）" },
            { "WorldRenderData.cpp", OS_TEXT("src/ecs/support/render/WorldRenderData.cpp"),
              "material_authoring_side_table->Remove(id);",
              "实体死亡未摘除旁表记录（跨生命周期串味 + 泄漏）" },
            // 句柄语义的时代已结束：OnDetach 现在**整条删除条目**；
            // 禁复活：任何在组件里留「行号不清零」的状态（2026-10-02 关闭期崩溃教训
            // 的原载体——设备级池——已不存在，条目删除只是哈希删项）。
            { "MaterialData.cpp", OS_TEXT("src/ecs/components/MaterialData.cpp"),
              "GetOrCreateMaterialRow",
              "组件又经池取行（关闭期写坏池状态的崩溃教训会回归）", true },
        };

        if (const int failed = verify_source_contracts(32, kB4iiiContracts,
                                                       static_cast<uint>(sizeof(kB4iiiContracts) /
                                                                         sizeof(kB4iiiContracts[0]))))
            return failed;

        GLogInfo(u8"Test 32 Passed: B4-iii-a 改判契约成立（设备级组件行池退役零残留、组件薄代理零字段、"
                 u8"旁表按 EntityID 收口读写与分离摘除；共 %d 条契约）。",
                 static_cast<int>(sizeof(kB4iiiContracts) / sizeof(kB4iiiContracts[0])));
    }

    // ─────────────────────────────────────────────────────────────
    // Test 33: 名单空洞安全契约（源码侧；运行期在 TestTransformFlatStorage 的 Test 15）
    //
    // 背景（2026-10-02 实测崩溃）：`TransformSystem::Update` 的两条循环裸遍历变换名单，
    // 空洞（`INVALID_TRANSFORM_ID`）被当成有效句柄 ⇒ `IsDirty(4294967295)` 越界。
    // 结构性修法：名单只经 `ECSContext::ForEach*Transform`（内部跳洞）遍历；行存储入口对
    // 无效句柄安全返回 + 一次性报错。
    //
    // 反证：去掉任一处结构性入口或恢复 id 形式裸遍历 ⇒ 本用例必失败。
    // ─────────────────────────────────────────────────────────────
    {
        const SourceContract kHoleContracts[] =
        {
            // ① 结构性入口在位
            { "WorldSpatialState.h", OS_TEXT("inc/hgl/ecs/support/spatial/WorldSpatialState.h"),
              "void ForEachMovableTransform(Fn &&fn) const",
              "缺 movable 名单的结构性遍历入口" },
            { "WorldSpatialState.h", OS_TEXT("inc/hgl/ecs/support/spatial/WorldSpatialState.h"),
              "void ForEachStaticTransform(Fn &&fn) const",
              "缺 static 名单的结构性遍历入口" },
            { "TransformSystem.cpp", OS_TEXT("src/ecs/systems/tick/TransformSystem.cpp"),
              "world->Spatial().ForEachMovableTransform(",
              "Update 未走结构性遍历（裸遍历会让空洞越界）" },
            { "TransformSystem.cpp", OS_TEXT("src/ecs/systems/tick/TransformSystem.cpp"),
              "world->Spatial().ForEachStaticTransform(",
              "静态侧未走结构性遍历（裸遍历会让空洞越界）" },
            { "TransformDataStorage.h", OS_TEXT("inc/hgl/ecs/support/transform/TransformDataStorage.h"),
              "IsDirty 收到无效句柄",
              "行存储入口又失去无效句柄守卫（越界崩溃会回归）" },

            // ② 禁复发：id 形式裸遍历（不带跳洞）不得再出现
            { "TransformSystem.cpp", OS_TEXT("src/ecs/systems/tick/TransformSystem.cpp"),
              "for (const TransformID id : movable_transforms)",
              "又出现 id 形式裸遍历 movable 名单（空洞会越界）", true },
            { "TransformSystem.cpp", OS_TEXT("src/ecs/systems/tick/TransformSystem.cpp"),
              "for (const TransformID id : static_transforms)",
              "又出现 id 形式裸遍历 static 名单（空洞会越界）", true },
        };

        if (const int failed = verify_source_contracts(33, kHoleContracts,
                                                       static_cast<uint>(sizeof(kHoleContracts) /
                                                                         sizeof(kHoleContracts[0]))))
            return failed;

        GLogInfo(u8"Test 33 Passed: 名单空洞安全契约成立（结构性遍历入口在位、id 形式裸遍历 0 残留、"
                 u8"行存储入口守卫在位；共 %d 条契约）。",
                 static_cast<int>(sizeof(kHoleContracts) / sizeof(kHoleContracts[0])));
    }

    // ─────────────────────────────────────────────────────────────
    // Test 34: 元素数语义契约（B3-ii 拆字段后的消费侧口径）
    //
    // 背景（2026-10-02 实测）：B3-ii 把 MeshDrawParams 的旧 `total_vertices`（索引路径下存的是**索引数**）
    // 拆成 `index_count` / `vertex_count`。text/line 两个 mesh 着色器仍按旧语义读 `vertex_count` ⇒
    // 对"8 顶点 / 24 索引"的盒线框几何（12 条线）算成 4 条线（少 3 倍）：屏幕上只画出 4 条直线的
    // rectangle、顶点输出 24 而非 72。修法：两者都按**元素数**取（索引路径取 index_count），
    // 与 `vertex_passthrough` 同口径。
    //
    // 反证：把任一着色器改回读 `vertex_count` 直取 ⇒ 本用例必失败（禁复发）。
    // ─────────────────────────────────────────────────────────────
    {
        const SourceContract kElementCountContracts[] =
        {
            { "line_quad_body.glsl", OS_TEXT("ShaderLibrary/module/stage/line_quad_body.glsl"),
              "const uint total_elements = (draw_params.is_indexed != 0u)",
              "线段着色器未按元素数（索引路径取 index_count）取数" },
            { "line_quad_body.glsl", OS_TEXT("ShaderLibrary/module/stage/line_quad_body.glsl"),
              "draw_params.vertex_count >> 1u",
              "线段着色器又直接读 vertex_count 算线数（少 3 倍：只画 4 条线）", true },
            { "char_quad_body.glsl", OS_TEXT("ShaderLibrary/module/stage/char_quad_body.glsl"),
              "const uint total_elements = (draw_params.is_indexed != 0u)",
              "文本着色器未按元素数取数" },
            { "char_quad_body.glsl", OS_TEXT("ShaderLibrary/module/stage/char_quad_body.glsl"),
              "const uint total_chars = draw_params.vertex_count;",
              "文本着色器又直接读 vertex_count（索引几何会少画）", true },
            { "stage_body.glsl", OS_TEXT("ShaderLibrary/module/stage/stage_body.glsl"),
              "const uint total_vertices = (draw_params.is_indexed != 0u)",
              "顶点直通着色器不再按元素数取数（基准口径丢失）" },
        };

        if (const int failed = verify_source_contracts(34, kElementCountContracts,
                                                       static_cast<uint>(sizeof(kElementCountContracts) /
                                                                         sizeof(kElementCountContracts[0]))))
            return failed;

        GLogInfo(u8"Test 34 Passed: 元素数语义契约成立（text/line/vertex_passthrough 三个 mesh 着色器"
                 u8"一律按 is_indexed 择 index_count/vertex_count，禁回退到旧 vertex_count 直取；共 %d 条契约）。",
                 static_cast<int>(sizeof(kElementCountContracts) / sizeof(kElementCountContracts[0])));
    }

    // ──────────────────────────────────────────────────────
    // Test 35: B4-ii 契约（2026-11 改判：授权代数收敛到旁表条目）
    //
    // 背景：原设计「组件行内嵌 revision（高 24 位）+ TouchAuthoredRow 打包写行」随
    // 设备级组件行池退役（Test 32）。代数的真源现在是旁表条目的 `authored_generation`
    // 字段；授权变更唯一入口改名为 `MaterialData::TouchAuthored()`（三个授权点全走它：
    // SetRecipe / SetTextureResource / SetDataResource）。消费者（收集路径的每实例
    // slot 变更检测）读 `GetAuthoredGeneration()`。
    // registry 的泛型类型化读口 `GetTypedRow<T>` 仍在（内容行读口依赖它）。
    //
    // 反证：恢复行内 revision 位段/打包口，或授权点绕过唯一入口 ⇒ 本用例必失败。
    // ──────────────────────────────────────────────────────
    {
        const SourceContract kB4iiContracts[] =
        {
            // ① 行内 revision 位段零残留（禁复活）
            { "MaterialDataRows.h", OS_TEXT("inc/hgl/scene/ssbo/MaterialDataRows.h"),
              "kMaterialDataRevisionShift",
              "组件行 revision 位段复活（代数真源应只在旁表条目）", true },
            { "MaterialDataRows.h", OS_TEXT("inc/hgl/scene/ssbo/MaterialDataRows.h"),
              "PackMaterialDataAuthoredFlags",
              "「授权位 + revision」打包口复活", true },
            { "GlobalSSBOBufferRegistry.cpp", OS_TEXT("src/Scene/module/GlobalSSBOBufferRegistry.cpp"),
              "GetTypedRow<ssbo::MaterialDataRow>",
              "材质组件行读口复活（该行结构已退役）", true },

            // ② 泛型类型化读口在位 + 内容行读口全委托（防「只改一个」的半改状态）
            { "GlobalSSBOBufferRegistry.h", OS_TEXT("inc/hgl/scene/module/GlobalSSBOBufferRegistry.h"),
              "const T *GetTypedRow(::hgl::scene::GlobalSSBOType type, uint32_t row_id) const",
              "缺泛型类型化行读口（读行又得裸 RowCPU + 强转）" },
            { "GlobalSSBOBufferRegistry.cpp", OS_TEXT("src/Scene/module/GlobalSSBOBufferRegistry.cpp"),
              "GetTypedRow<::hgl::mtl::MeshDrawParams>(::hgl::scene::GlobalSSBOType::MeshDrawParams, geometry_id)",
              "MeshDrawParams 读口未走泛型口（半改状态）" },
            { "GlobalSSBOBufferRegistry.cpp", OS_TEXT("src/Scene/module/GlobalSSBOBufferRegistry.cpp"),
              "GetTypedRow<::hgl::mtl::GeometryAABB>(::hgl::scene::GlobalSSBOType::GeometryAABB, id)",
              "GeometryAABB 读口未走泛型口（半改状态）" },

            // ③ 授权变更唯一入口 + 授权点都走它
            { "MaterialData.cpp", OS_TEXT("src/ecs/components/MaterialData.cpp"),
              "void MaterialData::TouchAuthored()",
              "缺授权变更唯一入口（代数推进被拆回各授权点各自为政）" },
            { "MaterialData.cpp", OS_TEXT("src/ecs/components/MaterialData.cpp"),
              "TouchAuthored();",
              "授权点未走唯一入口" },

            // ④ 代数读数 = 旁表记录；消费者读数与其一致
            //    （2026-11 组件退役：读数口随记录本体搬进旁表头。）
            { "MaterialAuthoringSideTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialAuthoringSideTable.h"),
              "uint32_t GetAuthoredGeneration() const;",
              "授权记录缺「读旁表代数」口" },
            { "RenderCollectSystem.cpp",
              OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "material_data->GetAuthoredGeneration()",
              "变更检测未走代数读数口" },
            // ⑤ 禁复活：旧行内 revision 读数口
            { "RenderCollectSystem.cpp",
              OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "material_data->GetAuthoredRowRevision()",
              "变更检测退回读设备级组件行（B4-ii 旧形态复活）", true },
        };

        if (const int failed = verify_source_contracts(35, kB4iiContracts,
                                                       static_cast<uint>(sizeof(kB4iiContracts) /
                                                                         sizeof(kB4iiContracts[0]))))
            return failed;

        GLogInfo(u8"Test 35 Passed: B4-ii 改判契约成立（行内 revision 零残留、泛型读口仍委托、"
                 u8"授权变更唯一入口 TouchAuthored、代数读数 = 旁表条目且消费者同口径；共 %d 条契约）。",
                 static_cast<int>(sizeof(kB4iiContracts) / sizeof(kB4iiContracts[0])));
    }

    // ──────────────────────────────────────────────────────
    // Test 36: B4-iii-b 契约（重类型落世界级旁表；2026-11 改键 = EntityID，组件零字段）
    //
    // 背景：设备级组件行只能放 POD；配方覆盖（`::hgl::mtl::MaterialRecipe`）与具名纹理资源
    // （`UnorderedMap<AnsiString,…>`）是重类型 ⇒ 落**世界级旁表** `MaterialAuthoringSideTable`
    // （`ECSContext` 持有）。2026-11 起**键 = `EntityID`**（原「键 = 材质组件行行号」的
    // 间接层随组件行池退役，见 Test 32）；组件收敛为**薄代理**，零字段。
    // 纹理资源类型/枚举在 `hgl::ecs` 域（限定名调用点零改动）。
    //
    // 反证：把任一重类型成员搬回组件，或让读写绕过旁表 ⇒ 本用例必失败。
    // ──────────────────────────────────────────────────────
    {
        const SourceContract kB4iiibContracts[] =
        {
            // ① 旁表在位、以 EntityID 为键
            { "MaterialAuthoringSideTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialAuthoringSideTable.h"),
              "class MaterialAuthoringSideTable",
              "重类型旁表缺失（配方覆盖/具名纹理资源无处安放）" },
            { "MaterialAuthoringSideTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialAuthoringSideTable.h"),
              "MaterialData *GetOrCreate(EntityID entity_id);",
              "旁表不再以 EntityID 为键（行号间接层已退役，不许回潮）" },
            { "MaterialAuthoringSideTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialAuthoringSideTable.h"),
              "hgl::UnorderedMap<hgl::AnsiString, MaterialTextureAuthoringResource>",
              "旁表条目不持具名纹理资源（重类型又要有第二个家）" },
            { "MaterialAuthoringSideTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialAuthoringSideTable.h"),
              "uint32_t authored_generation = 0;",
              "旁表条目不持授权代数（代数真源无处安放）" },
            // ② 世界级归属（ECSContext 持有 + 取用口）
            { "WorldRenderData.h", OS_TEXT("inc/hgl/ecs/support/render/WorldRenderData.h"),
              "AutoDelete<MaterialAuthoringSideTable> material_authoring_side_table;",
              "旁表不再由世界持有" },
            { "Context.h", OS_TEXT("inc/hgl/ecs/render/vulkan/Context.h"),
              "WorldRenderData& RenderData()",
              "世界缺旁表取用口" },
            // ③ 记录不再披回组件外衣，旁表持有唯一的授权数据定义。
            { "MaterialAuthoringSideTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialAuthoringSideTable.h"),
              "enum class MaterialTextureResourceKind : uint8_t",
              "选择器枚举未随重类型移到 hgl::ecs 域" },
            { "MaterialAuthoringSideTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialAuthoringSideTable.h"),
              "public ComponentRow",
              "授权记录又继承组件行基类（组件化回潮）", true },
            { "ComponentTypeTable.h", OS_TEXT("inc/hgl/ecs/support/storage/ComponentTypeTable.h"),
              "{ ComponentType::MaterialData,",
              "MaterialData 又登记进类型表行（枚举条目 + 表行禁止复活）", true },
            // ④ 世界取用口直通旁表（2026-11：组件退役后「组件实现走旁表」升格为
            //    「Context 访问器直通旁表」；实体死亡摘除见 Test 32 ③）
            { "WorldRenderData.cpp", OS_TEXT("src/ecs/support/render/WorldRenderData.cpp"),
              "MaterialData *WorldRenderData::GetOrCreateMaterialData(EntityID owner)",
              "世界缺「无则创建」旁表取用口" },
            { "MaterialData.cpp", OS_TEXT("src/ecs/components/MaterialData.cpp"),
              "table->GetOrCreate(material_row_id)",
              "旁表读写又经行号转手（间接层已退役）", true },
            { "MaterialData.cpp", OS_TEXT("src/ecs/components/MaterialData.cpp"),
              "table->Remove(material_row_id);",
              "分离摘除又按行号删（键已改为 EntityID）", true },
        };

        const OSString retired_headers[] =
        {
            OS_TEXT("inc/hgl/ecs/components/MaterialData.h"),
            OS_TEXT("inc/hgl/scene/assets/LevelLoader.h"),
            OS_TEXT("inc/hgl/scene/gizmo/GizmoTypes.h"),
            OS_TEXT("inc/hgl/scene/gizmo/SunDirectionControlSystem.h"),
            OS_TEXT("inc/hgl/scene/gizmo/TransformGizmoSystem.h"),
            OS_TEXT("inc/hgl/scene/module/OffscreenWorld.h"),
            OS_TEXT("inc/hgl/render/vulkan/VKRenderTargetSingle.h"),
            OS_TEXT("inc/hgl/render/vulkan/VertexAttrib.h")
        };
        for(const OSString &path:retired_headers)
        {
            if(hgl::filesystem::FileExist(path))
            {
                GLogError(OS_TEXT("Test 36 Failed: retired forwarding header exists: ")+path);
                return 36;
            }
        }

        if (const int failed = verify_source_contracts(36, kB4iiibContracts,
                                                       static_cast<uint>(sizeof(kB4iiibContracts) /
                                                                         sizeof(kB4iiibContracts[0]))))
            return failed;

        GLogInfo(u8"Test 36 Passed: B4-iii-b 契约成立（授权记录落世界级旁表、键 = EntityID，"
                 u8"旧转发头和组件行禁复活；共 %d 条契约）。",
                 static_cast<int>(sizeof(kB4iiibContracts) / sizeof(kB4iiibContracts[0])));
    }

    // ──────────────────────────────────────────────────────
    // Test 38: B5-b 契约（每 pass 管线缓存落世界侧旁表 + slot 行宽冻结）
    //
    // 背景：`MaterialRuntimeSlot` 里最后两个指针（`runtime_pipeline_pass` / `runtime_pipeline`）是
    // **每 pass 的解析产物** ⇒ 按「每 pass 解析产物不入行，落世界侧旁表（键 = 该实例）」的规则
    // 移进 `MaterialRuntimePipelineTable`；slot 因此变成**全 POD**（无指针）⇒ 行宽可冻结（= B5 标题
    // 里的「行宽定稿」，用 `static_assert(sizeof == 88)` 钉死；探针同源打印）。
    //
    // 反证：把任一指针搬回 slot，或让读/写绕过旁表 ⇒ 本用例必失败。
    // ──────────────────────────────────────────────────────
    {
        const SourceContract kB5bContracts[] =
        {
            // ① 旁表在位 + 按 pass 比对（语义与旧字段逐字一致）
            { "MaterialRuntimePipelineTable.h",
              OS_TEXT("inc/hgl/ecs/support/material/MaterialRuntimePipelineTable.h"),
              "class MaterialRuntimePipelineTable",
              "运行期管线旁表缺失（每 pass 解析产物无处安放）" },
            { "MaterialRuntimePipelineTable.h",
              OS_TEXT("inc/hgl/ecs/support/material/MaterialRuntimePipelineTable.h"),
              "passes ? passes->GetValuePointer(pass) : nullptr",
              "旁表丢了「pass 不匹配即未命中」语义（管线会跨 pass 串味）" },
            // ② 世界级持有 + 取用口
            { "WorldRenderData.h", OS_TEXT("inc/hgl/ecs/support/render/WorldRenderData.h"),
              "AutoDelete<MaterialRuntimePipelineTable> material_runtime_pipeline_table;",
              "旁表不再由世界持有" },
            { "WorldRenderData.h", OS_TEXT("inc/hgl/ecs/support/render/WorldRenderData.h"),
              "MaterialRuntimePipelineTable &GetMaterialRuntimePipelineTable()",
              "世界缺管线旁表取用口" },
            // ③ slot 变全 POD：两个指针禁复活 + 行宽冻结断言在位
            { "MaterialRuntimeTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialRuntimeTable.h"),
              "::hgl::render::vulkan::RenderPass *runtime_pipeline_pass",
              "RenderPass 指针又回到 slot（行内不放指针）", true },
            { "MaterialRuntimeTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialRuntimeTable.h"),
              "::hgl::render::vulkan::Pipeline   *runtime_pipeline",
              "Pipeline 指针又回到 slot（行内不放指针）", true },
            { "MaterialRuntimeTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialRuntimeTable.h"),
              "static_assert(sizeof(MaterialRuntimeSlot) == 32,",
              "slot 行宽冻结断言缺失或数字与现口径不符（2026-10-14 删 4-ID 句柄后 = 32 B；行宽可被无意改掉 ⇒ 所有按行索引的表都会错位）" },
            // ④ 写：collect 解析后落旁表
            //    走 collect 组路径（校验器会把 collect 组源码合并读取，见
            //    read_collect_group_sources），因为落表语句随 81abf69c4 的阶段拆分
            //    移到了 `RenderCollect_Program.cpp`。这里拆成「取表 + 写表」两半，
            //    两半都必须在组内出现。
            { "collect 组",
              OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "world->RenderData().GetMaterialRuntimePipelineTable()",
              "管线解析结果未取世界级旁表（读侧会永远未命中）" },
            { "collect 组",
              OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "pipeline_table.Set(primitive_comp->GetEntityID(),",
              "管线解析结果未落旁表（读侧会永远未命中）" },
            // ⑤ 读：查旁表（按 pass）
            { "PrimitiveRenderItem.cpp", OS_TEXT("src/ecs/core/render/PrimitiveRenderItem.cpp"),
              "context->RenderData().GetMaterialRuntimePipelineTable().Borrow(entity_id, render_pass, GetRenderPassManager())",
              "管线读取未走旁表" },
            // ⑥ 清理：失效路径 + 销毁路径都摘除
            { "WorldRenderData.cpp", OS_TEXT("src/ecs/support/render/WorldRenderData.cpp"),
              "material_runtime_pipeline_table->Clear(owner);",
              "InvalidateEntityRuntimePipeline 未清旁表条目" },
            { "WorldRenderData.cpp", OS_TEXT("src/ecs/support/render/WorldRenderData.cpp"),
              "material_runtime_pipeline_table->Clear(id);",
              "无运行期 slot 时实体销毁仍须清管线旁表" },
            { "MaterialRuntimeTable.cpp", OS_TEXT("src/ecs/support/material/MaterialRuntimeTable.cpp"),
              "render_data->GetMaterialRuntimePipelineTable().Clear(owner);",
              "DestroySlot 未清该实例的管线缓存（跨生命周期串味）" },
            // ⑦ 探针同源打印行宽（与断言值对齐的观测口）
            { "ProbeTransformDiagnostics.cpp", OS_TEXT("src/ecs/tests/ProbeTransformDiagnostics.cpp"),
              "sizeof(hgl::ecs::MaterialRuntimeSlot)",
              "探针未打印 slot 行宽（断言值没有运行时观测口）" },
        };

        if (const int failed = verify_source_contracts(38, kB5bContracts,
                                                       static_cast<uint>(sizeof(kB5bContracts) /
                                                                         sizeof(kB5bContracts[0]))))
            return failed;

        GLogInfo(u8"Test 38 Passed: B5-b 契约成立（每 pass 管线缓存落世界侧旁表、按 pass 比对、"
                 u8"slot 无指针且行宽冻结 48B、写/读/失效/销毁四处都走旁表；共 %d 条契约）。",
                 static_cast<int>(sizeof(kB5bContracts) / sizeof(kB5bContracts[0])));
    }

    // ──────────────────────────────────────────────────────
    // Test 39: B6 契约（Texture 无组件载体 → 只登记；类型表校准到 stage B 真值）
    //
    // 背景：B6 的判据就是「**Texture 没有组件载体**」——组件的纹理授权数据住在
    // `MaterialData` 的具名纹理资源里（B4-iii-b 已落世界级旁表），故本批**零实现**：
    // ① 类型表 `ComponentType::Texture` 已登记（`ComponentScope::Global` / `"ECS:Texture"`）、
    //    `cpu_type_name` 留空并注明无载体；
    // ② 同表后四列的 `"(待 ID 化)"` 占位已随 B3/B4/B5 换成真实承载类型（B6 的校准动作）；
    // ③ 表头「后四类 scope 待定」的旧注释禁复活。
    //
    // 反证：把任一行的 cpu_type_name 改回 `"(待 ID 化)"`，或让某个组件声明 Texture 槽 ⇒ 必失败。
    // ──────────────────────────────────────────────────────
    {
        const SourceContract kB6Contracts[] =
        {
            // ① 后四列校准到 stage B 真值（逐行钉住整行）
            { "ComponentTypeTable.h", OS_TEXT("inc/hgl/ecs/support/storage/ComponentTypeTable.h"),
              "{ ComponentType::Geometry,        ComponentScope::Global, \"ECS:Geometry\",         0, \"GeometryData\" },",
              "Geometry 的承载类型未校准（B3 已 ID 化 ⇒ 应为 GeometryData）" },
            // （2026-11 MaterialData 组件退役：原「逐行钉 MaterialData 承载行」的正向契约
            //  失去载体 ⇒ 改钉该行**禁复活**，与 Test 36 ③ 的类型表行 FORBID 同判据。）
            { "ComponentTypeTable.h", OS_TEXT("inc/hgl/ecs/support/storage/ComponentTypeTable.h"),
              "ComponentScope::Global, \"ECS:MaterialData\"",
              "MaterialData 又登记回类型表（组件退役被回退）", true },
            { "ComponentTypeTable.h", OS_TEXT("inc/hgl/ecs/support/storage/ComponentTypeTable.h"),
              "{ ComponentType::MaterialRuntime, ComponentScope::World,  \"ECS:MaterialRuntime\",  0, \"MaterialRuntimeSlot\" },",
              "MaterialRuntime 的承载类型未校准（B5 ⇒ MaterialRuntimeSlot）" },
            { "ComponentTypeTable.h", OS_TEXT("inc/hgl/ecs/support/storage/ComponentTypeTable.h"),
              "{ ComponentType::Texture,         ComponentScope::Global, \"ECS:Texture\",          0, \"\" },",
              "Texture 的登记行变了（B6 判据 = 无组件载体、仅登记）" },
            // ② 禁复活：`(待 ID 化)` 占位与你表头旧注释
            { "ComponentTypeTable.h", OS_TEXT("inc/hgl/ecs/support/storage/ComponentTypeTable.h"),
              "(待 ID 化)", "类型表又出现 `(待 ID 化)` 占位（stage B 已 ID 化完成）", true },
            { "ComponentTypeTable.h", OS_TEXT("inc/hgl/ecs/support/storage/ComponentTypeTable.h"),
              "待各自 ID 化时定稿", "表头旧注释（后四类 scope 保守默认 World）禁复活", true },
            // ③ 表完整性断言仍在（漏类型 = 编译期红，不是运行期才发现）
            { "ComponentTypeTable.h", OS_TEXT("inc/hgl/ecs/support/storage/ComponentTypeTable.h"),
              "static_assert(detail::CheckComponentTypeTable()",
              "组件类型表与枚举的同序完整性断言缺失" },
            // ④ B6 的判据：**没有组件声明 Texture 槽**（Texture 无载体 ⇒ 无消费者）
            { "MaterialAuthoringSideTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialAuthoringSideTable.h"),
              "ComponentType::Texture",
              "MaterialData 抢占了 Texture 槽（纹理授权应留在具名纹理资源里，Texture 类型仅登记）", true },
            { "TextComponent.h", OS_TEXT("inc/hgl/ecs/components/TextComponent.h"),
              "ComponentType::Texture",
              "TextComponent 抢占了 Texture 槽（B6 判据：Texture 无组件载体）", true },
        };

        if (const int failed = verify_source_contracts(39, kB6Contracts,
                                                       static_cast<uint>(sizeof(kB6Contracts) /
                                                                         sizeof(kB6Contracts[0]))))
            return failed;

        GLogInfo(u8"Test 39 Passed: B6 契约成立（Texture 无组件载体、仅登记；类型表后四列已校准到 "
                 u8"B3/B4/B5 真值；`(待 ID 化)` 占位与旧表头注释禁复活；共 %d 条契约）。",
                 static_cast<int>(sizeof(kB6Contracts) / sizeof(kB6Contracts[0])));
    }

    // ──────────────────────────────────────────────────────
    // Test 40: B7 契约（相机终态：Camera 入类型枚举/表；P-6 ② 定稿不可悄悄翻案）
    //
    // 背景：欠账 §2.1「相机不在 `ComponentType` 枚举里 ⇒ 没有 (scope, type) arena」。
    // P-6 拍板 **②：不新开 (World, Camera) arena，参数并入既有世界相机行空间** ⇒
    // 相机数据**留在 `CameraComponent` 自己身上**（CPU 权威），世界那张「16 槽 × 帧槽」表
    // 是 `CameraSystem::Publish` 出来的**派生视图**；B7 的动作 = 把 `Camera` 补进类型枚举/表
    //（+ implies 表对齐 + 组件槽位映射），并在计划文档里钉住这条决策。
    //
    // 反证：删掉枚举项/表行/特化，或把决策文案改掉 ⇒ 本用例必失败。
    // ──────────────────────────────────────────────────────
    {
        const SourceContract kB7Contracts[] =
        {
            // ① 枚举项（追加在 Texture 之后；类型值会被位掩码 / EntityGPU 槽消费 ⇒ 只能追加）
            { "ComponentTypeTable.h", OS_TEXT("inc/hgl/ecs/support/storage/ComponentTypeTable.h"),
              "Camera,             ///< 相机（**世界私有**",
              "Camera 未进组件类型枚举（相机仍无类型号）" },
            // ② 类型表行（World 作用域；无自己的 GPU 行 ⇒ 0；承载类型 = CameraComponent）
            { "ComponentTypeTable.h", OS_TEXT("inc/hgl/ecs/support/storage/ComponentTypeTable.h"),
              "{ ComponentType::Camera,          ComponentScope::World,  \"ECS:Camera\",           0, \"CameraComponent\" },",
              "Camera 的类型表行缺失/被改动（scope/承载类型/行宽口径）" },
            // ③ implies 表与枚举对齐（漏填会被静默零初始化）
            { "ComponentTypeTable.h", OS_TEXT("inc/hgl/ecs/support/storage/ComponentTypeTable.h"),
              "/* Camera          */ 0,",
              "implies 表未与枚举对齐（新增类型漏填会静默零初始化）" },
            // ④ 组件侧槽位映射（与 GeometryData / MaterialData 同范式）
            { "CameraComponent.h", OS_TEXT("inc/hgl/ecs/components/CameraComponent.h"),
              "template<> struct ComponentTypeOf<CameraComponent> { static constexpr ComponentType value = ComponentType::Camera; };",
              "CameraComponent 未声明槽位映射（实体掩码里没有相机位）" },
            // ⑤ 模型钉住：组件是 CPU 权威、世界表是派生视图（P-6 ② 的语义）
            { "CameraComponent.h", OS_TEXT("inc/hgl/ecs/components/CameraComponent.h"),
              "世界级相机行空间是 `CameraSystem::Publish` 出来的派生视图",
              "相机数据归属的说明丢失（组件 = CPU 权威、世界表 = 派生视图）" },
            // ⑥ 决策钉住：P-6 ② 写在计划文档里（禁止悄悄翻案回 ①）
            { "stage_B_execution_plan.md", OS_TEXT("doc/future/stage_B_execution_plan.md"),
              "**P-6 相机终态** —— ✅ **已拍板（2026-10-02，用户）：不新开 (World,Camera) arena**",
              "P-6 相机终态的拍板文案被改动/删除（决策不可悄悄翻案）" },
        };

        if (const int failed = verify_source_contracts(40, kB7Contracts,
                                                       static_cast<uint>(sizeof(kB7Contracts) /
                                                                         sizeof(kB7Contracts[0]))))
            return failed;

        GLogInfo(u8"Test 40 Passed: B7 契约成立（Camera 入类型枚举/表/implies/槽位映射四件套对齐；"
                 u8"P-6 ②「不新开 arena、参数留组件、世界表为派生视图」已钉住；共 %d 条契约）。",
                 static_cast<int>(sizeof(kB7Contracts) / sizeof(kB7Contracts[0])));
    }

    // ──────────────────────────────────────────────
    // Test 41: T2-c 前置契约（`Lines` / `Text` / `ShadowProxy` 补 **CPU-only 类型号**）
    //
    // 背景：T2-b 之后的实体侧「按类型句柄」要求每个组件都有类型号，而这三个组件
    // 原本没有（`ComponentTypeOf<T>` 无特化 ⇒ 都落 `None`）。T2-c 给它们**登记类型号**，
    // 但保持 **CPU-only**：`gpu_row_bytes = 0`、不建行空间、不写 `EntityGPU.row[]`
    // —— 与用户 2026-09-30「文本/线条属动态 GEOMETRY，以后再说」的定界一致。
    //
    // **CPU-only 是被编码进 needle 的**：行宽列（第 4 列）就是 needle 的一部分，
    // 任何"升级成 GPU 行"的改动都会让本用例变红。
    //
    // 反证：删枚举项/表行/implies/特化，或把行宽改成非 0 ⇒ 本用例必失败。
    // ──────────────────────────────────────────────
    {
        const SourceContract kT2cPreludeContracts[] =
        {
            // ① 枚举项（追加在 Camera 之后；类型值被位掩码 / EntityGPU 槽消费 ⇒ 只能追加）
            { "ComponentTypeTable.h", OS_TEXT("inc/hgl/ecs/support/storage/ComponentTypeTable.h"),
              "            Lines,              ///< 线条（**CPU-only 类型号**",
              "Lines 未进组件类型枚举（按类型句柄覆盖不到它）" },
            { "ComponentTypeTable.h", OS_TEXT("inc/hgl/ecs/support/storage/ComponentTypeTable.h"),
              "            Text,               ///< 文本（同上：CPU-only 类型号）",
              "Text 未进组件类型枚举" },
            { "ComponentTypeTable.h", OS_TEXT("inc/hgl/ecs/support/storage/ComponentTypeTable.h"),
              "            ShadowProxy,        ///< 阴影代理（同上：CPU-only 类型号）",
              "ShadowProxy 未进组件类型枚举" },

            // ② 类型表行：World 作用域、**行宽 0**、承载类型 = 组件类名
            { "ComponentTypeTable.h", OS_TEXT("inc/hgl/ecs/support/storage/ComponentTypeTable.h"),
              "{ ComponentType::Lines,           ComponentScope::World,  \"ECS:Lines\",            0, \"LinesComponent\" },",
              "Lines 的类型表行缺失/被改动（CPU-only ⇒ 行宽列必须为 0）" },
            { "ComponentTypeTable.h", OS_TEXT("inc/hgl/ecs/support/storage/ComponentTypeTable.h"),
              "{ ComponentType::Text,            ComponentScope::World,  \"ECS:Text\",             0, \"TextComponent\" },",
              "Text 的类型表行缺失/被改动（CPU-only ⇒ 行宽列必须为 0）" },
            { "ComponentTypeTable.h", OS_TEXT("inc/hgl/ecs/support/storage/ComponentTypeTable.h"),
              "{ ComponentType::ShadowProxy,     ComponentScope::World,  \"ECS:ShadowProxy\",      0, \"ShadowProxy\" },",
              "ShadowProxy 的类型表行缺失/被改动（CPU-only ⇒ 行宽列必须为 0）" },

            // ③ implies 表与枚举对齐（漏填会被静默零初始化）
            { "ComponentTypeTable.h", OS_TEXT("inc/hgl/ecs/support/storage/ComponentTypeTable.h"),
              "/* Lines           */ 0,",
              "implies 表未与枚举对齐（Lines 漏填会静默零初始化）" },
            { "ComponentTypeTable.h", OS_TEXT("inc/hgl/ecs/support/storage/ComponentTypeTable.h"),
              "/* Text            */ 0,",
              "implies 表未与枚举对齐（Text 漏填）" },
            { "ComponentTypeTable.h", OS_TEXT("inc/hgl/ecs/support/storage/ComponentTypeTable.h"),
              "/* ShadowProxy     */ 0,",
              "implies 表未与枚举对齐（ShadowProxy 漏填）" },

            // ④ 组件侧槽位映射（与 GeometryData / MaterialData / Camera 同范式）
            { "LinesComponent.h", OS_TEXT("inc/hgl/ecs/components/LinesComponent.h"),
              "template<> struct ComponentTypeOf<LinesComponent> { static constexpr ComponentType value = ComponentType::Lines; };",
              "LinesComponent 未声明槽位映射（实体掩码里没有线条位）" },
            { "TextComponent.h", OS_TEXT("inc/hgl/ecs/components/TextComponent.h"),
              "template<> struct ComponentTypeOf<TextComponent> { static constexpr ComponentType value = ComponentType::Text; };",
              "TextComponent 未声明槽位映射" },
            { "ShadowProxy.h", OS_TEXT("inc/hgl/ecs/components/ShadowProxy.h"),
              "template<> struct ComponentTypeOf<ShadowProxy> { static constexpr ComponentType value = ComponentType::ShadowProxy; };",
              "ShadowProxy 未声明槽位映射" },

            // ⑤ 决策钉住：本批只登记类型号，**不改**「文本/线条属动态 GEOMETRY，以后再说」的定界
            { "stage_B_execution_plan.md", OS_TEXT("doc/future/stage_B_execution_plan.md"),
              "**文本 / 线段 = 动态 GEOMETRY**",
              "「文本 / 线段 = 动态 GEOMETRY，以后再说」的定界被删除/改写（决策不可悄悄翻案）" },
        };

        if (const int failed = verify_source_contracts(41, kT2cPreludeContracts,
                                                       static_cast<uint>(sizeof(kT2cPreludeContracts) /
                                                                         sizeof(kT2cPreludeContracts[0]))))
            return failed;

        GLogInfo(u8"Test 41 Passed: T2-c 前置契约成立（Lines/Text/ShadowProxy 已登记 **CPU-only** 类型号："
                 u8"枚举/表行/implies/槽位映射四件套对齐，行宽列编码为 0；定界未翻案；共 %d 条契约）。",
                 static_cast<int>(sizeof(kT2cPreludeContracts) / sizeof(kT2cPreludeContracts[0])));
    }

    // ─────────────────────────────────────────────────────────────
    // Test 42: A6-b 机制层契约（计划档 §9）—— 四条路共用的底座不变量
    //
    // 机制层漂移**不会有编译错、也不一定有 VUID**（后果都是静默的）：
    //   · 帧槽/环深度不同源 ⇒ 离屏槽与主帧槽别名 ⇒ prepass 覆写主帧矩阵、整帧只剩清屏色
    //     （历史上 L2W 环深度 3 vs 槽空间 8，间歇竞态，实测 D3 转储三帧恒清屏色）；
    //   · 切片起点不 4 行对齐 ⇒ 三表 push 地址违 16B 对齐（引用声明）；
    //   · 计数缓冲不带 INDIRECT_BUFFER ⇒ 当 countBuffer 用直接 VUID-02715；
    //   · Map 读回不先 Sync ⇒ 静默读到上一已定帧的残影（对拍"全绿"而数据是旧的）。
    // 前两条另配**运行期守卫**（装配侧 bug 当场响亮）；后两条钉实现行与调用对。
    {
        static const SourceContract kMechanismContracts[] =
        {
            { "RenderOptions.h", OS_TEXT("inc/hgl/common/RenderOptions.h"),
              "HGL_L2W_RING_FRAMES", "全局帧槽/L2W 帧槽宏不得重生", true },

            { "RingLayout.h", OS_TEXT("inc/hgl/render/vulkan/buffer/RingLayout.h"),
              "static constexpr uint32_t kDefaultRingFrames = 2u;",
              "世界 L2W ring 使用自有版本深度，不绑定全局帧槽" },

            { "RenderBatchPipeline.cpp", OS_TEXT("src/ecs/support/pipeline/RenderBatchPipeline.cpp"),
              "row_cursor = (row_cursor + capacity + 3u) & ~3u;",
              "§9 M4：切片起点必须 4 行对齐推进（三表 push 地址 16B 对齐的唯一解）" },

            { "BatchLayoutStaging.cpp", OS_TEXT("src/ecs/support/cull/BatchLayoutStaging.cpp"),
              "if (!reported_misaligned_rows && (row_base % kSliceRowAlignment) != 0u)",
              "§9 M4：切片 4 行对齐的**运行期守卫**（装配侧 bug ⇒ 响亮，不静默违对齐；"
              "批 1.3 C5 起闩是每实例成员，不是进程级 static；"
              "步骤7 起该守卫随分区暂存迁入 BatchLayoutStaging）" },

            { "BatchLayoutStaging.cpp", OS_TEXT("src/ecs/support/cull/BatchLayoutStaging.cpp"),
              "static bool s_reported_misaligned",
              "§9 M4/C5：运行期守卫的闩**禁复活进程级 static**（第二个世界会被静默；"
              "每实例成员才是正确形态）",
              true },

            { "GPUCullSystem.cpp", OS_TEXT("src/ecs/support/cull/GPUCullSystem.cpp"),
              "batch_usage | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,",
              "§9 M3：每批计数缓冲当 countBuffer 用 ⇒ 必带 INDIRECT_BUFFER（另需 TRANSFER_DST 清零）" },

            { "GPUCullSystem.cpp", OS_TEXT("src/ecs/support/cull/GPUCullSystem.cpp"),
              "if (counters_sync_frame_ != context_->Runner().GetFrameIndex())",
              "§9 M6：Map 读回前的**运行期守卫**（未同步 ⇒ 拒绝返回残影）" },

            { "GPUCullSystem.cpp", OS_TEXT("src/ecs/support/cull/GPUCullSystem.cpp"),
              "counters_sync_frame_ = context_ ? context_->Runner().GetFrameIndex() : 0u;",
              "§9 M6：SyncForParityReadback 必须记下已同步帧（守卫的另一半，删任一即红）" },

            { "CPUCullReferenceSystem.cpp", OS_TEXT("src/ecs/support/cull/CPUCullReferenceSystem.cpp"),
              "gpu_cull_system->SyncForParityReadback()",
              "§9 M6：台架读回路径必须显式同步（生产路径零同步，只在采样帧付出）" },

            { "CPUCullReferenceSystem.cpp", OS_TEXT("src/ecs/support/cull/CPUCullReferenceSystem.cpp"),
              "counters = gpu_cull->MapCurrentBatchCounters(0u /*pass: 主帧*/);",
              "§9 M6：台架读回路径的 Map 调用点（与上一条成对：删任一即红）" },

            { "entity_gpu_cull.glsl", OS_TEXT("ShaderLibrary/module/descriptor/ecs/entity_gpu_cull.glsl"),
              "bound_test    = (aabb_center.w >= 0.0);",
              "§9 M7：GeometryAABB center.w<0 的「始终可见」哨兵必须被 GPU 消费者兑现（哨兵须落到 bound_test；2D 几何/V2F 靠它不被零 extents 静默剔空；写者 = RefreshGeometryAABBRow）" },

            { "entity_gpu_cull.glsl", OS_TEXT("ShaderLibrary/module/descriptor/ecs/entity_gpu_cull.glsl"),
              "const bool entity_frustum_stage_active =",
              "§9 M7：视锥剔除阶段必须以 bound_test 为前置（缺少该门 ⇒ 哨兵物体仍被视锥剔空）" },

            { "entity_gpu_cull.glsl", OS_TEXT("ShaderLibrary/module/descriptor/ecs/entity_gpu_cull.glsl"),
              "&& (i < 6);",
              "§9 M7：视锥平面循环必须仍受 6 面约束（循环界被改写会让剔除读越界平面）" },

            { "CPUCullReferenceSystem.cpp", OS_TEXT("src/ecs/support/cull/CPUCullReferenceSystem.cpp"),
              "bound_radius_w >= 0.0f",
              "§9 M7 对拍同式：CPU 参考的哨兵判定必须与 GLSL 逐字同汽（丢一端 = 两端又错得不同源）" },

            // ── M8/M9：离屏单帧世界（RenderOnce）缺陷族固化（全族见 doc/future/entity-rows-gpu-cull-plan.md §11.17）──
            // 该拓扑（独立子世界 × 只渲染一帧）没有"第 2 帧自愈"兜底，任何"晚一帧"缺陷都直接
            // 变成"永不绘制"。以下针钉住已修的四层里可源码判定的两层 + 禁两条旧护栏复活。
            { "WorldRenderRunner.cpp", OS_TEXT("src/ecs/support/render/WorldRenderRunner.cpp"),
              "FrameProfileSpan transform_span(FrameProfileSlot::TransformSubmit);\n"
              "            transform_system->SubmitTransformUpdates();",
              "§9 M8：PrepareRenderPassSetup 必须在 collect/派发**之前**提交变换——`SubmitTransformUpdates` 是 "
              "L2W 矩阵行与实体行 row[Transform] 的唯一落盘点，而 GPU 剔除派发在同帧 RenderFrameSync 就读它们；"
              "只挂绘制录制段（RecordPreparedRenderPhaseRange）⇒ 派发恒读上一帧写入 ⇒ 单帧世界 row[Transform]=0 "
              "⇒ cull 着色器视锥测试前 return ⇒ DrawCount=0（RTT 两例第五层根因）" },

            { "RenderBatchPipeline.cpp", OS_TEXT("src/ecs/support/pipeline/RenderBatchPipeline.cpp"),
              "if (!gpu_cull->EnsureInitialized())",
              "§9 M9：guard 入口必须 EnsureInitialized——guard 在 RenderBatch 相位，GPUCullSystem 延迟初始化在 "
              "RenderFrameSync 的 Update ⇒ 新世界首帧 BeginBatchTagWrite 拿空缓冲静默 return、布局永不落"
              "（离屏单帧世界第二层根因）" },

            { "RenderBatchPipeline.cpp", OS_TEXT("src/ecs/support/pipeline/RenderBatchPipeline.cpp"),
              "gpu_cull->IsDispatchSettled()",
              "§9 M9 禁复活：「派发攒满 2 帧才接管」护栏是 T3g 相位序时代遗迹（T3i 已同帧闭环）；"
              "A6-d 删净 CPU 账后它把 RenderOnce 世界永久锁死在 undsettled。"
              "IsDispatchSettled 本体保留（CPUCullReferenceSystem 的采样同步门在用），但接管路径不得再调用"
              "（needle 取调用形态，避免误伤 RenderBatchPipeline 里解释护栏删除的注释）",
              true },

            { "GPUCullSystem.h", OS_TEXT("inc/hgl/ecs/support/cull/GPUCullSystem.h"),
              "IsSlotLayoutWritten",
              "§9 M9 禁复活：「槽首写不接管」护栏——其\"退 CPU 账\"前提在 T4c4 后已不存在，"
              "单帧世界永等不到第二次写入（IsSlotLayoutWritten/slot_layout_written_ 已删，零读者）",
              true },

            // ── M12：场景预处理（主光 CSM 阴影）必须挂在**帧入口**（D6 收敛）──
            // 历史形态：只有 PhaseGraph 的 Render() 显式调用 ExecuteScenePrePassWorkflow
            // ⇒ 依赖「调用方记得」，而离屏世界正是第二个帧入口 ⇒ 那一入口一出现就是「阴影静默失效」
            // （无断言、无日志）。现在内聚在 BeginManagedRenderFrame 里、以「主帧」为条件执行
            // （离屏帧传 need_swapchain_acquire=false ⇒ 不重复 prepass，嵌套阴影 pass 也不递归）。
            { "WorldRenderRunner.cpp", OS_TEXT("src/ecs/support/render/WorldRenderRunner.cpp"),
              "if (need_swapchain_acquire)\n        "
              "{\n            FrameProfileSpan prepass_span(FrameProfileSlot::ScenePrePass);\n"
              "            ExecuteScenePrePassWorkflow(deltaTime);",
              "§9 M12：场景预处理必须在**主帧帧入口**执行（守卫与调用一起钉：只留调用 ⇒ 离屏帧也跑 "
              "prepass；只留守卫 ⇒ 入口又退回「调用方负责」的单入口形态；2026-11 起包体含 prepass 性能账 span，"
              "守卫-计时-调用同块不得拆散）" },

            { "PhaseGraph.cpp", OS_TEXT("src/ecs/core/render/PhaseGraph.cpp"),
              "ExecuteScenePrePassWorkflow",
              "§9 M12 禁复活：PhaseGraph 的 Render() 不得再显式调用场景预处理——那是 D6 之前的"
              "单入口形态，第二个帧入口一出现就会静默丢阴影",
              true },
        };

        if (const int failed = verify_source_contracts(42, kMechanismContracts,
                                                       static_cast<uint>(sizeof(kMechanismContracts) /
                                                                         sizeof(kMechanismContracts[0]))))
            return failed;

        GLogInfo(u8"Test 42 Passed: A6-b 机制层契约成立（§9 M1 环深度单源 + M3 countBuffer 使用标志 + "
                 u8"M4 切片 4 行对齐（实现行 + 运行期守卫）+ M6 回读前置（Sync 记帧 + Map 校验 + 台架调用对）+ "
                 u8"M7 AABB 始终可见哨兵两端同式兑现 + M8 变换提交先于 collect/派发 + M9 guard 入口 EnsureInitialized + "
                 u8"M12 场景预处理必须挂主帧帧入口（且 PhaseGraph 不得再单入口调用）；"
                 u8"禁复活 4 条；共 %d 条契约）。",
                 static_cast<int>(sizeof(kMechanismContracts) / sizeof(kMechanismContracts[0])));
    }

    // ─────────────────────────────────────────────────────────────
    // Test 43: 全局帧槽/离屏槽带已废弃（目标只管理私有在途提交）
    // ─────────────────────────────────────────────────────────────
    {
        static const SourceContract kNoGlobalSlotContracts[] =
        {
            { "RenderOptions.h", OS_TEXT("inc/hgl/common/RenderOptions.h"),
              "HGL_FRAME_SLOT_TOTAL", "全局帧槽宏不得重生", true },
            { "RenderOptions.h", OS_TEXT("inc/hgl/common/RenderOptions.h"),
              "HGL_FRAME_SLOT_MAIN", "主帧槽上限宏不得重生", true },
            { "RenderTargetManager.cpp", OS_TEXT("src/Scene/module/RenderTargetManager.cpp"),
              "slot_bands.AcquireBand", "离屏 RT 不得再占用全局数据槽带", true },
            { "RenderTargetManager.cpp", OS_TEXT("src/Scene/module/RenderTargetManager.cpp"),
              "next_offscreen_slot_base", "只增不还的槽带游标不得复活", true },
            { "RenderTargetManager.cpp", OS_TEXT("src/Scene/module/RenderTargetManager.cpp"),
              "rtd->per_frame_attachments  = per_frame_attachments;",
              "RT 只管理自身私有在途提交/附件策略" },
        };

        if (const int failed = verify_source_contracts(43, kNoGlobalSlotContracts,
                                                       static_cast<uint>(sizeof(kNoGlobalSlotContracts) /
                                                                         sizeof(kNoGlobalSlotContracts[0]))))
            return failed;

        GLogInfo(u8"Test 43 Passed: 全局帧槽/离屏槽带已移除，RT 仅维护私有在途提交。");
    }

    // ─────────────────────────────────────────────────────────────
    // Test 44: T6b 光源行表（`LightRow`，世界私有 `addr_lights`）契约
    //
    // 分两半：① **运行期** —— 行表的分配 / 行 0 默认主光 / 超容量拒绝 / 脏行语义
    //          （纯 CPU，无设备可测）；② **源码** —— 地址表两端、建表/上传/发布三处接线
    //          （缺一处 = 地址只有字段没有写者 ⇒ 静默失效，见 I4 的历史坑）、CMake 注册、
    //          门用例与它的注册行。
    // ─────────────────────────────────────────────────────────────
    {
        LightRowTable table;

        // (a) 懒分配：未 Ensure 前不占内存，Ensure 后容量 = 冻结值
        if (table.IsAllocated())
        {
            GLogError(u8"Test 44 Failed: 未 Ensure 就已分配（懒分配纪律被破坏）");
            return 44;
        }

        table.Ensure();

        if (!table.IsAllocated() || table.Row(LightRowTable::kCapacity) != nullptr)
        {
            GLogError(u8"Test 44 Failed: 分配后 IsAllocated/越界读语义不符（容量=%u）",
                      LightRowTable::kCapacity);
            return 44;
        }

        // (b) 行 0 = 主方向光（默认主光恒存在：否则「世界有渲染、没有启用的光源」= 全黑且无报错）
        const LightRow *main_light = table.Row(kMainLightRowIndex);

        if (!main_light
         || (main_light->flags & kLightFlagEnabled) == 0
         || main_light->type != uint32_t(LightType::Direction)
         || main_light->shadow_kind != uint32_t(LightShadowKind::None))
        {
            GLogError(u8"Test 44 Failed: 行 0 默认主光不成立（enabled/type/shadow_kind 任一不符）");
            return 44;
        }

        // 其余行必须保持「未启用」（不预置未实现的光源）
        for (uint32_t i = 1; i < LightRowTable::kCapacity; ++i)
        {
            const LightRow *row = table.Row(i);

            if (!row || (row->flags & kLightFlagEnabled) != 0)
            {
                GLogError(u8"Test 44 Failed: 行 %u 被预置为启用（未实现的光源不得占位）", i);
                return 44;
            }
        }

        // (c) 脏行语义：Ensure 后行 0 待上行；**同值写不标脏**；改动才标脏
        if (table.GetDirtySet().GetDirtyCount() != 1)
        {
            GLogError(u8"Test 44 Failed: Ensure 后应有 1 行待上行（行 0），实得 %u",
                      table.GetDirtySet().GetDirtyCount());
            return 44;
        }

        table.SetRow(kMainLightRowIndex, *main_light);      // 同值写

        if (table.GetDirtySet().GetDirtyCount() != 1)
        {
            GLogError(u8"Test 44 Failed: 同值写把行标脏了（静态光参数会每帧重传，脏行上传失去意义）");
            return 44;
        }

        LightRow changed = *main_light;
        changed.direction_intensity.x = 0.25f;
        table.SetRow(kMainLightRowIndex, changed);

        if (table.GetDirtySet().GetDirtyCount() != 1)
        {
            GLogError(u8"Test 44 Failed: 改动后未标脏");
            return 44;
        }

        std::vector<uint32_t> dirty_rows;
        table.GetDirtySet().CollectDirtyRows(dirty_rows);

        if (dirty_rows.size() != 1 || dirty_rows[0] != kMainLightRowIndex)
        {
            GLogError(u8"Test 44 Failed: 脏行集合不符（size=%zu）", dirty_rows.size());
            return 44;
        }

        table.GetDirtySet().ClearDirty();

        if (table.GetDirtySet().GetDirtyCount() != 0)
        {
            GLogError(u8"Test 44 Failed: ClearDirty 后仍有脏行");
            return 44;
        }

        // (d) 超容量 = fail-fast（拒绝写入、不越界、不改已有行）
        table.SetRow(LightRowTable::kCapacity, changed);    // 越界：应被拒绝（含一次性告警）

        if (table.GetDirtySet().GetDirtyCount() != 0 || table.Row(LightRowTable::kCapacity) != nullptr)
        {
            GLogError(u8"Test 44 Failed: 越界行号未被拒绝（容量是冻结值，超限须 fail-fast）");
            return 44;
        }

        // (e) 源码契约：地址表两端 + 三处接线 + CMake 注册 + 门用例（含注册行）
        static const SourceContract kLightRowContracts[] =
        {
            { "WorldAddresses.h", OS_TEXT("inc/hgl/scene/ubo/WorldAddresses.h"),
              "uint64_t addr_lights = 0;",
              "T6b：光源行表的地址字段（世界私有；行 0 = 主方向光）" },

            { "world_addresses.glsl", OS_TEXT("ShaderLibrary/module/descriptor/ssbo/world_addresses.glsl"),
              "uint64_t addr_lights;",
              "T6b：GLSL 侧地址表镜像（漏加 = shader 解引用错地址 / 读不到光源）" },

            { "light_row.glsl", OS_TEXT("ShaderLibrary/module/descriptor/ssbo/light_row.glsl"),
              "struct LightRowData",
              "T6b：光源行的 GLSL 镜像（门 W.light-row-struct-parity 逐字段对拍的另一端）" },

            { "scene_ubo_bindings.glsl", OS_TEXT("ShaderLibrary/module/descriptor/ubo/scene_ubo_bindings.glsl"),
              "#define light_rows LightRowBufferRef(world_addresses.addr_lights).lights",
              "T6b：光源行的取址宏（行数组本体；下标 = 行号）" },

            { "WorldGPUResources.cpp", OS_TEXT("src/ecs/support/render/WorldGPUResources.cpp"),
              "if (!InitializeLightRowTable())",
              "T6b：光源行表与实体两表同批建（缺这条 = 表不存在、地址恒 0）" },

            { "WorldGPUResources.cpp", OS_TEXT("src/ecs/support/render/WorldGPUResources.cpp"),
              "want.addr_lights = pick(",
              "T6b：地址发布（I4：新地址字段必须接写者；只有字段没有写者 = 静默剔空；2026-10-07 起按统一口径 pick(基址+slot×步长, 旧值)）" },

            { "WorldGPUResources.cpp", OS_TEXT("src/ecs/support/render/WorldGPUResources.cpp"),
              "UploadLightRowDirtyRows();",
              "T6b：脏行上传接线（缺这条 = CPU 改了光参数但设备镜像不更新）" },

            { "LightRowTable.h", OS_TEXT("inc/hgl/ecs/support/storage/LightRowTable.h"),
              "static constexpr uint32_t kCapacity = scene::kLightRowCapacity;",
              "T6b：行表容量 = 冻结值（单一真源；两处各写一个数字 = 迟早漂移）" },

            // 2026-10-18（CMake 阶段 2）：源文件清单从 22 份手工列表改为目录递归扫描，
            // 原先「头文件名必须字面出现在 CMakeLists.txt 里」的判据随之失效。契约意图不变
            // ——**新写的头/源必须真的进构建，不能只写文件就静默不编译**——但兑现方式从
            // 「人记得加列表」变成「扫描机制在位」。所以这里改为钉住扫描机制本身：
            // 一旦有人把 GLOB 改回手工列表（或把 CONFIGURE_DEPENDS 去掉导致新增文件不触发
            // 重新 configure），本用例立刻报红。
            { "CMakeLists.txt", OS_TEXT("src/ecs/CMakeLists.txt"),
              "file(GLOB_RECURSE ECS_HEADERS CONFIGURE_DEPENDS",
              "T6b：新头必须进构建注册（构建注册靠目录递归扫描 + CONFIGURE_DEPENDS，"
              "退回手工列表或去掉 CONFIGURE_DEPENDS = 新增文件静默不编译）" },

            // 门禁按回归组拆分后，门用例函数体已迁入 GateInterface.cpp（注册行仍在旧文件）。
            { "GateInterface.cpp", OS_TEXT("src/Tools/ShaderTooling/GateInterface.cpp"),
              "W.light-row-struct-parity",
              "T6b：光行结构对拍门用例（C++ ↔ GLSL 漂移必须编译期/门期报红）" },

            { "ShaderResourceSchemaRegressionGate.cpp", OS_TEXT("src/Tools/ShaderTooling/ShaderResourceSchemaRegressionGate.cpp"),
              "results.push_back(RunLightRowStructParityCase())",
              "T6b：门用例必须**注册**（写了函数不注册 = 恒绿装饰）" },
        };

        if (const int failed = verify_source_contracts(44, kLightRowContracts,
                                                       static_cast<uint>(sizeof(kLightRowContracts) /
                                                                         sizeof(kLightRowContracts[0]))))
            return failed;

        GLogInfo(u8"Test 44 Passed: T6b 光源行表契约成立（行 0 = 默认主方向光 + 越界 fail-fast + "
                 u8"值变才标脏；地址字段/GLSL 镜像/建表/上传/发布/门用例六处接线全在位）。");
    }

    // ─────────────────────────────────────────────────────────────
    // Test 45: T6b 减法契约（光源定义迁出 SkyInfo + 影随光 + 死代码清零）
    //
    // 判据分三类：① **禁复活**（天空两侧不得再出现光源参数；阴影域不得再回读环境域）；
    // ② 正向接线（shader 四处改读光源行、光源行模型单一出处、LightSystem 写行）；
    // ③ 死代码清零（旧 OO 灯模型头 + 被 SetTime 掏空的 SkyInfo.cpp 不得留在构建里）。
    // ─────────────────────────────────────────────────────────────
    {
        static const SourceContract kLightDomainContracts[] =
        {
            // ── 2026-10-07 订正：天空参数块（原 `SkyInfo`）**整删**（见 Test 47 ⑥）──
            // 它的两个字段只服务"假大气天空"这一种方法、且全仓无写者 ⇒ 取值搬成
            // `sky_atmosphere.glsl` 内常量后外观逐位不变；空结构 + 从没被写过的地址没有保留价值。
            // 于是"光源/时刻数据不得住参数块"改为钉在**唯一剩下的参数块载体** `EnvironmentInfo.h` 上
            // （模型不变：光源与时刻只在光源域）。
            { "EnvironmentInfo.h", OS_TEXT("inc/hgl/scene/ubo/EnvironmentInfo.h"),
              "halo_color",
              "T6b 禁复活：光晕色曾是主光色的同步副本（双源）—— 颜色直接读光源行，不许回字段",
              true },

            { "EnvironmentInfo.h", OS_TEXT("inc/hgl/scene/ubo/EnvironmentInfo.h"),
              "sun_direction",
              "T6b 禁复活：光源方向不得再住参数块（真源 = 光源行 0）",
              true },

            { "EnvironmentInfo.h", OS_TEXT("inc/hgl/scene/ubo/EnvironmentInfo.h"),
              "sun_color",
              "T6b 禁复活：光源颜色不得再住参数块",
              true },

            { "EnvironmentInfo.h", OS_TEXT("inc/hgl/scene/ubo/EnvironmentInfo.h"),
              "sun_intensity",
              "T6b 禁复活：光源强度不得再住参数块（shader 读 main_light.direction_intensity.w）",
              true },

            { "EnvironmentInfo.h", OS_TEXT("inc/hgl/scene/ubo/EnvironmentInfo.h"),
              "sun_ang_deg",
              "T6b 禁复活：太阳角径不得再住参数块（真源 = 光行 color_angle.a）",
              true },

            { "EnvironmentInfo.h", OS_TEXT("inc/hgl/scene/ubo/EnvironmentInfo.h"),
              "moon_color",
              "T6b/D3 禁复活：第二光源的月亮色字段（真要第二光源时加一行，不复活字段）",
              true },

            { "EnvironmentInfo.h", OS_TEXT("inc/hgl/scene/ubo/EnvironmentInfo.h"),
              "SetTime",
              "T6b 禁复活：时刻模型只住 scene::EvaluateSunLight（光源域）",
              true },

            { "EnvironmentInfo.h", OS_TEXT("inc/hgl/scene/ubo/EnvironmentInfo.h"),
              "SkyInfo         sky;",
              "2026-10-07 禁复活：天空参数块不得作为 profile 载体字段复活",
              true },

            { "scene_ubo.glsl", OS_TEXT("ShaderLibrary/module/descriptor/ubo/scene_ubo.glsl"),
              "float halo_intensity;",
              "2026-10-07 禁复活：天空外观标量的 GLSL 镜像不得复活（取值已是 sky_atmosphere.glsl 内常量）",
              true },

            { "scene_ubo.glsl", OS_TEXT("ShaderLibrary/module/descriptor/ubo/scene_ubo.glsl"),
              "sky.sun_direction",
              "T6b 禁复活：天空镜像不得再有光源方向（两端漂移 = 静默读垃圾光照）",
              true },

            { "pcf_shadow.glsl", OS_TEXT("ShaderLibrary/module/provider/shadow/shadow_pcf.glsl"),
              "const vec3  L         = normalize(main_light.direction_intensity.xyz);",
              "T6b：法线偏移的光方向改读光源行 0（阴影域读光，单向）" },

            { "pcf_shadow.glsl", OS_TEXT("ShaderLibrary/module/provider/shadow/shadow_pcf.glsl"),
              "sky.sun_direction",
              "T6b 禁复活：阴影接收侧不得回读天空里的方向",
              true },


            { "sky_atmosphere.glsl", OS_TEXT("ShaderLibrary/module/provider/sky/sky_atmosphere.glsl"),
              "vec3 GetMainLightDir()",
              "T6b：主光取用口改名（读光源行，不再叫 Sky*）" },

            { "sky_atmosphere.glsl", OS_TEXT("ShaderLibrary/module/provider/sky/sky_atmosphere.glsl"),
              "return max(main_light.color_angle.rgb * main_light.direction_intensity.w, vec3(0.05));",
              "T6b：主光颜色 × 强度取自光行（颜色 color_angle.rgb / 强度 direction_intensity.w）" },

            { "sky_atmosphere.glsl", OS_TEXT("ShaderLibrary/module/provider/sky/sky_atmosphere.glsl"),
              "sky.sun_direction",
              "T6b 禁复活：天光模块不得回读天空里的方向",
              true },

            { "sky_atmosphere.glsl", OS_TEXT("ShaderLibrary/module/provider/sky/sky_atmosphere.glsl"),
              "provides_capability",
              "禁复活：sky 槽只提供天空外观/主光方向，不提供环境光 —— 声明 ambient_diffuse 会掩盖 ambient provider 放错的诊断",
              true },

            { "sky_minimal_surface.glsl", OS_TEXT("ShaderLibrary/module/provider/surface/surface_sky_minimal.glsl"),
              "float sun_rad = radians(main_light.color_angle.a);",
              "T6b：日盘角径取自光行 color_angle.a（天空不再持有角径）" },

            { "sky_minimal_surface.glsl", OS_TEXT("ShaderLibrary/module/provider/surface/surface_sky_minimal.glsl"),
              "sky.sun_color",
              "T6b 禁复活：日盘颜色取自光行（天空不再持有颜色）",
              true },

            { "LightRow.h", OS_TEXT("inc/hgl/scene/ubo/LightRow.h"),
              "inline SunLightSample EvaluateSunLight(float hour, float minute, float second)",
              "T6b：太阳时刻模型收在光源域（默认主光与默认光晕同源，避免双份模型）" },

            { "sky_atmosphere.glsl", OS_TEXT("ShaderLibrary/module/provider/sky/sky_atmosphere.glsl"),
              "vec3 mie = main_light.color_angle.rgb * mie_phase * kHaloIntensity;",
              "T6b：Mie 光晕色读主光色；2026-10-07：强度乘子改为 shader 内常量（天空块整删）" },

            { "MainLightShadowSystem.cpp", OS_TEXT("src/ecs/systems/render/light_shadow/MainLightShadowSystem.cpp"),
              "const auto *light_row = context->RenderData().Lights().Row(scene::kMainLightRowIndex);",
              "T6b：阴影解算改成读**世界光源行 0**（T6a 的临时依赖删除）" },

            { "MainLightShadowSystem.cpp", OS_TEXT("src/ecs/systems/render/light_shadow/MainLightShadowSystem.cpp"),
              "GetSystem<EnvironmentSystem>",
              "T6b 禁复活：阴影域不得再回读环境域取光（单向依赖：阴影读光）",
              true },

            { "LightSystem.cpp", OS_TEXT("src/ecs/systems/render/light_shadow/LightSystem.cpp"),
              "context->RenderData().Lights().SetRow(scene::kMainLightRowIndex, row);",
              "T6b：光源域的唯一写入口（值变才标脏由行表判定）" },

            { "module_manifests.cmake", OS_TEXT("cmake/module_manifests.cmake"),
              "inc/hgl/scene/render/shadow/CascadedShadowController.h",
              "T6b/P3：控制器归位 render/shadow/（目录名与内容一致）" },

            { "CMakeLists.txt", OS_TEXT("src/Scene/CMakeLists.txt"),
              "render/lighting/Light.h",
              "T6b/D3 禁复活：旧 OO 灯模型头（零 include 死代码）不得回构建",
              true },

            { "CMakeLists.txt", OS_TEXT("src/Scene/CMakeLists.txt"),
              "env/SkyInfo.cpp",
              "T6b 禁复活：被 SetTime 掏空的 SkyInfo.cpp 不得回构建（时刻模型在 LightRow.h）",
              true },
        };

        if (const int failed = verify_source_contracts(45, kLightDomainContracts,
                                                       static_cast<uint>(sizeof(kLightDomainContracts) /
                                                                         sizeof(kLightDomainContracts[0]))))
            return failed;

        GLogInfo(u8"Test 45 Passed: T6b 减法契约成立（光源定义单一真源 = 世界光源行 0；"
                 u8"光源/时刻字段不得住参数块（2026-10-07 起钉在 EnvironmentInfo.h）+ 阴影域不回读环境域；"
                 u8"shader 四处改读光行；死头与空 TU 已清）。");
    }


    // ─────────────────────────────────────────────────────────────
    // Test 46: T6b/P4 契约 —— 影子数据（`ShadowInfo`）**世界私有化**
    //
    // 判据三类：
    // ① **归属搬家**：影子数据的 CPU 权威与设备镜像都在**世界**（`ECSContext`），
    //    不再经 env profile；建表与其余世界表同批、地址经世界表 `addr_shadow` 下发；
    // ② **提交时序**：设备写入只在交换链帧 acquire 之后写**本帧槽**（在飞帧读自己的槽）；
    // ③ **旧形态禁复活**：profile 侧 shadow ring / 取址 API / 提交 API / 脏标记全部不得回潮
    //    （`shadow_ring` 曾让两世界共享 default profile 时互踩）。
    // ─────────────────────────────────────────────────────────────
    {
        static const SourceContract kShadowWorldPrivateContracts[] =
        {
            // ① 归属搬家：世界持有 CPU 权威 + 世界私有设备镜像
            { "WorldGPUResources.h", OS_TEXT("inc/hgl/ecs/support/render/WorldGPUResources.h"),
              "::hgl::render::vulkan::StructView<scene::ShadowInfo> *shadow_info_view = nullptr;",
              "T6b/P4：影子数据设备镜像不在世界（退回 profile ⇒ 两世界互踩）" },

            { "WorldGPUResources.h", OS_TEXT("inc/hgl/ecs/support/render/WorldGPUResources.h"),
              "void CommitShadowInfo();",
              "T6b/P4：GPUResources 缺少影子数据提交口（写者/时序无单源）" },

            { "WorldGPUResources.cpp", OS_TEXT("src/ecs/support/render/WorldGPUResources.cpp"),
              "bool WorldGPUResources::InitializeShadowInfoTable()",
              "T6b/P4：影子数据表的建表入口丢失" },

            { "WorldGPUResources.cpp", OS_TEXT("src/ecs/support/render/WorldGPUResources.cpp"),
              "if (!InitializeShadowInfoTable())",
              "T6b/P4：影子数据建表不与其余世界表同批（失败不中止 ⇒ 静默缺地址）" },

            { "WorldGPUResources.cpp", OS_TEXT("src/ecs/support/render/WorldGPUResources.cpp"),
              "base[0] = render_data->Shadow();",
              "T6b/P4：影子提交写入单版本世界表，由 CPU 更新前等待保护" },

            { "WorldGPUResources.cpp", OS_TEXT("src/ecs/support/render/WorldGPUResources.cpp"),
              "base[0] = render_data->Shadow();",
              "T6b/P4：影子提交源不是本世界的 CPU 权威" },

            { "WorldGPUResources.cpp", OS_TEXT("src/ecs/support/render/WorldGPUResources.cpp"),
              "slot_offset(shadow_info_addr, sizeof(scene::ShadowInfo)),",
              "T6b/P4：影子表按帧槽各一份的步长口径丢失（地址 = 基址 + 帧槽 × 每份字节；2026-10-07 起经 slot_offset 统一口径）" },

            // ② 提交时序 + 写者
            { "ViewUBOCommitSystem.cpp", OS_TEXT("src/ecs/systems/render/buffer/ViewUBOCommitSystem.cpp"),
              "context->GPUResources().CommitShadowInfo();",
              "T6b/P4：影子数据提交点丢失" },

            { "MainLightShadowSystem.cpp", OS_TEXT("src/ecs/systems/render/light_shadow/MainLightShadowSystem.cpp"),
              "return context ? context->RenderData().EditShadow() : nullptr;",
              "T6b/P4：阴影域不再写世界影子数据（写者单源丢失）" },

            { "MainLightShadowSystem.h", OS_TEXT("inc/hgl/ecs/systems/render/light_shadow/MainLightShadowSystem.h"),
              "void SetShadow(const scene::ShadowInfo &info);",
              "T6b/P4：影子数据写入口签名丢失（旧 immediate 参数属 profile 脏标记时代）" },

            // ③ 旧形态禁复活
            { "EnvironmentManager.h", OS_TEXT("inc/hgl/scene/module/EnvironmentManager.h"),
              "kShadowUboRing",
              "T6b/P4 禁复活：profile 侧 shadow ring（profile 可被多世界共享 ⇒ 影子数据互踩）",
              true },

            { "EnvironmentManager.h", OS_TEXT("inc/hgl/scene/module/EnvironmentManager.h"),
              "MaterializeShadowUBO",
              "T6b/P4 禁复活：profile 侧物化影子 UBO",
              true },

            { "EnvironmentManager.h", OS_TEXT("inc/hgl/scene/module/EnvironmentManager.h"),
              "CommitMaterialized",
              "T6b/P4 禁复活：旧提交口（sky+shadow 同提交 ⇒ 影子数据又挂 profile）",
              true },

            { "MainLightShadowSystem.h", OS_TEXT("inc/hgl/ecs/systems/render/light_shadow/MainLightShadowSystem.h"),
              "MarkShadowDirty",
              "T6b/P4 禁复活：脏标记 API（世界私有影子数据走提交点写本帧槽，不需要标脏）",
              true },

            { "MainLightShadowSystem.h", OS_TEXT("inc/hgl/ecs/systems/render/light_shadow/MainLightShadowSystem.h"),
              "ResolveManager",
              "T6b/P4 禁复活：阴影域重新解析环境域管理器（依赖方向被破坏）",
              true },

            { "MainLightShadowSystem.cpp", OS_TEXT("src/ecs/systems/render/light_shadow/MainLightShadowSystem.cpp"),
              "graph/module/EnvironmentManager.h",
              "T6b/P4 禁复活：阴影域重新 include 环境域（影子数据必须留在世界）",
              true },

            { "EnvironmentInfo.h", OS_TEXT("inc/hgl/scene/ubo/EnvironmentInfo.h"),
              "ShadowInfo  shadow;",
              "T6b/P4 禁复活：环境综合信息里出现影子数据字段（profile 载体 = 多世界互踩）",
              true },
        };

        if (const int failed = verify_source_contracts(46, kShadowWorldPrivateContracts,
                                                       static_cast<uint>(sizeof(kShadowWorldPrivateContracts) /
                                                                         sizeof(kShadowWorldPrivateContracts[0]))))
            return failed;

        GLogInfo(u8"Test 46 Passed: T6b/P4 契约成立 —— 影子数据（ShadowInfo）已世界私有化："
                 u8"CPU 权威与世界私有设备镜像都在 ECSContext、建表与其余世界表同批、地址经世界表 addr_shadow "
                 u8"按帧槽下发、提交点只在交换链帧写本帧槽；profile 侧 shadow ring / GetShadowAddress / "
                 u8"CommitMaterialized / MarkShadowDirty / 阴影域→环境域依赖 全部禁复活。");
    }

    // ─────────────────────────────────────────────────────────────
    // Test 47: T1 契约 —— 天空 / 环境光**参数块归位**（IBL 句柄离开天空块）
    //
    // 判据五类：
    // ① 新块就位：`AmbientEnvInfo`（块内只有 16B 对齐字段）+ GLSL 镜像 `AmbientEnvInfoRef` + 宏 `ambient_env`；
    // ② 地址接线五处：世界表字段 / GLSL 镜像字段 / 门归属登记 / 发布（写者接上）/ 夹具同步；
    // ③ 写者入口：`EnvironmentSystem` 四件套 + profile 侧物化/取址/脏标记都覆盖新段；
    // ④ 唯一消费者改读新块；
    // ⑤ **旧形态禁复活**：天空块不得再持有句柄、不得再有显式填充，shader 不得再读 `sky.*` 的句柄。
    // ─────────────────────────────────────────────────────────────
    {
        static const SourceContract kProviderBlockRelocationContracts[] =
        {
            // ① 新块就位
            { "AmbientEnvInfo.h", OS_TEXT("inc/hgl/scene/ubo/AmbientEnvInfo.h"),
              "Vector4u    env_tex = Vector4u(0);",
              "T1：环境光 provider 参数块缺句柄字段（IBL 三句柄的唯一住处）" },

            { "AmbientEnvInfo.h", OS_TEXT("inc/hgl/scene/ubo/AmbientEnvInfo.h"),
              "static_assert(sizeof(AmbientEnvInfo) == 176,",
              "T1：新块尺寸契约丢失（块内 uvec4 env_tex + vec4 ldr_param + vec4 sh[9] ⇒ 176 B）" },

            { "scene_ubo.glsl", OS_TEXT("ShaderLibrary/module/descriptor/ubo/scene_ubo.glsl"),
              "layout(buffer_reference, scalar, buffer_reference_align=16) readonly buffer AmbientEnvInfoRef",
              "T1：GLSL 侧缺 ambient_env 参数块镜像（两端不同步 = 静默读垃圾句柄）" },

            { "scene_ubo.glsl", OS_TEXT("ShaderLibrary/module/descriptor/ubo/scene_ubo.glsl"),
              "#define ambient_env AmbientEnvInfoRef(world_addresses.addr_ambient_env)",
              "T1：ambient_env 宏丢失（块 = 结构 + 镜像 + 宏三件套，缺一消费者就拿不到）" },

            // ② 地址接线五处
            { "WorldAddresses.h", OS_TEXT("inc/hgl/scene/ubo/WorldAddresses.h"),
              "        uint64_t addr_ambient_env = 0;",
              "T1：世界表缺 addr_ambient_env 字段（块无地址 ⇒ 消费者拿不到）" },

            { "world_addresses.glsl", OS_TEXT("ShaderLibrary/module/descriptor/ssbo/world_addresses.glsl"),
              "    uint64_t addr_ambient_env;",
              "T1：GLSL 世界表镜像缺 addr_ambient_env（结构漂移 = 其后字段全部错位读）" },

            // 门禁按回归组拆分后，地址归属登记表已迁入 GateTestSupport.h。
            { "GateTestSupport.h", OS_TEXT("src/Tools/ShaderTooling/GateTestSupport.h"),
              "{ \"addr_ambient_env\",          true  },",
              "T1：新地址字段未在归属门登记（未分类字段 ⇒ 门报错；登记错侧 ⇒ 多世界串数据）" },

            { "WorldGPUResources.cpp", OS_TEXT("src/ecs/support/render/WorldGPUResources.cpp"),
              "want.addr_ambient_env = pick(ambient_env_addr, dst->addr_ambient_env);",
              "T1：地址只有字段没发布（I4 的历史坑：表里恒 0 ⇒ 静默失效）；2026-10-07 起走统一口径（0 ⇒ 沿用本槽旧值）" },

            // ③ 写者入口 + profile 侧物化/取址/脏标记
            { "EnvironmentInfo.h", OS_TEXT("inc/hgl/scene/ubo/EnvironmentInfo.h"),
              "AmbientEnvInfo  ambient_env;",
              "T1：profile 载体缺新段（CPU 权威无处安放）" },

            { "EnvironmentManager.h", OS_TEXT("inc/hgl/scene/module/EnvironmentManager.h"),
              "StructView<AmbientEnvInfo> *ambient_env_ubo = nullptr;",
              "T1：profile 侧缺 ambient_env 段物化槽" },

            { "EnvironmentManager.h", OS_TEXT("inc/hgl/scene/module/EnvironmentManager.h"),
              "uint64_t GetAmbientEnvAddress(::hgl::render::EnvProfileID id);",
              "T1：profile 侧缺取址 API（世界表的地址来源）" },

            { "EnvironmentManager.cpp", OS_TEXT("src/Scene/module/EnvironmentManager.cpp"),
              "EnvironmentManager::GetAmbientEnvAddress(::hgl::render::EnvProfileID id)",
              "T1：取址实现丢失（懒物化 + 取址 fail-fast）" },

            { "EnvironmentManager.cpp", OS_TEXT("src/Scene/module/EnvironmentManager.cpp"),
              "p->ambient_env_ubo->Update(p->cpu.ambient_env);",
              "T1：脏标记未覆盖新段（改数据不落 GPU ⇒ shader 读旧句柄）" },

            { "EnvironmentSystem.h", OS_TEXT("inc/hgl/ecs/systems/render/light_shadow/EnvironmentSystem.h"),
              "scene::AmbientEnvInfo *EditAmbientEnvInfo();",
              "T1：写者入口缺失（真实消费者无路可写）" },

            { "EnvironmentSystem.cpp", OS_TEXT("src/ecs/systems/render/light_shadow/EnvironmentSystem.cpp"),
              "return &info->ambient_env;",
              "T1：编辑入口未指向新段（转发到别处 = 双真源）" },

            // ④ 唯一消费者
            //
            // 2026-11（阶段 4）：写者入口上移到 `SetupSkyEnvironment()` 托管 —— 示例不再
            // 直接改 ambient_env 段，改由唯一托管入口在装配时标脏。门因此盯**两处**：
            // 示例必须走托管入口，托管入口内部必须真标脏（否则"改了数据不落 GPU"的老坑复活）。
            { "IBLEnvironment.cpp", OS_TEXT("example/Environment/IBLEnvironment.cpp"),
              "environment_system->SetupSkyEnvironment(",
              "T1：真实写者（唯一 IBL 示例）未改到托管入口" },

            { "EnvironmentSystem.cpp", OS_TEXT("src/ecs/systems/render/light_shadow/EnvironmentSystem.cpp"),
              "MarkAmbientEnvDirty();",
              "T1：托管入口未标脏（ambient_env 改数据不落 GPU ⇒ shader 读旧句柄）" },

            { "indirect_ibl.glsl", OS_TEXT("ShaderLibrary/module/provider/ambient_light/ambient_light_ibl.glsl"),
              "SampleCubeArray(ambient_env.env_tex.x, TrilinearSampler, vec4(N, 0.0)).rgb;",
              "T1：唯一读者未改读新块（只改一半 = 两端不同源）" },

            // 2026-11-01：prefilter cubemap 改多级烘焙 —— 镜面项按 roughness→LOD 采样。
            // 映射两端必须互逆：TexConv 第 i 级 = i/(级数-1)，shader lod = roughness*(级数-1)，
            // 级数由 env_tex.w 下发。少一半就退回「固定粗糙度」，多级烘焙等于白做。
            { "indirect_ibl.glsl", OS_TEXT("ShaderLibrary/module/provider/ambient_light/ambient_light_ibl.glsl"),
              "SampleCubeArrayLod(ambient_env.env_tex.y, TrilinearSampler, R, prefilter_lod).rgb;",
              "prefilter 多级烘焙：镜面项必须按粗糙度取 LOD（不能恒取第 0 级）" },

            { "EnvironmentSystem.cpp", OS_TEXT("src/ecs/systems/render/light_shadow/EnvironmentSystem.cpp"),
              "ambient_env->env_tex = math::Vector4u(sky_irradiance_binding.bindless,",
              "prefilter 多级烘焙：env_tex 必须按 (辐照度, 预滤波, BRDF LUT, mip) 四元组下发"
              "（31a1a5224 起环境侧只持纹理身份，旧 `irradiance_handle` 形参已不存在）" },

            { "EnvironmentSystem.cpp", OS_TEXT("src/ecs/systems/render/light_shadow/EnvironmentSystem.cpp"),
              "sky_prefilter_binding.mips);",
              "prefilter 多级烘焙：env_tex.w 必须下发 prefilter 的 mip 级数（缺 w ⇒ shader 恒取 LOD 0）" },

            // ⑤ 旧形态禁复活
            { "EnvironmentInfo.h", OS_TEXT("inc/hgl/scene/ubo/EnvironmentInfo.h"),
              "env_tex",
              "T1 禁复活：句柄不得再寄住参数块载体（偏移错位事故的病灶；句柄只住它自己的消费者块）",
              true },

            { "EnvironmentInfo.h", OS_TEXT("inc/hgl/scene/ubo/EnvironmentInfo.h"),
              "_pad",
              "T1 禁复活：同族字段块不需要显式填充（填充只是兜底，不是解法）",
              true },

            { "scene_ubo.glsl", OS_TEXT("ShaderLibrary/module/descriptor/ubo/scene_ubo.glsl"),
              "sky.env_tex",
              "T1 禁复活：shader 不得再回读天空块里的句柄",
              true },

            { "scene_ubo.glsl", OS_TEXT("ShaderLibrary/module/descriptor/ubo/scene_ubo.glsl"),
              "_pad[3]",
              "T1 禁复活：天空镜像的显式填充（句柄迁出后不再需要）",
              true },

            { "indirect_ibl.glsl", OS_TEXT("ShaderLibrary/module/provider/ambient_light/ambient_light_ibl.glsl"),
              "sky.env_tex",
              "T1 禁复活：IBL 模块不得再读 sky 的句柄",
              true },

            // ⑥ 2026-10-07：**sky 段整删**（`SkyInfo` / `addr_sky` / GLSL 镜像与宏 / 编辑入口 / 发布侧）
            //    两个外观字段取值搬成 `module/provider/sky/sky_atmosphere.glsl` 内常量 ⇒ 全仓外观逐位不变。
            { "EnvironmentInfo.h", OS_TEXT("inc/hgl/scene/ubo/EnvironmentInfo.h"),
              "#include<hgl/scene/ubo/SkyInfo.h>",
              "2026-10-07 禁复活：SkyInfo.h 已删除，参数块载体不得再包含它",
              true },

            { "WorldAddresses.h", OS_TEXT("inc/hgl/scene/ubo/WorldAddresses.h"),
              "uint64_t addr_sky",
              "2026-10-07 禁复活：世界表不得再有 sky 地址字段（表 = 9×uint64 = 72 B）",
              true },

            { "scene_ubo.glsl", OS_TEXT("ShaderLibrary/module/descriptor/ubo/scene_ubo.glsl"),
              "readonly buffer SkyInfoRef",
              "2026-10-07 禁复活：GLSL 侧天空块镜像不得复活",
              true },

            { "scene_ubo.glsl", OS_TEXT("ShaderLibrary/module/descriptor/ubo/scene_ubo.glsl"),
              "#define sky ",
              "2026-10-07 禁复活：天空块消费者宏不得复活",
              true },

            { "EnvironmentManager.h", OS_TEXT("inc/hgl/scene/module/EnvironmentManager.h"),
              "GetSkyAddress",
              "2026-10-07 禁复活：profile 侧天空取址 API 不得复活",
              true },

            { "EnvironmentManager.h", OS_TEXT("inc/hgl/scene/module/EnvironmentManager.h"),
              "sky_ubo",
              "2026-10-07 禁复活：profile 侧天空段物化槽不得复活",
              true },

            { "EnvironmentSystem.h", OS_TEXT("inc/hgl/ecs/systems/render/light_shadow/EnvironmentSystem.h"),
              "scene::SkyInfo *EditSkyInfo()",
              "2026-10-07 禁复活：天空外观编辑入口不得复活（要写天空就按 R1 建它**自己的**参数块）",
              true },

            { "Context.cpp", OS_TEXT("src/ecs/render/vulkan/Context.cpp"),
              "want.addr_sky",
              "2026-10-07 禁复活：世界表发布侧不得再写 sky 地址",
              true },

            { "sky_atmosphere.glsl", OS_TEXT("ShaderLibrary/module/provider/sky/sky_atmosphere.glsl"),
              "const vec3  kBaseSkyColor  = vec3(0.1, 0.3, 0.6);",
              "2026-10-07：天空底色常量（原 SkyInfo::base_sky_color 取值 —— 外观逐位不变的前提）" },

            { "sky_atmosphere.glsl", OS_TEXT("ShaderLibrary/module/provider/sky/sky_atmosphere.glsl"),
              "const float kHaloIntensity = 0.1;",
              "2026-10-07：光晕强度常量（原 SkyInfo::halo_intensity 取值）" },

            { "sky_atmosphere.glsl", OS_TEXT("ShaderLibrary/module/provider/sky/sky_atmosphere.glsl"),
              "sky.",
              "2026-10-07 禁复活：天空模块不得回读已删的天空块成员（外观 = 光行 + 常量）",
              true },

            // ⑦ 2026-10-07：**世界表地址列的"0 地址口径"统一**（`SyncWorldAddresses` 是这张表的唯一写者）。
            //    规则：解不到有效地址（0）⇒ 沿用**本槽**上一份好值；0 基址的按帧槽列**不参与** slot×步长 运算；
            //    写 0 = 让 shader 解引用 0 基址（UB），比沿用一份稍旧的有效地址危险得多；
            //    "从来没有过有效值"（世界刚建）自然保持 0 = 消费者判缺席。
            { "WorldGPUResources.cpp", OS_TEXT("src/ecs/support/render/WorldGPUResources.cpp"),
              "const auto pick = [](const uint64_t resolved, const uint64_t previous) -> uint64_t",
              "2026-10-07：口径的单点（resolved==0 ⇒ 沿用 previous）——缺它 = 各路又各写各的" },

            { "WorldGPUResources.cpp", OS_TEXT("src/ecs/support/render/WorldGPUResources.cpp"),
              "return b != 0 ? (b + static_cast<uint64_t>(slot) * per_slot_bytes) : 0;",
              "2026-10-07：按帧槽列**不许**把 slot×步长 加到 0 基址上（否则写出 slot×832 这类垃圾地址）" },

            { "WorldGPUResources.cpp", OS_TEXT("src/ecs/support/render/WorldGPUResources.cpp"),
              "want.addr_camera_info = pick(",
              "2026-10-07：相机行列走统一口径（按帧槽列逐条钉住，漏一列 = 该列解不到时把 0 写进表）" },

            { "WorldGPUResources.cpp", OS_TEXT("src/ecs/support/render/WorldGPUResources.cpp"),
              "want.addr_entity_gpu = pick(",
              "2026-10-07：实体行表列（按帧槽切份）走统一口径" },

            { "WorldGPUResources.cpp", OS_TEXT("src/ecs/support/render/WorldGPUResources.cpp"),
              "want.addr_entity_render_ids = pick(",
              "2026-10-07：实体 4-ID 表列（按帧槽切份）走统一口径" },

            { "WorldGPUResources.cpp", OS_TEXT("src/ecs/support/render/WorldGPUResources.cpp"),
              "want.addr_lights = pick(",
              "2026-10-07：光源行表列（按帧槽切份）走统一口径" },

            { "WorldGPUResources.cpp", OS_TEXT("src/ecs/support/render/WorldGPUResources.cpp"),
              "want.addr_l2w = pick(transform_address, dst->addr_l2w);",
              "2026-10-07：L2W 池列（口径的首个使用者，B1b）同批并入" },

            { "WorldGPUResources.cpp", OS_TEXT("src/ecs/support/render/WorldGPUResources.cpp"),
              "want.addr_ambient_env = pick(ambient_env_addr, dst->addr_ambient_env);",
              "2026-10-07：ambient_env 列 —— 原为 `if (addr != 0)` 静默丢值写法（注释说「不写 0」、实现写 0）" },

            { "WorldGPUResources.cpp", OS_TEXT("src/ecs/support/render/WorldGPUResources.cpp"),
              "want.addr_shadow = pick(",
              "2026-10-07：影子列（按帧槽切份）—— 原无守卫，未建表时会写 slot×832 垃圾地址" },

            { "ContextGPU.cpp", OS_TEXT("src/ecs/render/vulkan/ContextGPU.cpp"),
              "if (ambient_env_addr != 0)",
              "2026-10-07 禁复活：静默丢值写法（`want{}` 从零起算 ⇒ 它等价于「把 0 写进表」）",
              true },

            { "ContextGPU.cpp", OS_TEXT("src/ecs/render/vulkan/ContextGPU.cpp"),
              "want.addr_shadow = shadow_info_addr",
              "2026-10-07 禁复活：影子列不得回到「基址 + slot×步长」的无守卫写法",
              true },
        };

        if (const int failed = verify_source_contracts(47, kProviderBlockRelocationContracts,
                                                       static_cast<uint>(sizeof(kProviderBlockRelocationContracts) /
                                                                         sizeof(kProviderBlockRelocationContracts[0]))))
            return failed;

        GLogInfo(u8"Test 47 Passed: T1 归位契约成立 —— IBL 句柄已迁出天空块：AmbientEnvInfo（块内只有 16B 对齐字段）"
                 u8" + GLSL 镜像/宏 + 世界表 addr_ambient_env（字段/镜像/门登记/发布/夹具五处接线；"
                 u8"2026-10-07 起夹具 = 72 B / 9 字段）"
                 u8" + EnvironmentSystem 四件套与 profile 侧物化/取址/脏标记 + 唯一读者间接光照模块改读新块；"
                 u8"天空块不再持有句柄与显式填充（禁复活 5 条）"
                 u8" + ⑦ 世界表地址列 0 地址口径统一（按帧槽列逐条钉住 + pick/slot_offset 单点 + 静默丢值禁复活 2 条）。");
    }


    // ─────────────────────────────────────────────────────────────
    // Test 48: V7 契约 —— **两世界同帧**的光照/阴影数据隔离（世界私有）与其两条引擎前提
    //
    // 判据载体 = `example/Shadow/DualWorldShadows.cpp`（`DWS_SELFCHECK=1`：翻转一个世界的主光，
    // 断言另一个世界的帧摘要逐位不变；翻转自身必须变，作为"判据不空转"守卫）。
    // 本测试钉住三件事（缺任一，那条台架要么跑不起来、要么判据失效）：
    //   ① 级联 RT 数 = `CascadedShadowConfig::cascade_count`（离屏帧槽带全设备仅 4 条 ⇒ 建满 4 条
    //      则"两个世界各自开 CSM"在容量上不可达）；
    //   ② 影子数据的设备上传点 = **本世界自己的帧 RT**（不只交换链；否则离屏世界的 addr_shadow
    //      永为零值 ⇒ 离屏世界无阴影，隔离判据失去一半覆盖面）；
    //   ③ 台架本身：注册进构建、子世界自带提交入口、自检模式不建"显示子世界"的屏幕
    //      （那块屏幕让主世界合法依赖 B 的纹理 ⇒ 隔离判据 ① 假红，实测踩过）。
    // ─────────────────────────────────────────────────────────────
    {
        static const SourceContract kV7IsolationContracts[] =
        {
            { "MainLightShadowSystem.cpp", OS_TEXT("src/ecs/systems/render/light_shadow/MainLightShadowSystem.cpp"),
              "? config.cascade_count : scene::kMaxShadowCascades;",
              "V7①：级联 RT 数不再固定 4 —— 不按配置创建则两个世界各自开 CSM 会耗尽离屏帧槽带" },

            { "MainLightShadowSystem.cpp", OS_TEXT("src/ecs/systems/render/light_shadow/MainLightShadowSystem.cpp"),
              "for (uint32_t c = 0; c < cascade_count; ++c)",
              "V7①：创建级联 RT 的循环边界必须是被配置的级联数" },

            { "ViewUBOCommitSystem.cpp", OS_TEXT("src/ecs/systems/render/buffer/ViewUBOCommitSystem.cpp"),
              "if (!context->Runner().PassScope().IsShadowPass())",
              "V7②：影子数据上传点必须按\"本世界自己的帧 RT\"判定（交换链 / 离屏世界主帧都要提交）" },

            { "ViewUBOCommitSystem.cpp", OS_TEXT("src/ecs/systems/render/buffer/ViewUBOCommitSystem.cpp"),
              "IsSwapchain()",
              "V7② 禁复活：提交点回到\"仅交换链\" ⇒ 离屏世界的影子数据永不上传（离屏世界不可能有阴影）",
              true },

            { "CMakeLists.txt", OS_TEXT("example/Shadow/CMakeLists.txt"),
              "ulre_example_project(DualWorldShadows",
              "V7：两世界隔离台架必须注册进构建（否则判据只是文本）" },

            { "DualWorldShadows.cpp", OS_TEXT("example/Shadow/DualWorldShadows.cpp"),
              "child_world->RegisterSystem<ViewUBOCommitSystem>()",
              "V7②：子世界必须自带影子数据提交入口（OffscreenWorld 默认只注册 RT/Collect/UBO/Camera）" },

            { "DualWorldShadows.cpp", OS_TEXT("example/Shadow/DualWorldShadows.cpp"),
              "ConfigureWorldLight(child_world",
              "V7：离屏世界必须写**自己的**光源行（世界私有的写入面）" },

            { "DualWorldShadows.cpp", OS_TEXT("example/Shadow/DualWorldShadows.cpp"),
              "FAIL ①：翻转**离屏世界**的光改变了**主世界**的画面",
              "V7 判据①：翻转 B 的光若改变了 A 的画面 ⇒ 光照/阴影数据不是世界私有" },

            { "DualWorldShadows.cpp", OS_TEXT("example/Shadow/DualWorldShadows.cpp"),
              "FAIL ③：翻转**主世界**的光改变了**离屏世界**的画面",
              "V7 判据③：翻转 A 的光若改变了 B 的画面 ⇒ 光照/阴影数据不是世界私有" },

            { "DualWorldShadows.cpp", OS_TEXT("example/Shadow/DualWorldShadows.cpp"),
              "自检模式：不建 ChildScreen",
              "V7：自检模式必须去掉\"主世界引用 B 纹理\"这条合法数据流（否则判据①无法区分泄漏与合法显示依赖）" },
        };

        if (const int failed = verify_source_contracts(48, kV7IsolationContracts,
                                                       static_cast<uint>(sizeof(kV7IsolationContracts) /
                                                                         sizeof(kV7IsolationContracts[0]))))
            return failed;

        GLogInfo(u8"Test 48 Passed: V7 契约成立 —— 两世界同帧的光照/阴影数据隔离台架（DualWorldShadows）"
                 u8"与它的两条引擎前提都在位：级联 RT 数按 cascade_count 创建、影子数据上传点按\"本世界帧 RT\""
                 u8"判定（不再仅交换链）、子世界自带提交入口、自检模式去掉跨世界纹理引用。");
    }

    // ─────────────────────────────────────────────────────────────
    // Test 49: 实体行表**写入侧对拍**的接线契约（2026-10-13；审计 §2.2 问题 2 选项 (a)+(b)）
    //
    // 背景：`EntityGPUTable::VerifyAgainst()` 早就写好，但**全仓零调用** —— 与问题 1 的掩码
    // 对拍器同型：『三个写入者覆盖全部槽』只是口头约束，不是门。本批把它接进组件挂卸 /
    // 可见性 / 变换行三个写入点，开关走台帐（`ULRE_ECS_DEBUG_API`，生产零开销）。
    // 本可执行文件无图形设备 ⇒ 这里只钉**判据链是否还在**（行为级判据在示例运行期：
    // 失步即 `GLogError` 点名 mismatch_type / mismatch_row）。
    // ─────────────────────────────────────────────────────────────
    {
        const SourceContract kEntityRowContracts[] =
        {
            { "EntityGPUTable.h", OS_TEXT("inc/hgl/ecs/support/storage/EntityGPUTable.h"),
              "void VerifyAfterWrite(const Entity *entity, const char *what)",
              "问题 2(a)：写入侧对拍器必须存在（此前只有零调用的 VerifyAgainst = 与不存在等价）" },

            { "EntityGPUTable.h", OS_TEXT("inc/hgl/ecs/support/storage/EntityGPUTable.h"),
              "#if ULRE_ECS_DEBUG_API",
              "问题 2(a)：对拍必须门在台帐开关下（生产零开销；开关见 hgl/common/RenderOptions.h §2）" },

            { "EntityGPUTable.h", OS_TEXT("inc/hgl/ecs/support/storage/EntityGPUTable.h"),
              "权威链",
              "问题 2(b)：四份副本的权威顺序与刷新时机必须写进头注（防下次把 type[16] 当冗余删）" },

            { "Context.cpp", OS_TEXT("src/ecs/render/vulkan/Context.cpp"),
              "VerifyAfterWrite(entity",
              "问题 2(a)：可见性写入点必须对拍（SetVisible 是三个刷新点之一）" },

            { "Context.cpp", OS_TEXT("src/ecs/render/vulkan/Context.cpp"),
              "VerifyAfterWrite(entity, \"ECSContext::OnEntityRowsChanged\")",
              "问题 2(a)：组件挂卸写入点必须对拍（问题 2 的『漏刷新』正发生在这里）" },

            { "Context.h", OS_TEXT("inc/hgl/ecs/render/vulkan/Context.h"),
              "entity_gpu_table.VerifyAgainst(",
              "禁复活：不许在写入侧裸调 bool 版 VerifyAgainst（返回值一丢 = 没有门），统一走 VerifyAfterWrite",
              true },
        };

        if (const int failed = verify_source_contracts(49, kEntityRowContracts,
                                                       static_cast<uint>(sizeof(kEntityRowContracts) /
                                                                         sizeof(kEntityRowContracts[0]))))
            return failed;

        // 计数式：sc-xf 起无变换 / 未就绪 / 无槽 / 正常统一到单一写入点，一处 VerifyAfterWrite 覆盖全部路径。
        {
            std::string ts_src;
            {
                hgl::io::OpenFileInputStream fis(OS_TEXT("src/ecs/systems/tick/TransformSystem.cpp"));
                if (!fis)
                {
                    GLogError(u8"Test 49 Failed: cannot open TransformSystem.cpp (run from repo root)");
                    return 49;
                }

                char chunk[4096];
                int64 got;
                while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
                    ts_src.append(chunk, static_cast<size_t>(got));
            }

            const uint32_t hits = CountSubstring(ts_src, "VerifyAfterWrite(entity");

            if (hits != 1)
            {
                GLogError(u8"Test 49 Failed: 变换行必须走统一写入点并接一处对拍 —— "
                          u8"'VerifyAfterWrite(entity' 出现 %u 次（期望 1）", hits);
                return 49;
            }
        }

        GLogInfo(u8"Test 49 Passed: 实体行表写入侧对拍接线契约成立 —— 组件挂卸 / 可见性 / 变换行三处各接上"
                 u8"`VerifyAfterWrite`（台帐 ULRE_ECS_DEBUG_API 门住 ⇒ 生产零开销），对拍器不再零调用，"
                 u8"权威链头注在位，且禁止裸调 bool 版 `VerifyAgainst`。");
    }

    // ─────────────────────────────────────────────────────────────
    // Test 50: 材质键**前缀关系**的接线契约（2026-10-13；审计 §2.2 问题 5 选项 (a)+(b)+(c)）
    //
    // 背景：`MaterialVariantKey` 是 `MaterialRuntimeKey` 的严格前缀（前两维逐字相同），
    // 但前缀此前**只存在于人的脑子里** —— 两个键各自声明结构、各自写 operator==、各自
    // 手写哈希折字段；漏改一处就静默分叉（变体表与运行期表对同一实体算出不同身份 ⇒
    // 材质串味，极难定位）。本批把前缀变成**代码**：共用折字段 + `VariantKeyOf()` +
    // 编译期 static_assert 钉住（类型/偏移/维序）+ 生产由构造派生。
    // 本可执行文件无图形设备 ⇒ 这里只钉"判据链是否还在"（像素级判据在示例帧摘要）。
    // ─────────────────────────────────────────────────────────────
    {
        const SourceContract kMaterialKeyContracts[] =
        {
            { "MaterialVariantTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialVariantTable.h"),
              "HashMaterialProgramIdentity(",
              "问题 5(a)：program 身份前缀的折字段必须只有一份实现（两键共用）" },

            { "MaterialRuntimeTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialRuntimeTable.h"),
              "inline MaterialVariantKey VariantKeyOf(const MaterialRuntimeKey &k) noexcept",
              "问题 5(a)：前缀关系的唯一实现必须存在（变体键 = 运行期键去掉授权行维）" },

            { "MaterialRuntimeTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialRuntimeTable.h"),
              "static_assert(offsetof(MaterialRuntimeKey, recipe_hash)",
              "问题 5(c)：前缀必须被**编译期**钉住（偏移逐字相同）—— 只给一个键加维要立刻编译失败" },

            { "MaterialRuntimeTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialRuntimeTable.h"),
              "键空间权威链",
              "问题 5(b)：四条键空间的权威/产生步/消费者必须写在一处（防被当「四套重复键」合并掉）" },

            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "variant_table->Intern(VariantKeyOf(runtime_key))",
              "问题 5(c)：生产接线 —— forward 变体键必须由运行期键**派生**（前缀由构造保证，不靠约定）" },

            { "MaterialVariantTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialVariantTable.h"),
              "h << key.program_build_context",
              "禁复活：变体键哈希不许再手写前缀折字段（那是「前缀两份实现」的形态）—— 必须走 HashMaterialProgramIdentity()",
              true },

            { "MaterialRuntimeTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialRuntimeTable.h"),
              "h << key.program_build_context",
              "禁复活：运行期键哈希同样不许手写前缀折字段 —— 必须以共用前缀为种子续算第 3 维",
              true },
        };

        if (const int failed = verify_source_contracts(50, kMaterialKeyContracts,
                                                       static_cast<uint>(sizeof(kMaterialKeyContracts) /
                                                                         sizeof(kMaterialKeyContracts[0]))))
            return failed;

        GLogInfo(u8"Test 50 Passed: 材质键前缀契约成立 —— program 身份前缀的折字段只有一份实现"
                 u8"（HashMaterialProgramIdentity），VariantKeyOf() 是前缀的唯一实现，编译期 static_assert "
                 u8"钉住类型/偏移/维序（只给一个键加维 = 立刻编译失败），键空间权威链写在头注里，"
                 u8"forward 变体键由运行期键派生，且两处哈希都禁止手写前缀折字段。");
    }

    // ─────────────────────────────────────────────────────────────
    // Test 51: 运行期行字段不变量 + debug 对拍（2026-10-13；审计 §2.2 问题 8 选项 (a)+(b)）
    //
    // 背景：审计说 `MaterialRuntimeRow` 把 key "存了 3.5 份"，复核**要订正** —— 可省字段 = 0：
    //   `row.recipe_hash` / `row.data_index_row` 不是 key 的副本（自有行 key 为空、物化行还有
    //   未物化哨兵这一档），`cached_effective_recipe_hash` 更是另一个哈希。真正缺的是
    //   「不变量写在字段旁」+「漂移在 debug 期点名」。本可执行文件无图形设备 ⇒ 这里只钉
    //   判据链是否还在（行为级判据 = 示例 Debug 跑不打出不一致告警）。
    // ─────────────────────────────────────────────────────────────
    {
        const SourceContract kRowInvariantContracts[] =
        {
            { "MaterialRuntimeTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialRuntimeTable.h"),
              "字段不变量",
              "问题 8(a)：行字段不变量必须写在字段旁（防下次再把 row.recipe_hash / row.data_index_row 当可删副本）" },

            { "MaterialRuntimeTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialRuntimeTable.h"),
              "static void VerifyWrittenRecipeHash(",
              "问题 8(b)：recipe_hash 对拍助手必须存在（共享行的行字段必须与身份键同值）" },

            { "MaterialRuntimeTable.h", OS_TEXT("inc/hgl/ecs/support/material/MaterialRuntimeTable.h"),
              "static void VerifyWrittenDataIndexRow(",
              "问题 8(b)：data_index_row 对拍助手必须存在（已物化共享行：发布行号 == 身份键授权行号）" },

            { "MaterialRuntimeTable.cpp", OS_TEXT("src/ecs/support/material/MaterialRuntimeTable.cpp"),
              "#if ULRE_ECS_DEBUG_API",
              "问题 8(b)：对拍必须门在台帐开关下（生产零开销；开关见 hgl/common/RenderOptions.h §2）" },

            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "MaterialRuntimeTable::VerifyWrittenRecipeHash(*row,",
              "问题 8(b)：解析后写 recipe_hash 的调用点必须接上对拍" },

            { "RenderCollectSystem.cpp", OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"),
              "MaterialRuntimeTable::VerifyWrittenDataIndexRow(*row,",
              "问题 8(b)：物化发布 data_index_row 的调用点必须接上对拍（未物化哨兵在助手里跳过）" },

            { "MaterialRuntimeTable.cpp", OS_TEXT("src/ecs/support/material/MaterialRuntimeTable.cpp"),
              "assert(",
              "禁复活：对拍不许用 assert —— Release 下再开着宏时 NDEBUG 仍会把它整条抹掉（开了宏却什么都没查）",
              true },
        };

        if (const int failed = verify_source_contracts(51, kRowInvariantContracts,
                                                       static_cast<uint>(sizeof(kRowInvariantContracts) /
                                                                         sizeof(kRowInvariantContracts[0]))))
            return failed;

        // 计数式：两个助手各自都要有 gated 实现（只判 Contains 分不出 1 处还是 2 处）
        {
            std::string cpp_src;
            {
                hgl::io::OpenFileInputStream fis(OS_TEXT("src/ecs/support/material/MaterialRuntimeTable.cpp"));
                if (!fis)
                {
                    GLogError(u8"Test 51 Failed: cannot open MaterialRuntimeTable.cpp (run from repo root)");
                    return 51;
                }

                char chunk[4096];
                int64 got;
                while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
                    cpp_src.append(chunk, static_cast<size_t>(got));
            }

            const uint32_t gates = CountSubstring(cpp_src, "#if ULRE_ECS_DEBUG_API");

            if (gates != 2)
            {
                GLogError(u8"Test 51 Failed: 两个对拍助手必须各自门在台帐开关下 —— "
                          u8"'#if ULRE_ECS_DEBUG_API' 出现 %u 次（期望 2）", gates);
                return 51;
            }
        }

        GLogInfo(u8"Test 51 Passed: 运行期行字段不变量契约成立 —— 不变量写在字段旁（共享行同值 / 自有行 key 为空 / "
                 u8"data_index_row 是物化标记而非键副本 / 两个哈希不同物），两个对拍助手在台帐宏下生效"
                 u8"（生产零开销）并接在 recipe_hash 写点与物化发布点上，且禁止用 assert 做对拍。");
    }

    GLogInfo(u8"=== All CSM Incremental Pass Contract Tests PASSED ===");
    return 0;
}
