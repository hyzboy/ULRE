// Device-free GLSL text-batch ingress: ordering, provenance, read/parse counts, and dependency finalization.
#include <hgl/mtl/GlslModuleRegistry.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/String.h>
#include <hgl/type/Str.Comp.h>
#include <hgl/type/Str.Search.h>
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

        input->text = text;
        input->include_path = include_path;
        input->source_root = ToOSString(source_root);
        input->source_path = ToOSString(source_path);
        input->readable = readable;
        if (!readable)
            input->read_error = "simulated stream failure";
        return input;
    }

    bool SameText(const AnsiString &value, const char *expected)
    {
        return !value.IsEmpty() && hgl::strcmp(value.c_str(), expected) == 0;
    }

    bool SamePath(const OSString &value, const char *expected)
    {
        const OSString wanted = ToOSString(expected);
        return !value.IsEmpty() && hgl::strcmp(value.c_str(), wanted.c_str()) == 0;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestGlslModuleTextIngress"));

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

    int loaded = -1;
    int errors = -1;
    registry.LoadModuleTexts(batch, OS_TEXT("memory-batch"), &loaded, &errors);

    // consumer (later-satisfied dependency) + provider survive. No metadata: skipped without error.
    // Errors: parse(1) + duplicate(1) + unreadable(1) + orphan unresolved(1) + top removed(1).
    Check(loaded == 2, "文件计数只含成功保留的 consumer/provider");
    Check(errors == 5, "读取、解析、重名、不完整依赖错误按既有规则累计");
    Check(registry.GetCount() == 2, "失败或跳过条目不得注册");

    const GlslModuleDefinition *consumer = registry.FindByName("consumer");
    const GlslModuleDefinition *kept_provider = registry.FindByName("provider");
    Check(consumer != nullptr && kept_provider != nullptr, "前向依赖在批次结束后已解析");
    Check(registry.FindByName("orphan") == nullptr && registry.FindByName("top") == nullptr,
          "缺失依赖模块及传递依赖者均须剔除");
    Check(registry.FindByName("notes") == nullptr && registry.FindByName("bad") == nullptr,
          "无元数据与解析失败条目不得注册");
    Check(registry.FindFileByName("consumer_duplicate.glsl") == nullptr,
          "重名条目不得以 include_path 作为模块名注册");

    if (consumer)
    {
        Check(consumer->dependency_count == 1
                  && consumer->dependencies
                  && SameText(consumer->dependencies[0].module_name, "provider"),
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
        constexpr const char *kExpectedInclude = "shaders/provider.glsl";
        Check(hgl::strstr(consumer_file->glsl_code.c_str(), consumer_file->glsl_code.Length(),
                          kExpectedInclude, hgl::strlen(kExpectedInclude)) != nullptr,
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
              && SameText(late->dependencies[0].module_name, "provider"),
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
