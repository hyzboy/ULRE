#pragma once
#include <hgl/CoreType.h>
namespace hgl::render
{
    /// Backend-neutral shader stage bits; numeric parity with VkShaderStageFlagBits is asserted in Render.Vulkan.
    enum class ShaderStage:uint32_t
    {
        Fragment                    = 0x00000010u,
        Compute                     = 0x00000020u,
        Task                        = 0x00000040u,
        Mesh                        = 0x00000080u,
        MeshFragment                = 0x00000090u
    };
    // Mesh/Task/Fragment 是当前 mesh-shader 图形路径；VS/Tess/Geometry 已彻底废弃。
    // 注意：descriptor/push constant 的 stageFlags 只需包含实际访问的 stage；
    // 声明不存在的 stage 位虽合法（Vulkan 允许超集），但零兼容原则下不保留。
    constexpr uint32_t kMeshFragment = 0x00000090u;
    constexpr uint32_t kTaskMeshFragment = 0x000000D0u;
    // ── shader stage 工具函数（原 VertexInputDef.h，VBO 输入类删除后迁移至此）──
    const unsigned int GetShaderCountByBits(const uint32_t bits);
    const unsigned int GetMaxShaderStage(const uint32_t bits);
    const char *GetShaderStageName(const uint32_t stage);
    const unsigned int GetShaderStageFlagBits(const char *,int len=0);
}
