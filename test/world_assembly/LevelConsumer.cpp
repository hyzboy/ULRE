#include <hgl/world/assembly/LevelLoader.h>

namespace
{
    using InstantiateFn = bool (*)(const hgl::scene::LevelSpec &,
                                   hgl::ecs::ECSContext *,
                                   hgl::scene::GeometryCreater *,
                                   hgl::world::LevelInstance &,
                                   const hgl::OSString &);
}

int main()
{
    hgl::world::LevelInstance instance;
    if (instance.IsInstantiated())
        return 2;
    if (instance.GetNodeCount() != 0 || instance.GetMaterialCount() != 0)
        return 3;
    if (instance.GetNodeName(0) != nullptr
     || instance.GetNodePrimitive(0) != nullptr
     || instance.GetNodeRecipe(0) != nullptr)
        return 4;

    InstantiateFn instantiate = &hgl::world::LevelLoader::Instantiate;
    return instance.Release() && instantiate ? 0 : 5;
}
