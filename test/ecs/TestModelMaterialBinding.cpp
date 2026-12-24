// MDL4 AssetID material binding resolution + classified fallback (no GPU).
#include <hgl/scene/mesh/LoadStaticMesh.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/vulkan/assets/MaterialDataBlockRegistry.h>
#include <hgl/scene/vulkan/assets/MaterialRecipeRegistry.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/io/FileOutputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <cstring>
#include <string>
#include <vector>

using namespace hgl;
using namespace hgl::scene;

namespace
{
    constexpr const char *kDir = "ulre_mdl3_material_test_tmp/";

    bool WriteFile(const char *path, const char *text)
    {
        io::FileOutputStream *fos = io::CreateFileOutputStream(ToOSString(path));
        if (!fos)
            return false;
        const int size = static_cast<int>(std::strlen(text));
        const bool ok = fos->Write(text, size) == size;
        delete fos;
        return ok;
    }

    const char kGoodRecipe[] =
        "schema = 1\n"
        "name = \"Test.Good\"\n"
        "domain = \"UnlitSolid\"\n";

    const char kMissingTextureRecipe[] =
        "schema = 1\n"
        "name = \"Test.MissingTexture\"\n"
        "domain = \"UnlitTexture\"\n"
        "[transform]\n"
        "source = \"Vec2Position\"\n"
        "mapping = \"LiftXY_XY0\"\n"
        "orientation = \"World\"\n"
        "scale = \"World\"\n"
        "projection = \"OrthoViewport\"\n";

    const char kDataBlock[] =
        "schema = 1\n"
        "name = \"Test\"\n"
        "target = \"PBRSurface\"\n"
        "\n[[rows]]\n"
        "base_color = [1.0, 1.0, 1.0, 1.0]\n"
        "metallic = 0.0\n"
        "roughness = 1.0\n"
        "normal_scale = 1.0\n";
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestModelMaterialBinding"));

    if (!filesystem::MakePath(ToOSString(kDir)))
        return 1;

    WriteFile("ulre_mdl3_material_test_tmp/Good.recipe.toml", kGoodRecipe);
    WriteFile("ulre_mdl3_material_test_tmp/MissingTexture.recipe.toml", kMissingTextureRecipe);
    WriteFile("ulre_mdl3_material_test_tmp/Test.material_data.toml", kDataBlock);

    GraphicsContext ctx(nullptr);
    if (!ctx.LoadMaterialRecipeFile(OS_TEXT("ulre_mdl3_material_test_tmp/Good.recipe.toml"))
     || !ctx.LoadMaterialRecipeFile(OS_TEXT("ulre_mdl3_material_test_tmp/MissingTexture.recipe.toml")))
    {
        GLogError(u8"failed to load test recipes");
        return 2;
    }
    ::hgl::mtl::MaterialDataBlockRegistry *blocks = ctx.GetMaterialDataBlockRegistry();
    if (!blocks || !blocks->LoadFile(OS_TEXT("ulre_mdl3_material_test_tmp/Test.material_data.toml")))
    {
        GLogError(u8"failed to load test material data");
        return 3;
    }

    std::vector<ModelMaterialBindingSpec> specs;
    specs.push_back({ "Missing.recipe.toml", "", -1, "Missing" });
    specs.push_back({ "Good.recipe.toml", "", -1, "Good" });
    specs.push_back({ "Good.recipe.toml", "Absent.material_data.toml", 0, "NoData" });
    specs.push_back({ "Good.recipe.toml", "Test.material_data.toml", 5, "BadRow" });
    specs.push_back({ "MissingTexture.recipe.toml", "", -1, "MissingTexture" });

    SelfContainedModelMaterials mats;
    if (!ResolveSelfContainedModelMaterials(ctx, specs, ToOSString(kDir), mats))
    {
        GLogError(u8"material resolution unexpectedly failed");
        return 4;
    }
    if (mats.recipes.size() != specs.size() || mats.table.size() != specs.size())
        return 5;

    auto expect_kind = [&](size_t i, ::hgl::mtl::MaterialErrorKind kind) -> bool
    {
        if (mats.errors[i] != kind || !mats.table[i])
            return false;
        if (kind == ::hgl::mtl::MaterialErrorKind::None)
            return true;
        return mats.table[i]->fallback_error_kind == kind
            && mats.table[i]->domain == ::hgl::mtl::MaterialDomain::ErrorChecker3D
            && mats.bindings[i].IsValid() == false;
    };

    if (!expect_kind(0, ::hgl::mtl::MaterialErrorKind::MissingMaterialSource)
     || !expect_kind(1, ::hgl::mtl::MaterialErrorKind::None)
     || !expect_kind(2, ::hgl::mtl::MaterialErrorKind::MissingMaterialData)
     || !expect_kind(3, ::hgl::mtl::MaterialErrorKind::InvalidMaterialDataRow)
     || !expect_kind(4, ::hgl::mtl::MaterialErrorKind::MissingTextureResource)
     || mats.fallback != &mats.recipes[1] || !mats.HasErrors())
    {
        GLogError(u8"unexpected material resolution result: %u %u %u %u %u",
                  static_cast<uint32_t>(mats.errors[0]), static_cast<uint32_t>(mats.errors[1]),
                  static_cast<uint32_t>(mats.errors[2]), static_cast<uint32_t>(mats.errors[3]),
                  static_cast<uint32_t>(mats.errors[4]));
        return 6;
    }

    const auto &rule = ::hgl::mtl::GetFallbackMaterialRule(
        ::hgl::mtl::MaterialErrorKind::MissingMaterialData);
    if (rule.domain != ::hgl::mtl::MaterialDomain::ErrorChecker3D)
        return 7;

    GLogInfo(u8"=== TestModelMaterialBinding: 全部测试通过 ===");
    return 0;
}
