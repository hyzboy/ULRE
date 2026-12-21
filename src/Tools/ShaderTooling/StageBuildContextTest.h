#pragma once

#include<hgl/mtl/MtlIncludes.h>

// StageBuildContextTest.h — 回归门专用的 stage key/接口一致性测试辅助。
// 原生产头 ShaderStageBuildContext.h（2026-09 清扫迁出）：生产路径构建
// ShaderStageKey 的唯一位置是 ShaderKeyUtility/MaterialProgramAssembler，
// 本结构仅供门用例构造键与做 mesh↔fragment 接口一致性断言。
// 已相对原生产版删减：resources 集合与 GetResourceHash（全库零使用）、
// ShaderStageInterfaceFlags / ShaderStageResourceKind /
// ShaderStageResourceRequirement（零使用）。

#include <hgl/CoreType.h>
#include <hgl/render/contracts/ShaderStageDef.h>
#include <hgl/type/ValueArray.h>
#include <hgl/util/hash/FNV1a.h>
#include <hgl/mtl/ShaderStageKey.h>
#include <hgl/mtl/ShaderStageValueType.h>

namespace hgl::mtl
{
    using namespace hgl::mtl;

    struct ShaderStageInterfaceVariable
    {
        uint64 symbol_id = 0;
        mtl::ShaderStageValueType value_type = mtl::ShaderStageValueType::Unknown;
        uint32 location = 0;
        uint32 flags = 0;

        bool operator==(const ShaderStageInterfaceVariable &rhs) const noexcept
        {
            return symbol_id == rhs.symbol_id
                && value_type == rhs.value_type
                && location == rhs.location
                && flags == rhs.flags;
        }
    };

    template<typename T>
    inline void HashShaderStageValueArray(hgl::hash::FNV1aHasher64 &h,
                                          const ValueArray<T> &values) noexcept
    {
        const uint32 count = static_cast<uint32>(values.GetCount());
        h << count;

        for (uint32 i = 0; i < count; ++i)
            h << values[static_cast<int>(i)];
    }

    struct ShaderStageBuildContext
    {
        ::hgl::render::ShaderStage stage = ::hgl::render::ShaderStage::Mesh;
        uint64 definition_hash = 0;
        uint64 compile_inputs_hash = 0;
        uint64 compiler_hash = 0;

        ValueArray<ShaderStageInterfaceVariable> inputs;
        ValueArray<ShaderStageInterfaceVariable> outputs;

        uint64 GetInterfaceHash() const noexcept
        {
            hgl::hash::FNV1aHasher64 h;

            h << stage;
            HashShaderStageValueArray(h, inputs);
            HashShaderStageValueArray(h, outputs);
            return h;
        }

        mtl::ShaderStageKey BuildKey() const noexcept
        {
            mtl::ShaderStageKey key;
            key.stage = stage;
            key.definition_hash = definition_hash;
            key.compile_inputs_hash = compile_inputs_hash;
            key.interface_hash = GetInterfaceHash();
            key.compiler_hash = compiler_hash;
            return key;
        }
    };
}
