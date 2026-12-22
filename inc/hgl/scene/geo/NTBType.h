#pragma once

#include <hgl/serialize/EnumMeta.h>

namespace hgl::scene
{
    /// NTB 生成类型：几何参数与几何创建共享，不依赖图形后端。
    enum class NTBType
    {
        None = 0,
        Normal,
        NormalTangent,
        NormalTangentBitangent,

        ENUM_CLASS_RANGE(None, NormalTangentBitangent)
    };
}

HGL_ENUM_BEGIN(hgl::scene::NTBType)
    HGL_ENUM_ITEM_NAME(None,                  "none",                     "不生成法线/切线")
    HGL_ENUM_ITEM_NAME(Normal,                "normal",                   "只生成法线")
    HGL_ENUM_ITEM_NAME(NormalTangent,         "normal_tangent",           "法线+切线（切线含 w 分量）")
    HGL_ENUM_ITEM_NAME(NormalTangentBitangent, "normal_tangent_bitangent", "法线+切线+副法线")
HGL_ENUM_END(hgl::scene::NTBType)
