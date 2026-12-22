#include <hgl/app/AppFramework.h>
#include <hgl/render/contracts/VertexAttribDef.h>
#include <hgl/render/vulkan/VK.h>
#include <hgl/scene/geo/GeometryBufferPool.h>
#include <hgl/scene/geo/GeometryCreater.h>
#include <hgl/scene/geo/GeometryVertexFormat.h>
#include <hgl/scene/module/GeometryManager.h>
#include <hgl/scene/assets/LevelSpec.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/world/assembly/LevelLoader.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/Smart.h>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::render;
using namespace hgl::render::vulkan;
using namespace hgl::scene;
using namespace hgl::world;

namespace
{
    bool Check(const bool value, const char *message)
    {
        if (!value)
            GLogError("[TestLevelLoadGPU] %s", message);
        return value;
    }

    GeometryVertexFormat StandardFormat()
    {
        return GeometryVertexFormat{
            {VertexSemantic::Position, VF_V3F},
            {VertexSemantic::TexCoord, VF_V2HF},
            {VertexSemantic::Normal, VF_V2UN8},
        };
    }

    LevelNodeSpec *AddNode(LevelSpec &spec, const char *name, const char *geometry)
    {
        LevelNodeSpec *node = spec.nodes.Create();
        if (!node)
            return nullptr;
        node->name = name;
        node->geometry = geometry;
        return node;
    }

