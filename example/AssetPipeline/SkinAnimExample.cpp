#include "AssetProbe.h"
#include <hgl/log/Logger.h>

int main(int argc, char **argv)
{
    hgl::logger::InitLogger(hgl::OSString(OS_TEXT("SkinAnimExample")));
    if (argc < 4) { GLogError(u8"usage: SkinAnimExample <model.geometry> <model.skeleton> <model.anim>"); return 1; }
    const char *geo_tokens[] = { "skin_meta", "skin_joints", "skin_weights" };
    const char *skel_tokens[] = { "SkeletonHeader", "SkeletonBindTRS", "SkeletonInverseBind" };
    const char *anim_tokens[] = { "AnimationHeader", "channel_0_times", "channel_0_values" };
    bool ok = asset_example::FileContainsAll(argv[1], geo_tokens, 3);
    ok = asset_example::FileContainsAll(argv[2], skel_tokens, 3) && ok;
    ok = asset_example::FileContainsAll(argv[3], anim_tokens, 3) && ok;
    return ok ? 0 : 1;
}
