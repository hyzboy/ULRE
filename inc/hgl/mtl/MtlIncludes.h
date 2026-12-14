#pragma once

// 材质域依赖聚合头（引入图形契约头与必要单符号别名；不向其它域注入命名空间）。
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
