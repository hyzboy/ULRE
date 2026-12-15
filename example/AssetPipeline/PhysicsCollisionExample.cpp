#include "AssetProbe.h"
#include <hgl/log/Logger.h>

int main(int argc, char **argv)
{
    hgl::logger::InitLogger(hgl::OSString(OS_TEXT("PhysicsCollisionExample")));
    if (argc < 2) { GLogError(u8"usage: PhysicsCollisionExample <model.collision>"); return 1; }
    const char *tokens[] = { "CollisionHeader", "CollisionVertices", "CollisionIndices" };
    return asset_example::FileContainsAll(argv[1], tokens, 3) ? 0 : 1;
}
