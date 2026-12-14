#pragma once


// TEMPORARY Phase-B bridge (B1: hgl::scene::mtl -> hgl::mtl). Removed in B6.
//
// 材质域原来是 hgl::scene::mtl，靠外层命名空间自动看到 hgl::graph 的契约类型
// （ShaderStage / PrimitiveType / ...）与 hgl::graph 的契约。提权到顶层
// hgl::mtl 后这层“隐式父命名空间可见性”消失，这里显式补回。
//
// 只做单向注入：不允许任何 namespace 反向 using hgl::mtl。

#include<hgl/graph/contracts/DescriptorSetTypeDef.h>
#include<hgl/graph/contracts/PrimitiveType.h>
#include<hgl/common/RenderTargetOutputConfig.h>
#include<hgl/graph/contracts/ShaderStageDef.h>
#include<hgl/graph/contracts/TextureSamplerTypeDef.h>
#include<hgl/graph/contracts/VertexAttribDef.h>
#include<hgl/graph/contracts/EnvironmentProfile.h>
#include<hgl/graph/contracts/ShaderBufferContract.h>
#include<hgl/graph/contracts/ViewportInfo.h>

namespace hgl::scene {}   // 前向声明：允许下面的 using-directive
namespace hgl::vk {}      // 前向声明：同上

namespace hgl::mtl
{
    using namespace ::hgl::scene;
    using namespace ::hgl::graph;
    using namespace ::hgl::vk;
}

namespace hgl::scene
{
    struct MaterialDataBlockSpec;
}

namespace hgl::mtl
{
    using ::hgl::scene::MaterialDataBlockSpec;
}
