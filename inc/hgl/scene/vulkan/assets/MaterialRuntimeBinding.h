#pragma once

#include <hgl/scene/ssbo/GlobalSSBOTypes.h>
#include <hgl/mtl/MaterialRecipe.h>

namespace hgl::scene
{
    /**
     * 材质运行绑定（Scene 层）：把纯描述配方与材质数据行身份放在一起消费。
     *
     * 行绑定本身是 `GlobalSSBOBinding`（类型 + 池 ID + 行号）；它不进入配方描述，
     * 由实体 `MaterialData`、模型模板运行行或关卡运行节点持有。
     */
    inline uint64_t HashMaterialRuntimeRecipe(
        const mtl::MaterialRecipe &recipe,
        const GlobalSSBOBinding &binding) noexcept
    {
        return mtl::HashMaterialRecipe(
            recipe,
            binding.IsValid(),
            static_cast<uint8_t>(binding.ssbo_type),
            binding.ssbo_id);
    }
}//namespace hgl::scene
