// TestPipelineHandleLifecycle.cpp —— P2-5：管线缓存值的代际校验
//
// 背景：`MaterialRuntimePipelineTable` 是**跨帧缓存**（键 = 实体 + 通道 + 组），
// 缓存值是 `Pipeline*`。管线归 `RenderPass` 所有、随通道销毁；一旦管线被释放或
// 重建，缓存里的裸指针既无法自证有效，又会与同地址的新管线静默混淆。
//
// 本步给 `RenderPass` 加管线代际槽表，并把缓存值改为「句柄 + 值」：
// 句柄有效时以通道解析为准，解析为空或解析到别的管线一律返回 nullptr，
// 调用方据此重新解析，而不是拿旧指针去画。
//
// 判据：
//   P1 结构契约（编译期）：缓存条目带 `PipelineHandle`，且 `PipelineHandle` 的 kind 正确。
//   P2 无通道（`pass == nullptr`）时句柄无效 ⇒ 保持改造前的直接读缓存语义。
//   P3 句柄无效（旧登记路径）⇒ 同样直接返回缓存值，不误伤既有调用点。
//
// 说明：槽表本身的失效语义（释放后解析失败、复用后旧句柄失败）由
// `TestResourceHandleCore` 在通用层钉住；本测试只钉「缓存条目如何消费句柄」。
//
// 运行：`TestPipelineHandleLifecycle`，退出码 0 = 全部通过。

#include <hgl/ecs/support/material/MaterialRuntimePipelineTable.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <type_traits>

using namespace hgl;
using namespace hgl::ecs;

namespace
{
    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestPipelineHandleLifecycle 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    // ── P1 结构契约（编译期）─────────────────────────────────────────────
    static_assert(std::is_same_v<decltype(MaterialRuntimePipelineTable::Entry::pipeline_handle),
                                 PipelineHandle>,
                  "P2-5 缓存条目的管线身份必须是 PipelineHandle");

    static_assert(std::is_same_v<decltype(MaterialRuntimePipelineTable::Entry::depth_prepass_pipeline_handle),
                                 PipelineHandle>,
                  "P2-5 深度预通道缓存条目同样必须带 PipelineHandle");

    static_assert(PipelineHandle::Kind == ResourceKind::Pipeline,
                  "P2-5 PipelineHandle 的 kind 必须是 Pipeline");

    // ── P2/P3：无通道 / 无句柄时不得改变既有语义 ─────────────────────────
    void TestLegacyCachePath()
    {
        MaterialRuntimePipelineTable table;

        // 用一个"假管线"地址即可：本用例只验证缓存条目的返回路径，
        // 不触碰任何 Vulkan 对象（ValidatePipeline 在句柄无效时不做解析）。
        auto *fake_pipeline = reinterpret_cast<graph::Pipeline *>(0x1000);

        const EntityID id(7u, 1u);

        // pass = nullptr ⇒ 无法登记句柄 ⇒ 句柄无效 ⇒ 直接返回缓存值（改造前语义）。
        table.Set(id, nullptr, fake_pipeline, graph::mtl::MaterialPipelineConfig{}, 0, nullptr);

        const MaterialRuntimePipelineTable::Entry *entry = table.GetEntry(id, nullptr, 0);
        Check(entry != nullptr, "P2-5 登记后必须能取到条目");
        Check(entry && !entry->pipeline_handle.IsValid(),
              "P2-5 无通道登记的条目必须没有句柄");
        Check(table.Get(id, nullptr, 0) == fake_pipeline,
              "P2-5 无句柄时 Get 必须返回缓存值（不误伤既有调用点）");
        Check(table.GetConfig(id, nullptr, 0).cull_mode ==
                  graph::mtl::MaterialPipelineConfig{}.cull_mode,
              "P2-5 无句柄时配置读取不得改变");

        table.SetDepthPrepass(id, nullptr, MaterialDepthPrepassRole::AlphaTestDepth,
                              fake_pipeline, nullptr,
                              graph::mtl::MaterialPipelineConfig{}, 0);

        entry = table.GetEntry(id, nullptr, 0);
        Check(entry && !entry->depth_prepass_pipeline_handle.IsValid(),
              "P2-5 深度预通道无通道登记同理不得有句柄");
        Check(table.GetDepthPrepassPipeline(id, nullptr, 0) == fake_pipeline,
              "P2-5 深度预通道无句柄时必须返回缓存值");

        Check(MaterialDepthPrepassRole::AlphaTestDepth == table.GetDepthPrepassRole(id, nullptr, 0),
              "P2-5 深度预通道角色必须原样可读");

        table.SetDepthPrepass(id, nullptr, MaterialDepthPrepassRole::None,
                              nullptr, nullptr, graph::mtl::MaterialPipelineConfig{}, 0);
        Check(table.GetDepthPrepassPipeline(id, nullptr, 0) == nullptr,
              "深度管线为空时不得返回主管线");
        Check(table.Get(id, nullptr, 0) == fake_pipeline,
              "清除深度管线不得改变主管线");

        table.Clear(id);
        Check(nullptr == table.Get(id, nullptr, 0), "P2-5 摘除后必须读不到");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestPipelineHandleLifecycle"));

    TestLegacyCachePath();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestPipelineHandleLifecycle: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestPipelineHandleLifecycle: %d 项全部通过 ===", g_passed);
    return 0;
}
