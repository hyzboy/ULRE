#pragma once

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::mtl {}

#include <hgl/CoreType.h>
#include <hgl/asset/AssetAnnotation.h>
#include <hgl/render/contracts/ShaderStageDef.h>
#include <hgl/mtl/ShaderStageKey.h>
#include <hgl/mtl/ShaderProgramKey.h>

namespace hgl::mtl
{
    /// 字段序列化由 `[group.ShaderCache]` 生成的反射表驱动（派生逻辑
    /// `IsValid` / `BuildKey` 不参与序列化，留在本文件手写）。
    struct HGL_ASSET_STRUCT ShaderLinkSpec
    {
        ShaderStageKey mesh_stage;    // mesh shader 顶点处理 stage（VS 已彻底废弃）
        ShaderStageKey fragment_stage;
        // 注：管线状态（混合/深度/模板）由运行时管，不参与 program key——
        // 恒 0 维度只会制造"缓存 key 覆盖管线状态"的假安全感。
        //
        // link_contract_hash = 资源布局身份 + 输出契约（attachment / render target 形状）。
        // 这两样都不属于任何单个 stage 的编译输入（资源布局已各自折进 stage 的
        // compile_inputs_hash，输出契约到 link 期才确定），因此在这里单独汇总一份，
        // 而不是在 program key 里再摊成三个独立字段。
        uint64 link_contract_hash = 0;
        ShaderStageKey task_stage;
        bool has_task_stage = false;

        bool IsValid() const noexcept
        {
            return mesh_stage.stage == ::hgl::render::ShaderStage::Mesh
                && fragment_stage.stage == ::hgl::render::ShaderStage::Fragment
                && (!has_task_stage || task_stage.stage == ::hgl::render::ShaderStage::Task);
        }

        ShaderProgramKey BuildKey() const noexcept
        {
            ShaderProgramKey key;
            key.mesh_stage_digest = mesh_stage.GetDigest();
            key.fragment_stage_digest = fragment_stage.GetDigest();
            key.link_contract_hash = link_contract_hash;
            key.has_task_stage = has_task_stage;
            if (has_task_stage)
                key.task_stage_digest = task_stage.GetDigest();
            return key;
        }
    };
}
