// TestPipelineHandleLifecycle.cpp —— P2-5：管线缓存值的代际校验
//
// 背景：`MaterialRuntimePipelineTable` 是**跨帧缓存**（键 = 实体 + 通道 + 组），
// 管线归 `RenderPass` 所有、随通道销毁；旧缓存裸指针在释放或重建后无法自证有效。
//
// 缓存存储通道与管线身份及控制存储，消费时同时借用通道与管线；
// 无效身份不能借出管线。
//
// 判据：
//   P1 结构契约（编译期）：缓存条目带 `PipelineHandle`，且 `PipelineHandle` 的 kind 正确。
//   P2/P3 无通道或无句柄时拒绝借出缓存指针。
//
// 说明：槽表本身的失效语义（释放后解析失败、复用后旧句柄失败）由
// `TestResourceHandleCore` 在通用层钉住；本测试只钉「缓存条目如何消费句柄」。
//
// 运行：`TestPipelineHandleLifecycle`，退出码 0 = 全部通过。

#include <hgl/ecs/support/material/MaterialRuntimePipelineTable.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <type_traits>

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;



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

    // ── P2/P3：无通道 / 无句柄时拒绝借用 ──────────────────────────────
    void TestUnregisteredCachePath()
    {
        MaterialRuntimePipelineTable table;

        // 用一个"假管线"地址即可：本用例只验证缓存条目的返回路径，
        // 不触碰任何 Vulkan 对象。
        auto *fake_pipeline = reinterpret_cast<::hgl::render::vulkan::Pipeline *>(0x1000);

        const EntityID id(7u, 1u);

        // pass = nullptr ⇒ 无法登记句柄，必须拒绝借用。
        table.Set(id, nullptr, nullptr, fake_pipeline, ::hgl::mtl::MaterialPipelineConfig{}, 0, nullptr);

        const MaterialRuntimePipelineTable::Entry *entry = table.GetEntry(id, nullptr, 0);
        Check(entry != nullptr, "P2-5 登记后必须能取到条目");
        Check(entry && !entry->pipeline_handle.IsValid(),
              "P2-5 无通道登记的条目必须没有句柄");
        Check(!table.Borrow(id, nullptr, nullptr, 0),
              "P2-5 无句柄时不得借出缓存值");
        Check(table.GetConfig(id, nullptr, 0).cull_mode ==
                  ::hgl::mtl::MaterialPipelineConfig{}.cull_mode,
              "P2-5 无句柄时配置读取不得改变");

        table.SetDepthPrepass(id, nullptr, nullptr, MaterialDepthPrepassRole::AlphaTestDepth, nullptr, {},
                              fake_pipeline, nullptr,
                              ::hgl::mtl::MaterialPipelineConfig{}, 0);

        entry = table.GetEntry(id, nullptr, 0);
        Check(entry && !entry->depth_prepass_pipeline_handle.IsValid(),
              "P2-5 深度预通道无通道登记同理不得有句柄");
        Check(!table.BorrowDepthPrepassPipeline(id, nullptr, nullptr, 0),
              "P2-5 深度预通道无句柄时不得借出缓存值");

        Check(MaterialDepthPrepassRole::AlphaTestDepth == table.GetDepthPrepassRole(id, nullptr, 0),
              "P2-5 深度预通道角色必须原样可读");

        table.SetDepthPrepass(id, nullptr, nullptr, MaterialDepthPrepassRole::None, nullptr, {},
                              nullptr, nullptr, ::hgl::mtl::MaterialPipelineConfig{}, 0);
        Check(!table.BorrowDepthPrepassPipeline(id, nullptr, nullptr, 0),
              "深度管线为空时不得返回主管线");
        Check(!table.Borrow(id, nullptr, nullptr, 0),
              "清除深度管线不得使无身份的主管线可用");

        table.Clear(id);
        Check(!table.Borrow(id, nullptr, nullptr, 0), "P2-5 摘除后必须读不到");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestPipelineHandleLifecycle"));

    TestUnregisteredCachePath();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestPipelineHandleLifecycle: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestPipelineHandleLifecycle: %d 项全部通过 ===", g_passed);
    return 0;
}
