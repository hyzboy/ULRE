#include "../Shared/AssetProbe.h"
#include <hgl/log/Logger.h>

namespace
{
    struct DefaultAssetCheck
    {
        const char *path;
        const char *const *tokens;
        int token_count;
    };

    const char *kModelTokens[] = { "ModelPackHeader", "ModelPayload" };
    const char *kCollisionTokens[] = { "CollisionHeader", "CollisionVertices", "CollisionIndices", "CollisionHulls" };
    const char *kSkinTokens[] = { "skin_meta", "skin_joints", "skin_weights" };
    const char *kSkinDgfTokens[] = { "skin_meta", "skin_joints", "skin_weights", "cluster_header", "cluster_descriptors", "cluster_dgf_blocks" };
    const char *kSkeletonTokens[] = { "SkeletonHeader", "SkeletonBindTRS", "SkeletonInverseBind" };
    const char *kAnimTokens[] = { "AnimationHeader", "channel_0_meta" };
    const char *kMorphTokens[] = { "morph_meta" };

    const DefaultAssetCheck kDefaults[] = {
        { "res/model/Duck.ModelAsset/Duck.model", kModelTokens, 2 },
        { "res/model/Duck.ModelAsset/Duck.collision", kCollisionTokens, 4 },
        { "res/model/SimpleCollision.ModelAsset/SimpleCollision.model", kModelTokens, 2 },
        { "res/model/CesiumMan.ModelAsset/CesiumMan.geometry", kSkinDgfTokens, 6 },
        { "res/model/CesiumMan.ModelAsset/CesiumMan.Armature.skeleton", kSkeletonTokens, 3 },
        { "res/model/CesiumMan.ModelAsset/CesiumMan.anim0.anim", kAnimTokens, 2 },
        { "res/model/RiggedFigure.ModelAsset/RiggedFigure.geometry", kSkinTokens, 3 },
        { "res/model/RiggedFigure.ModelAsset/RiggedFigure.Armature.skeleton", kSkeletonTokens, 3 },
        { "res/model/RiggedFigure.ModelAsset/RiggedFigure.anim0.anim", kAnimTokens, 2 },
        { "res/model/AnimatedMorphCube.ModelAsset/AnimatedMorphCube.geometry", kMorphTokens, 1 },
        { "res/model/AnimatedMorphCube.ModelAsset/AnimatedMorphCube.Square.anim", kAnimTokens, 2 },
        { "res/model/SimpleMorph.ModelAsset/SimpleMorph.geometry", kMorphTokens, 1 },
        { "res/model/SimpleMorph.ModelAsset/SimpleMorph.anim0.anim", kAnimTokens, 2 },
    };
}

int main(int argc, char **argv)
{
    hgl::logger::InitLogger(hgl::OSString(OS_TEXT("VerifyAssetPipeline")));
    if (argc < 2)
    {
        bool ok = true;
        for (const auto &entry : kDefaults)
            ok = asset_example::FileContainsAll(entry.path, entry.tokens, entry.token_count) && ok;
        GLogInfo(u8"VerifyAssetPipeline defaults: %d assets checked, result=%s",
                 static_cast<int>(sizeof(kDefaults) / sizeof(kDefaults[0])), ok ? "PASS" : "FAIL");
        return ok ? 0 : 1;
    }

    int failed = 0;
    for (int i = 1; i < argc; ++i)
    {
        if (!asset_example::FileContainsAll(argv[i], nullptr, 0))
            ++failed;
    }
    return failed == 0 ? 0 : 1;
}
