#include <hgl/scene/assets/LevelAssetFile.h>
#include <hgl/scene/vulkan/assets/LevelAssetRegistry.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <cstring>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

using namespace hgl;
using namespace hgl::scene;

namespace
{
    constexpr char kValidLevel[] =
        "schema = 1\n"
        "name = \"LevelTest\"\n"
        "\n"
        "[camera]\n"
        "mode = \"view_model\"\n"
        "target = [0.0, 0.0, 0.0]\n"
        "distance = 14.0\n"
        "yaw = 45.0\n"
        "pitch = -20.0\n"
        "main = true\n"
        "\n"
        "[clear_color]\n"
        "value = [0.18, 0.18, 0.20, 1.0]\n"
        "\n"
        "[[materials]]\n"
        "name = \"lit\"\n"
        "type = \"PBRSurface\"\n"
        "base_color = [0.8, 0.7, 0.6, 1.0]\n"
        "metallic = 0.3\n"
        "\n"
        "[materials.textures]\n"
        "base_color = \"res/image/pbr/albedo.png\"\n"
        "normal = \"res/image/pbr/normal.png\"\n"
        "\n"
        "[[materials]]\n"
        "name = \"glow\"\n"
        "type = \"EmissiveSurface\"\n"
        "color = [1.0, 0.4, 0.2, 1.0]\n"
        "\n"
        "[[materials]]\n"
        "name = \"glass\"\n"
        "type = \"TransmissionSurface\"\n"
        "trans_color = [0.9, 0.95, 1.0, 0.6]\n"
        "\n"
        "[[nodes]]\n"
        "name = \"Root\"\n"
        "geometry = \"presets:sphere_64\"\n"
        "recipe = \"06b.BasicLit.Lit\"\n"
        "material = \"lit\"\n"
        "mobility = \"static\"\n"
        "\n"
        "[[nodes]]\n"
        "name = \"Child\"\n"
        "parent = \"Root\"\n"
        "geometry = \"presets:cube\"\n"
        "recipe = \"06b.BasicLit.Lit\"\n"
        "material = \"glow\"\n"
        "transform.position = [1.0, 2.0, 3.0]\n"
        "transform.rotation_axis = [0.0, 0.0, 1.0]\n"
        "transform.rotation_angle_deg = 30.0\n";

    bool Parse(const char *text, LevelSpec &spec)
    {
        return ParseLevelSpec(text, std::strlen(text), OS_TEXT("TestLevelFile"), spec);
    }

    bool TestValidLevel()
    {
        LevelSpec spec;
        if (!Parse(kValidLevel, spec))
            return false;

        if (spec.name != "LevelTest" || spec.schema != 1
            || spec.materials.GetCount() != 3 || spec.nodes.GetCount() != 2)
            return false;
        if (!spec.camera.enabled
            || spec.camera.mode != LevelCameraMode::ViewModel
            || spec.camera.distance != 14.0f
            || !spec.clear_color.enabled
            || spec.clear_color.value.x != 0.18f)
            return false;
        if (spec.materials[0]->type != LevelMaterialType::PBRSurface
            || spec.materials[1]->type != LevelMaterialType::EmissiveSurface
            || spec.materials[2]->type != LevelMaterialType::TransmissionSurface)
            return false;
        if (spec.materials[0]->textures.GetCount() != 2
            || spec.materials[0]->textures[0]->name != "base_color"
            || spec.materials[0]->textures[0]->uri != OS_TEXT("res/image/pbr/albedo.png")
            || !spec.materials[0]->textures[0]->required)
            return false;
        if (spec.nodes[0]->mobility != "static"
            || spec.nodes[1]->parent != "Root"
            || spec.nodes[1]->transform.position.y != 2.0f
            || spec.nodes[1]->transform.rotation_angle_deg != 30.0f)
            return false;
        return true;
    }

