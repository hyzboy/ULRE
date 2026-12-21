#pragma once

// 材质域依赖聚合头（引入图形契约头与必要单符号别名；不向其它域注入命名空间）。
// hgl::mtl 代码一律显式限定 scene:: / render:: / ::hgl::render::vulkan::。

#include<hgl/render/contracts/DescriptorSetTypeDef.h>
#include<hgl/render/contracts/PrimitiveType.h>
#include<hgl/common/RenderTargetOutputConfig.h>
#include<hgl/render/contracts/ShaderStageDef.h>
#include<hgl/render/contracts/TextureSamplerTypeDef.h>
#include<hgl/render/contracts/VertexAttribDef.h>
#include<hgl/render/contracts/EnvironmentProfile.h>
#include<hgl/render/contracts/ShaderBufferContract.h>
#include<hgl/render/contracts/ViewportInfo.h>

namespace hgl::scene
{
    struct MaterialDataBlockSpec;
}

namespace hgl::mtl
{
    using namespace ::hgl::math;
    using ::hgl::scene::MaterialDataBlockSpec;
}
