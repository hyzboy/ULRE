#pragma once

#include<hgl/vk/VkFwd.h>

// Vulkan backend contract aliases (explicit single-symbol re-exports).
//
// 注意：不要在这里引入 SceneGraph 的实体/资源类型（GeometryData、TextureManager 等）——
// 那会与 hgl::ecs / hgl::graph 中的同名类型在使用 using-directive 时产生二义性。

#include<hgl/graph/contracts/DescriptorSetTypeDef.h>
#include<hgl/graph/contracts/PrimitiveType.h>
#include<hgl/common/RenderTargetOutputConfig.h>
#include<hgl/graph/contracts/ShaderStageDef.h>
#include<hgl/graph/contracts/TextureSamplerTypeDef.h>
#include<hgl/graph/contracts/VertexAttribDef.h>
#include<hgl/graph/contracts/EnvironmentProfile.h>
#include<hgl/graph/contracts/ShaderBufferContract.h>
#include<hgl/graph/contracts/ViewportInfo.h>
#include<hgl/scene/core/AssetAdmissionGate.h>

namespace hgl::vk
{
    using hgl::scene::AssetAdmissionGate;
    using hgl::graph::DESCRIPTOR_SET_TYPE_COUNT;
    using hgl::graph::DescriptorSetType;
    using hgl::graph::EnvProfileID;
    using hgl::graph::kEnvProfileDefault;
    using hgl::graph::kEnvProfileInvalid;
    using hgl::graph::PrimitiveType;
    using hgl::graph::RenderTargetOutputConfig;
    using hgl::graph::SamplerType;
    using hgl::graph::ShaderBufferDesc;
    using hgl::graph::ShaderStage;
    using hgl::graph::TextureType;
    using hgl::graph::VABaseType;
    using hgl::graph::VAType;
    using hgl::graph::VertexAttribBaseType;
    using hgl::graph::VertexAttribType;
    using hgl::graph::VertexSemantic;
    using hgl::graph::ViewportInfo;
}

