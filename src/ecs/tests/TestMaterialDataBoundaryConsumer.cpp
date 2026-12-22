// Independent material-data consumer: compiles public material headers and links only ULRE.ShaderMaterialData.
#include <hgl/mtl/MaterialDomain.h>
#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/mtl/MaterialRecipeSpec.h>
#include <hgl/mtl/MaterialRecipeFile.h>
#include <hgl/mtl/MaterialRecipeInherit.h>
#include <hgl/mtl/MaterialDataBlockSpec.h>
#include <hgl/mtl/MaterialTextureProjection.h>
#include <hgl/mtl/ShaderBuildContext.h>
#include <hgl/mtl/GlslModuleFile.h>
#include <hgl/mtl/GlslModuleRegistry.h>
#include <hgl/mtl/ShaderProgramBuildBackend.h>
#include <hgl/mtl/contract/ShaderGenContract.h>
#include <hgl/mtl/contract/ShaderGenProfileTargetVersion.h>
#include <hgl/render/contracts/GlobalSSBOType.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>

#include <cstring>

using namespace hgl;
using namespace hgl::mtl;

namespace
{
    int g_checks = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestMaterialDataBoundaryConsumer 失败: %s", what);
        }
        return ok;
    }

    constexpr char kRecipe[] =
        "schema = 1\n"
        "name = \"Boundary.Consumer\"\n"
        "domain = \"UnlitSolid\"\n";
}

int main()
{
    ::hgl::render::GlobalSSBOType row_type = ::hgl::render::GlobalSSBOType::MeshDrawParams;
    Check(GetMaterialDomainCanonicalMaterialDataType(MaterialDomain::StandardOpaque, row_type),
          "领域契约给出材质私有行类型");
    Check(row_type == ::hgl::render::GlobalSSBOType::PBRSurface,
          "StandardOpaque 使用 PBR 表面行");
    Check(static_cast<uint32_t>(row_type)
              == static_cast<uint32_t>(MaterialDataBlockTarget::PBRSurface),
          "材质逻辑目标与共享行类型逐值一致");

    MaterialRecipeFileData parsed;
    MaterialRecipeSpec spec;
    Check(ParseMaterialRecipeFile(kRecipe, static_cast<int>(std::strlen(kRecipe)), parsed, &spec)
              == MaterialRecipeFileParseResult::OK,
          "材质数据层独立解析配方");
    Check(parsed.recipe.recipe_name == "Boundary.Consumer"
              && parsed.recipe.domain == MaterialDomain::UnlitSolid
              && spec.name == "Boundary.Consumer"
              && spec.domain == MaterialDomain::UnlitSolid,
          "解析结果与规约字段一致");

    MaterialRecipeSpec child;
    child.schema = 1;
    child.name = "Boundary.Child";
    child.domain = MaterialDomain::UnlitSolid;
    MaterialRecipeSpec merged;
    MergeMaterialRecipeSpec(spec, child, merged);
    Check(merged.name == "Boundary.Child" && merged.domain == MaterialDomain::UnlitSolid,
          "差量规约合并仍由材质数据层完成");

    MaterialPipelineConfig pipeline;
    Check(pipeline.cull_mode == MaterialCullMode::Back
              && pipeline.depth_compare_op == MaterialCompareOp::GreaterOrEqual,
          "中立管线默认值保持");

    if (g_failed != 0)
    {
        GLogError(u8"TestMaterialDataBoundaryConsumer 失败 %d 项 / %d 项", g_failed, g_checks);
        return 1;
    }

    GLogInfo(u8"TestMaterialDataBoundaryConsumer 全部通过：%d 项断言", g_checks);
    return 0;
}