    void InitSpec(LevelSpec &spec, const char *name)
    {
        spec.schema = 1;
        spec.name = name;
        spec.camera = LevelCameraSpec{};
        spec.clear_color = LevelClearColorSpec{};
        spec.materials.Clear();
        spec.nodes.Clear();
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestLevelLoadGPU"));
    AppFramework app(OS_TEXT("TestLevelLoadGPU"));
    if (!app.Init(128, 128))
    {
        GLogWarning("[TestLevelLoadGPU] no Vulkan device or window; skipping");
        (void)app.Close();
        return 77;
    }

    bool ok = true;
    {
        ECSContext *world = app.GetECSContext();
        GraphicsContext *graphics = world ? world->Environment().GetGraphicsContext() : nullptr;
        GeometryManager *geometry_manager = graphics ? graphics->GetGeometryManager() : nullptr;
        GeometryBufferPool *pool = geometry_manager
            ? geometry_manager->CreateGeometryBufferPool(StandardFormat()) : nullptr;
        ok = Check(pool && pool->Init(HGL_SIZE_1MB, HGL_SIZE_1MB, IndexType::U32),
                   "geometry buffer pool initialization failed") && ok;
        GeometryCreater creater(pool);
        ok = Check(graphics && graphics->FindOrLoadMaterialRecipe("PBRSpheres.Lit") != nullptr,
                   "test primitive recipe could not be loaded") && ok;

        LevelInstance instance;
        LevelSpec spec;
        InitSpec(spec, "LevelLoadInvalidArgs");

        ok = Check(!LevelLoader::Instantiate(spec, nullptr, &creater, instance),
                   "null world was accepted") && ok;
        ok = Check(!LevelLoader::Instantiate(spec, world, nullptr, instance),
                   "null geometry creater was accepted") && ok;
        spec.schema = 0;
        ok = Check(!LevelLoader::Instantiate(spec, world, &creater, instance),
                   "unsupported schema was accepted") && ok;
        spec.schema = 1;
        spec.name.Clear();
        ok = Check(!LevelLoader::Instantiate(spec, world, &creater, instance),
                   "empty level name was accepted") && ok;

        // Missing recipe: fails before allocating geometry or entities; partial state must be released.
        InitSpec(spec, "LevelLoadMissingRecipe");
        AddNode(spec, "BadRecipe", "presets:cube")->recipe = "NoSuchRecipe";
        ok = Check(!LevelLoader::Instantiate(spec, world, &creater, instance),
                   "missing material recipe was accepted") && ok;
        ok = Check(!instance.IsInstantiated()
                   && instance.GetNodeCount() == 0
                   && instance.GetMaterialCount() == 0
                   && instance.GetCameraEntityID() == EntityID::Invalid()
                   && instance.GetNodeName(0) == nullptr
                   && instance.GetNodeEntityID(0) == EntityID::Invalid()
                   && instance.GetNodePrimitive(0) == nullptr
                   && instance.GetNodeRecipe(0) == nullptr,
                   "failed instantiate retained public state") && ok;

        // Missing primitive resource: fails before entity creation.
        InitSpec(spec, "LevelLoadMissingPrimitive");
        AddNode(spec, "BadPrimitive", "primitive:res/primitive/not_found.primitive.toml");
        ok = Check(!LevelLoader::Instantiate(spec, world, &creater, instance),
                   "missing primitive asset was accepted") && ok;
        ok = Check(!instance.IsInstantiated() && instance.GetNodeCount() == 0,
                   "missing primitive retained public state") && ok;

        // Partial failure: first node succeeds, second fails after material/node allocation.
        InitSpec(spec, "LevelLoadPartialFailure");
        AddNode(spec, "LoadedSphere", "primitive:res/primitive/pbr_sphere.primitive.toml");
        AddNode(spec, "MissingRecipe", "presets:cube")->recipe = "NoSuchRecipe";
        ok = Check(!LevelLoader::Instantiate(spec, world, &creater, instance),
                   "partial failure was accepted") && ok;
        ok = Check(!instance.IsInstantiated()
                   && instance.GetNodeCount() == 0
                   && instance.GetMaterialCount() == 0
                   && instance.GetNodeName(0) == nullptr
                   && instance.GetNodeEntityID(0) == EntityID::Invalid(),
                   "partial failure retained allocated nodes") && ok;

        // Invalid camera mode: camera entity is created then rejected; cleanup must destroy it and node.
        InitSpec(spec, "LevelLoadInvalidCamera");
        AddNode(spec, "Sphere", "primitive:res/primitive/pbr_sphere.primitive.toml");
        spec.camera.enabled = true;
        spec.camera.mode = static_cast<LevelCameraMode>(99);
        ok = Check(!LevelLoader::Instantiate(spec, world, &creater, instance),
                   "invalid camera mode was accepted") && ok;
        ok = Check(!instance.IsInstantiated()
                   && instance.GetNodeCount() == 0
                   && instance.GetCameraEntityID() == EntityID::Invalid(),
                   "invalid camera failure retained state") && ok;

        // Success path via registry primitive asset (no runtime geometry retirement side effects).
        InitSpec(spec, "LevelLoadSuccess");
        AddNode(spec, "Sphere", "primitive:res/primitive/pbr_sphere.primitive.toml");
        spec.camera.enabled = true;
        spec.camera.mode = LevelCameraMode::ViewModel;
        ok = Check(LevelLoader::Instantiate(spec, world, &creater, instance),
                   "valid level instantiate failed") && ok;
        ok = Check(instance.IsInstantiated()
                   && instance.GetNodeCount() == 1
                   && instance.GetMaterialCount() == 0
                   && instance.GetNodeName(0)
                   && *instance.GetNodeName(0) == "Sphere"
                   && instance.GetNodeEntityID(0).IsValid()
                   && instance.GetNodePrimitive(0) != nullptr
                   && instance.GetNodeRecipe(0) != nullptr
                   && instance.GetCameraEntityID().IsValid()
                   && world->GetEntity(instance.GetNodeEntityID(0)) != nullptr
                   && world->GetEntity(instance.GetCameraEntityID()) != nullptr,
                   "successful level has unexpected instance state") && ok;
        ok = Check(instance.GetNodeName(-1) == nullptr
                   && instance.GetNodeName(1) == nullptr
                   && instance.GetNodeEntityID(1) == EntityID::Invalid()
                   && instance.GetNodePrimitive(1) == nullptr
                   && instance.GetNodeRecipe(1) == nullptr,
                   "node accessors did not reject out-of-range index") && ok;

        // Occupied instance must be rejected without disturbing the existing level.
        LevelSpec second;
        InitSpec(second, "LevelLoadOccupied");
        AddNode(second, "OtherSphere", "primitive:res/primitive/pbr_sphere.primitive.toml");
        ok = Check(!LevelLoader::Instantiate(second, world, &creater, instance),
                   "occupied instance was accepted") && ok;
        ok = Check(instance.IsInstantiated() && instance.GetNodeCount() == 1
                   && instance.GetNodeName(0) && *instance.GetNodeName(0) == "Sphere",
                   "occupied rejection damaged existing instance") && ok;

        ok = Check(instance.Release(), "level instance release failed") && ok;
        ok = Check(!instance.IsInstantiated()
                   && instance.GetNodeCount() == 0
                   && instance.GetMaterialCount() == 0
                   && instance.GetCameraEntityID() == EntityID::Invalid()
                   && instance.GetNodeName(0) == nullptr
                   && instance.GetNodePrimitive(0) == nullptr
                   && instance.GetNodeRecipe(0) == nullptr,
                   "released level retained public state") && ok;
    }

    ok = Check(app.Close().IsTerminalSuccess(), "application close failed") && ok;
    return ok ? 0 : 1;
}