    bool TestInvalidLevels()
    {
        constexpr char kUnknownRootKey[] =
            "schema = 1\nname = \"Bad\"\nunknown = true\n"
            "[[nodes]]\nname = \"N\"\ngeometry = \"presets:cube\"\nrecipe = \"R\"\n";
        constexpr char kWrongMaterialKey[] =
            "schema = 1\nname = \"Bad\"\n"
            "[[materials]]\nname = \"m\"\ntype = \"EmissiveSurface\"\nmetallic = 0.5\n"
            "[[nodes]]\nname = \"N\"\ngeometry = \"presets:cube\"\nrecipe = \"R\"\nmaterial = \"m\"\n";
        constexpr char kDuplicateTextureSlot[] =
            "schema = 1\nname = \"Bad\"\n"
            "[[materials]]\nname = \"m\"\ntype = \"PBRSurface\"\n"
            "textures = [{ name = \"normal\", uri = \"a\" }, { name = \"normal\", uri = \"b\" }]\n"
            "[[nodes]]\nname = \"N\"\ngeometry = \"presets:cube\"\nrecipe = \"R\"\nmaterial = \"m\"\n";
        constexpr char kMissingReference[] =
            "schema = 1\nname = \"Bad\"\n"
            "[[nodes]]\nname = \"N\"\ngeometry = \"presets:cube\"\nrecipe = \"R\"\nmaterial = \"missing\"\n";
        constexpr char kUnsupportedGeometry[] =
            "schema = 1\nname = \"Bad\"\n"
            "[[nodes]]\nname = \"N\"\ngeometry = \"sphere_64\"\nrecipe = \"R\"\n";
        constexpr char kParentCycle[] =
            "schema = 1\nname = \"Bad\"\n"
            "[[nodes]]\nname = \"A\"\nparent = \"B\"\ngeometry = \"presets:cube\"\nrecipe = \"R\"\n"
            "[[nodes]]\nname = \"B\"\nparent = \"A\"\ngeometry = \"presets:cube\"\nrecipe = \"R\"\n";
        constexpr char kWrongVersion[] =
            "schema = 2\nname = \"Bad\"\n"
            "[[nodes]]\nname = \"N\"\ngeometry = \"presets:cube\"\nrecipe = \"R\"\n";
        constexpr char kInvalidCamera[] =
            "schema = 1\nname = \"Bad\"\n"
            "[camera]\nmode = \"not_a_camera\"\n"
            "[[nodes]]\nname = \"N\"\ngeometry = \"presets:cube\"\nrecipe = \"R\"\n";
        constexpr char kInvalidClearColor[] =
            "schema = 1\nname = \"Bad\"\n"
            "[clear_color]\nvalue = [0.0, 0.0, 0.0, 1.0e999]\n"
            "[[nodes]]\nname = \"N\"\ngeometry = \"presets:cube\"\nrecipe = \"R\"\n";

        LevelSpec spec;
        return !Parse(kUnknownRootKey, spec)
            && !Parse(kWrongMaterialKey, spec)
            && !Parse(kDuplicateTextureSlot, spec)
            && !Parse(kMissingReference, spec)
            && !Parse(kUnsupportedGeometry, spec)
            && !Parse(kParentCycle, spec)
            && !Parse(kWrongVersion, spec)
            && !Parse(kInvalidCamera, spec)
            && !Parse(kInvalidClearColor, spec);
    }

    bool TestBasicLitMeshesLevelFile()
    {
        LevelSpec spec;
        if (!LoadLevelSpecFromTOML(
                OS_TEXT("example/Material/BasicLitMeshes.level.toml"),
                spec))
            return false;

        return spec.name == "BasicLitMeshes"
            && spec.materials.GetCount() == 1
            && spec.materials[0]->textures.GetCount() == 3
            && spec.nodes.GetCount() == 12;
    }

    bool TestGeometryReferenceKinds()
    {
        constexpr char kGeometryAssetLevel[] =
            "schema = 1\nname = \"GeometryAssetLevel\"\n"
            "[[nodes]]\nname = \"Geo\"\n"
            "geometry = \"geo:../../res/geo/unit_sphere.geo.toml\"\n"
            "recipe = \"Core.PBR.Lit\"\n";
        constexpr char kPrimitiveAssetLevel[] =
            "schema = 1\nname = \"PrimitiveAssetLevel\"\n"
            "[[nodes]]\nname = \"Primitive\"\n"
            "geometry = \"primitive:../../res/primitive/sphere.primitive.toml\"\n";
        constexpr char kMissingGeometryRecipe[] =
            "schema = 1\nname = \"MissingRecipe\"\n"
            "[[nodes]]\nname = \"Geo\"\ngeometry = \"geo:res/geo/unit_sphere.geo.toml\"\n";

        LevelSpec spec;
        if (!Parse(kGeometryAssetLevel, spec)
            || spec.nodes.GetCount() != 1
            || spec.nodes[0]->recipe != "Core.PBR.Lit")
            return false;

        if (!Parse(kPrimitiveAssetLevel, spec)
            || spec.nodes.GetCount() != 1
            || !spec.nodes[0]->recipe.IsEmpty())
            return false;

        if (Parse(kMissingGeometryRecipe, spec))
            return false;

        // `model` 节点：与 geometry 二选一，recipe 必填（.material 兜底）。
        constexpr char kModelLevel[] =
            "schema = 1\nname = \"ModelLevel\"\n"
            "[[nodes]]\nname = \"Model\"\n"
            "model = \"../../res/model/castle.model\"\n"
            "recipe = \"Core.PBR.Lit\"\n";
        constexpr char kModelWithoutRecipe[] =
            "schema = 1\nname = \"ModelNoRecipe\"\n"
            "[[nodes]]\nname = \"Model\"\nmodel = \"castle.model\"\n";
        constexpr char kModelWithGeometry[] =
            "schema = 1\nname = \"ModelBoth\"\n"
            "[[nodes]]\nname = \"Model\"\n"
            "model = \"castle.model\"\ngeometry = \"presets:cube\"\nrecipe = \"R\"\n";

        LevelSpec model_spec;
        if (!Parse(kModelLevel, model_spec)
            || model_spec.nodes.GetCount() != 1
            || model_spec.nodes[0]->model != "../../res/model/castle.model")
            return false;

        LevelSpec throwaway;
        return !Parse(kModelWithoutRecipe, throwaway)
            && !Parse(kModelWithGeometry, throwaway);
    }

