#pragma once

// 材质域对下层契约/场景/后端的依赖入口。
// 仅负责引入契约头与单符号兼容别名；不做 namespace using-directive 注入。
// hgl::mtl 代码一律显式限定 scene:: / graph:: / vk::。

#include<hgl/graph/contracts/DescriptorSetTypeDef.h>
#include<hgl/graph/contracts/PrimitiveType.h>
#include<hgl/common/RenderTargetOutputConfig.h>
#include<hgl/graph/contracts/ShaderStageDef.h>
#include<hgl/graph/contracts/TextureSamplerTypeDef.h>
#include<hgl/graph/contracts/VertexAttribDef.h>
#include<hgl/graph/contracts/EnvironmentProfile.h>
#include<hgl/graph/contracts/ShaderBufferContract.h>
#include<hgl/graph/contracts/ViewportInfo.h>

namespace hgl::scene
{
    struct MaterialDataBlockSpec;
}

namespace hgl::mtl
{
    using namespace ::hgl::math;
    using ::hgl::scene::MaterialDataBlockSpec;
}
