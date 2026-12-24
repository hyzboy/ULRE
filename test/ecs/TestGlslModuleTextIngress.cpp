// Device-free GLSL text-batch ingress: ordering, provenance, read/parse counts, and dependency finalization.
#include <hgl/mtl/GlslModuleRegistry.h>
#include <hgl/mtl/ShaderKeyUtility.h>
#include <hgl/shader/ShaderSemanticTypes.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/String.h>
#include <hgl/utf.h>

using namespace hgl;
using namespace hgl::mtl;

namespace
{
    int g_checks = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestGlslModuleTextIngress 失败: %s", what);
        }
        return ok;
    }

    AnsiString MakeModule(const char *name, const char *uses = nullptr, const char *include = nullptr)
    {
        AnsiString text("// @ulre begin\n// @ulre name ");
        text += name;
        text += "\n";
        if (uses)
        {
            text += "// @ulre uses ";
            text += uses;
            text += "\n";
        }
        text += "// @ulre end\n";
        if (include)
        {
            text += "#include <";
            text += include;
            text += ">\n";
        }
        return text;
    }

    GlslModuleTextInput *AddInput(ManagedArray<GlslModuleTextInput> &inputs,
                                  const char *include_path,
                                  const char *source_path,
                                  const AnsiString &text,
                                  const char *source_root = "/virtual/root",
                                  const bool readable = true)
    {
        GlslModuleTextInput *input = inputs.Create();
        if (!input)
            return nullptr;

        if (!input->text.Assign(text.c_str(), text.Length()))
        {
            input->readable = false;
            input->read_error = "shader source assignment failed";
            return input;
        }
        if (!input->include_path.Assign(include_path))
        {
            input->readable = false;
            input->read_error = "shader include path assignment failed";
            return input;
        }
        input->source_root = ToOSString(source_root);
        input->source_path = ToOSString(source_path);
        input->readable = readable;
        if (!readable)
            input->read_error = "simulated stream failure";
        return input;
    }

    bool SameText(const AnsiString &value, const char *expected)
    {
        return !value.IsEmpty() && value.Compare(expected) == 0;
    }

    bool SameText(const shader::ShaderIdentifier &value, const char *expected)
    {
        return !value.IsEmpty() && value.ToAnsiString().Compare(expected) == 0;
    }

    bool SameText(const shader::ShaderIncludePath &value, const char *expected)
    {
        return !value.IsEmpty() && value.ToAnsiString().Compare(expected) == 0;
    }

    bool SamePath(const OSString &value, const char *expected)
    {
        return !value.IsEmpty() && value == ToOSString(expected);
    }

    void CheckTypedSemanticBoundaries()
    {
        shader::ShaderSource source;
        Check(!source.Assign(nullptr, 3) && source.IsEmpty(),
              "ShaderSource 拒绝空指针");
        Check(!source.Assign("abc", -1) && source.IsEmpty(),
              "ShaderSource 拒绝负长度");
        Check(source.Assign("", 0) && source.IsEmpty(),
              "ShaderSource 接受显式空串");

        const char raw_source[] = {'a', 'b', '\0', 'c', 'd'};
        Check(source.Assign(raw_source, int(sizeof(raw_source)))
                  && source.Length() == int(sizeof(raw_source))
                  && source.ContainsNul() && !source.IsAbiSafe(),
              "ShaderSource 保留嵌入 NUL 并标记 ABI 不安全");
        Check(source.Assign(source.Data(), source.Length())
                  && source.Length() == int(sizeof(raw_source)),
              "ShaderSource 自别名赋值保留字节");
        const int source_length = source.Length();
        const char *const source_data = source.Data();
        const shader::ShaderSourceView short_view("ab", 2);
        Check(source.View() != short_view
                  && shader::ShaderSourceView(source_data, source_length) == source.View(),
              "ShaderSourceView 按长度比较而非在 NUL 截断");

        shader::ShaderIncludePath include_path;
        Check(!include_path.Assign(nullptr, 4) && include_path.IsEmpty(),
              "ShaderIncludePath 拒绝空指针");
        Check(!include_path.Assign("module\\provider.glsl", 0)
                  && include_path.IsEmpty(),
              "ShaderIncludePath 拒绝零长度");
        Check(!include_path.Assign("module/../provider.glsl", -1)
                  && include_path.IsEmpty(),
              "ShaderIncludePath 拒绝负长度");
        const char nul_path[] = {'a', '/', '\0', 'b'};
        Check(!include_path.Assign(nul_path, int(sizeof(nul_path)))
                  && include_path.IsEmpty(),
              "ShaderIncludePath 拒绝嵌入 NUL");
        Check(include_path.Assign("module\\sub//../provider.glsl")
                  && SameText(include_path, "module/provider.glsl"),
              "ShaderIncludePath 归一化分隔符、重复斜杠和 ..");
        if (!include_path.IsEmpty())
        {
            const AnsiString before = include_path.ToAnsiString();
            Check(include_path.Assign(include_path.Data(), include_path.Length())
                      && include_path.ToAnsiString() == before,
                  "ShaderIncludePath 自别名赋值保持归一化路径");
        }
        Check(!include_path.Assign("../escape.glsl") && include_path.IsEmpty(),
              "ShaderIncludePath 拒绝越界路径并清空旧值");
        Check(include_path.Assign("a/../b") && SameText(include_path, "b"),
              "ShaderIncludePath 归一首层 ..");
        Check(include_path.Assign("module/a/../b") && SameText(include_path, "module/b"),
              "ShaderIncludePath 归一模块内 ..");
        Check(!include_path.Assign("/absolute.glsl") && include_path.IsEmpty(),
              "ShaderIncludePath 拒绝绝对路径");
        Check(!include_path.Assign("C:drive.glsl") && include_path.IsEmpty(),
              "ShaderIncludePath 拒绝盘符/冒号");
        Check(!include_path.Assign("generated/temp.glsl") && include_path.IsEmpty(),
              "ShaderIncludePath 拒绝 generated/ 分区");

        shader::ShaderIdentifier identifier;
        Check(!identifier.Assign(nullptr, 2) && identifier.IsEmpty(),
              "ShaderIdentifier 拒绝空指针");
        Check(!identifier.Assign("name", 0) && identifier.IsEmpty(),
              "ShaderIdentifier 拒绝零长度");
        Check(!identifier.Assign("name", -1) && identifier.IsEmpty(),
              "ShaderIdentifier 拒绝负长度");
        const char nul_name[] = {'n', 'a', '\0', 'm', 'e'};
        Check(!identifier.Assign(nul_name, int(sizeof(nul_name)))
                  && identifier.IsEmpty(),
              "ShaderIdentifier 拒绝嵌入 NUL");
        Check(identifier.Assign("provider") && SameText(identifier, "provider"),
              "ShaderIdentifier 接受合法标识符");
        if (!identifier.IsEmpty())
        {
            Check(identifier.Assign(identifier.Data(), identifier.Length())
                      && SameText(identifier, "provider"),
                  "ShaderIdentifier 自别名赋值保留名称");
        }
        const char view_name[] = {'p', 'r', '\0', 'v'};
        const shader::ShaderIdentifierView full(view_name, int(sizeof(view_name)));
        const shader::ShaderIdentifierView prefix(view_name, 2);
        Check(full != prefix && full.Compare(prefix) != 0,
              "ShaderIdentifierView 保留嵌入 NUL 的长度语义");

        const char nul_hash_late[] = {'x', 'y', 'z', '\0', 'q'};
        const char nul_hash_early[] = {'x', '\0', 'z', 'q', 'y'};
        Check(mtl::HashFinalShaderSource(nullptr, 0) == 0
                  && mtl::HashFinalShaderSource("abc", 0) == 0,
              "空 shader 源码摘要固定为零");
        Check(mtl::HashFinalShaderSource(nul_hash_late, int(sizeof(nul_hash_late)))
                  != mtl::HashFinalShaderSource(nul_hash_early, int(sizeof(nul_hash_early))),
              "shader 摘要按完整长度哈希，区分 NUL 位置");
        Check(mtl::HashFinalShaderSource(nul_hash_late, int(sizeof(nul_hash_late)))
                  != mtl::HashFinalShaderSource(nul_hash_late, 3),
              "shader 摘要区分嵌入 NUL 后的尾部字节");

        GlslModuleRegistry local_registry;
        const AnsiString nul_module = MakeModule("nul_module");
        AnsiString with_nul = nul_module;
        const char nul_tail[] = {'\0', 't', 'a', 'i', 'l'};
        Check(with_nul.Insert(with_nul.Length(), nul_tail, int(sizeof(nul_tail)))
                  && with_nul.Length() == nul_module.Length() + int(sizeof(nul_tail)),
              "NUL 模块 fixture 构造成功");
        shader::ShaderSource nul_source;
        Check(nul_source.Assign(with_nul.c_str(), with_nul.Length())
                  && nul_source.ContainsNul(),
              "NUL 模块源码保留嵌入 NUL");
        shader::ShaderIncludePath nul_include_path;
        Check(nul_include_path.Assign("shaders/nul_module.glsl"),
              "NUL 模块 include path 合法");
        GlslModuleFileData parsed_nul;
        const GlslModuleParseResult nul_parse_result =
            ParseGlslModuleFile(with_nul.c_str(), with_nul.Length(), parsed_nul);
        Check(nul_parse_result == GlslModuleParseResult::EmbeddedNul
                  && SameText(AnsiString(GetGlslModuleParseResultName(nul_parse_result)),
                              "EmbeddedNul"),
              "模块解析器以独立结果拒绝嵌入 NUL");

        const int before_count = local_registry.GetCount();
        ManagedArray<GlslModuleTextInput> nul_batch;
        GlslModuleTextInput *nul_input = nul_batch.Create();
        Check(nul_input != nullptr, "NUL 模块输入创建成功");
        if (nul_input)
        {
            nul_input->text = nul_source;
            nul_input->include_path = nul_include_path;
            nul_input->source_root.Clear();
            nul_input->source_path = ToOSString("memory:nul");
            nul_input->readable = true;
        }
        int nul_loaded = -1;
        int nul_errors = -1;
        local_registry.LoadModuleTexts(nul_batch, OSString(), &nul_loaded, &nul_errors);
        Check(nul_loaded == 0 && nul_errors == 1
                  && local_registry.GetCount() == before_count
                  && local_registry.FindByName("nul_module") == nullptr,
              "模块注册边界拒绝嵌入 NUL 且不残留条目");
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestGlslModuleTextIngress"));

    CheckTypedSemanticBoundaries();

    GlslModuleRegistry registry;
    ManagedArray<GlslModuleTextInput> batch;

    Check(AddInput(batch, "shaders/consumer.glsl", "/virtual/root/shaders/consumer.glsl",
                   MakeModule("consumer", "provider", "shaders/provider.glsl")) != nullptr,
          "consumer 输入创建成功");
    GlslModuleTextInput *provider = AddInput(batch, "shaders/provider.glsl",
                                             "/virtual/root/shaders/provider.glsl",
                                             MakeModule("provider"));
    Check(provider != nullptr, "provider 输入创建成功");
    if (provider)
        provider->source_root.Clear();  // package-style provenance has no physical root.
    Check(AddInput(batch, "shaders/notes.glsl", "/virtual/root/shaders/notes.glsl",
                   "// non-module GLSL\nfloat note;\n") != nullptr,
          "普通 GLSL 输入创建成功");
    Check(AddInput(batch, "shaders/bad.glsl", "/virtual/root/shaders/bad.glsl",
                   "// @ulre begin\n// @ulre bogus\n// @ulre end\n") != nullptr,
          "损坏元数据输入创建成功");
    Check(AddInput(batch, "shaders/consumer_duplicate.glsl",
                   "/virtual/root/shaders/consumer_duplicate.glsl",
                   MakeModule("consumer", "provider", "shaders/provider.glsl")) != nullptr,
          "重名输入创建成功");
    Check(AddInput(batch, "shaders/unreadable.glsl", "/virtual/root/shaders/unreadable.glsl",
                   AnsiString(), "/virtual/root", false) != nullptr,
          "读取失败输入创建成功");
    Check(AddInput(batch, "shaders/orphan.glsl", "/virtual/root/shaders/orphan.glsl",
                   MakeModule("orphan", "missing_provider")) != nullptr,
          "缺依赖输入创建成功");
    Check(AddInput(batch, "shaders/top.glsl", "/virtual/root/shaders/top.glsl",
                   MakeModule("top", "orphan")) != nullptr,
          "传递依赖者输入创建成功");
    AnsiString nul_module_text = MakeModule("nul_module");
    {
        const int module_text_length = nul_module_text.Length();
        const char nul_tail[] = {'\0', 't', 'a', 'i', 'l'};
        Check(nul_module_text.Insert(module_text_length, nul_tail, int(sizeof(nul_tail)))
                  && nul_module_text.Length() == module_text_length + int(sizeof(nul_tail))
                  && AddInput(batch, "shaders/nul_module.glsl",
                              "/virtual/root/shaders/nul_module.glsl", nul_module_text) != nullptr,
              "嵌入 NUL 模块输入创建成功");
    }

    int loaded = -1;
    int errors = -1;
    registry.LoadModuleTexts(batch, OS_TEXT("memory-batch"), &loaded, &errors);

    // consumer (later-satisfied dependency) + provider survive. No metadata: skipped without error.
    // Errors: parse(1) + duplicate(1) + unreadable(1) + orphan unresolved(1) + top removed(1) + embedded NUL(1).
    Check(loaded == 2, "文件计数只含成功保留的 consumer/provider");
    Check(errors == 6, "读取、解析、重名、不完整依赖和嵌入 NUL 错误按既有规则累计");
    Check(registry.GetCount() == 2, "失败或跳过条目不得注册");

    const GlslModuleDefinition *consumer = registry.FindByName("consumer");
    const GlslModuleDefinition *kept_provider = registry.FindByName("provider");
    Check(consumer != nullptr && kept_provider != nullptr, "前向依赖在批次结束后已解析");
    Check(registry.FindByName("orphan") == nullptr && registry.FindByName("top") == nullptr,
          "缺失依赖模块及传递依赖者均须剔除");
    Check(registry.FindByName("notes") == nullptr && registry.FindByName("bad") == nullptr
              && registry.FindByName("nul_module") == nullptr,
          "无元数据、解析失败和嵌入 NUL 条目不得注册");
    Check(registry.FindFileByName("consumer_duplicate.glsl") == nullptr,
          "重名条目不得以 include_path 作为模块名注册");

    if (consumer)
    {
        Check(consumer->dependency_count == 1
                  && consumer->dependencies
                  && AnsiString(consumer->dependencies[0].module_name).Compare("provider") == 0,
              "依赖按 uses 名称绑定到后到模块");
    }

    const GlslModuleFileData *consumer_file = registry.FindFileByName("consumer");
    const GlslModuleFileData *provider_file = registry.FindFileByName("provider");
    Check(consumer_file != nullptr && provider_file != nullptr,
          "保留模块必须可追溯到文件数据");
    if (consumer_file)
    {
        Check(SameText(consumer_file->include_path, "shaders/consumer.glsl"),
              "重名时保留先到条目的 include_path");
        Check(SamePath(consumer_file->source_root, "/virtual/root")
                  && SamePath(consumer_file->source_path, "/virtual/root/shaders/consumer.glsl"),
              "consumer 的物理来源字段保持传入值");
        Check(SameText(consumer_file->name, "consumer"),
              "consumer 身份来自元数据 name");
        Check(consumer_file->glsl_code.ToAnsiString().FindSubStringPosition(
                  AnsiString("shaders/provider.glsl")) >= 0,
              "模块正文未被改写");
    }
    if (provider_file)
    {
        Check(provider_file->source_root.IsEmpty()
                  && SamePath(provider_file->source_path, "/virtual/root/shaders/provider.glsl"),
              "provider 的空根与展示路径原样保留");
        Check(SameText(provider_file->include_path, "shaders/provider.glsl"),
              "provider include_path 原样保留");
    }
    if (consumer_file && provider_file)
        Check(consumer_file->source_root != provider_file->source_root,
              "不同来源条目不得共享错误溯源信息");

    // A second batch appends to the same registry and may depend on modules already retained.
    ManagedArray<GlslModuleTextInput> followup;
    Check(AddInput(followup, "shaders/late_consumer.glsl", "pack:late",
                   MakeModule("late_consumer", "provider", "shaders/provider.glsl"),
                   "") != nullptr,
          "后续批次输入创建成功");
    loaded = -1;
    errors = -1;
    registry.LoadModuleTexts(followup, OS_TEXT("memory-followup"), &loaded, &errors);
    Check(loaded == 1 && errors == 0, "后续批次解析依赖已注册模块");
    const GlslModuleDefinition *late = registry.FindByName("late_consumer");
    Check(registry.GetCount() == 3 && late && late->dependency_count == 1
              && late->dependencies
              && AnsiString(late->dependencies[0].module_name).Compare("provider") == 0,
          "后续批次保留既有条目并绑定到 provider");

    // A failed batch never replaces the first module with the same identity.
    ManagedArray<GlslModuleTextInput> duplicate_batch;
    Check(AddInput(duplicate_batch, "shaders/consumer_copy.glsl", "copy",
                   MakeModule("consumer", "provider", "shaders/provider.glsl")) != nullptr,
          "冲突重放输入创建成功");
    loaded = -1;
    errors = -1;
    registry.LoadModuleTexts(duplicate_batch, OS_TEXT("memory-duplicate"), &loaded, &errors);
    Check(loaded == 0 && errors == 1, "跨批次重名只计一次错误");
    const GlslModuleFileData *consumer_after = registry.FindFileByName("consumer");
    Check(registry.GetCount() == 3 && consumer_after
              && SameText(consumer_after->include_path, "shaders/consumer.glsl"),
          "跨批次重名保留原条目和来源");

    if (g_failed != 0)
    {
        GLogError(u8"TestGlslModuleTextIngress 失败 %d 项 / %d 项", g_failed, g_checks);
        return 1;
    }

    GLogInfo(u8"TestGlslModuleTextIngress 全部通过：%d 项断言", g_checks);
    return 0;
}
