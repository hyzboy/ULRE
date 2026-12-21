#pragma once

#include<hgl/render/vulkan/VkFwd.h>

// Vulkan backend contract aliases (explicit single-symbol re-exports).
//
// 注意：不要在这里引入 SceneGraph 的实体/资源类型（GeometryData、TextureManager 等）——
// 那会与 hgl::ecs / hgl::render 中的同名类型在使用 using-directive 时产生二义性。

#include<hgl/render/contracts/DescriptorSetTypeDef.h>
#include<hgl/render/contracts/PrimitiveType.h>
#include<hgl/common/RenderTargetOutputConfig.h>
#include<hgl/render/contracts/ShaderStageDef.h>
#include<hgl/render/contracts/TextureSamplerTypeDef.h>
#include<hgl/render/contracts/VertexAttribDef.h>
#include<hgl/render/contracts/EnvironmentProfile.h>
#include<hgl/render/contracts/ShaderBufferContract.h>
#include<hgl/render/contracts/ViewportInfo.h>
#include<hgl/render/contracts/AssetAdmissionGate.h>

namespace hgl::render::vulkan
{
    using hgl::render::AssetAdmissionGate;
    using hgl::render::DESCRIPTOR_SET_TYPE_COUNT;
    using hgl::render::DescriptorSetType;
    using hgl::render::EnvProfileID;
    using hgl::render::kEnvProfileDefault;
    using hgl::render::kEnvProfileInvalid;
    using hgl::render::PrimitiveType;
    using hgl::render::RenderTargetOutputConfig;
    using hgl::render::SamplerType;
    using hgl::render::ShaderBufferDesc;
    using hgl::render::ShaderStage;
    using hgl::render::TextureType;
    using hgl::render::VABaseType;
    using hgl::render::VAType;
    using hgl::render::VertexAttribBaseType;
    using hgl::render::VertexAttribType;
    using hgl::render::VertexSemantic;
    using hgl::render::ViewportInfo;
}