    bool TestLevelAssetRegistry()
    {
        LevelAssetRegistry registry;
        LevelAsset *first = registry.GetOrLoad(
            OS_TEXT("example/Material/BasicLitMeshes.level.toml"));
        LevelAsset *second = registry.GetOrLoad(
            OS_TEXT("example\\Material\\BasicLitMeshes.level.toml"));

        return first
            && first == second
            && registry.GetCount() == 1
            && registry.FindByFilename(
                   OS_TEXT("example/Material/BasicLitMeshes.level.toml")) == first;
    }

    // ── c51：关卡定义的身份层与借用期保护 ─────────────────────────────────
    bool TestLevelHandleIdentity()
    {
        LevelAssetRegistry registry;

        const OSString path = OS_TEXT("example/Material/BasicLitMeshes.level.toml");
        const LevelHandle handle = registry.GetOrLoadHandle(path);

        if (!handle.IsValid())
            return false;

        LevelAsset *asset = registry.FindByFilename(path);
        if (!asset || registry.HandleOf(asset) != handle)
            return false;
        if (!registry.IsLevelHandleAlive(handle))
            return false;

        // 同一 URI 再取必须拿到**同一个身份**（不是新发一个）。
        if (registry.GetOrLoadHandle(path) != handle)
            return false;

        {
            auto borrow = registry.BorrowLevel(handle);
            if (!borrow || borrow.Get() != asset)
                return false;

            // 借用期 Clear 必须被拒绝**且如实报告**：否则载荷会在借用者脚下被释放。
            const int before = registry.GetCount();
            if (registry.Clear() != LevelAssetRegistry::ClearResult::BlockedBorrowed)
                return false;
            if (registry.GetCount() != before || !registry.IsLevelHandleAlive(handle))
                return false;

            // R2-a：关闭准入后不得再发新身份，但已持有的借用仍可读完。
            registry.BeginClose();
            if (registry.GetOrLoadHandle(path).IsValid())
                return false;
            if (registry.BorrowLevel(handle))
                return false;

            // 已持有借用不受关闭准入影响：载荷仍可读。
            if (!borrow || borrow->GetFilename().IsEmpty())
                return false;
        }

        if (registry.Clear() != LevelAssetRegistry::ClearResult::Cleared)
            return false;

        return registry.GetCount() == 0
            && !registry.IsLevelHandleAlive(handle)
            && !registry.BorrowLevel(handle);
    }

    bool TestLevelFlatBuffersFile()
    {
        const OSString filename =
            OS_TEXT("build/Testing/Temporary/level_asset_roundtrip.level.fb");
        hgl::filesystem::FileDelete(filename);

        LevelSpec source;
        if (!Parse(kValidLevel, source))
            return false;
        if (!SaveLevelSpecToFlatBuffers(source, filename))
            return false;

        LevelSpec loaded;
        const bool load_ok = LoadLevelSpecFromFile(filename, loaded);
        hgl::filesystem::FileDelete(filename);
        return load_ok
            && loaded.name == source.name
            && loaded.camera.enabled == source.camera.enabled
            && loaded.camera.mode == source.camera.mode
            && loaded.camera.distance == source.camera.distance
            && loaded.clear_color.enabled == source.clear_color.enabled
            && loaded.clear_color.value == source.clear_color.value
            && loaded.materials.GetCount() == source.materials.GetCount()
            && loaded.materials[0]->textures.GetCount() == 2
            && loaded.nodes.GetCount() == source.nodes.GetCount();
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestLevelFile"));
    if (!TestValidLevel()
        || !TestInvalidLevels()
        || !TestBasicLitMeshesLevelFile()
        || !TestGeometryReferenceKinds()
        || !TestLevelAssetRegistry()
        || !TestLevelHandleIdentity()
        || !TestLevelFlatBuffersFile())
    {
        GLogError(u8"=== TestLevelFile: 测试失败 ===");
        return 1;
    }

    GLogInfo(u8"=== TestLevelFile: 全部测试通过 ===");
    return 0;
}
